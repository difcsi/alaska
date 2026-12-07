# barrier-stderr: a thread that blocks the barrier's signal makes every barrier fail for about 3 s;
# nothing may appear on the program's stdout, and stderr must say why exactly once. Self-checks and
# exits non-zero otherwise.
add_custom_target(barrier-stderr
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/barrier_stderr.c -o ${CMAKE_BINARY_DIR}/barrier_stderr
  COMMAND ${CMAKE_BINARY_DIR}/barrier_stderr
  COMMENT "Building and running the barrier-stderr test"
)
