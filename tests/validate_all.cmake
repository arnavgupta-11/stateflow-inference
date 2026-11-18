# Validate every shipped configuration with the stateflow CLI.
file(GLOB configs "${CONFIG_DIR}/*.json")
foreach(cfg IN LISTS configs)
  execute_process(COMMAND ${STATEFLOW} validate ${cfg} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "validation failed for ${cfg}:\n${out}${err}")
  endif()
  message(STATUS "${out}")
endforeach()
