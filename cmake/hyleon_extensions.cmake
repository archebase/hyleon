get_filename_component(HYLEON_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

duckdb_extension_load(json)

duckdb_extension_load(httpfs
    GIT_URL https://github.com/duckdb/duckdb-httpfs
    GIT_TAG 77392a72077a85897db2519fae11e2c0da972b8a
)

duckdb_extension_load(physical_ai
    SOURCE_DIR "${HYLEON_ROOT}/src/physical_ai"
    INCLUDE_DIR "${HYLEON_ROOT}/src/physical_ai/include"
)

duckdb_extension_statically_link(httpfs physical_ai)

function(add_extension_definitions)
endfunction()

function(hyleon_collect_engine_link_items)
  set_property(GLOBAL PROPERTY HYLEON_ENGINE_LINK_ITEMS
               "${DUCKDB_STATICALLY_LINKED_CAPABILITIES};${DUCKDB_STATICALLY_LINKED_EXTENSIONS}")
  set_property(GLOBAL PROPERTY HYLEON_DUCKDB_MODULE_BASE_DIR "${DUCKDB_MODULE_BASE_DIR}")
  hyleon_link_pending_engine_targets()
endfunction()
cmake_language(DEFER CALL hyleon_collect_engine_link_items)
