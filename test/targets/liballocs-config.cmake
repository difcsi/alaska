# liballocs-config: the installed alaska-config --cflags reports ALASKA_ENABLE_LIBALLOCS as
# configured and ALASKA_LIBALLOCS_INSERT_RESERVE: 8 (sizeof(struct insert)) when the switch is
# ON, else the configured reserve (0 unless overridden, e.g. 8 injected by the stackscan build).
# The target runs this file again as a script (-P) to do the check.
if(CMAKE_SCRIPT_MODE_FILE)
  execute_process(COMMAND ${PFX}/bin/alaska-config --cflags
    OUTPUT_VARIABLE flags RESULT_VARIABLE rc)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "[liballocs-config] FAIL: ${PFX}/bin/alaska-config --cflags exited ${rc}")
  endif()
  string(REGEX MATCH "-DALASKA_ENABLE_LIBALLOCS=([0-9]+)" m "${flags}")
  set(on "${CMAKE_MATCH_1}")
  string(REGEX MATCH "-DALASKA_LIBALLOCS_INSERT_RESERVE=([0-9]+)" m "${flags}")
  set(reserve "${CMAKE_MATCH_1}")
  message(STATUS "[liballocs-config] ALASKA_ENABLE_LIBALLOCS=${on} ALASKA_LIBALLOCS_INSERT_RESERVE=${reserve}")
  if(on STREQUAL "" OR reserve STREQUAL "")
    message(FATAL_ERROR "[liballocs-config] FAIL: alaska-config --cflags does not report both")
  endif()
  if(SWITCH)
    set(want 1)
  else()
    set(want 0)
  endif()
  if(NOT on EQUAL want)
    message(FATAL_ERROR "[liballocs-config] FAIL: configured ALASKA_ENABLE_LIBALLOCS=${SWITCH}, alaska-config says ${on}")
  endif()
  if(on EQUAL 1 AND NOT reserve EQUAL 8)
    message(FATAL_ERROR "[liballocs-config] FAIL: switch ON but reserve ${reserve}, not 8")
  endif()
  if(on EQUAL 0 AND NOT reserve EQUAL RESERVE)
    message(FATAL_ERROR "[liballocs-config] FAIL: switch OFF, configured reserve ${RESERVE}, alaska-config says ${reserve}")
  endif()
  message(STATUS "[liballocs-config] PASS")
  return()
endif()

add_custom_target(liballocs-config
  COMMAND ${CMAKE_COMMAND} -DPFX=${CMAKE_INSTALL_PREFIX} -DSWITCH=${ALASKA_ENABLE_LIBALLOCS} -DRESERVE=${ALASKA_LIBALLOCS_INSERT_RESERVE} -P ${CMAKE_CURRENT_LIST_FILE}
  COMMENT "Checking alaska-config's ALASKA_ENABLE_LIBALLOCS and insert reserve"
)
