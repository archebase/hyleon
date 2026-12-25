# The embedding library: DuckDB plus the static physical_ai extensions, exposed through a stable C ABI.
# It links the shared engine library, so a wheel ships libhyleon.so and libduckdb.so side by side and
# the loader finds the engine next to the SDK (RPATH $ORIGIN).
add_library(hyleon SHARED hyleon.cpp)

target_compile_definitions(hyleon PRIVATE HYLEON_SDK_VERSION="${HYLEON_VERSION_STRING}")

target_include_directories(
  hyleon PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
               "$<INSTALL_INTERFACE:include>"
  PRIVATE "${HYLEON_DUCKDB_INCLUDE_DIR}")

# The target named duckdb is the shared engine library (libduckdb.so). The physical_ai extension
# calls into hyleon_pgwire for its failure messages, and the server supplies those symbols when it
# links the engine; an embedder has no server, so the SDK links the same static library and exports
# the symbols for libduckdb.so to resolve on load.
target_link_libraries(hyleon PRIVATE duckdb hyleon_pgwire)

# A wheel unpacks both libraries into one directory, so the engine is resolved relative to the SDK.
set_target_properties(hyleon PROPERTIES OUTPUT_NAME hyleon BUILD_RPATH "$ORIGIN"
                                             INSTALL_RPATH "$ORIGIN")

include(GNUInstallDirs)
install(TARGETS hyleon LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(DIRECTORY include/hyleon DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")

# The C ABI smoke test: one query, one Arrow batch, one error path.
#
# It used to be EXCLUDE_FROM_ALL, which kept it out of every gate: the only test that
# covers the C ABI never ran. It is a normal target and a registered test now.
add_executable(hyleon_smoke test/hyleon_smoke.cpp)
target_include_directories(hyleon_smoke PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(hyleon_smoke PRIVATE hyleon)
add_test(NAME hyleon_smoke COMMAND hyleon_smoke)
