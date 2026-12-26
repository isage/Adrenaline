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

# Shaders of the GE renderer. There are no compiled ones in the source tree: they are built from Cg
# with psp2cgc or vita3k-shacc, or come from a header that was built before.
set(GE_SHADERS_HEADER "" CACHE FILEPATH "Compiled ge_shaders_gxp.h to use instead of a shader compiler")
find_program(GE_SHADER_COMPILER NAMES psp2cgc psp2cgc.exe vita3k-shacc
  DOC "psp2cgc or vita3k-shacc (https://github.com/shoui520/Vita3K-Shacc)")
set(GE_SHACC_CONFIG "" CACHE STRING "Configs of vita3k-shacc, one for every job that may run at a time")

set(GE_SHADERS_DIR ${CMAKE_CURRENT_BINARY_DIR}/gxm_ge)
if(GE_SHADERS_HEADER)
  configure_file(${GE_SHADERS_HEADER} ${GE_SHADERS_DIR}/ge_shaders_gxp.h COPYONLY)
elseif(GE_SHADER_COMPILER)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(GE_SHACC_ARGS "")
  foreach(config ${GE_SHACC_CONFIG})
    list(APPEND GE_SHACC_ARGS --shacc-config ${config})
  endforeach()
  file(GLOB GE_SHADER_SOURCES CONFIGURE_DEPENDS gxm_ge/shaders/*.cg gxm_ge/shaders/*.cgh)
  add_custom_command(OUTPUT ${GE_SHADERS_DIR}/ge_shaders_gxp.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GE_SHADERS_DIR}
    COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gxm_ge/shaders/compile_shaders.py
      --compiler ${GE_SHADER_COMPILER} ${GE_SHACC_ARGS} --cpp ${CMAKE_C_COMPILER}
      --cache ${GE_SHADERS_DIR}/cache -o ${GE_SHADERS_DIR}/ge_shaders_gxp.h
    DEPENDS gxm_ge/shaders/compile_shaders.py ${GE_SHADER_SOURCES}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "Compiling the shaders of the GE renderer"
    VERBATIM
  )
else()
  message(FATAL_ERROR "The GE renderer needs a shader compiler: set GE_SHADER_COMPILER to psp2cgc or "
    "vita3k-shacc, or GE_SHADERS_HEADER to a compiled ge_shaders_gxp.h")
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
