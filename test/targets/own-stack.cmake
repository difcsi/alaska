# own-stack: a thread running on a stack it made itself (a coroutine's) is not scanned from there
# (no crash), what its own stack holds is not reclaimed meanwhile, and once it is back and lets go,
# the GC goes on. Self-checks.
add_custom_target(own-stack
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/own_stack.c -o ${CMAKE_BINARY_DIR}/own_stack
  COMMAND ${CMAKE_BINARY_DIR}/own_stack
  COMMENT "Building and running the own-stack test"
)
