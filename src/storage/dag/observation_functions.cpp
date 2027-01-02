#include "hyleon/storage/dag/observation_functions.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include "common/detail/internal_catalog.hpp"
#include "hyleon/dag/observation.hpp"
#include "hyleon/extension/positional_arguments.hpp"

using namespace duckdb;
using namespace hyleon::dag;

namespace hyleon::storage {
namespace {

enum class ObservationKind : uint8_t { Queries, Stages, Tasks, Exchanges };

struct ObservationBindData final : public TableFunctionData {
  ObservationKind kind = ObservationKind::Queries;
  std::string query_id;
};

struct ObservationGlobalState final : public GlobalTableFunctionState {
  std::vector<std::vector<Value>> rows;
  idx_t offset = 0;
  bool loaded = false;
  idx_t MaxThreads() const override { return 1; }
};

unique_ptr<FunctionData> BindObservation(ClientContext&, TableFunctionBindInput& input,
                                         vector<LogicalType>& return_types,
                                         vector<Identifier>& names, ObservationKind kind,
                                         bool has_query_id) {
  auto bind_data = make_uniq<ObservationBindData>();
  bind_data->kind = kind;
  if (has_query_id) {
    bind_data->query_id = hyleon::extension::ArgumentString(input, 0, "query_id");
  }
  if (kind == ObservationKind::Queries) {
    names = {Identifier("query_id"),      Identifier("plan_id"),        Identifier("plan_kind"),
             Identifier("execution_mode"), Identifier("state"),          Identifier("command"),
             Identifier("sql_text"),      Identifier("user_name"),      Identifier("session_id"),
             Identifier("pg_backend_pid"), Identifier("current_stage"), Identifier("stage_count"),
             Identifier("tasks_total"),   Identifier("tasks_done"),     Identifier("duration_ms"),
             Identifier("error_sqlstate"), Identifier("error_message"), Identifier("created_at"),
             Identifier("started_at"),    Identifier("finished_at"),    Identifier("plan_text")};
    return_types = {LogicalType::VARCHAR,  LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::VARCHAR,  LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::VARCHAR,  LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::INTEGER,  LogicalType::VARCHAR, LogicalType::INTEGER,
                    LogicalType::INTEGER,  LogicalType::INTEGER, LogicalType::DOUBLE,
                    LogicalType::VARCHAR,  LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::VARCHAR,  LogicalType::VARCHAR, LogicalType::VARCHAR};
  } else if (kind == ObservationKind::Stages) {
    names = {Identifier("query_id"),      Identifier("plan_id"),       Identifier("stage_id"),
             Identifier("stage_no"),      Identifier("kind"),          Identifier("name"),
             Identifier("state"),         Identifier("task_count"),    Identifier("operator_tree"),
             Identifier("execution_ms"),  Identifier("elapsed_ms"),    Identifier("ready_at"),
             Identifier("started_at"),    Identifier("finished_at")};
    return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
                    LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::VARCHAR,
                    LogicalType::VARCHAR, LogicalType::VARCHAR};
  } else if (kind == ObservationKind::Tasks) {
    names = {Identifier("query_id"),      Identifier("plan_id"),      Identifier("task_id"),
             Identifier("stage_id"),      Identifier("operator_name"), Identifier("partition_key"),
             Identifier("state"),         Identifier("attempt"),      Identifier("worker_pod"),
             Identifier("rows_processed"), Identifier("bytes_written"), Identifier("duration_ms"),
             Identifier("started_at"),    Identifier("finished_at"),  Identifier("error_sqlstate"),
             Identifier("error_message")};
    return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::VARCHAR,
                    LogicalType::BIGINT,  LogicalType::BIGINT,  LogicalType::DOUBLE,
                    LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::VARCHAR};
  } else {
    names = {Identifier("query_id"),      Identifier("exchange_id"), Identifier("from_stage"),
             Identifier("to_stage"),      Identifier("state"),       Identifier("kind"),
             Identifier("partitioning"),  Identifier("transport"),   Identifier("writer_ready_ms"),
             Identifier("consume_ms"),    Identifier("created_at"),  Identifier("writer_ready_at"),
             Identifier("consumed_at"),   Identifier("endpoints_json")};
    return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::DOUBLE,
                    LogicalType::DOUBLE,  LogicalType::VARCHAR, LogicalType::VARCHAR,
                    LogicalType::VARCHAR, LogicalType::VARCHAR};
  }
  return bind_data;
}

#define DEFINE_OBSERVATION_BIND(name, kind, arg)                                      \
  unique_ptr<FunctionData> name(ClientContext& context, TableFunctionBindInput& input, \
                                vector<LogicalType>& return_types,                    \
                                vector<Identifier>& names) {                          \
    return BindObservation(context, input, return_types, names, kind, arg);           \
  }
DEFINE_OBSERVATION_BIND(BindQueries, ObservationKind::Queries, false)
DEFINE_OBSERVATION_BIND(BindStages, ObservationKind::Stages, true)
DEFINE_OBSERVATION_BIND(BindTasks, ObservationKind::Tasks, true)
DEFINE_OBSERVATION_BIND(BindExchanges, ObservationKind::Exchanges, true)
#undef DEFINE_OBSERVATION_BIND

unique_ptr<GlobalTableFunctionState> InitObservation(ClientContext&, TableFunctionInitInput& input) {
  auto state = make_uniq<ObservationGlobalState>();
  const auto& bind_data = input.bind_data->Cast<ObservationBindData>();
  DagObservationSource* source = GetDagObservationSource();
  if (source == nullptr) return state;
  state->loaded = true;
  if (bind_data.kind == ObservationKind::Queries) {
    for (const auto& query : source->ListQueries()) {
      state->rows.push_back(
          {Value(query.query_id), Value(query.plan_id), Value(query.plan_kind),
           Value(query.execution_mode), Value(query.state), Value(query.command),
           Value(query.sql_text), Value(query.user_name), Value(query.session_id),
           Value::INTEGER(query.pg_backend_pid), Value(query.current_stage),
           Value::INTEGER(query.stage_count), Value::INTEGER(query.tasks_total),
           Value::INTEGER(query.tasks_done), Value::DOUBLE(query.duration_ms),
           Value(query.error_sqlstate), Value(query.error_message), Value(query.created_at),
           Value(query.started_at), Value(query.finished_at), Value(query.plan_text)});
    }
  } else if (bind_data.kind == ObservationKind::Stages) {
    for (const auto& stage : source->ListStages(bind_data.query_id)) {
      state->rows.push_back(
          {Value(stage.query_id), Value(stage.plan_id), Value(stage.stage_id),
           Value::INTEGER(stage.stage_no), Value(stage.kind), Value(stage.name),
           Value(stage.state), Value::INTEGER(stage.task_count), Value(stage.operator_tree),
           Value::DOUBLE(stage.execution_ms), Value::DOUBLE(stage.elapsed_ms),
           Value(stage.ready_at), Value(stage.started_at), Value(stage.finished_at)});
    }
  } else if (bind_data.kind == ObservationKind::Tasks) {
    for (const auto& task : source->ListTasks(bind_data.query_id)) {
      state->rows.push_back(
          {Value(task.query_id), Value(task.plan_id), Value(task.task_id), Value(task.stage_id),
           Value(task.operator_name), Value(task.partition_key), Value(task.state),
           Value::INTEGER(task.attempt), Value(task.worker_pod),
           Value::BIGINT(task.rows_processed), Value::BIGINT(task.bytes_written),
           Value::DOUBLE(task.duration_ms), Value(task.started_at), Value(task.finished_at),
           Value(task.error_sqlstate), Value(task.error_message)});
    }
  } else {
    for (const auto& exchange : source->ListExchanges(bind_data.query_id)) {
      state->rows.push_back(
          {Value(exchange.query_id), Value(exchange.exchange_id), Value(exchange.from_stage),
           Value(exchange.to_stage), Value(exchange.state), Value(exchange.kind),
           Value(exchange.partitioning), Value(exchange.transport),
           Value::DOUBLE(exchange.writer_ready_ms), Value::DOUBLE(exchange.consume_ms),
           Value(exchange.created_at), Value(exchange.writer_ready_at),
           Value(exchange.consumed_at), Value(exchange.endpoints_json)});
    }
  }
  return state;
}

void ExecuteObservation(ClientContext&, TableFunctionInput& data, DataChunk& output) {
  auto& state = data.global_state->Cast<ObservationGlobalState>();
  if (state.offset >= state.rows.size()) {
    output.SetChildCardinality(0);
    return;
  }
  const idx_t count =
      std::min<idx_t>(state.rows.size() - state.offset, static_cast<idx_t>(STANDARD_VECTOR_SIZE));
  output.SetChildCardinality(count);
  for (idx_t row = 0; row < count; ++row) {
    for (idx_t column = 0; column < output.ColumnCount(); ++column) {
      output.data[column].SetValue(row, state.rows[state.offset + row][column]);
    }
  }
  state.offset += count;
}

TableFunction MakeObservationFunction(const char* name, bool has_query_id, table_function_bind_t bind) {
  TableFunction function =
      has_query_id
          ? TableFunction(Identifier(name), {LogicalType::VARCHAR}, ExecuteObservation, bind,
                          InitObservation)
          : TableFunction(Identifier(name), {}, ExecuteObservation, bind, InitObservation);
  function.projection_pushdown = false;
  function.parallelism = TableFunctionParallelism::FORCE_SINGLE_THREADED;
  return function;
}

}  // namespace

void RegisterDagObservationFunctions(duckdb::ExtensionLoader& loader) {
  auto& db = loader.GetDatabaseInstance();
  auto register_hidden = [&](const char* name, TableFunction function) {
    CreateTableFunctionInfo info(std::move(function));
    ::hyleon::common::RegisterHelperFunction(db, info, name);
  };
  register_hidden("__hyleon_dag_queries",
                  MakeObservationFunction("__hyleon_dag_queries", false, BindQueries));
  register_hidden("__hyleon_dag_query_stages",
                  MakeObservationFunction("__hyleon_dag_query_stages", true, BindStages));
  register_hidden("__hyleon_dag_query_tasks",
                  MakeObservationFunction("__hyleon_dag_query_tasks", true, BindTasks));
  register_hidden("__hyleon_dag_query_exchanges",
                  MakeObservationFunction("__hyleon_dag_query_exchanges", true, BindExchanges));
}

}  // namespace hyleon::storage
