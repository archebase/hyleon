#pragma once

#include "duckdb/optimizer/optimizer_extension.hpp"

namespace hyleon::sql {
using namespace ::duckdb;

void RegisterAIOptimizer(DatabaseInstance& instance);

class AIOptimizerExtension : public OptimizerExtension {
public:
  AIOptimizerExtension() {
    optimize_function = Optimize;
  }

private:
  static void Optimize(OptimizerExtensionInput& input, unique_ptr<LogicalOperator>& plan);
  static void RewriteFilter(unique_ptr<LogicalOperator>& op);
  static void RewriteProjection(OptimizerExtensionInput& input, unique_ptr<LogicalOperator>& op);
};

}
