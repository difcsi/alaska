# refcount-keep-raw: a temporary malloc'd array of handles takes part in refcounting
# (keep-raw leaves no region a handle can reach on libc): exact refcounts, the array
# alone keeps the children alive, and its free releases them. Built again with
# --refcount-int-stores, where an array of uintptr_t takes part too, in every design.
add_custom_target(refcount-keep-raw
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_keep_raw.c -o ${CMAKE_BINARY_DIR}/refcount_keep_raw
  COMMAND ${CMAKE_BINARY_DIR}/refcount_keep_raw
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 --refcount-int-stores -DREFCOUNT_INT_STORES=1 ${CMAKE_SOURCE_DIR}/test/refcount_keep_raw.c -o ${CMAKE_BINARY_DIR}/refcount_keep_raw_int
  COMMAND ${CMAKE_BINARY_DIR}/refcount_keep_raw_int
  COMMENT "Building and running the kept-raw handle array test"
)
