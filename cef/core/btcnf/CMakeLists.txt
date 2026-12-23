set(BTCNF_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/btcnf.py")

set(BTCNFS
  pspbtknf:pspbtcnf_inferno
  pspbtlnf:pspbtcnf_march33
  pspbtnnf:pspbtcnf_me
  pspbtjnf:pspbtcnf_normal
  pspbtmnf:pspbtcnf_np9660
  pspbtrnf:pspbtcnf_recovery
)

foreach(BTCNF IN LISTS BTCNFS)
  string(REPLACE ":" ";" kv "${BTCNF}")
  list(GET kv 0 BTCNF_NAME)
  list(GET kv 1 FOLDER)

  set(BTCNF_SRC_TXT "${CMAKE_CURRENT_LIST_DIR}/${FOLDER}/pspbtcnf.txt")
  set(BTCNF_WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}/${FOLDER}")
  set(BTCNF_WORK_TXT "${BTCNF_WORK_DIR}/pspbtcnf.txt")
  set(BTCNF_WORK_BIN "${BTCNF_WORK_DIR}/pspbtcnf.bin")
  list(APPEND BTCNF_BIN_FILES "${BTCNF_NAME}.bin")

  if(ENABLE_CHD)
    add_custom_command(
      OUTPUT ${BTCNF_NAME}.bin
      DEPENDS "${BTCNF_SRC_TXT}"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${BTCNF_WORK_DIR}"
      COMMAND ${CMAKE_COMMAND} -E copy "${BTCNF_SRC_TXT}" "${BTCNF_WORK_TXT}"
      COMMAND python3 ${BTCNF_SCRIPT} build "${BTCNF_WORK_TXT}"
      COMMAND ${CMAKE_COMMAND} -E copy "${BTCNF_WORK_BIN}" ${BTCNF_NAME}.bin
      COMMAND ${CMAKE_COMMAND} -E copy "${BTCNF_WORK_BIN}" "${FLASH0_DIR}/kd/${BTCNF_NAME}.bin"
    )
  else()
    add_custom_command(
      OUTPUT ${BTCNF_NAME}.bin
      DEPENDS "${BTCNF_SRC_TXT}"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${BTCNF_WORK_DIR}"
      COMMAND python3 -c "import sys; lines=[l for l in open(sys.argv[1]) if '/kd/libchd.prx' not in l]; open(sys.argv[2],'w').writelines(lines)" "${BTCNF_SRC_TXT}" "${BTCNF_WORK_TXT}"
      COMMAND python3 ${BTCNF_SCRIPT} build "${BTCNF_WORK_TXT}"
      COMMAND ${CMAKE_COMMAND} -E copy "${BTCNF_WORK_BIN}" ${BTCNF_NAME}.bin
      COMMAND ${CMAKE_COMMAND} -E copy "${BTCNF_WORK_BIN}" "${FLASH0_DIR}/kd/${BTCNF_NAME}.bin"
    )
  endif()
endforeach()

add_custom_target(build_btcnfs ALL
  DEPENDS ${BTCNF_BIN_FILES}
)
