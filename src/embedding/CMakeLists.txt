add_library(hyleon SHARED auth.cpp open.cpp prepare.cpp query.cpp)

target_compile_definitions(hyleon PRIVATE HYLEON_SDK_VERSION="${HYLEON_VERSION_STRING}")

target_include_directories(
  hyleon PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
               "$<INSTALL_INTERFACE:include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/detail"
    "${CMAKE_SOURCE_DIR}/src/common/include"
    "${CMAKE_SOURCE_DIR}/src/metadata/include"
    "${CMAKE_SOURCE_DIR}/src/pgwire/include"
    "${CMAKE_SOURCE_DIR}/src/storage/lance/include"
    "${HYLEON_DUCKDB_INCLUDE_DIR}")

target_link_libraries(hyleon PRIVATE duckdb hyleon_pgwire hyleon_common)

set_target_properties(hyleon PROPERTIES OUTPUT_NAME hyleon BUILD_RPATH "$ORIGIN"
                                             INSTALL_RPATH "$ORIGIN")

include(GNUInstallDirs)
install(TARGETS hyleon LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(DIRECTORY include/hyleon DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")

add_executable(hyleon_smoke test/hyleon_smoke.cpp)
target_include_directories(hyleon_smoke PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(hyleon_smoke PRIVATE hyleon)
add_test(NAME hyleon_smoke COMMAND hyleon_smoke)
