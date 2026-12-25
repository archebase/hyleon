add_executable(hyleon_server config.cpp main.cpp startup.cpp)

set_target_properties(hyleon_server PROPERTIES OUTPUT_NAME hyleon-server)

target_compile_definitions(hyleon_server PRIVATE HYLEON_SERVER_VERSION="${HYLEON_VERSION_STRING}")

find_package(tomlplusplus CONFIG REQUIRED)
target_include_directories(hyleon_server PRIVATE "${HYLEON_SOURCE_INCLUDE_DIR}"
                                             "${CMAKE_SOURCE_DIR}/src/physical_ai/lance/include")

target_link_libraries(hyleon_server PRIVATE hyleon_pgwire hyleon_metadata hyleon_env
                                             tomlplusplus::tomlplusplus)
hyleon_link_engine(hyleon_server)
hyleon_instrument(hyleon_server)
hyleon_require_clean_compile(hyleon_server)

include(GNUInstallDirs)
install(TARGETS hyleon_server RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

hyleon_add_cxx_test_group(
  hyleon_server
  SOURCES config.cpp startup.cpp
  LIBRARIES hyleon_pgwire hyleon_metadata tomlplusplus::tomlplusplus)
