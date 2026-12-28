include("${HYLEON_CMAKE_DIR}/hyleon_libpq.cmake")

find_package(CURL CONFIG REQUIRED)
find_package(tomlplusplus CONFIG REQUIRED)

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
  PUBLIC "$<BUILD_INTERFACE:${HYLEON_SOURCE_INCLUDE_DIR}>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
          "${CMAKE_SOURCE_DIR}/src/pgwire/include")
target_link_libraries(hyleon_serverless PRIVATE CURL::libcurl)
hyleon_link_static_libpq(hyleon_serverless)
hyleon_instrument(hyleon_serverless)
hyleon_require_clean_compile(hyleon_serverless)

set(HYLEON_SERVER_SOURCES
    arguments.cpp
    config.cpp
    engine.cpp
    startup.cpp)

add_executable(hyleon_server main.cpp ${HYLEON_SERVER_SOURCES})

set_target_properties(hyleon_server PROPERTIES OUTPUT_NAME hyleon-server)

target_compile_definitions(hyleon_server PRIVATE HYLEON_SERVER_VERSION="${HYLEON_VERSION_STRING}")

target_include_directories(hyleon_server PRIVATE "${HYLEON_SOURCE_INCLUDE_DIR}"
                                             "${CMAKE_SOURCE_DIR}/src/pgwire"
                                             "${CMAKE_SOURCE_DIR}/src/physical_ai/lance/include"
                                             "${CMAKE_SOURCE_DIR}/vendor/duckdb/third_party/fmt/include")

target_link_libraries(hyleon_server PRIVATE hyleon_pgwire hyleon_metadata hyleon_env
                                             hyleon_serverless tomlplusplus::tomlplusplus)
hyleon_link_engine(hyleon_server)
hyleon_instrument(hyleon_server)
hyleon_require_clean_compile(hyleon_server)

include(GNUInstallDirs)
install(TARGETS hyleon_server RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

hyleon_add_cxx_test_group(
  hyleon_server
  SOURCES ${HYLEON_SERVER_SOURCES}
  LIBRARIES hyleon_pgwire hyleon_metadata hyleon_env hyleon_serverless
            tomlplusplus::tomlplusplus
  INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/src/pgwire"
                      "${CMAKE_SOURCE_DIR}/src/physical_ai/lance/include"
                      "${CMAKE_SOURCE_DIR}/vendor/duckdb/third_party/fmt/include")
