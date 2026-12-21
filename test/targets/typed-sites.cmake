# typed-sites: an object gets a type only from its own allocation site: one allocated through a
# function pointer right after a typed one is __uninterpreted_byte, as a malloc(len) byte buffer and
# an object grown by a realloc(p, len) are; one from a library allocscc never saw has none. Skips when
# ALASKA_ENABLE_LIBALLOCS is off; self-checks otherwise. With ALASKA_REFCOUNT_FREE=typed it also
# checks libalaska's layout of each object, the one-time warnings of untyped frees and of a type
# it cannot lay out, and the ALASKA_TYPED_FREE_STATS
# lines (the frees' count, each path's time), and runs again without the preload:
# nothing typed, and the warning says liballocs is not loaded.
set(_typed_sites_checks)
set(_typed_sites_no_preload)
if(ALASKA_REFCOUNT_FREE STREQUAL "typed")
  set(_typed_sites_checks
    --stderr-once "alaska: typed free: objects freed without a type .*"
    --stderr-once "alaska: typed free: an allocation site's type is one the typed free cannot lay out .*"
    --stderr-once "alaska: typed free: an allocation site's size adds the sizeofs of several types.*"
    --stderr-once "alaska: typed free: [1-9][0-9]* typed, [1-9][0-9]* untyped frees"
    --stderr-once "alaska: typed free: time in ms: free walks [0-9.]+, record scans [0-9.]+, copy decrements [0-9.]+, gc barriers [0-9.]+, of [0-9.]+ since start")
  set(_typed_sites_no_preload
    COMMAND ${CMAKE_COMMAND} -E env ALASKA_TYPED_FREE_STATS=1 bash ${CMAKE_SOURCE_DIR}/test/allocscc_test.sh ${ALASKA_ENABLE_LIBALLOCS} ${CMAKE_INSTALL_PREFIX} "${ALASKA_LIBALLOCS_PREFIX}" ${CMAKE_BINARY_DIR}/typed_sites_np.d ${CMAKE_SOURCE_DIR}/test/typed_sites.c --untyped-lib ${CMAKE_SOURCE_DIR}/test/typed_sites.c --no-preload
      --stderr-once "alaska: typed free: .* Fix: .*"
      --stderr-once "alaska: typed free: liballocs is not loaded.*"
      --stderr-once "alaska: typed free: 0 typed, [1-9][0-9]* untyped frees")
endif()
add_custom_target(typed-sites
  COMMAND ${CMAKE_COMMAND} -E env ALASKA_TYPED_FREE_STATS=1 bash ${CMAKE_SOURCE_DIR}/test/allocscc_test.sh ${ALASKA_ENABLE_LIBALLOCS} ${CMAKE_INSTALL_PREFIX} "${ALASKA_LIBALLOCS_PREFIX}" ${CMAKE_BINARY_DIR}/typed_sites.d ${CMAKE_SOURCE_DIR}/test/typed_sites.c --untyped-lib ${CMAKE_SOURCE_DIR}/test/typed_sites.c ${_typed_sites_checks}
  ${_typed_sites_no_preload}
  VERBATIM
  COMMENT "Building and running the typed-sites test"
)
if(TARGET liballocs-build)
  add_dependencies(typed-sites liballocs-build)
endif()
