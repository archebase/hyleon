include("${HYLEON_CMAKE_DIR}/hyleon_libpq.cmake")

find_package(CURL CONFIG REQUIRED)
find_package(tomlplusplus CONFIG REQUIRED)

set(HYLEON_SERVER_SOURCES
    arguments.cpp
    config.cpp
    engine.cpp
    startup.cpp)

add_executable(hyleon_server main.cpp ${HYLEON_SERVER_SOURCES})

set_target_properties(hyleon_server PROPERTIES OUTPUT_NAME hyleon-server)

target_compile_definitions(hyleon_server PRIVATE HYLEON_SERVER_VERSION="${HYLEON_VERSION_STRING}")

target_include_directories(hyleon_server PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/src/common/include"
    "${CMAKE_SOURCE_DIR}/src/metadata/include"
    "${CMAKE_SOURCE_DIR}/src/pgwire/include"
    "${CMAKE_SOURCE_DIR}/src/serverless/include"
    "${CMAKE_SOURCE_DIR}/src/extension/include"
    "${CMAKE_SOURCE_DIR}/src/storage/lance/include"
    "${CMAKE_SOURCE_DIR}/src/functions/library/include"
    "${CMAKE_SOURCE_DIR}/vendor/duckdb/third_party/fmt/include")

target_link_libraries(hyleon_server PRIVATE hyleon_pgwire hyleon_metadata hyleon_serverless
                                             hyleon_common tomlplusplus::tomlplusplus)
hyleon_link_engine(hyleon_server)
hyleon_instrument(hyleon_server)
hyleon_require_clean_compile(hyleon_server)

include(GNUInstallDirs)
install(TARGETS hyleon_server RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

hyleon_add_cxx_test_group(
  hyleon_server
  SOURCES ${HYLEON_SERVER_SOURCES}
  LIBRARIES hyleon_pgwire hyleon_metadata hyleon_serverless hyleon_common tomlplusplus::tomlplusplus
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/include"
                      "${CMAKE_SOURCE_DIR}/src/common/include"
                      "${CMAKE_SOURCE_DIR}/src/metadata/include"
                      "${CMAKE_SOURCE_DIR}/src/pgwire/include"
                      "${CMAKE_SOURCE_DIR}/src/serverless/include"
                      "${CMAKE_SOURCE_DIR}/src/extension/include"
                      "${CMAKE_SOURCE_DIR}/src/storage/lance/include"
                      "${CMAKE_SOURCE_DIR}/src/functions/library/include"
                      "${CMAKE_SOURCE_DIR}/vendor/duckdb/third_party/fmt/include")
