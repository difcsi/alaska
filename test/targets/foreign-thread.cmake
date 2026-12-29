# foreign-thread: a thread made without alaska's pthread_create that joins with alaska_join_thread
# keeps what its stack refers to, and barriers do not wait for it once it has ended. Self-checks.
add_custom_target(foreign-thread
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/foreign_thread.c -o ${CMAKE_BINARY_DIR}/foreign_thread
  COMMAND ${CMAKE_BINARY_DIR}/foreign_thread
  COMMENT "Building and running the foreign-thread test"
)
