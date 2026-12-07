# barrier-quiet: a loop with long stretches between polls, which the barrier's signal mostly
# interrupts away from a poll, runs for about 2 s; nothing may appear on the program's stdout.
# Self-checks and exits non-zero otherwise.
add_custom_target(barrier-quiet
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/barrier_quiet.c -o ${CMAKE_BINARY_DIR}/barrier_quiet
  COMMAND ${CMAKE_BINARY_DIR}/barrier_quiet
  COMMENT "Building and running the barrier-quiet test"
)
