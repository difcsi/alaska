# refcount-thread-exit: regression test for a thread that ends in pthread_exit
# staying registered, after which every barrier failed and nothing was reclaimed.
# Exits non-zero if dropped handles are not reclaimed in time.
add_custom_target(refcount-thread-exit
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_thread_exit.c -o ${CMAKE_BINARY_DIR}/refcount_thread_exit
  COMMAND ${CMAKE_BINARY_DIR}/refcount_thread_exit
  COMMENT "Building and running the pthread_exit thread-registry regression test"
)
