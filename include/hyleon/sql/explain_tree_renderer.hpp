#pragma once

#include "duckdb.hpp"
#include "duckdb/common/tree_renderer.hpp"

#include <cstdint>

namespace hyleon::sql {

using duckdb::BaseTreeRenderer;
using duckdb::ProfilingNode;
using duckdb::RenderTree;
using duckdb::RenderTreeNode;
using duckdb::TreeRenderer;
using duckdb::unique_ptr;
using duckdb::Value;
using duckdb::vector;
using std::string;
using std::unordered_map;

class ExplainTreeRenderer : public TreeRenderer {
public:
  void ToStreamInternal(RenderTree& root, BaseTreeRenderer& ss) override;
  void Render(const ProfilingNode& op, BaseTreeRenderer& ss) override;
  void Configure(const unordered_map<string, Value>& settings) override;

  void SetTiming(bool enabled) {
    timing_ = enabled;
  }

  bool UsesRawKeyNames() override {
    return true;
  }

private:
  enum class NodePosition : std::uint8_t { ROOT, MiddleChild, LastChild };

  enum class OperatorCasing : std::uint8_t { CAMEL, TITLE, UPPER };

  enum class ExplainVerbosity : std::uint8_t { SUMMARY, FULL };

  bool timing_ = true;

  enum class ChildRole : std::uint8_t { NONE, BUILD, PROBE };

  struct TreeNode;

  [[nodiscard]] string DisplayOperatorName(const string& operator_name) const;

  [[nodiscard]] unique_ptr<TreeNode> BuildNode(const string& kernel_name) const;

  unique_ptr<TreeNode> BuildSubtree(RenderTree& tree, const RenderTreeNode& render_node);
  unique_ptr<TreeNode> BuildSubtree(const ProfilingNode& profiling_node);

  void AddRenderTreeDetails(TreeNode& node, const RenderTreeNode& render_node) const;
  void AddProfilingDetails(TreeNode& node, const ProfilingNode& profiling_node) const;
  void ApplyDetailPolicy(TreeNode& node);
  static void MarkBuildProbeChildren(TreeNode& node);

  void RenderBuiltTree(TreeNode& node, BaseTreeRenderer& ss);
  void RenderSubtree(const TreeNode& node, const string& prefix, NodePosition position,
                     BaseTreeRenderer& ss);
  void RenderDetails(const TreeNode& node, BaseTreeRenderer& ss) const;

  static vector<TreeNode*> DisplayChildren(const TreeNode& node);
  static void AssignExecutionIds(TreeNode& node, idx_t& next_id);

  bool show_details_ = true;
  bool use_ascii_connectors_ = false;
  OperatorCasing operator_casing_ = OperatorCasing::CAMEL;
  ExplainVerbosity verbosity_ = ExplainVerbosity::SUMMARY;
  idx_t max_detail_count_ = 6;
  idx_t max_detail_value_width_ = 120;
  char thousand_separator_ = ',';
};

}  // namespace hyleon::sql
