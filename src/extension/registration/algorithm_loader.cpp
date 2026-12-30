#include "algorithm_loader.hpp"
#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/extension/value_row_emitter.hpp"

#include "duckdb/hyleon/functions/algorithm/algorithm_framing.hpp"
#include "duckdb/hyleon/functions/algorithm/algorithm_gateway.hpp"
#include "duckdb/hyleon/functions/algorithm/algorithm_identity.hpp"
#include "duckdb/hyleon/functions/algorithm/algorithm_jobs.hpp"
#include "duckdb/hyleon/functions/algorithm/algorithm_options.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <cstdint>
#include <limits>
#include <utility>
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::functions::algorithm {}
using namespace duckdb::hyleon::functions::algorithm;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::extension::registration {

void RegisterAlgorithmFunctions(ExtensionLoader& loader);

namespace {

struct AlgorithmBindData : TableFunctionData {
  string job;
  string params;
  const AlgorithmJobSpec* spec = nullptr;
  idx_t batch_rows = kDefaultAlgorithmBatchRows;
};

struct AlgorithmLocalState : LocalTableFunctionState {
  AlgorithmFrame buffer;
  vector<vector<Value>> pending;
  idx_t pending_offset = 0;
  bool draining = false;
};

string InputColumnsOf(const AlgorithmJobSpec& spec) {
  string text;
  for (const auto& column : spec.inputs) {
    if (!text.empty()) {
      text += ", ";
    }
    text += string(column.name) + " " + column.type.ToString();
  }
  return text;
}

void ResetBuffer(AlgorithmFrame& buffer, const AlgorithmJobSpec& spec) {
  buffer.fields.clear();
  for (const auto& column : spec.inputs) {
    buffer.Add(column.name, column.wire_type);
  }
}

void AppendRow(AlgorithmLocalState& state, const AlgorithmBindData& bind, DataChunk& input,
               idx_t row) {
  if (state.buffer.fields.empty()) {
    ResetBuffer(state.buffer, *bind.spec);
  }
  for (idx_t column = 0; column < bind.spec->inputs.size(); column++) {
    auto& field = state.buffer.fields[column];
    auto value = input.data[column].GetValue(row);
    if (value.IsNull()) {
      throw InvalidInputException(
          "execute_job('%s', ...): input row %llu carries NULL in column '%s'", bind.job,
          static_cast<uint64_t>(row), bind.spec->inputs[column].name);
    }
    switch (field.type) {
      case AlgorithmFieldType::INT64:
        field.integers.push_back(value.GetValue<int64_t>());
        break;
      case AlgorithmFieldType::DOUBLE:
        field.doubles.push_back(value.GetValue<double>());
        break;
      case AlgorithmFieldType::STRING:
      case AlgorithmFieldType::BLOB:
        field.strings.push_back(StringValue::Get(value));
        break;
      default:
        field.booleans.push_back(value.GetValue<bool>() ? 1 : 0);
        break;
    }
  }
}

Value ValueOfField(const AlgorithmField& field, idx_t row, const AlgorithmColumn& column) {
  switch (field.type) {
    case AlgorithmFieldType::INT64: {
      const auto value = field.integers[row];
      if (column.type.id() == LogicalTypeId::INTEGER) {
        if (value < static_cast<int64_t>(std::numeric_limits<int32_t>::min()) ||
            value > static_cast<int64_t>(std::numeric_limits<int32_t>::max())) {
          throw InvalidInputException("execute_job: '%s' value %lld does not fit an INTEGER",
                                      column.name, static_cast<int64_t>(value));
        }
        return Value::INTEGER(static_cast<int32_t>(value));
      }
      return Value::BIGINT(value);
    }
    case AlgorithmFieldType::DOUBLE:
      return Value::DOUBLE(field.doubles[row]);
    case AlgorithmFieldType::STRING: {
      const Value text(field.strings[row]);
      return column.type.HasAlias() ? text.WithType(column.type) : text;
    }
    case AlgorithmFieldType::BLOB: {
      const auto& blob = field.strings[row];
      return BlobValue(blob);
    }
    default:
      return Value::BOOLEAN(field.booleans[row] != 0);
  }
}

void SendBatch(ClientContext& context, const AlgorithmBindData& bind, AlgorithmLocalState& state) {
  AlgorithmMessage request;
  request.params = bind.params;
  request.frame = std::move(state.buffer);
  ResetBuffer(state.buffer, *bind.spec);

  auto answer = RunAlgorithmBatch(context, bind.job, request);
  if (state.pending_offset >= state.pending.size()) {
    state.pending.clear();
    state.pending_offset = 0;
  }

  const auto rows = answer.frame.RowCount();
  vector<const AlgorithmField*> fields;
  fields.reserve(bind.spec->outputs.size());
  for (const auto& column : bind.spec->outputs) {
    const auto* field = answer.frame.Find(column.name);
    if (field == nullptr) {
      throw InvalidInputException(
          "execute_job('%s', ...): the gateway answer carries no '%s' column", bind.job,
          column.name);
    }
    if (field->type != column.wire_type) {
      throw InvalidInputException(
          "execute_job('%s', ...): the gateway answer carries '%s' with wire type %u, expected "
          "%u",
          bind.job, column.name, static_cast<unsigned>(field->type),
          static_cast<unsigned>(column.wire_type));
    }
    fields.push_back(field);
  }

  state.pending.reserve(rows);
  for (idx_t row = 0; row < rows; row++) {
    vector<Value> values;
    values.reserve(fields.size());
    for (idx_t column = 0; column < fields.size(); column++) {
      values.push_back(ValueOfField(*fields[column], row, bind.spec->outputs[column]));
    }
    state.pending.push_back(std::move(values));
  }
}

bool EmitRows(AlgorithmLocalState& state, DataChunk& output) {
  duckdb::hyleon::extension::EmitValueRows(output, state.pending, state.pending_offset,
                                           "execute_job");
  return state.pending_offset < state.pending.size();
}

unique_ptr<FunctionData> BindRun(ClientContext& context, TableFunctionBindInput& input,
                                 vector<LogicalType>& return_types, vector<Identifier>& names) {
  if (input.inputs.size() != 3 || Argument(input, 0, "BindRun").IsNull() ||
      Argument(input, 1, "BindRun").IsNull()) {
    throw InvalidInputException(
        "execute_job needs a job name, a params JSON and a table of input rows");
  }
  auto bind = make_uniq<AlgorithmBindData>();
  bind->job = ArgumentString(input, 0, "BindRun");
  bind->params = ArgumentString(input, 1, "BindRun");
  bind->spec = &AlgorithmSpecFor(bind->job);
  bind->batch_rows = GetAlgorithmBatchRows(context);

  const auto expected = AlgorithmInputTypes(*bind->spec);
  if (input.input_table_types.size() != expected.size()) {
    throw InvalidInputException(
        "execute_job('%s', ...) reads %llu input columns (%s); the table has %llu", bind->job,
        static_cast<uint64_t>(expected.size()), InputColumnsOf(*bind->spec),
        static_cast<uint64_t>(input.input_table_types.size()));
  }
  for (idx_t index = 0; index < expected.size(); index++) {
    if (input.input_table_types[index].id() != expected[index].id()) {
      throw InvalidInputException(
          "execute_job('%s', ...) input column %llu is %s, expected %s (%s)", bind->job,
          static_cast<uint64_t>(index), input.input_table_types[index].ToString(),
          expected[index].ToString(), InputColumnsOf(*bind->spec));
    }
  }

  return_types = AlgorithmOutputTypes(*bind->spec);
  names = AlgorithmOutputNames(*bind->spec);
  return bind;
}

unique_ptr<GlobalTableFunctionState> InitGlobal([[maybe_unused]] ClientContext& context,
                                                [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<GlobalTableFunctionState>();
}

unique_ptr<LocalTableFunctionState> InitLocal(
    [[maybe_unused]] ExecutionContext& context, [[maybe_unused]] TableFunctionInitInput& input,
    [[maybe_unused]] GlobalTableFunctionState* global_state) {
  return make_uniq<AlgorithmLocalState>();
}

OperatorResultType RunInOut(ExecutionContext& context, TableFunctionInput& data, DataChunk& input,
                            DataChunk& output) {
  const auto& bind = data.bind_data->Cast<AlgorithmBindData>();
  auto& state = data.local_state->Cast<AlgorithmLocalState>();
  if (!state.draining) {
    if (input.size() == 0) {
      return OperatorResultType::NEED_MORE_INPUT;
    }
    for (idx_t row = 0; row < input.size(); row++) {
      AppendRow(state, bind, input, row);
      if (state.buffer.RowCount() >= bind.batch_rows) {
        SendBatch(context.client, bind, state);
      }
    }
  }
  state.draining = false;
  if (EmitRows(state, output)) {
    state.draining = true;
    return OperatorResultType::HAVE_MORE_OUTPUT;
  }
  return OperatorResultType::NEED_MORE_INPUT;
}

OperatorFinalizeResultType RunFinal(ExecutionContext& context, TableFunctionInput& data,
                                    DataChunk& output) {
  const auto& bind = data.bind_data->Cast<AlgorithmBindData>();
  auto& state = data.local_state->Cast<AlgorithmLocalState>();
  if (state.buffer.RowCount() > 0) {
    SendBatch(context.client, bind, state);
  }
  if (EmitRows(state, output)) {
    return OperatorFinalizeResultType::HAVE_MORE_OUTPUT;
  }
  return OperatorFinalizeResultType::FINISHED;
}

}

void RegisterAlgorithmFunctions(ExtensionLoader& loader) {
  TableFunction run(Identifier("execute_job"),
                    {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::TABLE}, nullptr,
                    BindRun, InitGlobal, InitLocal);
  run.in_out_function = RunInOut;
  run.in_out_function_final = RunFinal;
  loader.RegisterFunction(run);
  RegisterJobFingerprintFunction(loader);
}

}

namespace duckdb::hyleon::extension::registration {

void RegisterAlgorithm(ExtensionLoader& loader) {
  ::duckdb::hyleon::functions::algorithm::RegisterAlgorithmOptions(loader.GetDatabaseInstance());
  duckdb::hyleon::extension::registration::RegisterAlgorithmFunctions(loader);
}

}
