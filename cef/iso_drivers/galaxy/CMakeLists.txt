set(GALAXY_CHD_STUBS)
set(GALAXY_CHD_DEFS)

if(ENABLE_CHD)
  list(APPEND GALAXY_CHD_STUBS libchd_stub pspmodulemgr_kernel)
  list(APPEND GALAXY_CHD_DEFS ADRENALINE_CHD)
endif()

add_cef_prx(galaxy
  SRC_FILES
    src/main.c
    src/syspatches.c
    ../../bits/iso_common.c
  LINK_STATICS
    pspsdk
    cisoread
  LINK_STUBS
    pspinit_kernel
    psputils_kernel
    pspsysmem_kernel
    pspkernel_library
    pspsysclib_kernel
    psploadcore_kernel
    pspthreadman_kernel
    pspiofilemgr_kernel
    pspsystemctrl_kernel
    pspstdio_kernel
    pspumd_driver
    ${GALAXY_CHD_STUBS}
)

if(ENABLE_CHD)
  target_compile_definitions(galaxy PRIVATE ${GALAXY_CHD_DEFS})
endif()

copy_prx_flash0(galaxy GalaxyController)
