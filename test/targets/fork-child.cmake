# fork-child: a fork's child finds no runtime lock held by a thread it does not
# have (a fork during a barrier), and has a barrier thread of its own.
add_custom_target(fork-child
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/fork_child.c -o ${CMAKE_BINARY_DIR}/fork_child
  COMMAND timeout -s KILL 60 ${CMAKE_BINARY_DIR}/fork_child
  COMMENT "Building and running the fork test"
)
