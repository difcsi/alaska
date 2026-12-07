# barrier-restart: a thread blocked in read() while the periodic barrier
# signals it must not see EINTR; the barrier's signal restarts the call.
add_custom_target(barrier-restart
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/barrier_restart.c -o ${CMAKE_BINARY_DIR}/barrier_restart
  COMMAND ${CMAKE_BINARY_DIR}/barrier_restart
  COMMENT "Building and running the barrier system-call restart test"
)
