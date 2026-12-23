set_source_files_properties(
  ../../bits/chd/chd_data.c
  ../../bits/chd/chd_image_reader.c
  PROPERTIES COMPILE_OPTIONS "-O2"
)

add_cef_prx(libchd
  SRC_FILES
    src/main.c
    ../../bits/chd/chd_data.c
    ../../bits/chd/chd_image_reader.c
  LINK_STATICS
    pspsdk
    portable_chdr_kernel
  LINK_STUBS
    pspinit_kernel
    pspiofilemgr_kernel
    pspkernel_library
    psploadcore_kernel
    pspstdio_kernel
    pspsysclib_kernel
    pspsysmem_kernel
    pspsystemctrl_kernel
    pspthreadman_kernel
    psputils_kernel
)

target_compile_definitions(libchd PRIVATE
  ADRENALINE_CHD
  CHD_DATA_KERNEL
  CHD_PORTABLE_ALLOC
  CHD_KERNEL_PRX
  NDEBUG
)

copy_prx_flash0(libchd LibChd)

# Build the kernel import stub library (`libchd_stub`) from libchd.S so
# vshctrl and all ISO drivers can link against libchd.prx without duplicating
# libchdr.
add_library(libchd_stub STATIC)
target_compile_options(libchd_stub PRIVATE -std=c99 -Os -G0 -Wall -fno-builtin-printf)
target_include_directories(libchd_stub PUBLIC "${PROJECT_SOURCE_DIR}/include")

set(LIBCHD_STUB_SRC "${CMAKE_CURRENT_SOURCE_DIR}/libchd.S")
file(READ "${LIBCHD_STUB_SRC}" LIBCHD_STUB_CONTENT)
string(REGEX MATCHALL "IMPORT_FUNC" LIBCHD_STUB_MATCHES "${LIBCHD_STUB_CONTENT}")
list(LENGTH LIBCHD_STUB_MATCHES LIBCHD_NUM_STUBS)

foreach(i RANGE 0 ${LIBCHD_NUM_STUBS})
  math(EXPR PaddedNum "10000 + ${i}")
  string(SUBSTRING "${PaddedNum}" 1 4 PaddedNum)
  set(STUB_DEFINE "F_libchd_${PaddedNum}")
  set(STUB_FILE "${CMAKE_CURRENT_BINARY_DIR}/libchd_stub_${PaddedNum}.S")

  add_custom_command(
    OUTPUT "${STUB_FILE}"
    COMMAND ${CMAKE_COMMAND} -E copy "${LIBCHD_STUB_SRC}" "${STUB_FILE}"
    DEPENDS "${LIBCHD_STUB_SRC}"
  )

  target_sources(libchd_stub PRIVATE "${STUB_FILE}")
  set_source_files_properties("${STUB_FILE}" PROPERTIES COMPILE_DEFINITIONS "${STUB_DEFINE}")
endforeach()
