# stub-wrappers: preadv, pwritev, recvmsg, the exec family and posix_spawn with their iovecs, msghdr
# buffers and argv/envp strings on the handle heap get raw addresses from the stub, not handles.
# Self-checks and exits non-zero on a failed call or wrong data.
add_custom_target(stub-wrappers
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/stub_wrappers.c -o ${CMAKE_BINARY_DIR}/stub_wrappers
  COMMAND ${CMAKE_BINARY_DIR}/stub_wrappers
  COMMENT "Building and running the stub-wrappers test"
)
