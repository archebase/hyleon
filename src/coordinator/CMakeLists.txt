include("${HYLEON_CMAKE_DIR}/hyleon_libpq.cmake")

find_package(CURL CONFIG REQUIRED)
find_package(tomlplusplus CONFIG REQUIRED)

add_library(hyleon_task_store STATIC task_store.cpp)
target_include_directories(
  hyleon_task_store
  PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
hyleon_link_static_libpq(hyleon_task_store)
hyleon_instrument(hyleon_task_store)
hyleon_require_clean_compile(hyleon_task_store)

add_library(
  hyleon_coordinator_core STATIC
  worker_pod_template.cpp
  pod_client.cpp
  coordinator.cpp)

target_include_directories(
  hyleon_coordinator_core
  PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../pgwire/include")
target_link_libraries(
  hyleon_coordinator_core
  PUBLIC hyleon_task_store
  PRIVATE CURL::libcurl tomlplusplus::tomlplusplus)
hyleon_instrument(hyleon_coordinator_core)
hyleon_require_clean_compile(hyleon_coordinator_core)

hyleon_add_cxx_test_group(
  coordinator
  LIBRARIES hyleon_coordinator_core
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}")
