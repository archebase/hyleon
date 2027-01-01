set(HYLEON_LANCE_PREBUILT_LIB
    "$ENV{HYLEON_LANCE_PREBUILT_LIB}"
    CACHE FILEPATH "Prebuilt Lance Rust static library to link instead of building the crate")

set(HYLEON_LANCE_PREBUILT_DEBUG_LIB
    "$ENV{HYLEON_LANCE_PREBUILT_DEBUG_LIB}"
    CACHE FILEPATH "Prebuilt Lance Rust debug static library to link instead of building the crate")

set(HYLEON_CARGO_TARGET_DIR
    "${CMAKE_SOURCE_DIR}/build/cargo"
    CACHE PATH "Cargo target directory shared by every Hyleon build tree")

function(hyleon_rust_target out_var)
  set(duckdb_platform "$ENV{DUCKDB_PLATFORM}")

  if(duckdb_platform STREQUAL "linux_amd64_musl")
    set(rust_target "x86_64-unknown-linux-musl")
  elseif(duckdb_platform STREQUAL "linux_arm64_musl")
    set(rust_target "aarch64-unknown-linux-musl")
  elseif(duckdb_platform STREQUAL "windows_amd64_mingw")
    set(rust_target "x86_64-pc-windows-gnu")
  else()
    set(rust_arch "x86_64")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
      set(rust_arch "aarch64")
    endif()
    if(APPLE AND CMAKE_OSX_ARCHITECTURES)
      list(LENGTH CMAKE_OSX_ARCHITECTURES osx_arch_count)
      if(osx_arch_count GREATER 1)
        message(FATAL_ERROR "The Rust archive cannot be built for universal macOS: "
                            "CMAKE_OSX_ARCHITECTURES lists ${CMAKE_OSX_ARCHITECTURES}")
      endif()
      if(CMAKE_OSX_ARCHITECTURES MATCHES "arm64|aarch64")
        set(rust_arch "aarch64")
      else()
        set(rust_arch "x86_64")
      endif()
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_TARGET MATCHES "musl")
      set(rust_abi "unknown-linux-musl")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      set(rust_abi "unknown-linux-gnu")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
      set(rust_abi "apple-darwin")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows" AND MINGW)
      set(rust_abi "pc-windows-gnu")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows")
      set(rust_abi "pc-windows-msvc")
    else()
      message(FATAL_ERROR "No Rust target for ${CMAKE_SYSTEM_NAME}; set DUCKDB_PLATFORM or extend "
                          "hyleon_rust_target()")
    endif()
    set(rust_target "${rust_arch}-${rust_abi}")
  endif()

  set(${out_var} "${rust_target}" PARENT_SCOPE)
endfunction()

function(hyleon_rust_archive out_var)
  cmake_parse_arguments(ARG "" "PROFILE;MANIFEST_DIR;TARGET;TARGET_DIR" "INPUTS;CARGO_ENV" ${ARGN})

  if(WIN32 AND NOT ARG_TARGET MATCHES "windows-gnu")
    set(lib_name "lance_duckdb_ffi.lib")
  else()
    set(lib_name "liblance_duckdb_ffi.a")
  endif()
  set(archive "${ARG_TARGET_DIR}/${ARG_TARGET}/${ARG_PROFILE}/${lib_name}")

  set(prebuilt_lib "")
  if(ARG_PROFILE STREQUAL "release")
    set(prebuilt_lib "${HYLEON_LANCE_PREBUILT_LIB}")
  elseif(ARG_PROFILE STREQUAL "debug")
    set(prebuilt_lib "${HYLEON_LANCE_PREBUILT_DEBUG_LIB}")
  endif()
  if(prebuilt_lib AND EXISTS "${prebuilt_lib}")
    add_custom_command(
      OUTPUT "${archive}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${ARG_TARGET_DIR}/${ARG_TARGET}/${ARG_PROFILE}"
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${prebuilt_lib}" "${archive}"
      DEPENDS ${ARG_INPUTS} "${prebuilt_lib}"
      COMMENT "Using the prebuilt Lance Rust ${ARG_PROFILE} static library"
      VERBATIM)
  else()
    set(release_flag "")
    if(ARG_PROFILE STREQUAL "release")
      set(release_flag --release)
    endif()
    add_custom_command(
      OUTPUT "${archive}"
      COMMAND ${CMAKE_COMMAND} -E env ${ARG_CARGO_ENV} "${CARGO_BIN}" build
              --manifest-path "${ARG_MANIFEST_DIR}/Cargo.toml" --target "${ARG_TARGET}"
              ${release_flag}
      WORKING_DIRECTORY "${ARG_MANIFEST_DIR}"
      DEPENDS ${ARG_INPUTS}
      COMMENT "Building the Lance Rust static library (${ARG_PROFILE})"
      VERBATIM)
  endif()

  set(${out_var} "${archive}" PARENT_SCOPE)
endfunction()

function(hyleon_rust_gates manifest_dir rust_target cargo_env)
  set(gate_profile --release)
  if(NOT CMAKE_CONFIGURATION_TYPES AND CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(gate_profile "")
  endif()

  add_custom_target(
    hyleon_test_rust
    COMMAND ${CMAKE_COMMAND} -E env ${cargo_env} "${CARGO_BIN}" test ${gate_profile} --all-targets
            --manifest-path "${manifest_dir}/Cargo.toml" --target "${rust_target}"
    WORKING_DIRECTORY "${manifest_dir}"
    COMMENT "Running the Lance Rust unit tests"
    VERBATIM)

  add_custom_target(
    hyleon_check_rust_clippy
    COMMAND ${CMAKE_COMMAND} -E env ${cargo_env} "${CARGO_BIN}" clippy ${gate_profile} --all-targets
            --no-deps --manifest-path "${manifest_dir}/Cargo.toml" --target "${rust_target}"
            -- -W clippy::pedantic -W clippy::nursery -W clippy::cognitive_complexity -D warnings
    WORKING_DIRECTORY "${manifest_dir}"
    COMMENT "Running clippy on the Lance Rust crate"
    VERBATIM)

  add_custom_target(
    hyleon_check_rust_fmt
    COMMAND ${CMAKE_COMMAND} -E env ${cargo_env} "${CARGO_BIN}" fmt --all --check
    WORKING_DIRECTORY "${manifest_dir}"
    COMMENT "Checking the Lance Rust crate formatting"
    VERBATIM)

  add_custom_target(
    hyleon_check_rust_deps
    COMMAND python3 "${CMAKE_SOURCE_DIR}/scripts/check_rust_dependency_policy.py"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    COMMENT "Checking the Lance Rust dependency graph"
    VERBATIM)

  hyleon_record_targets(HYLEON_CHECK_TARGETS hyleon_test_rust hyleon_check_rust_clippy hyleon_check_rust_fmt
                       hyleon_check_rust_deps)
endfunction()

function(hyleon_rust_staticlib target manifest_dir)
  find_program(CARGO_BIN NAMES cargo REQUIRED)
  hyleon_rust_target(rust_target)
  set(target_dir "${HYLEON_CARGO_TARGET_DIR}")

  set(cargo_env "CARGO_TARGET_DIR=${target_dir}")
  foreach(name IN ITEMS CARGO_HOME CARGO_BUILD_JOBS CARGO_INCREMENTAL RUSTC RUSTC_WRAPPER
                         SCCACHE_DIR SCCACHE_ERROR_LOG SCCACHE_LOG)
    if(NOT "$ENV{${name}}" STREQUAL "")
      list(APPEND cargo_env "${name}=$ENV{${name}}")
    endif()
  endforeach()
  foreach(name IN ITEMS VCPKG_ROOT VCPKG_INSTALLED_DIR VCPKG_HOST_TRIPLET VCPKG_TARGET_TRIPLET)
    if(DEFINED ${name} AND NOT "${${name}}" STREQUAL "")
      list(APPEND cargo_env "${name}=${${name}}")
    endif()
  endforeach()
  if(NOT APPLE AND NOT "${CMAKE_OSX_DEPLOYMENT_TARGET}" STREQUAL "")
    list(APPEND cargo_env "MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}")
  endif()
  if(rust_target STREQUAL "x86_64-unknown-linux-gnu")
    list(APPEND cargo_env "RUSTFLAGS=-C target-cpu=x86-64")
  endif()
  if(NOT "$ENV{PROTOC}" STREQUAL "")
    list(APPEND cargo_env "PROTOC=$ENV{PROTOC}")
  elseif(DEFINED VCPKG_TARGET_TRIPLET)
    if(DEFINED VCPKG_INSTALLED_DIR)
      set(protoc_root "${VCPKG_INSTALLED_DIR}")
    else()
      set(protoc_root "${CMAKE_BINARY_DIR}/vcpkg_installed")
    endif()
    if(WIN32)
      set(protoc_name "protoc.exe")
    else()
      set(protoc_name "protoc")
    endif()
    set(protoc "${protoc_root}/${VCPKG_TARGET_TRIPLET}/tools/protobuf/${protoc_name}")
    if(EXISTS "${protoc}")
      list(APPEND cargo_env "PROTOC=${protoc}")
    endif()
  endif()

  file(
    GLOB_RECURSE rust_inputs CONFIGURE_DEPENDS
    "${manifest_dir}/Cargo.toml"
    "${manifest_dir}/Cargo.lock"
    "${manifest_dir}/rust-toolchain.toml"
    "${manifest_dir}/rust/*.rs"
    "${manifest_dir}/.cargo/*.toml")

  if(CMAKE_CONFIGURATION_TYPES)
    set(rust_profiles debug release)
  elseif(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(rust_profiles debug)
  else()
    set(rust_profiles release)
  endif()

  set(rust_debug_archive "")
  set(rust_release_archive "")
  foreach(profile IN LISTS rust_profiles)
    hyleon_rust_archive(
      archive
      PROFILE "${profile}"
      MANIFEST_DIR "${manifest_dir}"
      TARGET "${rust_target}"
      TARGET_DIR "${target_dir}"
      CARGO_ENV ${cargo_env}
      INPUTS ${rust_inputs})
    if(profile STREQUAL "debug")
      set(rust_debug_archive "${archive}")
    else()
      set(rust_release_archive "${archive}")
    endif()
  endforeach()

  add_custom_target(hyleon_build_lance_ffi DEPENDS ${rust_debug_archive}
                                                  ${rust_release_archive})
  add_dependencies(${target} hyleon_build_lance_ffi)

  target_link_libraries(${target}
                        "$<IF:$<CONFIG:Debug>,${rust_debug_archive},${rust_release_archive}>")

  if(APPLE)
    foreach(framework IN ITEMS CoreFoundation SystemConfiguration Security IOKit)
      target_link_libraries(${target} "-framework ${framework}")
    endforeach()
  elseif(UNIX)
    target_link_libraries(${target} m c)
  elseif(WIN32)
    target_link_libraries(${target} ws2_32 userenv advapi32 crypt32 ntdll bcrypt ncrypt secur32)
  endif()

  hyleon_rust_gates("${manifest_dir}" "${rust_target}" "${cargo_env}")
endfunction()
