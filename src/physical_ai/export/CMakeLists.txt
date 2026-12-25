set(EXPORT_SOURCES
    export_copy.cpp
    export_loader.cpp
    lerobot_copy.cpp
    zarr_copy.cpp)

target_sources(${EXTENSION_TARGET} PRIVATE ${EXPORT_SOURCES})
target_include_directories(${EXTENSION_TARGET} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/include")

add_library(hyleon_export_warning_gate OBJECT ${EXPORT_SOURCES})
target_include_directories(hyleon_export_warning_gate PRIVATE ${HYLEON_EXPORT_WARNING_GATE_INCLUDE_DIRS})
target_compile_definitions(
  hyleon_export_warning_gate PRIVATE ${HYLEON_EXPORT_WARNING_GATE_COMPILE_DEFINITIONS})
hyleon_require_clean_compile(hyleon_export_warning_gate)
