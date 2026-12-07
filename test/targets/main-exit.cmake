# main-exit: a program whose main calls pthread_exit ends when its last worker
# does, as glibc ends it, though the runtime's barrier thread lives on.
add_custom_target(main-exit
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/main_exit.c -o ${CMAKE_BINARY_DIR}/main_exit
  COMMAND timeout -s KILL 20 ${CMAKE_BINARY_DIR}/main_exit
  COMMENT "Building and running the main-calls-pthread_exit test"
)
