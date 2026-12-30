include("${HYLEON_CMAKE_DIR}/hyleon_libpq.cmake")

find_package(CURL CONFIG REQUIRED)

add_library(
  hyleon_serverless STATIC
  coordinator.cpp
  pod_client.cpp
  task_handler.cpp
  task_store.cpp
  worker.cpp
  worker_pod_template.cpp)
target_include_directories(
  hyleon_serverless
  PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(hyleon_serverless PUBLIC hyleon_common PRIVATE CURL::libcurl)
hyleon_link_static_libpq(hyleon_serverless)
hyleon_instrument(hyleon_serverless)
hyleon_require_clean_compile(hyleon_serverless)

hyleon_add_cxx_test_group(
  serverless
  LIBRARIES hyleon_serverless
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/include")
