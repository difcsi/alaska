# refcount-collect-mt: the multithreaded counterpart. Several producer threads
# create+drop handles and then park, alive, while the background collector
# reclaims their garbage -- so the stop-the-world barrier must coordinate every
# thread, not just main. Self-checks and exits non-zero on failure.
add_custom_target(refcount-collect-mt
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_collect_mt.c -o ${CMAKE_BINARY_DIR}/refcount_collect_mt
  COMMAND ${CMAKE_BINARY_DIR}/refcount_collect_mt
  COMMENT "Building and running the multithreaded refcount auto-reclamation integration test"
)
