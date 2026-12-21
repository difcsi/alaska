# refcount-int-handle: a handle stored through a uintptr_t field is counted when built with
# --refcount-int-stores, so the runtime's decrements of that field (dec-on-free, a pointer
# store over it, a byte copy over it) free no child a pointer still holds.
add_custom_target(refcount-int-handle
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 --refcount-int-stores ${CMAKE_SOURCE_DIR}/test/refcount_int_handle.c -o ${CMAKE_BINARY_DIR}/refcount_int_handle
  COMMAND ${CMAKE_BINARY_DIR}/refcount_int_handle
  COMMENT "Building and running the integer-held handle test"
)
