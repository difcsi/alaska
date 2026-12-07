# refcount-collect-cycle: integration test that a heap *cycle* of handles that
# reference only each other -- which plain reference counting can never reclaim --
# is collected automatically by Anchorage's background cycle collector, with no
# explicit hfree and no forced barrier. Self-checks and exits non-zero on failure.
add_custom_target(refcount-collect-cycle
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_collect_cycle.c -o ${CMAKE_BINARY_DIR}/refcount_collect_cycle
  COMMAND ${CMAKE_BINARY_DIR}/refcount_collect_cycle
  COMMENT "Building and running the cycle-collection auto-reclamation integration test"
)
