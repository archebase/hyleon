include(GNUInstallDirs)
find_package(tomlplusplus CONFIG REQUIRED)

add_library(hyleon_worker_core STATIC config.cpp task_handler.cpp worker.cpp)
target_include_directories(
  hyleon_worker_core PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(hyleon_worker_core PUBLIC hyleon_task_store
                      PRIVATE tomlplusplus::tomlplusplus)
hyleon_instrument(hyleon_worker_core)
hyleon_require_clean_compile(hyleon_worker_core)

add_executable(hyleon_worker main.cpp)
set_target_properties(hyleon_worker PROPERTIES OUTPUT_NAME hyleon-worker)
target_link_libraries(hyleon_worker PRIVATE hyleon_worker_core)
hyleon_instrument(hyleon_worker)
hyleon_require_clean_compile(hyleon_worker)
install(TARGETS hyleon_worker RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

hyleon_add_cxx_test_group(
  worker
  LIBRARIES hyleon_worker_core
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}")
