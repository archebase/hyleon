set(HYLEON_SERVER_SOURCES
    arguments.cpp
    config.cpp
    engine.cpp
    maintenance_controller.cpp
    maintenance_handler.cpp
    maintenance_plan.cpp
    maintenance_task_handler.cpp
    startup.cpp)

add_executable(hyleon_server main.cpp ${HYLEON_SERVER_SOURCES})

set_target_properties(hyleon_server PROPERTIES OUTPUT_NAME hyleon-server)

target_compile_definitions(hyleon_server PRIVATE HYLEON_SERVER_VERSION="${HYLEON_VERSION_STRING}")

find_package(tomlplusplus CONFIG REQUIRED)
target_include_directories(hyleon_server PRIVATE "${HYLEON_SOURCE_INCLUDE_DIR}"
                                             "${CMAKE_SOURCE_DIR}/src/pgwire"
                                             "${CMAKE_SOURCE_DIR}/src/physical_ai/lance/include"
                                             "${CMAKE_SOURCE_DIR}/vendor/duckdb/third_party/fmt/include")

target_link_libraries(hyleon_server PRIVATE hyleon_pgwire hyleon_metadata hyleon_env
                                             hyleon_coordinator_core hyleon_worker_core
                                             tomlplusplus::tomlplusplus)
hyleon_link_engine(hyleon_server)
hyleon_instrument(hyleon_server)
hyleon_require_clean_compile(hyleon_server)

include(GNUInstallDirs)
install(TARGETS hyleon_server RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

hyleon_add_cxx_test_group(
  hyleon_server
  SOURCES ${HYLEON_SERVER_SOURCES}
  LIBRARIES hyleon_pgwire hyleon_metadata hyleon_env hyleon_coordinator_core hyleon_worker_core
            tomlplusplus::tomlplusplus
  INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/src/pgwire"
                      "${CMAKE_SOURCE_DIR}/src/physical_ai/lance/include"
                      "${CMAKE_SOURCE_DIR}/vendor/duckdb/third_party/fmt/include")
