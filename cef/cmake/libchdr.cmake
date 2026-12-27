include("FetchContent")

set(LIBCHDR_PATH "" CACHE PATH "Path to local libchdr repository (for local development)")
set(LIBCHDR_PATCH_FILE "${CMAKE_CURRENT_LIST_DIR}/../bits/chd/patches/libchdr-psp-lowram.patch")
set(LIBCHDR_PATCH_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/apply-patch.cmake")

if(LIBCHDR_PATH)
  message(STATUS "Using local libchdr repo: ${LIBCHDR_PATH}")
  set(LIBCHDR_SOURCE_DIR "${LIBCHDR_PATH}")
else()
  FetchContent_Declare(
    libchdr
    GIT_REPOSITORY https://github.com/rtissera/libchdr.git
    GIT_TAG 72db197125ab29f1ef3bec4066884ec0e10851c8
    SOURCE_SUBDIR docs
    PATCH_COMMAND "${CMAKE_COMMAND}" "-DPATCH_FILE=${LIBCHDR_PATCH_FILE}" -P "${LIBCHDR_PATCH_SCRIPT}"
    EXCLUDE_FROM_ALL
  )
  FetchContent_MakeAvailable(libchdr)
  set(LIBCHDR_SOURCE_DIR "${libchdr_SOURCE_DIR}")
endif()

set(CHD_BITS_DIR "${CMAKE_CURRENT_LIST_DIR}/../bits/chd")
set(CHD_BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}/chd_kernel")
set(CHD_KERNEL_LIB "${CHD_BUILD_DIR}/libportable_chdr_kernel.a")

set(PSP_GCC "${CMAKE_C_COMPILER}")
set(PSP_LD "$ENV{PSPDEV}/bin/psp-ld")
set(PSP_OBJCOPY "$ENV{PSPDEV}/bin/psp-objcopy")
set(PSP_AR "$ENV{PSPDEV}/bin/psp-gcc-ar")

execute_process(
  COMMAND "${PSP_GCC}" -print-libgcc-file-name
  OUTPUT_VARIABLE PSP_LIBGCC_FILE
  OUTPUT_STRIP_TRAILING_WHITESPACE
  RESULT_VARIABLE PSP_LIBGCC_RC
)
if(NOT PSP_LIBGCC_RC EQUAL 0)
  message(FATAL_ERROR "Failed to locate libgcc for psp-gcc")
endif()

set(CHD_DECODER_FLAGS
  -std=gnu11 -Os -G0 -fno-pic -mno-check-zero-division -falign-functions -falign-jumps -falign-labels -falign-loops -freorder-blocks-algorithm=stc -DNDEBUG
  -ffunction-sections -fdata-sections -D_POSIX_C_SOURCE=200809L
  -DLOWRAM_TARGET=1 -DLOWRAM_TARGET_CHECKPOINT_STRIDE=512
  "-I${CHD_BITS_DIR}"
  "-I${LIBCHDR_SOURCE_DIR}"
  "-I${LIBCHDR_SOURCE_DIR}/include"
  "-I${LIBCHDR_SOURCE_DIR}/deps/lzma-26.02/include"
  "-I${LIBCHDR_SOURCE_DIR}/deps/miniz-3.1.2"
  "-I${LIBCHDR_SOURCE_DIR}/deps/zstd-1.6.0"
)

add_custom_command(
  OUTPUT "${CHD_KERNEL_LIB}"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${CHD_BUILD_DIR}"
  COMMAND "${PSP_GCC}" ${CHD_DECODER_FLAGS}
    -c "${CHD_BITS_DIR}/portable_unity.c" -o "${CHD_BUILD_DIR}/decoder.o"
  COMMAND "${PSP_GCC}" ${CHD_DECODER_FLAGS}
    -c "${CHD_BITS_DIR}/chd_port.c" -o "${CHD_BUILD_DIR}/allocator.o"
  COMMAND "${PSP_GCC}" -std=gnu11 -Os -G0 -fno-pic -mno-check-zero-division -DNDEBUG
    -ffunction-sections -fdata-sections
    -c "${CHD_BITS_DIR}/chd_kshim.c" -o "${CHD_BUILD_DIR}/kshim.o"
  COMMAND "${PSP_LD}" -r --gc-sections
    -u chd_open_core_file_callbacks -u chd_read -u chd_close -u chd_get_header
    -u chd_set_cache_budget -u chd_get_cache_budget -u chd_get_cache_stats
    -u chd_port_configure -u chd_port_live_bytes -u chd_port_peak_bytes
    -u chd_port_malloc -u chd_port_calloc -u chd_port_realloc -u chd_port_free
    "${CHD_BUILD_DIR}/decoder.o"
    "${CHD_BUILD_DIR}/allocator.o"
    "${CHD_BUILD_DIR}/kshim.o"
    "${PSP_LIBGCC_FILE}"
    -o "${CHD_BUILD_DIR}/portable_kernel.o"
  COMMAND "${PSP_OBJCOPY}"
    --strip-symbol=fopen --strip-symbol=fclose --strip-symbol=fread
    --strip-symbol=fseeko --strip-symbol=ftello
    "${CHD_BUILD_DIR}/portable_kernel.o"
  COMMAND ${CMAKE_COMMAND} -E rm -f "${CHD_KERNEL_LIB}"
  COMMAND "${PSP_AR}" rcs "${CHD_KERNEL_LIB}" "${CHD_BUILD_DIR}/portable_kernel.o"
  DEPENDS
    "${CHD_BITS_DIR}/portable_unity.c"
    "${CHD_BITS_DIR}/chd_port.c"
    "${CHD_BITS_DIR}/chd_port.h"
    "${CHD_BITS_DIR}/chd_kshim.c"
    "${LIBCHDR_PATCH_FILE}"
  COMMENT "Building kernel-clean libportable_chdr_kernel.a (LOWRAM stride=512)"
  VERBATIM
)

add_custom_target(portable_chdr_kernel_build DEPENDS "${CHD_KERNEL_LIB}")

add_library(portable_chdr_kernel STATIC IMPORTED GLOBAL)
add_dependencies(portable_chdr_kernel portable_chdr_kernel_build)
set_target_properties(portable_chdr_kernel PROPERTIES
  IMPORTED_LOCATION "${CHD_KERNEL_LIB}"
  INTERFACE_INCLUDE_DIRECTORIES "${LIBCHDR_SOURCE_DIR}/include;${CHD_BITS_DIR}"
)
