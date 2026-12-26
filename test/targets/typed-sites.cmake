# typed-sites: an object gets a type only from its own allocation site: one allocated through a
# function pointer right after a typed one, a site allocscc does not record, has none, nor has one
# from a library allocscc never saw; a malloc(len) byte buffer is __uninterpreted_byte. Skips when
# ALASKA_ENABLE_LIBALLOCS is off; self-checks otherwise.
add_custom_target(typed-sites
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/allocscc_test.sh ${ALASKA_ENABLE_LIBALLOCS} ${CMAKE_INSTALL_PREFIX} "${ALASKA_LIBALLOCS_PREFIX}" ${CMAKE_BINARY_DIR}/typed_sites.d ${CMAKE_SOURCE_DIR}/test/typed_sites.c --untyped-lib ${CMAKE_SOURCE_DIR}/test/typed_sites.c
  VERBATIM
  COMMENT "Building and running the typed-sites test"
)
if(TARGET liballocs-build)
  add_dependencies(typed-sites liballocs-build)
endif()
