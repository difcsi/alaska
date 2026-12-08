# stub-hold: a buffer whose handle is only in a heap iovec stays in place while a thread is blocked
# in readv, writev, sendmsg or recvmsg on it (the stubs hold the handles they translate), and moves after.
# Self-checks and exits non-zero on a move during the call, wrong data, or no move after.
add_custom_target(stub-hold
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/stub_hold.c -o ${CMAKE_BINARY_DIR}/stub_hold
  COMMAND ${CMAKE_BINARY_DIR}/stub_hold
  COMMENT "Building and running the stub-hold test"
)
