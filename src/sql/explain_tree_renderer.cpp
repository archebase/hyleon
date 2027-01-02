#include "hyleon/sql/explain_tree_renderer.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/insertion_order_preserving_map.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/profiler/profiling_node.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/common/text/string_util.hpp"
#include "hyleon/common/text/whitespace.hpp"

using namespace ::hyleon::common;
using namespace ::duckdb;

namespace hyleon::sql {

namespace {

namespace metric_label {
constexpr const char* kEstimatedRows = "rows";
constexpr const char* kActualRows = "actual_rows";
constexpr const char* kActualBytes = "act_bytes";
constexpr const char* kDuration = "time";
constexpr const char* kPath = "path";
constexpr const char* kRowGroupsScanned = "Row Groups Scanned";
}  // namespace metric_label

namespace renderer_setting {
constexpr const char* kOperatorCasing = "operator_casing";
constexpr const char* kShowMetrics = "show_metrics";
constexpr const char* kExplainVerbosity = "explain_verbosity";
constexpr const char* kMaxDetailCount = "max_detail_count";
constexpr const char* kMaxWidth = "max_width";
constexpr const char* kThousandSeparator = "thousand_separator";
constexpr const char* kAscii = "ascii";
constexpr const char* kCamelCase = "camel";
constexpr const char* kTitleCase = "title";
constexpr const char* kUpperCase = "upper";
constexpr const char* kSummary = "summary";
constexpr const char* kFull = "full";
}  // namespace renderer_setting

namespace explain_wrapper {
constexpr const char* kResultCollector = "RESULT_COLLECTOR";
constexpr const char* kExplainAnalyze = "EXPLAIN_ANALYZE";
constexpr const char* kExecute = "EXECUTE";
}  // namespace explain_wrapper

constexpr double kMillisecondsPerSecond = 1000.0;
constexpr double kMicrosecondsPerSecond = 1000000.0;

bool IsBuildProbeJoinOperator(const string& operator_name) {
  static const case_insensitive_set_t kBuildProbeJoinOperators = {
      "HASH_JOIN", "NESTED_LOOP_JOIN", "PIECEWISE_MERGE_JOIN",
      "IE_JOIN",   "ASOF_JOIN",        "BLOCKWISE_NL_JOIN"};
  return kBuildProbeJoinOperators.find(operator_name) != kBuildProbeJoinOperators.end();
}

string CamelCaseWord(const string& word) {
  if (word == "ASOF") {
    return "AsOf";
  }
  static const case_insensitive_set_t kAcronyms = {"AI", "CTE", "IE", "NL", "CSV", "JSON"};
  if (kAcronyms.find(word) != kAcronyms.end()) {
    return ::hyleon::common::UnfoldAscii(word);
  }
  return StringUtil::Title(word);
}

string CamelCaseOperatorName(const string& operator_name) {
  auto words = StringUtil::Split(StringUtil::Replace(operator_name, "__", ""), '_');
  string display;
  for (auto& word : words) {
    if (word.empty()) {
      continue;
    }
    display += CamelCaseWord(word);
  }
  return display;
}

string TitleCaseOperatorName(const string& operator_name) {
  auto display = StringUtil::Replace(operator_name, "_", " ");
  display = ::hyleon::common::TrimSpaceCopy(display);
  display = StringUtil::Title(display);
  display = StringUtil::Replace(display, "Cte", "CTE");
  display = StringUtil::Replace(display, "Ie Join", "IE Join");
  return display;
}

string DisplayMetricKey(const string& key) {
  if (StringUtil::StartsWith(key, "Lance Partition ")) {
    return StringUtil::Replace(key, "Lance ", "");
  }
  if (StringUtil::StartsWith(key, "Lance ")) {
    auto lance_key = ::hyleon::common::FoldAscii(StringUtil::Replace(key, "Lance ", ""));
    return StringUtil::Replace(lance_key, " ", "_");
  }
  if (!StringUtil::StartsWith(key, "__")) {
    return key;
  }
  auto display = StringUtil::Replace(StringUtil::Replace(key, "__", ""), "_", " ");
  return StringUtil::Title(display);
}

string FlattenToSingleLine(const string& value) {
  auto without_carriage_returns = StringUtil::Replace(value, "\r", "");
  return StringUtil::Replace(without_carriage_returns, "\n", ", ");
}

string FormatCardinality(idx_t count, char separator) {
  auto digits = std::to_string(count);
  if (separator == '\0') {
    return digits;
  }
  for (idx_t position = digits.size(); position > 3; position -= 3) {
    digits.insert(position - 3, 1, separator);
  }
  return digits;
}

string FormatCardinalityText(const string& value, char separator) {
  uint64_t parsed = 0;
  if (!::hyleon::common::ParseDecimalInteger(value, parsed)) {
    return value;
  }
  return FormatCardinality(parsed, separator);
}

string FormatDuration(double seconds) {
  if (seconds >= 1.0) {
    return StringUtil::Format("%.2fs", seconds);
  }
  if (seconds >= 1.0 / kMillisecondsPerSecond) {
    return StringUtil::Format("%.2fms", seconds * kMillisecondsPerSecond);
  }
  if (seconds >= 1.0 / kMicrosecondsPerSecond) {
    return StringUtil::Format("%.2fus", seconds * kMicrosecondsPerSecond);
  }
  return "0us";
}

bool ParseSeconds(const string& value, double& seconds) {
  return ::hyleon::common::ParseDecimalReal(value, seconds);
}

bool IsCoreDetailLabel(const string& label) {
  return label == metric_label::kEstimatedRows || label == metric_label::kActualRows ||
         label == metric_label::kActualBytes || label == metric_label::kDuration;
}

string QuoteDetailValue(const string& value) {
  if (value.find(',') == string::npos) {
    return value;
  }
  auto escaped = StringUtil::Replace(value, "\"", "\\\"");
  return "\"" + escaped + "\"";
}

string FormatDetail(const string& label, const string& value) {
  if (label == "Join Type") {
    return value + " JOIN";
  }
  if (label == "Conditions") {
    return QuoteDetailValue(value);
  }
  return label + "=" + QuoteDetailValue(value);
}

bool IsSyntheticDetailKey(const string& key) {
  return key == RenderTreeNode::ESTIMATED_CARDINALITY || key == RenderTreeNode::CARDINALITY ||
         key == RenderTreeNode::TIMING;
}

bool IsTimingValuedDetail(const string& key) {
  static const case_insensitive_set_t kTimingValuedDetails = {"Lance Scan Wall",
                                                              "Lance Scan Parallelism"};
  return kTimingValuedDetails.find(key) != kTimingValuedDetails.end();
}

bool IsExplainWrapper(const string& operator_name) {
  return operator_name == explain_wrapper::kResultCollector ||
         operator_name == explain_wrapper::kExplainAnalyze ||
         operator_name == explain_wrapper::kExecute;
}

const ProfilingNode& UnwrapExplainWrappers(const ProfilingNode& node) {
  const auto* root = &node;
  while (root->children.size() == 1 && IsExplainWrapper(root->GetOperatorMetrics().name)) {
    root = root->children[0].get();
  }
  return *root;
}

bool IsSummaryDetail(const string& operator_name, const string& label) {
  if (label == "Limit" || label == "Offset") {
    return StringUtil::Contains(operator_name, "Limit");
  }
  static const case_insensitive_set_t kAIDetails = {"ai_calls", "ai_secret", "ai_model"};
  if (kAIDetails.find(label) != kAIDetails.end()) {
    return StringUtil::Contains(operator_name, "AI");
  }
  static const case_insensitive_set_t kSummaryDetails = {
      metric_label::kEstimatedRows,
      metric_label::kActualRows,
      metric_label::kActualBytes,
      metric_label::kDuration,
      metric_label::kPath,
      "rows_scanned",
      "bytes_decoded",
      "scan_wall",
      "scan_parallelism",
      "filter_pushed",
      "filter_not_pushed",
      "Join Type",
      "Conditions",
      "Groups",
      "Aggregates",
      "Filters",
      "Expressions",
      "Partition Column",
      "Partition Pruning",
      "Partition Selected",
      "Partition Pruned",
      "Table",
      "Function",
      "Order By",
      "Top",
      "Set Operation",
  };
  return kSummaryDetails.find(label) != kSummaryDetails.end();
}

char ParseSeparator(const string& setting_name, const Value& value) {
  auto separator = value.ToString();
  if (separator.size() > 1) {
    throw InvalidInputException(R"(Renderer setting "%s" must be a single character, got "%s")",
                                setting_name, separator);
  }
  return separator.empty() ? '\0' : separator[0];
}

}  // namespace

struct ExplainTreeRenderer::TreeNode {
  struct Detail {
    string label;
    string value;
  };

  idx_t id = 0;
  string display_name;
  vector<Detail> details;
  vector<unique_ptr<TreeNode>> children;
  ChildRole role = ChildRole::NONE;
  bool display_build_child_first = false;
};

string ExplainTreeRenderer::DisplayOperatorName(const string& operator_name) const {
  switch (operator_casing_) {
    case OperatorCasing::CAMEL:
      return CamelCaseOperatorName(operator_name);
    case OperatorCasing::TITLE:
      return TitleCaseOperatorName(operator_name);
    case OperatorCasing::UPPER:
      return operator_name;
  }
  return operator_name;
}

unique_ptr<ExplainTreeRenderer::TreeNode> ExplainTreeRenderer::BuildNode(
    const string& kernel_name) const {
  auto node = make_uniq<TreeNode>();
  node->display_name = DisplayOperatorName(kernel_name);
  node->display_build_child_first = IsBuildProbeJoinOperator(kernel_name);
  return node;
}

unique_ptr<ExplainTreeRenderer::TreeNode> ExplainTreeRenderer::BuildSubtree(
    RenderTree& tree, const RenderTreeNode& render_node) {
  auto node = BuildNode(render_node.name);
  AddRenderTreeDetails(*node, render_node);
  ApplyDetailPolicy(*node);

  for (const auto& position : render_node.child_positions) {
    auto child = tree.GetNode(position.x, position.y);
    if (child) {
      node->children.push_back(BuildSubtree(tree, *child));
    }
  }
  MarkBuildProbeChildren(*node);
  return node;
}

unique_ptr<ExplainTreeRenderer::TreeNode> ExplainTreeRenderer::BuildSubtree(
    const ProfilingNode& profiling_node) {
  const auto& metrics = profiling_node.GetOperatorMetrics();
  auto node = BuildNode(metrics.name);
  AddProfilingDetails(*node, profiling_node);
  ApplyDetailPolicy(*node);

  for (const auto& child : profiling_node.children) {
    node->children.push_back(BuildSubtree(*child));
  }
  MarkBuildProbeChildren(*node);
  return node;
}

void ExplainTreeRenderer::AddRenderTreeDetails(TreeNode& node,
                                               const RenderTreeNode& render_node) const {
  for (const auto& entry : render_node.extra_text) {
    if (entry.second.empty()) {
      continue;
    }
    if (entry.first == RenderTreeNode::ESTIMATED_CARDINALITY) {
      node.details.push_back(
          {metric_label::kEstimatedRows, FormatCardinalityText(entry.second, thousand_separator_)});
    } else if (entry.first == RenderTreeNode::CARDINALITY) {
      node.details.push_back(
          {metric_label::kActualRows, FormatCardinalityText(entry.second, thousand_separator_)});
    } else if (entry.first == RenderTreeNode::TIMING) {
      double seconds = 0;
      if (timing_ && ParseSeconds(entry.second, seconds)) {
        node.details.push_back({metric_label::kDuration, FormatDuration(seconds)});
      }
    } else {
      node.details.push_back({DisplayMetricKey(entry.first), FlattenToSingleLine(entry.second)});
    }
  }
}

void ExplainTreeRenderer::AddProfilingDetails(TreeNode& node,
                                              const ProfilingNode& profiling_node) const {
  const auto& info = profiling_node.GetOperatorMetrics();
  const auto& extra_info = info.GetExtraInfo();

  auto estimated = extra_info.find(RenderTreeNode::ESTIMATED_CARDINALITY);
  if (estimated != extra_info.end() && !estimated->second.empty()) {
    node.details.push_back({metric_label::kEstimatedRows,
                            FormatCardinalityText(estimated->second, thousand_separator_)});
  }
  node.details.push_back(
      {metric_label::kActualRows, FormatCardinality(info.elements_returned, thousand_separator_)});
  if (timing_) {
    node.details.push_back({metric_label::kActualBytes, StringUtil::BytesToHumanReadableString(
                                                            info.intermediate_size_bytes, 1024)});
    node.details.push_back({metric_label::kDuration, FormatDuration(info.time)});
  }

  for (const auto& entry : extra_info) {
    if (IsSyntheticDetailKey(entry.first) || entry.second.empty()) {
      continue;
    }
    if (!timing_ && IsTimingValuedDetail(entry.first)) {
      continue;
    }
    node.details.push_back({DisplayMetricKey(entry.first), FlattenToSingleLine(entry.second)});
  }
  if (info.total_row_groups_to_scan > 0) {
    auto scanned = FormatCardinality(info.row_groups_scanned, thousand_separator_);
    auto total = FormatCardinality(info.total_row_groups_to_scan, thousand_separator_);
    node.details.push_back({metric_label::kRowGroupsScanned, scanned + " / " + total});
  }
}

void ExplainTreeRenderer::ApplyDetailPolicy(TreeNode& node) {
  if (verbosity_ == ExplainVerbosity::FULL) {
    return;
  }
  vector<TreeNode::Detail> summary;
  summary.reserve(node.details.size());
  for (auto& detail : node.details) {
    if (!IsSummaryDetail(node.display_name, detail.label)) {
      continue;
    }
    auto value = detail.label == metric_label::kPath ? ::hyleon::common::PathBasename(detail.value)
                                                     : detail.value;
    summary.push_back({detail.label, std::move(value)});
  }
  node.details = std::move(summary);
}

void ExplainTreeRenderer::MarkBuildProbeChildren(TreeNode& node) {
  if (!node.display_build_child_first || node.children.size() != 2) {
    return;
  }
  node.children[0]->role = ChildRole::PROBE;
  node.children[1]->role = ChildRole::BUILD;
}

vector<ExplainTreeRenderer::TreeNode*> ExplainTreeRenderer::DisplayChildren(const TreeNode& node) {
  vector<TreeNode*> children;
  children.reserve(node.children.size());
  bool const build_child_first = node.display_build_child_first && node.children.size() == 2;
  for (idx_t index = 0; index < node.children.size(); index++) {
    auto child_index = build_child_first ? node.children.size() - 1 - index : index;
    children.push_back(node.children[child_index].get());
  }
  return children;
}

void ExplainTreeRenderer::AssignExecutionIds(TreeNode& node, idx_t& next_id) {
  for (auto* child : DisplayChildren(node)) {
    AssignExecutionIds(*child, next_id);
  }
  node.id = next_id++;
}

void ExplainTreeRenderer::RenderBuiltTree(TreeNode& node, BaseTreeRenderer& ss) {
  idx_t next_id = 1;
  AssignExecutionIds(node, next_id);
  RenderSubtree(node, "", NodePosition::ROOT, ss);
}

void ExplainTreeRenderer::RenderSubtree(const TreeNode& node, const string& prefix,
                                        NodePosition position, BaseTreeRenderer& ss) {
  string connector;
  string child_indent;
  switch (position) {
    case NodePosition::ROOT:
      break;
    case NodePosition::MiddleChild:
      connector = use_ascii_connectors_ ? "|-- " : "├── ";
      child_indent = use_ascii_connectors_ ? "|   " : "│   ";
      break;
    case NodePosition::LastChild:
      connector = use_ascii_connectors_ ? "`-- " : "└── ";
      child_indent = "    ";
      break;
  }

  ss << prefix << connector;
  auto label = node.display_name + "_" + std::to_string(node.id);
  switch (node.role) {
    case ChildRole::NONE:
      break;
    case ChildRole::BUILD:
      label += "(build)";
      break;
    case ChildRole::PROBE:
      label += "(probe)";
      break;
  }
  ss.Render(label, TreeRenderType::NODE_NAME);
  if (show_details_) {
    RenderDetails(node, ss);
  }
  ss << "\n";

  auto child_prefix = prefix + child_indent;
  auto children = DisplayChildren(node);
  for (idx_t index = 0; index < children.size(); index++) {
    auto child_position =
        index + 1 == children.size() ? NodePosition::LastChild : NodePosition::MiddleChild;
    RenderSubtree(*children[index], child_prefix, child_position, ss);
  }
}

void ExplainTreeRenderer::RenderDetails(const TreeNode& node, BaseTreeRenderer& ss) const {
  idx_t rendered = 0;
  bool omitted = false;
  for (const auto& detail : node.details) {
    if (IsCoreDetailLabel(detail.label)) {
      continue;
    }
    if (max_detail_count_ > 0 && rendered >= max_detail_count_) {
      omitted = true;
      break;
    }
    ss << ", ";
    auto value = ::hyleon::common::TruncateWithEllipsis(detail.value, max_detail_value_width_);
    ss.Render(FormatDetail(detail.label, value), TreeRenderType::VALUE);
    rendered++;
  }
  if (omitted) {
    ss << ", ...";
  }
  for (const auto& detail : node.details) {
    if (!IsCoreDetailLabel(detail.label)) {
      continue;
    }
    ss << ", ";
    auto value = ::hyleon::common::TruncateWithEllipsis(detail.value, max_detail_value_width_);
    ss.Render(FormatDetail(detail.label, value), TreeRenderType::VALUE);
  }
}

void ExplainTreeRenderer::ToStreamInternal(RenderTree& root, BaseTreeRenderer& ss) {
  auto root_node = root.GetNode(0, 0);
  if (!root_node) {
    return;
  }
  auto node = BuildSubtree(root, *root_node);
  RenderBuiltTree(*node, ss);
}

void ExplainTreeRenderer::Render(const ProfilingNode& op, BaseTreeRenderer& ss) {
  auto node = BuildSubtree(UnwrapExplainWrappers(op));
  RenderBuiltTree(*node, ss);
}

void ExplainTreeRenderer::Configure(const unordered_map<string, Value>& settings) {
  for (const auto& entry : settings) {
    auto setting_name = ::hyleon::common::FoldAscii(entry.first);
    const auto& value = entry.second;
    if (setting_name == renderer_setting::kOperatorCasing) {
      auto casing = ::hyleon::common::FoldAscii(value.ToString());
      if (casing == renderer_setting::kCamelCase) {
        operator_casing_ = OperatorCasing::CAMEL;
      } else if (casing == renderer_setting::kTitleCase) {
        operator_casing_ = OperatorCasing::TITLE;
      } else if (casing == renderer_setting::kUpperCase) {
        operator_casing_ = OperatorCasing::UPPER;
      } else {
        throw InvalidInputException(
            R"(Renderer setting "%s" must be 'camel', 'title' or 'upper', got "%s")", setting_name,
            casing);
      }
    } else if (setting_name == renderer_setting::kShowMetrics) {
      show_details_ = value.DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>();
    } else if (setting_name == renderer_setting::kExplainVerbosity) {
      auto verbosity = ::hyleon::common::FoldAscii(value.ToString());
      if (verbosity == renderer_setting::kSummary) {
        verbosity_ = ExplainVerbosity::SUMMARY;
      } else if (verbosity == renderer_setting::kFull) {
        verbosity_ = ExplainVerbosity::FULL;
      } else {
        throw InvalidInputException(
            R"(Renderer setting "%s" must be 'summary' or 'full', got "%s")", setting_name,
            verbosity);
      }
    } else if (setting_name == renderer_setting::kMaxDetailCount) {
      max_detail_count_ = value.DefaultCastAs(LogicalType::UBIGINT).GetValue<idx_t>();
    } else if (setting_name == renderer_setting::kMaxWidth) {
      max_detail_value_width_ = value.DefaultCastAs(LogicalType::UBIGINT).GetValue<idx_t>();
    } else if (setting_name == renderer_setting::kThousandSeparator) {
      thousand_separator_ = ParseSeparator(setting_name, value);
    } else if (setting_name == renderer_setting::kAscii) {
      use_ascii_connectors_ = value.DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>();
    }
  }
}

}  // namespace hyleon::sql
