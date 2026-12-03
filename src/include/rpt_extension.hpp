#pragma once

#include "duckdb.hpp"
#include "predicate_transfer/predicate_transfer_optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"

namespace duckdb {

struct PlannerExtensionInput;

class RptExtension : public OptimizerExtension {
public:
	RptExtension() {
		optimize_function = RptOptimizeFunction;
	}

	static void PreaggregateOuterJoins(PlannerExtensionInput &input, BoundStatement &statement);

	static void RptOptimizeFunction(OptimizerExtensionInput &input, duckdb::unique_ptr<LogicalOperator> &plan);

	std::string Name() const;

	std::string Version() const;

	void Load(ExtensionLoader &loader);
};

} // namespace duckdb
