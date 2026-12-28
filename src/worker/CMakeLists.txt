find_package(tomlplusplus CONFIG REQUIRED)

add_library(hyleon_worker_core STATIC task_handler.cpp worker.cpp)
target_include_directories(
  hyleon_worker_core PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(hyleon_worker_core PUBLIC hyleon_task_store
                      PRIVATE tomlplusplus::tomlplusplus)
hyleon_instrument(hyleon_worker_core)
hyleon_require_clean_compile(hyleon_worker_core)

hyleon_add_cxx_test_group(
  worker
  LIBRARIES hyleon_worker_core
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}")
