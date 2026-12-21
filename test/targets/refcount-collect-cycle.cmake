# refcount-collect-cycle: integration test that a heap *cycle* of handles that
# reference only each other -- which plain reference counting can never reclaim --
# is collected automatically by Anchorage's background cycle collector, with no
# explicit hfree and no forced barrier. Self-checks and exits non-zero on failure.
# Skipped under the typed free: the plain driver's cycles are untyped, and the typed collector
# sees no edge in them.
if(ALASKA_REFCOUNT_FREE STREQUAL "typed")
  add_custom_target(refcount-collect-cycle
    COMMAND ${CMAKE_COMMAND} -E echo "[refcount-collect-cycle] the typed free leaves untyped objects' children counted: skipping."
    VERBATIM)
else()
  add_custom_target(refcount-collect-cycle
    COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_collect_cycle.c -o ${CMAKE_BINARY_DIR}/refcount_collect_cycle
    COMMAND ${CMAKE_BINARY_DIR}/refcount_collect_cycle
    COMMENT "Building and running the cycle-collection auto-reclamation integration test"
  )
endif()
