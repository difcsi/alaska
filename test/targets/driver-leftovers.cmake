# driver-leftovers: a driver build that succeeds leaves the program and what was
# asked for, not its intermediates.
add_custom_target(driver-leftovers
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" bash ${CMAKE_SOURCE_DIR}/test/driver_leftovers.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/sanity.c ${CMAKE_BINARY_DIR}
  COMMENT "Running the driver leftovers test"
)
