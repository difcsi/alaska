# pinned-cycle: a garbage cycle a stack slot held while the collector traced it is collected once
# the slot is gone, though no count changes then. Self-checks.
# Skipped under the typed free: the plain driver's cycle is untyped, and the typed collector
# sees no edge in it.
if(ALASKA_REFCOUNT_FREE STREQUAL "typed")
  add_custom_target(pinned-cycle
    COMMAND ${CMAKE_COMMAND} -E echo "[pinned-cycle] the typed free leaves untyped objects' children counted: skipping."
    VERBATIM)
else()
  add_custom_target(pinned-cycle
    COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/pinned_cycle.c -o ${CMAKE_BINARY_DIR}/pinned_cycle
    COMMAND ${CMAKE_BINARY_DIR}/pinned_cycle
    COMMENT "Building and running the pinned cycle test"
  )
endif()
