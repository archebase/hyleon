#include <optional>
#include <string>
#include "detail/numeric_quotient.hpp"

namespace hyleon::pgwire {

std::string DecimalScale(const std::string& value) {
  return "COALESCE(TRY_CAST(regexp_extract(typeof(" + value +
         "), ',([0-9]+)\\)', 1) AS INTEGER),0)";
}

std::string CheckedIntegerValue(const std::string& value) {
  return "list_extract(list_transform([(" + value +
         ")], lambda _pi: (CASE "
         "WHEN _pi IS NULL THEN NULL::DECIMAL(18,0) "
         "WHEN typeof(_pi) NOT IN ('SMALLINT','INTEGER','BIGINT','HUGEINT') AND "
         "typeof(_pi) NOT LIKE 'DECIMAL%' THEN error('PG numeric quotient requires integer or "
         "checked DECIMAL operands') WHEN TRY_CAST(_pi AS DECIMAL(18,0)) IS NULL OR "
         "TRY_CAST(_pi AS DECIMAL(18,0))<>_pi THEN error('PG numeric quotient requires lossless "
         "bounded integer values') ELSE CAST(_pi AS DECIMAL(18,0)) END)),1)";
}

namespace {

std::string BaseWeight(const std::string& value, bool leading) {
  std::string result = "(CASE ";
  for (const auto& band : kIntegerWeightBands) {
    const std::string power = std::to_string(band.power);
    result.append("WHEN abs(").append(value).append(")>=").append(power).append(" THEN ");
    if (leading) {
      result.append("CAST(abs(").append(value).append(") AS HUGEINT)//").append(power);
    } else {
      result.append(std::to_string(band.weight));
    }
    result += " ";
  }
  return result + "ELSE " + (leading ? "CAST(abs(" + value + ") AS HUGEINT)" : "0") + " END)";
}

}

std::string ExactIntegerQuotient(const IntegerOperand& left, const IntegerOperand& right,
                                 std::optional<int> round_scale) {
  std::string type = "DECIMAL(38,";
  type += std::to_string(round_scale.value_or(20));
  type += ")";
  std::string weight = "(";
  weight += BaseWeight("_pq.n", false);
  weight += "-";
  weight += BaseWeight("_pq.d", false);
  weight += "-CASE WHEN ";
  weight += BaseWeight("_pq.n", true);
  weight += "<=";
  weight += BaseWeight("_pq.d", true);
  weight += " THEN 1 ELSE 0 END)";
  std::string body = "CASE WHEN _pq.n IS NULL OR _pq.d IS NULL THEN NULL::";
  body += type;
  body += " WHEN _pq.d=0 THEN error('division by zero') WHEN _pq.n=0 THEN 0::";
  body += type;
  body += " ";
  const int maximum_scale =
      round_scale ? kIntegerQuotientMaximumScale : kIntegerQuotientDefaultScale;
  for (const auto& step : IntegerQuotientScaleSteps(0, maximum_scale)) {
    std::string division;
    if (round_scale && *round_scale <= 2 && 38 - step.scale < 10) {
      division = "0";
    } else {
      division = "decimal_division(CAST(_pq.n AS DECIMAL(" + std::to_string(38 - step.scale) +
                 ",0)),CAST(_pq.d AS DECIMAL(18,0))," + std::to_string(step.scale) + ")";
      if (round_scale) {
        division.insert(0, "ROUND(");
        division.append(",").append(std::to_string(*round_scale)).append(")");
      }
    }
    body.append("WHEN _qw=")
        .append(std::to_string(step.weight))
        .append(" AND ")
        .append(std::to_string(step.scale));
    body.append(">=_pq.ns AND ").append(std::to_string(step.scale)).append(">=_pq.ds THEN CAST(");
    body.append(division).append(" AS ").append(type).append(") ");
  }
  body += "ELSE error('PG numeric quotient scale exceeds the verified precision range') END";
  return "list_extract(list_transform([struct_pack(n := " + left.value + ", d := " + right.value +
         ", ns := " + left.scale + ", ds := " + right.scale +
         ")], lambda _pq: "
         "list_extract(list_transform([" +
         weight + "], lambda _qw: (" + body + ")),1)),1)";
}

std::string BoundedChainedRound(const ChainedRoundInput& input) {
  const auto& [numerator, count, divisor, maximum_count, divisor_scale, round_scale] = input;
  const std::string checked = "TRY_CAST(_qc.n AS DECIMAL(18,0))";
  const std::string supported =
      "(typeof(_qc.n) IN ('TINYINT','SMALLINT','INTEGER','BIGINT','HUGEINT') OR "
      "(typeof(_qc.n) LIKE 'DECIMAL%' AND " +
      DecimalScale("_qc.n") + "=0))";
  const IntegerOperand left{"CAST(_qc.n AS DECIMAL(18,0))", "0", true};
  const IntegerOperand right{
      "(CAST(" + divisor + " AS DECIMAL(18,0))*CAST(_qc.d AS DECIMAL(18,0)))",
      std::to_string(divisor_scale), true};
  const std::string fallback = "ROUND(CAST((_qc.n/" + divisor + "/_qc.d) AS DECIMAL(18,3))," +
                               std::to_string(round_scale) + ")";
  return "list_extract(list_transform([struct_pack(n := (" + numerator + "), d := (" + count +
         "))], lambda _qc: (CASE WHEN " + supported + " AND " + checked + " IS NOT NULL AND " +
         checked + "=_qc.n AND abs(" + checked +
         ")<1000000000000 AND _qc.d>0 AND _qc.d<=" + maximum_count + " THEN " +
         ExactIntegerQuotient(left, right, round_scale) + " ELSE " + fallback + " END)),1)";
}

}
