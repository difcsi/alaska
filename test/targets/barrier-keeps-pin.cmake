# barrier-keeps-pin: an object the program pinned with alaska_pin stays pinned and in place across
# barriers that found its handle on a stack, and moves once unpinned. Self-checks and exits
# non-zero on a lost pin, a move while pinned, or no move after.
add_custom_target(barrier-keeps-pin
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/barrier_keeps_pin.c -o ${CMAKE_BINARY_DIR}/barrier_keeps_pin
  COMMAND ${CMAKE_BINARY_DIR}/barrier_keeps_pin
  COMMENT "Building and running the barrier-keeps-pin test"
)
