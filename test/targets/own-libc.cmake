# own-libc: a program may define a libc function the stub links in (strchr,
# strlen). Its own must win, the stub's strdup must keep the stub's strlen, and
# the program must build and run.
add_custom_target(own-libc
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 -fno-builtin ${CMAKE_SOURCE_DIR}/test/own_libc.c -o ${CMAKE_BINARY_DIR}/own_libc
  COMMAND ${CMAKE_BINARY_DIR}/own_libc
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O0 -fno-builtin ${CMAKE_SOURCE_DIR}/test/own_libc.c -o ${CMAKE_BINARY_DIR}/own_libc
  COMMAND ${CMAKE_BINARY_DIR}/own_libc
  COMMENT "Building and running the own-libc-function test"
)
