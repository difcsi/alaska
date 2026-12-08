# refcount-unaligned-copy: a byte copy starting off the 8-byte grid (from offset 4,
# as a C++ copy constructor's memcpy of a run of members) counts the handles it moves
# onto the destination's grid, and decs those it overwrites.
add_custom_target(refcount-unaligned-copy
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_unaligned_copy.c -o ${CMAKE_BINARY_DIR}/refcount_unaligned_copy
  COMMAND ${CMAKE_BINARY_DIR}/refcount_unaligned_copy
  COMMENT "Building and running the unaligned byte-copy refcount test"
)
