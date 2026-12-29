# refcount-atomic: an atomic handle store is counted, its decrement of the value it
# replaced (an exchange): two threads racing stores into one slot leave exact counts.
add_custom_target(refcount-atomic
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_atomic.c -o ${CMAKE_BINARY_DIR}/refcount_atomic
  COMMAND ${CMAKE_BINARY_DIR}/refcount_atomic
  COMMENT "Building and running the atomic handle-store refcount test"
)
