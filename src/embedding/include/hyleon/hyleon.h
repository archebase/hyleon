#ifndef HYLEON_SDK_H
#define HYLEON_SDK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#define HYLEON_SDK_EXPORT __declspec(dllexport)
#else
#define HYLEON_SDK_EXPORT __attribute__((visibility("default")))
#endif

struct ArrowSchema {
  const char* format;
  const char* name;
  const char* metadata;
  int64_t flags;
  int64_t n_children;
  struct ArrowSchema** children;
  struct ArrowSchema* dictionary;
  void (*release)(struct ArrowSchema*);
  void* private_data;
};

struct ArrowArray {
  int64_t length;
  int64_t null_count;
  int64_t offset;
  int64_t n_buffers;
  int64_t n_children;
  const void** buffers;
  struct ArrowArray** children;
  struct ArrowArray* dictionary;
  void (*release)(struct ArrowArray*);
  void* private_data;
};

#ifdef __cplusplus
using hyleon_handle = struct hyleon_handle;
using hyleon_result = struct hyleon_result;
using hyleon_prepared = struct hyleon_prepared;
#else
typedef struct hyleon_handle hyleon_handle;
typedef struct hyleon_result hyleon_result;
typedef struct hyleon_prepared hyleon_prepared;
#endif

HYLEON_SDK_EXPORT hyleon_handle* hyleon_open(const char* db_path_or_null, int threads,
                                             const char* memory_limit, const char* temp_directory,
                                             char** err);

HYLEON_SDK_EXPORT void hyleon_close(hyleon_handle* handle);

HYLEON_SDK_EXPORT int hyleon_execute_setup(hyleon_handle* handle, const char* sql, char** err);

HYLEON_SDK_EXPORT int hyleon_query_begin_setup(hyleon_handle* handle, const char* sql,
                                               hyleon_result** out, char** err);

HYLEON_SDK_EXPORT int hyleon_authenticate(hyleon_handle* handle, const char* role,
                                          const char* password, char** err);

HYLEON_SDK_EXPORT int hyleon_execute(hyleon_handle* handle, const char* sql, char** err);

HYLEON_SDK_EXPORT int hyleon_query_begin(hyleon_handle* handle, const char* sql,
                                         hyleon_result** out, char** err);

HYLEON_SDK_EXPORT int hyleon_result_next_batch(hyleon_result* result,
                                               struct ArrowSchema** out_schema,
                                               struct ArrowArray** out_array, char** err);

HYLEON_SDK_EXPORT void hyleon_result_destroy(hyleon_result* result);

HYLEON_SDK_EXPORT int hyleon_prepare(hyleon_handle* handle, const char* sql, hyleon_prepared** out,
                                     char** err);

HYLEON_SDK_EXPORT void hyleon_prepared_destroy(hyleon_prepared* prepared);

HYLEON_SDK_EXPORT int hyleon_bind_null(hyleon_prepared* prepared, uint64_t index);
HYLEON_SDK_EXPORT int hyleon_bind_bool(hyleon_prepared* prepared, uint64_t index, int value);
HYLEON_SDK_EXPORT int hyleon_bind_int64(hyleon_prepared* prepared, uint64_t index, int64_t value);
HYLEON_SDK_EXPORT int hyleon_bind_double(hyleon_prepared* prepared, uint64_t index, double value);
HYLEON_SDK_EXPORT int hyleon_bind_varchar(hyleon_prepared* prepared, uint64_t index,
                                          const char* value);
HYLEON_SDK_EXPORT int hyleon_bind_blob(hyleon_prepared* prepared, uint64_t index, const void* data,
                                       uint64_t length);

HYLEON_SDK_EXPORT int hyleon_execute_prepared(hyleon_prepared* prepared, hyleon_result** out,
                                              char** err);

HYLEON_SDK_EXPORT const char* hyleon_version(void);

HYLEON_SDK_EXPORT const char* hyleon_last_error(hyleon_handle* handle);

HYLEON_SDK_EXPORT void hyleon_string_free(char* text);

#ifdef __cplusplus
}
#endif

#endif  // HYLEON_SDK_H
