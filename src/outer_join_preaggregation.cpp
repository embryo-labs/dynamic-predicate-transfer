#include "rpt_extension.hpp"

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/optimizer/aggregate_function_rewriter.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/bound_statement.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_subquery_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/planner_extension.hpp"

namespace duckdb {
namespace {

static bool IsPrimaryKeyColumn(LogicalGet &get, ColumnBinding binding) {
	auto table = get.GetTable();
	auto col = binding.column_index.GetIndex();
	if (!table || !table->IsDuckTable() || !table->GetPrimaryKey() || binding.table_index != get.table_index ||
	    col >= get.GetColumnIds().size() || get.GetColumnIds()[col].IsVirtualColumn() ||
	    get.GetColumnIds()[col].IsPushdownExtract()) {
		return false;
	}
	auto keys = table->GetPrimaryKey()->Cast<UniqueConstraint>().GetLogicalIndexes(table->GetColumns());
	return keys.size() == 1 && get.GetColumnIds()[col].GetPrimaryIndex() == keys[0].index;
}

static bool IsReadOnlyGroupPlan(const LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_EXPLAIN && op.children.size() == 1) {
		return IsReadOnlyGroupPlan(*op.children[0]);
	}
	if (op.type == LogicalOperatorType::LOGICAL_DEPENDENT_JOIN || op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE || op.type == LogicalOperatorType::LOGICAL_COPY_TO_FILE ||
	    op.type == LogicalOperatorType::LOGICAL_COPY_DATABASE || op.type == LogicalOperatorType::LOGICAL_SECURE_VIEW ||
	    op.type >= LogicalOperatorType::LOGICAL_INSERT) {
		return false;
	}
	for (auto &child : op.children) {
		if (!IsReadOnlyGroupPlan(*child)) {
			return false;
		}
	}
	return true;
}

// Fold literal casts and arithmetic on a copy before checking whether a
// preserved-side predicate could throw when evaluated at a different point.
static void FoldGroupConstants(ClientContext &context, unique_ptr<Expression> &expr) {
	ExpressionIterator::EnumerateChildren(*expr,
	                                      [&](unique_ptr<Expression> &child) { FoldGroupConstants(context, child); });
	if (expr->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || !expr->IsFoldable() || expr->IsVolatile() ||
	    expr->HasParameter()) {
		return;
	}
	auto &fn = expr->Cast<BoundFunctionExpression>().Function();
	if (expr->GetExpressionType() != ExpressionType::OPERATOR_CAST &&
	    (fn.GetCatalogName() != "system" || fn.GetSchemaName() != "main" ||
	     (fn.GetName() != "+" && fn.GetName() != "-"))) {
		return;
	}
	for (auto &child : expr->Cast<BoundFunctionExpression>().GetChildren()) {
		if (child->GetExpressionType() != ExpressionType::VALUE_CONSTANT) {
			return;
		}
	}
	Value result;
	if (ExpressionExecutor::TryEvaluateScalar(context, *expr, result)) {
		expr = make_uniq<BoundConstantExpression>(std::move(result));
	}
}

static bool ReferencesOnly(const Expression &expr, const vector<ColumnBinding> &columns) {
	if (expr.GetExpressionType() == ExpressionType::BOUND_COLUMN_REF) {
		auto &ref = expr.Cast<BoundColumnRefExpression>();
		return !ref.Depth() && std::find(columns.begin(), columns.end(), ref.Binding()) != columns.end();
	}
	bool valid = expr.GetExpressionType() != ExpressionType::BOUND_REF;
	ExpressionIterator::EnumerateChildren(expr,
	                                      [&](const Expression &child) { valid &= ReferencesOnly(child, columns); });
	return valid;
}

static bool SafeToMove(ClientContext &context, const Expression &expr) {
	if (expr.IsVolatile() || expr.HasParameter() || expr.HasSubquery()) {
		return false;
	}
	if (!expr.CanThrow()) {
		return true;
	}
	auto checked = expr.Copy();
	FoldGroupConstants(context, checked);
	return !checked->CanThrow();
}

// The product of a signed value up to 64 bits and a BIGINT match count
// fits in HUGEINT. A NULL value stays NULL for every duplicated row.
static bool IsIntegralSumInput(ClientContext &context, const Expression &arg, const vector<ColumnBinding> &columns,
                               Value *null_value = nullptr) {
	auto kind = arg.GetReturnType().id();
	if (kind != LogicalTypeId::TINYINT && kind != LogicalTypeId::SMALLINT && kind != LogicalTypeId::INTEGER &&
	    kind != LogicalTypeId::BIGINT) {
		return false;
	}
	if (arg.GetExpressionType() != ExpressionType::BOUND_COLUMN_REF &&
	    arg.GetExpressionType() != ExpressionType::OPERATOR_COALESCE &&
	    arg.GetExpressionClass() != ExpressionClass::BOUND_CASE) {
		return false;
	}
	if (!ReferencesOnly(arg, columns) || !SafeToMove(context, arg)) {
		return false;
	}
	bool has_column = false;
	if (null_value) {
		auto value = arg.Copy();
		FoldGroupConstants(context, value);
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(value, [&](auto &ref, auto &part) {
			has_column = true;
			part = make_uniq<BoundConstantExpression>(Value(ref.GetReturnType()));
		});
		Value missing;
		if (!has_column || !ExpressionExecutor::TryEvaluateScalar(context, *value, missing)) {
			return false;
		}
		*null_value = missing.DefaultCastAs(LogicalType::HUGEINT);
	} else {
		ExpressionIterator::VisitExpression<BoundColumnRefExpression>(arg, [&](auto &) { has_column = true; });
	}
	return has_column;
}

// A partial COUNT is combined by SUM(BIGINT), whose return type is HUGEINT.
// Preserve the original BIGINT at every bound reference to the aggregate.
static void RestoreCountType(ClientContext &context, LogicalOperator &consumer, ColumnBinding binding) {
	for (auto &expr : consumer.expressions) {
		ExpressionIterator::EnumerateExpression(expr, [&](unique_ptr<Expression> &part) {
			if (part->GetExpressionType() == ExpressionType::BOUND_COLUMN_REF &&
			    part->GetReturnType() == LogicalType::BIGINT &&
			    part->Cast<BoundColumnRefExpression>().Binding() == binding) {
				auto alias = part->GetAlias();
				auto ref = make_uniq<BoundColumnRefExpression>(LogicalType::HUGEINT, binding);
				part = BoundCastExpression::AddCastToType(context, std::move(ref), LogicalType::BIGINT);
				part->SetAlias(alias);
			}
		});
	}
}

struct PartialAggregate {
	idx_t slot;
	Identifier combine;
	Value unmatched;
};

// A partial aggregate moves to the right input; a weighted aggregate stays
// above the join and accounts for the copies removed from the right input.
struct Preaggregation {
	vector<PartialAggregate> partials;
	vector<idx_t> weighted;

	bool ClassifyCount(const BoundAggregateExpression &agg, idx_t slot, ClientContext &context, LogicalGet &right,
	                   const vector<ColumnBinding> &left, bool grouped_on_key, bool can_rebind_count) {
		auto &arg = *agg.GetChildren()[0];
		bool column = arg.GetExpressionType() == ExpressionType::BOUND_COLUMN_REF;
		bool on_right = column && arg.Cast<BoundColumnRefExpression>().Binding().table_index == right.table_index;
		if (auto &filter = agg.GetFilter()) {
			if (!column || filter->IsVolatile() || filter->HasParameter() || filter->HasSubquery() ||
			    !ReferencesOnly(*filter, on_right ? right.GetColumnBindings() : left)) {
				return false;
			}
			// Moving a filtered count to the right input evaluates its predicate even on unmatched keys.
			if (on_right ? (agg.IsDistinct() || !SafeToMove(context, *filter)) : !agg.IsDistinct()) {
				return false;
			}
		}
		if (!column) {
			return agg.IsDistinct() && SafeToMove(context, arg) && ReferencesOnly(arg, left);
		}
		if (arg.Cast<BoundColumnRefExpression>().Depth() || (!on_right && !ReferencesOnly(arg, left))) {
			return false;
		}
		if (agg.IsDistinct()) {
			if (!on_right) {
				return true;
			}
			// A primary key occurs at most once in each right-side group.
			if (!grouped_on_key || !arg.GetReturnType().IsIntegral() ||
			    !IsPrimaryKeyColumn(right, arg.Cast<BoundColumnRefExpression>().Binding())) {
				return false;
			}
			partials.push_back({slot, Identifier("max"), Value::BIGINT(0)});
		} else if (!can_rebind_count) {
			return false;
		} else if (on_right) {
			partials.push_back({slot, Identifier("sum"), Value::BIGINT(0)});
		} else {
			weighted.push_back(slot);
		}
		return true;
	}

	bool Classify(ClientContext &context, const LogicalAggregate &group, idx_t slot, LogicalGet &right,
	              const vector<ColumnBinding> &left, bool grouped_on_key, bool can_rebind_count) {
		auto &agg = group.expressions[slot]->Cast<BoundAggregateExpression>();
		auto &fn = agg.Function();
		auto &name = fn.GetName();
		auto &args = agg.GetChildren();
		if (args.empty() || agg.GetOrderBys() || agg.StateExportMode() != AggregateStateExportMode::NONE ||
		    fn.GetCatalogName() != "system" || fn.GetSchemaName() != "main") {
			return false;
		}
		if (agg.IsDistinct() && !agg.GetFilter() && (name == "string_agg" || name == "list" || name == "array_agg")) {
			bool has_column = false;
			for (auto &arg : args) {
				if (arg->GetExpressionType() == ExpressionType::VALUE_CONSTANT) {
					continue;
				}
				if (arg->GetExpressionType() != ExpressionType::BOUND_COLUMN_REF || !ReferencesOnly(*arg, left)) {
					return false;
				}
				has_column = true;
			}
			return has_column;
		}
		if (args.size() != 1) {
			return false;
		}
		auto &arg = *args[0];
		if (name == "count") {
			return ClassifyCount(agg, slot, context, right, left, grouped_on_key, can_rebind_count);
		}
		if (agg.IsDistinct() || agg.GetFilter()) {
			return false;
		}
		if (name == "avg") {
			// Uniform repetition within a group preserves this average.
			return grouped_on_key && arg.GetReturnType() != LogicalType::BIGINT &&
			       IsIntegralSumInput(context, arg, left);
		}
		if ((name == "min" || name == "max") && arg.GetExpressionType() == ExpressionType::BOUND_COLUMN_REF) {
			bool on_right = arg.Cast<BoundColumnRefExpression>().Binding().table_index == right.table_index;
			auto &type = arg.GetReturnType();
			if (arg.Cast<BoundColumnRefExpression>().Depth() ||
			    !(type.IsIntegral() || type.id() == LogicalTypeId::DATE || LogicalType::TypeIsTimestamp(type))) {
				return false;
			}
			if (on_right) {
				partials.push_back({slot, name, Value(agg.GetReturnType())});
			}
			return on_right || ReferencesOnly(arg, left);
		}
		if (name == "sum" && agg.GetReturnType() == LogicalType::HUGEINT) {
			if (IsIntegralSumInput(context, arg, left)) {
				weighted.push_back(slot);
				return true;
			}
			Value unmatched;
			if (IsIntegralSumInput(context, arg, right.GetColumnBindings(), &unmatched)) {
				partials.push_back({slot, name, std::move(unmatched)});
				return true;
			}
		}
		return false;
	}
};

static unique_ptr<Expression> IfNull(unique_ptr<Expression> test, Value fallback, unique_ptr<Expression> value) {
	auto absent = make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN);
	absent->GetChildrenMutable().push_back(std::move(test));
	return make_uniq<BoundCaseExpression>(std::move(absent), make_uniq<BoundConstantExpression>(std::move(fallback)),
	                                      std::move(value));
}

static void ApplyPreaggregation(PlannerExtensionInput &input, LogicalAggregate &group, LogicalComparisonJoin &join,
                                const vector<LogicalOperator *> &consumers, const Preaggregation &plan) {
	auto &on = join.conditions[0];
	auto group_index = input.binder.GenerateTableIndex();
	auto aggregate_index = input.binder.GenerateTableIndex();
	vector<unique_ptr<Expression>> inner_counts;
	FunctionBinder binder(input.context);
	// Both rewrite forms preserve the aggregate's output slot and its consumers' bound types.
	auto combine = [&](idx_t slot, const Identifier &function, unique_ptr<Expression> value) {
		auto original = std::move(group.expressions[slot]);
		auto aggregate = GetBuiltinAggregateFunction(input.context, function, {value->GetReturnType()});
		vector<unique_ptr<Expression>> args;
		args.push_back(std::move(value));
		auto combined = binder.BindAggregateFunction(std::move(aggregate), std::move(args));
		combined->SetAlias(original->GetAlias());
		if (combined->GetReturnType() != original->GetReturnType()) {
			for (auto *consumer : consumers) {
				RestoreCountType(input.context, *consumer, ColumnBinding(group.aggregate_index, ProjectionIndex(slot)));
			}
		}
		group.expressions[slot] = std::move(combined);
		return original;
	};
	for (auto &entry : plan.partials) {
		auto &count = group.expressions[entry.slot];
		auto type = count->GetReturnType();
		unique_ptr<Expression> partial_value = make_uniq<BoundColumnRefExpression>(
		    type, ColumnBinding(aggregate_index, ProjectionIndex(inner_counts.size())));
		if (!entry.unmatched.IsNull()) {
			// A matched group can have an all-NULL sum. Only replace an absent group.
			auto key = make_uniq<BoundColumnRefExpression>(on.GetRHS().GetReturnType(),
			                                               ColumnBinding(group_index, ProjectionIndex(0)));
			partial_value = IfNull(std::move(key), entry.unmatched, std::move(partial_value));
		}
		auto original = combine(entry.slot, entry.combine, std::move(partial_value));
		original->Cast<BoundAggregateExpression>().GetAggregateTypeMutable() = AggregateType::NON_DISTINCT;
		inner_counts.push_back(std::move(original));
	}
	if (!plan.weighted.empty()) {
		auto weight_binding = ColumnBinding(aggregate_index, ProjectionIndex(inner_counts.size()));
		vector<unique_ptr<Expression>> empty;
		inner_counts.push_back(binder.BindAggregateFunction(
		    GetBuiltinAggregateFunction(input.context, "count_star", {}), std::move(empty)));
		for (auto idx : plan.weighted) {
			auto &expr = group.expressions[idx];
			auto &argument = expr->Cast<BoundAggregateExpression>().GetChildren()[0];
			auto weight = make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_COALESCE, LogicalType::BIGINT);
			weight->GetChildrenMutable().push_back(
			    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, weight_binding));
			weight->GetChildrenMutable().push_back(make_uniq<BoundConstantExpression>(Value::BIGINT(1)));
			unique_ptr<Expression> contribution;
			if (expr->Cast<BoundAggregateExpression>().Function().GetName() == "count") {
				contribution = IfNull(argument->Copy(), Value::BIGINT(0), std::move(weight));
			} else {
				vector<unique_ptr<Expression>> factors;
				factors.push_back(
				    BoundCastExpression::AddCastToType(input.context, argument->Copy(), LogicalType::HUGEINT));
				factors.push_back(
				    BoundCastExpression::AddCastToType(input.context, std::move(weight), LogicalType::HUGEINT));
				contribution = BindBuiltinScalarExpression(input.context, "*", std::move(factors));
			}
			combine(idx, Identifier("sum"), std::move(contribution));
		}
	}
	auto partial = make_uniq<LogicalAggregate>(group_index, aggregate_index, std::move(inner_counts));
	partial->groups.push_back(on.GetRHS().Copy());
	partial->children.push_back(std::move(join.children[1]));
	partial->ResolveOperatorTypes();
	auto group_ref = make_uniq<BoundColumnRefExpression>(on.GetRHS().GetReturnType(),
	                                                     ColumnBinding(group_index, ProjectionIndex(0)));
	join.conditions[0] = JoinCondition(on.GetLHS().Copy(), std::move(group_ref), ExpressionType::COMPARE_EQUAL);
	join.children[1] = std::move(partial);
	group.children[0]->ResolveOperatorTypes();
}

static bool TryPregroupJoin(PlannerExtensionInput &input, LogicalAggregate &group, LogicalComparisonJoin &join,
                            const vector<reference<LogicalOperator>> &ancestors,
                            const vector<LogicalOperator *> &consumers, bool prefer_group_table) {
	auto &source = *group.children[0];
	const bool filtered = source.type == LogicalOperatorType::LOGICAL_FILTER;
	if (join.conditions.size() != 1 ||
	    (ancestors.empty() && join.children[0]->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) ||
	    join.children[1]->type != LogicalOperatorType::LOGICAL_GET) {
		return false;
	}
	auto &fact = join.children[1]->Cast<LogicalGet>();
	auto &on = join.conditions[0];
	if (!on.IsComparison() || on.GetComparisonType() != ExpressionType::COMPARE_EQUAL ||
	    on.GetLHS().GetExpressionType() != ExpressionType::BOUND_COLUMN_REF ||
	    on.GetRHS().GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
		return false;
	}
	auto fk = on.GetRHS().Cast<BoundColumnRefExpression>().Binding();
	if (fact.function.GetName() != "seq_scan" || fk.table_index != fact.table_index ||
	    IsPrimaryKeyColumn(fact, fk)) {
		return false;
	}
	bool grouped_on_key = false;
	bool grouped_on_same_table = false;
	auto left = join.children[0]->GetColumnBindings();
	for (auto &parent : ancestors) {
		bool independent = true;
		LogicalOperatorVisitor::EnumerateExpressions(parent.get(), [&](unique_ptr<Expression> *expr) {
			ExpressionIterator::EnumerateExpression(*expr, [&](const Expression &part) {
				if (part.GetExpressionType() == ExpressionType::BOUND_COLUMN_REF) {
					auto &ref = part.Cast<BoundColumnRefExpression>();
					independent &= !ref.Depth() && ref.Binding().table_index != fact.table_index;
				} else if (part.GetExpressionClass() == ExpressionClass::BOUND_SUBQUERY) {
					independent &= !part.Cast<BoundSubqueryExpression>().IsCorrelated();
				} else if (part.GetExpressionType() == ExpressionType::BOUND_REF) {
					independent = false;
				}
			});
		});
		if (!independent) {
			return false;
		}
		for (auto binding : parent.get().children[1]->GetColumnBindings()) {
			left.push_back(binding);
		}
	}
	if (filtered) {
		if (!source.Cast<LogicalFilter>().projection_map.empty()) {
			return false;
		}
		for (auto &predicate : source.expressions) {
			if (!SafeToMove(input.context, *predicate) || !ReferencesOnly(*predicate, left)) {
				return false;
			}
		}
	}

	for (auto &key : group.groups) {
		if (key->GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
			return false;
		}
		auto id = key->Cast<BoundColumnRefExpression>().Binding();
		if (std::find(left.begin(), left.end(), id) == left.end()) {
			return false;
		}
		const auto lhs = on.GetLHS().Cast<BoundColumnRefExpression>().Binding();
		grouped_on_key |= id == lhs;
		grouped_on_same_table |= id.table_index == lhs.table_index;
	}
	if (group.groups.empty() || prefer_group_table != grouped_on_same_table) {
		return false;
	}
	Preaggregation plan;
	for (idx_t slot = 0; slot < group.expressions.size(); ++slot) {
		if (!plan.Classify(input.context, group, slot, fact, left, grouped_on_key, !consumers.empty())) {
			return false;
		}
	}
	if ((plan.partials.empty() && plan.weighted.empty()) || plan.partials.size() == group.expressions.size()) {
		return false;
	}
	ApplyPreaggregation(input, group, join, consumers, plan);
	return true;
}

static bool HasOuterJoinAverage(const LogicalOperator &op) {
	if (op.type != LogicalOperatorType::LOGICAL_PROJECTION ||
	    op.children[0]->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		return false;
	}
	auto &group = op.children[0]->Cast<LogicalAggregate>();
	if (group.children[0]->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN || group.expressions.size() < 2) {
		return false;
	}
	auto &join = group.children[0]->Cast<LogicalComparisonJoin>();
	if (join.join_type != JoinType::LEFT || join.conditions.size() != 1 || !join.conditions[0].IsComparison()) {
		return false;
	}
	for (auto &key : group.groups) {
		if (key->Equals(join.conditions[0].GetLHS())) {
			return false;
		}
	}
	for (auto &expr : group.expressions) {
		auto &agg = expr->Cast<BoundAggregateExpression>();
		if (agg.Function().GetName() == "avg" && !agg.IsDistinct() && agg.GetChildren().size() == 1 &&
		    agg.GetChildren()[0]->GetReturnType().IsIntegral()) {
			return true;
		}
	}
	return false;
}

static vector<LogicalOperator *> CountConsumers(LogicalOperator *parent, LogicalOperator *grandparent) {
	// HAVING and window order keys can read the count before its final projection.
	vector<LogicalOperator *> consumers;
	if (parent && grandparent && grandparent->type == LogicalOperatorType::LOGICAL_PROJECTION &&
	    (parent->type == LogicalOperatorType::LOGICAL_WINDOW ||
	     (parent->type == LogicalOperatorType::LOGICAL_FILTER &&
	      parent->Cast<LogicalFilter>().projection_map.empty()))) {
		consumers = {parent, grandparent};
	} else if (parent && parent->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		consumers.push_back(parent);
	}

	for (auto *consumer : consumers) {
		for (auto &expr : consumer->expressions) {
			bool positional = false;
			ExpressionIterator::VisitExpressionClass(*expr, ExpressionClass::BOUND_REF,
			                                         [&](auto &) { positional = true; });
			if (positional || expr->HasSubquery()) {
				return {};
			}
		}
	}
	return consumers;
}

static void PregroupOuterCounts(PlannerExtensionInput &input, unique_ptr<LogicalOperator> &root,
                                LogicalOperator *parent = nullptr, LogicalOperator *grandparent = nullptr) {
	// Let DuckDB choose its AVG finalization and expose shared SUM/COUNT inputs before weighting them.
	if (HasOuterJoinAverage(*root) &&
	    !Optimizer::OptimizerDisabled(input.context, OptimizerType::AGGREGATE_FUNCTION_REWRITER)) {
		Optimizer optimizer(input.binder, input.context);
		AggregateFunctionRewriter(optimizer).Optimize(root);
	}
	auto &op = *root;
	for (auto &child : op.children) {
		PregroupOuterCounts(input, child, &op, parent);
	}
	if (op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		return;
	}
	auto &group = op.Cast<LogicalAggregate>();
	if (group.expressions.size() < 2 || group.grouping_sets.size() > 1 || !group.grouping_functions.empty() ||
	    (group.grouping_sets.size() == 1 && group.grouping_sets[0].size() != group.groups.size())) {
		return;
	}
	auto consumers = CountConsumers(parent, grandparent);
	// Prefer a many-side branch attached directly to a grouped table.
	// Its multiplicity otherwise repeats every row of independent join branches.
	for (bool prefer_group_table : {true, false}) {
		vector<reference<LogicalOperator>> ancestors;
		auto *node = group.children[0].get();
		if (node->type == LogicalOperatorType::LOGICAL_FILTER) {
			node = node->children[0].get();
		}
		while (node->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		       node->type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
			auto &join = static_cast<LogicalJoin &>(*node);
			if ((join.join_type != JoinType::LEFT && join.join_type != JoinType::INNER) || join.HasProjectionMap()) {
				break;
			}
			if (join.join_type == JoinType::LEFT && node->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
			    TryPregroupJoin(input, group, node->Cast<LogicalComparisonJoin>(), ancestors, consumers,
			                    prefer_group_table)) {
				return;
			}
			auto &right = *node->children[1];
			if ((right.type != LogicalOperatorType::LOGICAL_CTE_REF &&
			     (right.type != LogicalOperatorType::LOGICAL_GET ||
			      right.Cast<LogicalGet>().function.GetName() != "seq_scan")) ||
			    node->HasVolatileExpressions()) {
				break;
			}
			ancestors.emplace_back(*node);
			node = node->children[0].get();
		}
	}
}

} // namespace

void RptExtension::PreaggregateOuterJoins(PlannerExtensionInput &input, BoundStatement &statement) {
	auto &plan = statement.plan;
	bool enabled = true;
	bool preaggregate = true;
	input.context.TryGetCurrentSetting("rpt_enabled", enabled);
	input.context.TryGetCurrentSetting("rpt_outer_preaggregation", preaggregate);
	if (!plan || !enabled || !preaggregate || !Settings::Get<EnableOptimizerSetting>(input.context) ||
	    Optimizer::OptimizerDisabled(input.context, OptimizerType::EXTENSION) || !IsReadOnlyGroupPlan(*plan) ||
	    plan->HasSideEffects() || plan->HasVolatileExpressions()) {
		return;
	}
	PregroupOuterCounts(input, plan);
}

} // namespace duckdb
