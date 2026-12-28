set(ME_CHD_STUBS)
set(ME_CHD_DEFS)

if(ENABLE_CHD)
  list(APPEND ME_CHD_STUBS libchd_stub pspmodulemgr_kernel)
  list(APPEND ME_CHD_DEFS ADRENALINE_CHD)
endif()

add_cef_prx(minimal_edition
  SRC_FILES
    src/main.c
    src/sceumd.c
    src/sceumdman.c
    src/umd9660_march_driver.c
    ../../bits/iso_common.c
  LINK_STATICS
    pspsdk
    cisoread
  LINK_STUBS
    pspsemaphore
    pspinit_kernel
    psputils_kernel
    pspsysmem_kernel
    pspkernel_library
    pspsysclib_kernel
    pspsysevent_kernel
    psploadcore_kernel
    pspiofilemgr_kernel
    pspthreadman_kernel
    pspsystemctrl_kernel
    pspstdio_kernel
    ${ME_CHD_STUBS}
)

if(ENABLE_CHD)
  target_compile_definitions(minimal_edition PRIVATE ${ME_CHD_DEFS})
endif()

copy_prx_flash0(minimal_edition MEisoDriver)
