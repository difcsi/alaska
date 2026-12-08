# refcount-dec-stopped: the decrement barrier's slow path, stopped by a barrier that freed its handle,
# leaves the handle free list alone (it used to crash the next allocations). Exits non-zero otherwise.
add_custom_target(refcount-dec-stopped
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_dec_stopped.c -o ${CMAKE_BINARY_DIR}/refcount_dec_stopped
  COMMAND ${CMAKE_BINARY_DIR}/refcount_dec_stopped
  COMMENT "Building and running the stopped decrement slow path test"
)
