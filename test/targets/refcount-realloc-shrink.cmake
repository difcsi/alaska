# refcount-realloc-shrink: a shrinking realloc drops the references held in the part it cuts off
# (they used to leak), and only those. Exits non-zero on a wrong count.
add_custom_target(refcount-realloc-shrink
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_realloc_shrink.c -o ${CMAKE_BINARY_DIR}/refcount_realloc_shrink
  COMMAND ${CMAKE_BINARY_DIR}/refcount_realloc_shrink
  COMMENT "Building and running the shrinking realloc refcount test"
)
