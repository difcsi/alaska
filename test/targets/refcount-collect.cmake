# refcount-collect: integration test that a handle with no references is
# reclaimed automatically (in bounded time) by the background barrier thread,
# with no explicit hfree and no forced barrier. The program self-checks and
# exits non-zero if the collector does not free the garbage in time.
add_custom_target(refcount-collect
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_collect.c -o ${CMAKE_BINARY_DIR}/refcount_collect
  COMMAND ${CMAKE_BINARY_DIR}/refcount_collect
  COMMENT "Building and running the refcount auto-reclamation integration test"
)
