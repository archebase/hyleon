add_library(hyleon_env STATIC env.cpp)

target_include_directories(hyleon_env PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")

target_include_directories(hyleon_env PRIVATE "${HYLEON_SOURCE_INCLUDE_DIR}")
target_include_directories(hyleon_env SYSTEM PRIVATE "${HYLEON_DUCKDB_INCLUDE_DIR}")
hyleon_instrument(hyleon_env)
hyleon_require_clean_compile(hyleon_env)
