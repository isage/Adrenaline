execute_process(
  COMMAND git apply --ignore-whitespace --reverse --check "${PATCH_FILE}"
  RESULT_VARIABLE ALREADY_APPLIED
  OUTPUT_QUIET
  ERROR_QUIET
)

if(ALREADY_APPLIED EQUAL 0)
  message(STATUS "Patch already applied: ${PATCH_FILE}")
  return()
endif()

execute_process(
  COMMAND git apply --ignore-whitespace "${PATCH_FILE}"
  RESULT_VARIABLE APPLY_RC
)

if(NOT APPLY_RC EQUAL 0)
  message(FATAL_ERROR "Failed to apply patch: ${PATCH_FILE}")
endif()
