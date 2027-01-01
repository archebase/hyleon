include("${HYLEON_CMAKE_DIR}/hyleon_libpq.cmake")

find_package(CURL CONFIG REQUIRED)
find_package(tomlplusplus CONFIG REQUIRED)

set(HYLEON_SERVER_SOURCES
    arguments.cpp
    config.cpp
    engine.cpp
    startup.cpp)

set(HYLEON_SERVERLESS_SOURCES
    serverless/coordinator.cpp
    serverless/pod_client.cpp
    serverless/task_handler.cpp
    serverless/task_store.cpp
    serverless/worker.cpp
    serverless/worker_pod_template.cpp)

add_library(hyleon_serverless STATIC ${HYLEON_SERVERLESS_SOURCES})
target_include_directories(hyleon_serverless
    PUBLIC "$<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/serverless")
target_link_libraries(hyleon_serverless PUBLIC hyleon_common PRIVATE CURL::libcurl)
hyleon_link_static_libpq(hyleon_serverless)
hyleon_instrument(hyleon_serverless)
hyleon_require_clean_compile(hyleon_serverless)

add_executable(hyleon_server main.cpp ${HYLEON_SERVER_SOURCES})

set_target_properties(hyleon_server PROPERTIES OUTPUT_NAME hyleon-server)

target_compile_definitions(hyleon_server PRIVATE HYLEON_SERVER_VERSION="${HYLEON_VERSION_STRING}")

target_include_directories(hyleon_server PRIVATE
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/vendor/duckdb/third_party/fmt/include"
    "${CMAKE_SOURCE_DIR}/src")

target_link_libraries(hyleon_server PRIVATE hyleon_pgwire hyleon_metadata hyleon_serverless
                                             hyleon_common tomlplusplus::tomlplusplus)
hyleon_link_engine(hyleon_server)
hyleon_instrument(hyleon_server)
hyleon_require_clean_compile(hyleon_server)

include(GNUInstallDirs)
install(TARGETS hyleon_server RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

hyleon_add_cxx_test_group(
  hyleon_server
  DIRECTORY "${CMAKE_SOURCE_DIR}/tests/server"
  SOURCES ${HYLEON_SERVER_SOURCES}
  LIBRARIES hyleon_pgwire hyleon_metadata hyleon_serverless hyleon_common CURL::libcurl tomlplusplus::tomlplusplus
  INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/include"
                      "${CMAKE_CURRENT_SOURCE_DIR}"
                      "${CMAKE_SOURCE_DIR}/vendor/duckdb/third_party/fmt/include"
  INTEGRATION_SUITES server_startup task_store)

# The metadata and serverless PostgreSQL suites share the single temporary test database.
if(TEST task_store)
  set_tests_properties(task_store PROPERTIES RESOURCE_LOCK hyleon-postgres)
endif()
