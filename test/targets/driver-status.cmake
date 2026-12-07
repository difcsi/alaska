# driver-status: a failed step of the driver (llc, the final link) fails it and
# leaves no untransformed program at the output path.
add_custom_target(driver-status
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" bash ${CMAKE_SOURCE_DIR}/test/driver_status.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/sanity.c ${CMAKE_BINARY_DIR}
  COMMENT "Running the driver exit-status test"
)
