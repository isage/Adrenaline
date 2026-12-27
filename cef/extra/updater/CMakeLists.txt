add_executable(updater EXCLUDE_FROM_ALL)

target_sources(updater PRIVATE
  src/main.c
  ${CMAKE_CURRENT_SOURCE_DIR}/psp-updatelist.txt
)

target_compile_options(updater PRIVATE -Os -G0 -Wall -fshort-wchar -fno-pic -mno-check-zero-division)
target_include_directories(updater PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_directories(updater PRIVATE $ENV{PSPDEV}/psp/lib)
target_link_libraries(updater PRIVATE
  pspdebug
  pspdisplay
  pspge
  pspctrl
  adrenalinectrl
  pspsystemctrl_user
)

create_pbp_file(
  TARGET updater
  SFO_PATH "${CMAKE_CURRENT_SOURCE_DIR}/UPDATE.SFO"
  ICON_PATH "${CMAKE_CURRENT_SOURCE_DIR}/assets/ICON0.PNG"
  ANIM_PATH "${CMAKE_CURRENT_SOURCE_DIR}/assets/ICON1.PMF"
  BACKGROUND_PATH "${CMAKE_CURRENT_SOURCE_DIR}/assets/PIC1.PNG"
  MUSIC_PATH "${CMAKE_CURRENT_SOURCE_DIR}/assets/SND0.AT3"
  BUILD_PRX
)

add_custom_command(
  OUTPUT ${CMAKE_CURRENT_SOURCE_DIR}/psp-updatelist.txt
  COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/gen_updatelist.py
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/psp-updatelist.template
)