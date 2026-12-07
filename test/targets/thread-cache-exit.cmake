# thread-cache-exit: the cache of a thread that has ended is deleted (once a barrier has drained
# what it owes), and its heap pages go to the caches made after it. Self-checks.
add_custom_target(thread-cache-exit
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/thread_cache_exit.c -o ${CMAKE_BINARY_DIR}/thread_cache_exit
  COMMAND ${CMAKE_BINARY_DIR}/thread_cache_exit
  COMMENT "Building and running the thread-cache exit test"
)
