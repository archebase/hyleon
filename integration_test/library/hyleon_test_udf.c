#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "duckdb_extension.h"

DUCKDB_EXTENSION_EXTERN

#ifndef HYLEON_UDF_ADD_OFFSET
#define HYLEON_UDF_ADD_OFFSET 1000
#endif

#define HYLEON_UDF_MAX_COLUMNS 32

typedef int64_t (*HyleonUdfUnaryKernel)(int32_t value);

typedef int64_t (*HyleonUdfPairKernel)(const char* uri, int32_t value);

typedef void (*HyleonUdfErrorReport)(void* context, const char* message);

typedef struct {
  duckdb_extension_info info;
  struct duckdb_extension_access* access;
} HyleonUdfExtensionContext;

static void HyleonUdfReportExtensionError(void* context, const char* message) {
  HyleonUdfExtensionContext* extension = (HyleonUdfExtensionContext*)context;
  extension->access->set_error(extension->info, message);
}

static void HyleonUdfReportBindError(void* context, const char* message) {
  duckdb_bind_set_error((duckdb_bind_info)context, message);
}

static duckdb_logical_type HyleonUdfCreateLogicalType(duckdb_type type, const char* owner,
                                                     HyleonUdfErrorReport report, void* context) {
  duckdb_logical_type logical = duckdb_create_logical_type(type);
  if (!logical) {
    char message[96];
    snprintf(message, sizeof(message), "%s: could not create a logical type", owner);
    report(context, message);
  }
  return logical;
}

static bool HyleonUdfRegisterScalar(duckdb_connection connection, duckdb_extension_info info,
                                   struct duckdb_extension_access* access, const char* name,
                                   const duckdb_type* parameter_types, idx_t parameter_count,
                                   duckdb_type return_type, duckdb_scalar_function_t function) {
  duckdb_scalar_function scalar = duckdb_create_scalar_function();
  if (!scalar) {
    char message[96];
    snprintf(message, sizeof(message), "%s: could not create the scalar function", name);
    access->set_error(info, message);
    return false;
  }
  duckdb_scalar_function_set_name(scalar, name);
  HyleonUdfExtensionContext extension = {info, access};
  for (idx_t parameter = 0; parameter < parameter_count; parameter++) {
    duckdb_logical_type type = HyleonUdfCreateLogicalType(parameter_types[parameter], name,
                                                         HyleonUdfReportExtensionError, &extension);
    if (!type) {
      duckdb_destroy_scalar_function(&scalar);
      return false;
    }
    duckdb_scalar_function_add_parameter(scalar, type);
    duckdb_destroy_logical_type(&type);
  }
  duckdb_logical_type result =
      HyleonUdfCreateLogicalType(return_type, name, HyleonUdfReportExtensionError, &extension);
  if (!result) {
    duckdb_destroy_scalar_function(&scalar);
    return false;
  }
  duckdb_scalar_function_set_return_type(scalar, result);
  duckdb_destroy_logical_type(&result);
  duckdb_scalar_function_set_function(scalar, function);
  const bool registered = duckdb_register_scalar_function(connection, scalar) != DuckDBError;
  duckdb_destroy_scalar_function(&scalar);
  if (!registered) {
    char message[96];
    snprintf(message, sizeof(message), "%s: registering the function failed", name);
    access->set_error(info, message);
  }
  return registered;
}

static bool HyleonUdfRegisterTable(duckdb_connection connection, duckdb_extension_info info,
                                  struct duckdb_extension_access* access, const char* name,
                                  duckdb_type parameter_type, duckdb_table_function_bind_t bind,
                                  duckdb_table_function_init_t init,
                                  duckdb_table_function_t function) {
  duckdb_table_function table = duckdb_create_table_function();
  if (!table) {
    char message[96];
    snprintf(message, sizeof(message), "%s: could not create the table function", name);
    access->set_error(info, message);
    return false;
  }
  duckdb_table_function_set_name(table, name);
  HyleonUdfExtensionContext extension = {info, access};
  duckdb_logical_type parameter =
      HyleonUdfCreateLogicalType(parameter_type, name, HyleonUdfReportExtensionError, &extension);
  if (!parameter) {
    duckdb_destroy_table_function(&table);
    return false;
  }
  duckdb_table_function_add_parameter(table, parameter);
  duckdb_destroy_logical_type(&parameter);
  duckdb_table_function_set_bind(table, bind);
  duckdb_table_function_set_init(table, init);
  duckdb_table_function_set_function(table, function);
  const bool registered = duckdb_register_table_function(connection, table) != DuckDBError;
  duckdb_destroy_table_function(&table);
  if (!registered) {
    char message[96];
    snprintf(message, sizeof(message), "%s: registering the function failed", name);
    access->set_error(info, message);
  }
  return registered;
}

static void* HyleonUdfBindState(duckdb_bind_info info, size_t size, const char* message) {
  void* state = malloc(size);
  if (!state) {
    duckdb_bind_set_error(info, message);
    return NULL;
  }
  duckdb_bind_set_bind_data(info, state, free);
  return state;
}

static void* HyleonUdfInitState(duckdb_init_info info, size_t size, const char* message) {
  void* state = malloc(size);
  if (!state) {
    duckdb_init_set_error(info, message);
    return NULL;
  }
  duckdb_init_set_init_data(info, state, free);
  return state;
}

static void HyleonUdfApplyUnaryScalar(duckdb_function_info info, duckdb_data_chunk input,
                                     duckdb_vector output, HyleonUdfUnaryKernel kernel,
                                     const char* overflow_message) {
  const idx_t count = duckdb_data_chunk_get_size(input);
  const duckdb_vector value_vector = duckdb_data_chunk_get_vector(input, 0);
  duckdb_vector_ensure_validity_writable(output);
  uint64_t* value_validity = duckdb_vector_get_validity(value_vector);
  uint64_t* output_validity = duckdb_vector_get_validity(output);
  const int32_t* values = (const int32_t*)duckdb_vector_get_data(value_vector);
  int32_t* results = (int32_t*)duckdb_vector_get_data(output);
  for (idx_t row = 0; row < count; row++) {
    if (!duckdb_validity_row_is_valid(value_validity, row)) {
      duckdb_validity_set_row_invalid(output_validity, row);
      continue;
    }
    const int64_t result = kernel(values[row]);
    if (result < INT32_MIN || result > INT32_MAX) {
      duckdb_scalar_function_set_error(info, overflow_message);
      return;
    }
    results[row] = (int32_t)result;
  }
}

static void HyleonUdfApplyPairScalar(duckdb_function_info info, duckdb_data_chunk input,
                                    duckdb_vector output, HyleonUdfPairKernel kernel,
                                    const char* overflow_message) {
  const idx_t count = duckdb_data_chunk_get_size(input);
  const duckdb_vector uri_vector = duckdb_data_chunk_get_vector(input, 0);
  const duckdb_vector value_vector = duckdb_data_chunk_get_vector(input, 1);
  duckdb_vector_ensure_validity_writable(output);
  uint64_t* uri_validity = duckdb_vector_get_validity(uri_vector);
  uint64_t* value_validity = duckdb_vector_get_validity(value_vector);
  uint64_t* output_validity = duckdb_vector_get_validity(output);
  duckdb_string_t* uris = (duckdb_string_t*)duckdb_vector_get_data(uri_vector);
  const int32_t* values = (const int32_t*)duckdb_vector_get_data(value_vector);
  int32_t* results = (int32_t*)duckdb_vector_get_data(output);
  for (idx_t row = 0; row < count; row++) {
    if (!duckdb_validity_row_is_valid(uri_validity, row) ||
        !duckdb_validity_row_is_valid(value_validity, row)) {
      duckdb_validity_set_row_invalid(output_validity, row);
      continue;
    }
    const int64_t result = kernel(duckdb_string_t_data(&uris[row]), values[row]);
    if (result < INT32_MIN || result > INT32_MAX) {
      duckdb_scalar_function_set_error(info, overflow_message);
      return;
    }
    results[row] = (int32_t)result;
  }
}

static int64_t HyleonUdfAddValue(int32_t value) {
  return (int64_t)value + HYLEON_UDF_ADD_OFFSET;
}

static int64_t HyleonUdfDoubleValue(int32_t value) {
  return (int64_t)value * 2;
}

static int64_t HyleonUdfPairValue(const char* uri, int32_t value) {
  int64_t weight = 0;
  for (const char* at = uri; *at != '\0'; at++) {
    weight += (int64_t)(unsigned char)*at;
  }
  return (int64_t)value + 1 + weight % 1000;
}

static void HyleonUdfAddFunction(duckdb_function_info info, duckdb_data_chunk input,
                                duckdb_vector output) {
  HyleonUdfApplyUnaryScalar(info, input, output, HyleonUdfAddValue,
                           "udf_add: the result does not fit in INTEGER");
}

typedef struct {
  int64_t limit;
} HyleonUdfRangeBindData;

typedef struct {
  int64_t next;
} HyleonUdfRangeState;

static void HyleonUdfRangeBind(duckdb_bind_info info) {
  duckdb_value limit = duckdb_bind_get_parameter(info, 0);
  if (!limit || duckdb_is_null_value(limit)) {
    duckdb_destroy_value(&limit);
    duckdb_bind_set_error(info, "udf_range: the range limit must not be NULL");
    return;
  }
  HyleonUdfRangeBindData* data = (HyleonUdfRangeBindData*)HyleonUdfBindState(
      info, sizeof(HyleonUdfRangeBindData), "udf_range: could not allocate the bind data");
  if (!data) {
    duckdb_destroy_value(&limit);
    return;
  }
  data->limit = duckdb_get_int64(limit);
  duckdb_destroy_value(&limit);
  duckdb_logical_type bigint =
      HyleonUdfCreateLogicalType(DUCKDB_TYPE_BIGINT, "udf_range", HyleonUdfReportBindError, info);
  if (!bigint) {
    return;
  }
  duckdb_bind_add_result_column(info, "range", bigint);
  duckdb_destroy_logical_type(&bigint);
}

static void HyleonUdfRangeInit(duckdb_init_info info) {
  HyleonUdfRangeState* state = (HyleonUdfRangeState*)HyleonUdfInitState(
      info, sizeof(HyleonUdfRangeState), "udf_range: could not allocate the init data");
  if (!state) {
    return;
  }
  state->next = 0;
}

static void HyleonUdfRangeFunction(duckdb_function_info info, duckdb_data_chunk output) {
  HyleonUdfRangeState* state = (HyleonUdfRangeState*)duckdb_function_get_init_data(info);
  const HyleonUdfRangeBindData* bind =
      (const HyleonUdfRangeBindData*)duckdb_function_get_bind_data(info);
  duckdb_vector vector = duckdb_data_chunk_get_vector(output, 0);
  int64_t* data = (int64_t*)duckdb_vector_get_data(vector);
  idx_t row = 0;
  const idx_t capacity = duckdb_vector_size();
  duckdb_vector_ensure_validity_writable(vector);
  for (; row < capacity && state->next < bind->limit; row++, state->next++) {
    data[row] = state->next;
  }
  duckdb_data_chunk_set_size(output, row);
}

typedef struct {
  idx_t columns;
} HyleonUdfColumnsBindData;

typedef struct {
  bool finished;
} HyleonUdfColumnsState;

static void HyleonUdfColumnsBind(duckdb_bind_info info) {
  duckdb_value spec = duckdb_bind_get_parameter(info, 0);
  if (!spec || duckdb_is_null_value(spec)) {
    duckdb_destroy_value(&spec);
    duckdb_bind_set_error(info, "udf_columns: the column list must not be NULL");
    return;
  }
  char* text = duckdb_get_varchar(spec);
  duckdb_destroy_value(&spec);
  if (!text) {
    duckdb_bind_set_error(info, "udf_columns: could not read the column list as text");
    return;
  }
  duckdb_logical_type bigint =
      HyleonUdfCreateLogicalType(DUCKDB_TYPE_BIGINT, "udf_columns", HyleonUdfReportBindError, info);
  if (!bigint) {
    duckdb_free(text);
    return;
  }
  const char* failure = NULL;
  idx_t columns = 0;
  const char* name = text;
  for (const char* at = text;; at++) {
    if (*at != ',' && *at != '\0') {
      continue;
    }
    if (at > name) {
      if (columns == HYLEON_UDF_MAX_COLUMNS) {
        failure = "udf_columns: the column list has more than 32 entries";
        break;
      }
      const size_t length = (size_t)(at - name);
      char* column = (char*)malloc(length + 1);
      if (!column) {
        failure = "udf_columns: could not allocate a result column name";
        break;
      }
      memcpy(column, name, length);
      column[length] = '\0';
      duckdb_bind_add_result_column(info, column, bigint);
      free(column);
      columns++;
    }
    name = at + 1;
    if (*at == '\0') {
      break;
    }
  }
  if (!failure && columns == 0) {
    failure = "udf_columns: the column list must not be empty";
  }
  HyleonUdfColumnsBindData* data = NULL;
  if (!failure) {
    data = (HyleonUdfColumnsBindData*)HyleonUdfBindState(
        info, sizeof(HyleonUdfColumnsBindData), "udf_columns: could not allocate the bind data");
    if (data) {
      data->columns = columns;
    }
  } else {
    duckdb_bind_set_error(info, failure);
  }
  duckdb_destroy_logical_type(&bigint);
  duckdb_free(text);
}

static void HyleonUdfColumnsInit(duckdb_init_info info) {
  HyleonUdfColumnsState* state = (HyleonUdfColumnsState*)HyleonUdfInitState(
      info, sizeof(HyleonUdfColumnsState), "udf_columns: could not allocate the init data");
  if (!state) {
    return;
  }
  state->finished = false;
}

static void HyleonUdfColumnsFunction(duckdb_function_info info, duckdb_data_chunk output) {
  HyleonUdfColumnsState* state = (HyleonUdfColumnsState*)duckdb_function_get_init_data(info);
  const HyleonUdfColumnsBindData* bind =
      (const HyleonUdfColumnsBindData*)duckdb_function_get_bind_data(info);
  if (state->finished) {
    duckdb_data_chunk_set_size(output, 0);
    return;
  }
  for (idx_t column = 0; column < bind->columns; column++) {
    duckdb_vector vector = duckdb_data_chunk_get_vector(output, column);
    int64_t* data = (int64_t*)duckdb_vector_get_data(vector);
    data[0] = (int64_t)column;
  }
  duckdb_data_chunk_set_size(output, 1);
  state->finished = true;
}

static void DoubleFunction(duckdb_function_info info, duckdb_data_chunk input,
                           duckdb_vector output) {
  HyleonUdfApplyUnaryScalar(info, input, output, HyleonUdfDoubleValue,
                           "udf_double: the result does not fit in INTEGER");
}

static void PairFunction(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
  HyleonUdfApplyPairScalar(info, input, output, HyleonUdfPairValue,
                          "udf_pair: the result does not fit in INTEGER");
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection connection, duckdb_extension_info info,
                            struct duckdb_extension_access* access) {
  const duckdb_type integer_parameters[] = {DUCKDB_TYPE_INTEGER};
  const duckdb_type pair_parameters[] = {DUCKDB_TYPE_VARCHAR, DUCKDB_TYPE_INTEGER};
  if (!HyleonUdfRegisterScalar(connection, info, access, "udf_add", integer_parameters, 1,
                              DUCKDB_TYPE_INTEGER, HyleonUdfAddFunction)) {
    return false;
  }
  if (!HyleonUdfRegisterTable(connection, info, access, "udf_range", DUCKDB_TYPE_BIGINT,
                             HyleonUdfRangeBind, HyleonUdfRangeInit, HyleonUdfRangeFunction)) {
    return false;
  }
  if (!HyleonUdfRegisterTable(connection, info, access, "udf_columns", DUCKDB_TYPE_VARCHAR,
                             HyleonUdfColumnsBind, HyleonUdfColumnsInit, HyleonUdfColumnsFunction)) {
    return false;
  }
  if (!HyleonUdfRegisterScalar(connection, info, access, "udf_double", integer_parameters, 1,
                              DUCKDB_TYPE_INTEGER, DoubleFunction)) {
    return false;
  }
  if (!HyleonUdfRegisterScalar(connection, info, access, "udf_pair", pair_parameters, 2,
                              DUCKDB_TYPE_INTEGER, PairFunction)) {
    return false;
  }
  return true;
}
