# raw-cycle: a garbage cycle one of whose members a stopped thread uses through its raw address
# alone is not collected, and once let go it is. Self-checks.
add_custom_target(raw-cycle
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/raw_cycle.c -o ${CMAKE_BINARY_DIR}/raw_cycle
  COMMAND ${CMAKE_BINARY_DIR}/raw_cycle
  COMMENT "Building and running the raw-address cycle test"
)
