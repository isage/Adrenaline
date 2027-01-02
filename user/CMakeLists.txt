cmake_minimum_required(VERSION 3.28)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(adrenaline_user)
include("${VITASDK}/share/vita.cmake" REQUIRED)

if(DEFINED DEBUG)
	set_source_files_properties(avcdec.c utils.c PROPERTIES COMPILE_DEFINITIONS "DEBUG=${DEBUG}")
endif()

include(ExternalProject)
find_package(Git REQUIRED)

if(DEFINED NIGHTLY AND NIGHTLY EQUAL 1)
	set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -Wall -O3 -nostartfiles -fno-lto -nostdlib -fno-builtin -DNIGHTLY=1")
else()
	set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -Wall -O3 -nostartfiles -fno-lto -nostdlib -fno-builtin")
endif()
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-rtti -fno-exceptions")

ExternalProject_Add(libvita2dfbo
    DOWNLOAD_DIR ${CMAKE_CURRENT_BINARY_DIR}
    GIT_REPOSITORY https://github.com/frangarcj/vita2dlib.git
    GIT_TAG        fbo
    SOURCE_DIR ${CMAKE_CURRENT_BINARY_DIR}/libvita2dfbo
    UPDATE_DISCONNECTED TRUE
    PATCH_COMMAND ${CMAKE_COMMAND} -E chdir <SOURCE_DIR>
      ${GIT_EXECUTABLE} apply ${CMAKE_CURRENT_SOURCE_DIR}/patches/vita2d-fbo-utf8.patch && true
	UPDATE_COMMAND ${CMAKE_COMMAND} -E chdir <SOURCE_DIR>
      ${GIT_EXECUTABLE} reset --hard
    BUILD_IN_SOURCE 1
    CONFIGURE_COMMAND ""
    BUILD_COMMAND make -C libvita2d
    INSTALL_COMMAND ""
)

add_library(libvita2dfbo_libA STATIC IMPORTED GLOBAL)
set_property(TARGET libvita2dfbo_libA
    PROPERTY IMPORTED_LOCATION
    ${CMAKE_CURRENT_BINARY_DIR}/libvita2dfbo/libvita2d/libvita2d.a
)

ExternalProject_Add(vitashadercollection
    DOWNLOAD_DIR ${CMAKE_CURRENT_BINARY_DIR}
    URL https://github.com/VitaArchive/vita-shader-collection/releases/download/master-0.2-v1767160600/vita-shader-collection.tar.gz
    SOURCE_DIR ${CMAKE_CURRENT_BINARY_DIR}/vitashadercollection
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    BUILD_IN_SOURCE 1
    CONFIGURE_COMMAND ""
    BUILD_COMMAND ""
    INSTALL_COMMAND ""
)

add_library(vitashadercollection_libA STATIC IMPORTED GLOBAL)
set_property(TARGET vitashadercollection_libA
    PROPERTY IMPORTED_LOCATION
    ${CMAKE_CURRENT_BINARY_DIR}/vitashadercollection/lib/libvitashaders.a
)


# Builds
FUNCTION(ADD_RESOURCES out_var)
  SET(result)
  FOREACH(in_f ${ARGN})
  SET(out_f "${CMAKE_CURRENT_BINARY_DIR}/${in_f}.o")
  GET_FILENAME_COMPONENT(out_dir ${out_f} DIRECTORY)
  ADD_CUSTOM_COMMAND(OUTPUT ${out_f}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${out_dir}
    COMMAND ${CMAKE_LINKER} -r -b binary -o ${out_f} ${in_f}
    DEPENDS ${in_f}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "Building resource ${out_f}"
    VERBATIM
    )
  LIST(APPEND result ${out_f})
  ENDFOREACH()
  SET(${out_var} "${result}" PARENT_SCOPE)
ENDFUNCTION()

file(GLOB res_files RELATIVE
  ${CMAKE_CURRENT_SOURCE_DIR}
  flash0/kd/*.prx
  flash0/kd/*.bin
  flash0/vsh/module/*.prx
  flash0/*.bin
)
add_resources(cef_res ${res_files})

add_executable(adrenaline_user
  ${cef_res}
  main.c
  avcdec.c
  m4vdec.c
  pops.c
  titleinfo.c
  flashfs.c
  msfs.c
  menu.c
  states.c
  savestate.c
  usb.c
  utils.c
  math_utils.c
  gxm_ge/ge_shader_mgr.c
  gxm_ge/ge_vfb.c
  gxm_ge/ge_texcache.c
  gxm_ge/ge_parser.c
  gxm_ge/ge_renderer.c
  gxm_ge/ge_state.c
  gxm_ge/ge_debug.c
  lz4/lz4.c
  lodepng/lodepng.c
)

# Shaders of the GE renderer. By default the build uses the compiled header that is kept in git.
# With GE_COMPILE_SHADERS=ON they are built from Cg with psp2cgc or vita3k-shacc, and that header
# is updated.
option(GE_COMPILE_SHADERS "Compile the GE shaders and update the precompiled header in the source tree" OFF)
set(GE_SHADERS_HEADER "" CACHE FILEPATH "Compiled ge_shaders_gxp.h to use instead of the one in git")
set(GE_SHADERS_PRECOMPILED ${CMAKE_CURRENT_SOURCE_DIR}/gxm_ge/shaders/precompiled/ge_shaders_gxp.h)

option(GE_STALE_SHADERS_ERROR "Fail, instead of only warning, if the precompiled shaders are out of date" ON)

set(GE_SHADERS_DIR ${CMAKE_CURRENT_BINARY_DIR}/gxm_ge)
if(GE_COMPILE_SHADERS)
  find_program(GE_SHADER_COMPILER NAMES psp2cgc psp2cgc.exe vita3k-shacc
    DOC "psp2cgc or vita3k-shacc (https://github.com/shoui520/Vita3K-Shacc)")
  set(GE_SHACC_CONFIG "" CACHE STRING "Configs of vita3k-shacc, one for every job that may run at a time")
  if(NOT GE_SHADER_COMPILER)
    message(FATAL_ERROR "GE_COMPILE_SHADERS needs a shader compiler: set GE_SHADER_COMPILER to psp2cgc "
      "or vita3k-shacc")
  endif()
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(GE_SHACC_ARGS "")
  foreach(config ${GE_SHACC_CONFIG})
    list(APPEND GE_SHACC_ARGS --shacc-config ${config})
  endforeach()
  file(GLOB GE_SHADER_SOURCES CONFIGURE_DEPENDS gxm_ge/shaders/*.cg gxm_ge/shaders/*.cgh)
  set(GE_SHADER_COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gxm_ge/shaders/compile_shaders.py
    --compiler ${GE_SHADER_COMPILER} ${GE_SHACC_ARGS} --cpp ${CMAKE_C_COMPILER}
    --cache ${GE_SHADERS_DIR}/cache)
  set(GE_SHADER_INCLUDES ${GE_SHADER_SOURCES})
  list(FILTER GE_SHADER_INCLUDES INCLUDE REGEX "\\.cgh$")
  # One command for each shader. They run one after the other, as vita3k-shacc locks its configs
  set(GE_SHADER_STAMPS "")
  set(previous "")
  foreach(shader ${GE_SHADER_SOURCES})
    if(NOT shader MATCHES "\\.cg$")
      continue()
    endif()
    get_filename_component(name ${shader} NAME)
    set(stamp ${GE_SHADERS_DIR}/stamps/${name}.stamp)
    add_custom_command(OUTPUT ${stamp}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${GE_SHADERS_DIR}/stamps
      COMMAND ${GE_SHADER_COMMAND} --only ${shader}
      COMMAND ${CMAKE_COMMAND} -E touch ${stamp}
      DEPENDS ${shader} ${GE_SHADER_INCLUDES} gxm_ge/shaders/compile_shaders.py ${previous}
      COMMENT "Building shader ${shader}"
      VERBATIM
    )
    list(APPEND GE_SHADER_STAMPS ${stamp})
    set(previous ${stamp})
  endforeach()
  # OUTPUT stays in the build directory: "clean" deletes outputs, and must not delete the file in git
  add_custom_command(OUTPUT ${GE_SHADERS_DIR}/ge_shaders_gxp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GE_SHADERS_DIR}
    COMMAND ${GE_SHADER_COMMAND} -o ${GE_SHADERS_DIR}/ge_shaders_gxp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_SOURCE_DIR}/gxm_ge/shaders/precompiled
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      ${GE_SHADERS_DIR}/ge_shaders_gxp.h ${GE_SHADERS_PRECOMPILED}
    DEPENDS gxm_ge/shaders/compile_shaders.py ${GE_SHADER_SOURCES} ${GE_SHADER_STAMPS}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "Writing the header of the GE shaders"
    VERBATIM
  )
else()
  if(GE_SHADERS_HEADER)
    set(GE_SHADERS_INPUT ${GE_SHADERS_HEADER})
  else()
    set(GE_SHADERS_INPUT ${GE_SHADERS_PRECOMPILED})
  endif()
  if(NOT EXISTS ${GE_SHADERS_INPUT})
    message(FATAL_ERROR "${GE_SHADERS_INPUT} not found: configure with -DGE_COMPILE_SHADERS=ON to create it")
  endif()

  # Configure again, and so check again, when a shader source changes
  file(GLOB GE_SHADER_SOURCES CONFIGURE_DEPENDS gxm_ge/shaders/*.cg gxm_ge/shaders/*.cgh)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${GE_SHADER_SOURCES} ${CMAKE_CURRENT_SOURCE_DIR}/gxm_ge/shaders/compile_shaders.py)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  execute_process(
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/gxm_ge/shaders/compile_shaders.py
      --check ${GE_SHADERS_INPUT}
    RESULT_VARIABLE GE_SHADERS_CHECK)
  if(NOT GE_SHADERS_CHECK EQUAL 0)
    if(GE_STALE_SHADERS_ERROR)
      set(GE_STALE_LEVEL FATAL_ERROR)
    else()
      set(GE_STALE_LEVEL WARNING)
    endif()
    message(${GE_STALE_LEVEL} "${GE_SHADERS_INPUT} does not match the shader sources. Regenerate it "
      "with -DGE_COMPILE_SHADERS=ON, or configure with -DGE_STALE_SHADERS_ERROR=OFF to only warn.")
  endif()
  configure_file(${GE_SHADERS_INPUT} ${GE_SHADERS_DIR}/ge_shaders_gxp.h COPYONLY)
endif()
target_sources(adrenaline_user PRIVATE ${GE_SHADERS_DIR}/ge_shaders_gxp.h)
target_include_directories(adrenaline_user PRIVATE ${GE_SHADERS_DIR})

# Half floats for the uniforms. No automatic prefetching: vertices go to uncached memory
set_source_files_properties(gxm_ge/ge_parser.c PROPERTIES
  COMPILE_OPTIONS "-mfpu=neon-fp16;-mfp16-format=ieee;-fno-prefetch-loop-arrays"
)

option(GE_DEBUG_DRAWS "Log files and remote commands for debugging the GE renderer" OFF)
target_compile_definitions(adrenaline_user PRIVATE GE_DEBUG_DRAWS=$<BOOL:${GE_DEBUG_DRAWS}>)

add_dependencies(adrenaline_user libvita2dfbo)
add_dependencies(adrenaline_user vitashadercollection)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/flash0/kd/libchd.prx")
  target_compile_definitions(adrenaline_user PRIVATE HAS_LIBCHD_PRX)
endif()

target_include_directories(adrenaline_user PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/libvita2dfbo/libvita2d/include)
target_include_directories(adrenaline_user PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/vitashadercollection/includes)
target_link_directories(adrenaline_user PRIVATE ${CMAKE_BINARY_DIR}/kernel)
target_link_libraries(adrenaline_user
  AdrenalineKernel_stub
  taihen_stub
  libvita2dfbo_libA
  vitashadercollection_libA
  SceRtabi_stub
  SceLibc_stub
  SceAppMgr_stub
  SceAppUtil_stub
  SceAudio_stub
  SceCommonDialog_stub
  SceCompat_stub
  SceCtrl_stub
  SceDisplay_stub
  SceKernelDmacMgr_stub
  SceGxm_stub
  SceIofilemgr_stub
  SceKernelModulemgr_stub
  SceKernelThreadMgr_stub
  SceLibKernel_stub
  SceMtpIfDriver_stub
  SceNet_stub_weak
  ScePgf_stub_weak
  ScePower_stub
  SceProcessmgr_stub
  SceRtc_stub
  SceScreenShot_stub_weak
  SceShellSvc_stub
  SceSysmem_stub
  SceSysmodule_stub
  SceUdcd_stub
  SceUsbstorVStorDriver_stub
  SceVshBridge_stub
  SceVideodec_stub_weak
  SceCodecEngine_stub_weak
  SceLiveArea_stub_weak
  SceAVConfig_stub
)

vita_create_self(adrenaline_user.suprx adrenaline_user CONFIG exports.yml UNSAFE)

add_custom_target(user_all
  ALL
  DEPENDS adrenaline_user.suprx-self
)
