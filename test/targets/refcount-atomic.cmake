# refcount-atomic: an atomic handle store is counted, its decrement of the value it
# replaced (an exchange): two threads racing stores into one slot leave exact counts.
# clang stores a pointer atomically as an i64: the pointer store design counts it under
# --refcount-int-stores.
set(_refcount_atomic_flag)
if(ALASKA_REFCOUNT_STORE_DESIGN STREQUAL "pointer")
  set(_refcount_atomic_flag --refcount-int-stores)
endif()
add_custom_target(refcount-atomic
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${_refcount_atomic_flag} ${CMAKE_SOURCE_DIR}/test/refcount_atomic.c -o ${CMAKE_BINARY_DIR}/refcount_atomic
  COMMAND ${CMAKE_BINARY_DIR}/refcount_atomic
  COMMENT "Building and running the atomic handle-store refcount test"
)
