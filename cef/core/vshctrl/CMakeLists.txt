set(VSHCTRL_CHD_STUBS)
set(VSHCTRL_CHD_DEFS)

if(ENABLE_CHD)
  list(APPEND VSHCTRL_CHD_STUBS libchd_stub)
  list(APPEND VSHCTRL_CHD_DEFS ADRENALINE_CHD)
endif()

add_cef_prx(vshctrl
  SRC_FILES
    src/main.c
    src/isofs_driver/isofs_driver.c
    src/isofs_driver/umd9660_driver.c
    src/patch_io.c
    src/patch_vsh.c
    src/virtualpbpmgr.c
    src/virtual_mp4.c
    src/virtualsfo.c
    src/vshctrl.c
    imports.S
    ../../bits/iso_common.c
  LINK_STATICS
    pspsdk
    cisoread
  LINK_STUBS
    pspsystemctrl_kernel
    adrenalinectrl
    psppower_driver
    psprtc_driver
    pspusb_driver
    pspreg_driver
    pspsysclib_kernel
    pspsysmem_kernel
    pspinit_kernel
    pspctrl_driver
    pspkernel
    ${VSHCTRL_CHD_STUBS}
)

target_include_directories(vshctrl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(vshctrl PRIVATE __USE_USER_ALLOC ${VSHCTRL_CHD_DEFS})

copy_prx_flash0(vshctrl VshControl)
