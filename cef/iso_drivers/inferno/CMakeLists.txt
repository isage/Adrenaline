set(INFERNO_CHD_STUBS)
set(INFERNO_CHD_DEFS)

if(ENABLE_CHD)
  list(APPEND INFERNO_CHD_STUBS libchd_stub pspmodulemgr_kernel)
  list(APPEND INFERNO_CHD_DEFS ADRENALINE_CHD)
endif()

add_cef_prx(inferno
  SRC_FILES
    src/main.c
    src/iodrv_funcs.c
    src/umd.c
    src/isoread.c
    src/isocache.c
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
    ${INFERNO_CHD_STUBS}
)

if(ENABLE_CHD)
  target_compile_definitions(inferno PRIVATE ${INFERNO_CHD_DEFS})
endif()

copy_prx_flash0(inferno InfernoDriver)
