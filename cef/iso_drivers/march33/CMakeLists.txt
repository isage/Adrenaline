set(MARCH33_CHD_STUBS)
set(MARCH33_CHD_DEFS)

if(ENABLE_CHD)
  list(APPEND MARCH33_CHD_STUBS libchd_stub pspmodulemgr_kernel)
  list(APPEND MARCH33_CHD_DEFS ADRENALINE_CHD)
endif()

add_cef_prx(march33
  SRC_FILES
    src/main.c
    src/umdman.c
    src/mediaman.c
    src/umd9660.c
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
    ${MARCH33_CHD_STUBS}
)

if(ENABLE_CHD)
  target_compile_definitions(march33 PRIVATE ${MARCH33_CHD_DEFS})
endif()

copy_prx_flash0(march33 March33Driver)
