function(hyleon_link_static_libpq target)
  if(NOT DEFINED VCPKG_INSTALLED_DIR OR NOT DEFINED VCPKG_TARGET_TRIPLET)
    message(FATAL_ERROR "hyleon_link_static_libpq needs the vcpkg toolchain, which defines "
                        "VCPKG_INSTALLED_DIR and VCPKG_TARGET_TRIPLET")
  endif()
  set(vcpkg_lib_dir "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/lib")

  set(libpq_archives "")
  foreach(library IN ITEMS pq pgport pgcommon)
    find_library(
      hyleon_libpq_${library}
      NAMES "lib${library}.a"
      PATHS "${vcpkg_lib_dir}"
      NO_DEFAULT_PATH)
    if(NOT hyleon_libpq_${library})
      message(
        FATAL_ERROR
          "lib${library}.a is not installed in ${vcpkg_lib_dir}; install it with: vcpkg install "
          "--triplet ${VCPKG_TARGET_TRIPLET} --x-install-root=${VCPKG_INSTALLED_DIR}")
    endif()
    list(APPEND libpq_archives "${hyleon_libpq_${library}}")
  endforeach()

  find_package(lz4 CONFIG REQUIRED)
  find_package(ZLIB REQUIRED)
  target_link_libraries(${target} PRIVATE ${libpq_archives} lz4::lz4 ZLIB::ZLIB OpenSSL::SSL
                                          OpenSSL::Crypto Threads::Threads)

  if(APPLE)
    find_package(Iconv REQUIRED)
    target_link_libraries(${target} PRIVATE Iconv::Iconv)
  else()
    target_link_libraries(${target} PRIVATE m)
  endif()
endfunction()
