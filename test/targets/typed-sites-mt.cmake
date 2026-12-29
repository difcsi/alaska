# typed-sites-mt: four threads make a site's first allocations together; libalaska's layout of
# each object is none or whole, never torn, and whole once they are joined. Skips unless
# ALASKA_REFCOUNT_FREE is typed.
if(ALASKA_REFCOUNT_FREE STREQUAL "typed")
  add_custom_target(typed-sites-mt
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/allocscc_test.sh ${ALASKA_ENABLE_LIBALLOCS} ${CMAKE_INSTALL_PREFIX} "${ALASKA_LIBALLOCS_PREFIX}" ${CMAKE_BINARY_DIR}/typed_sites_mt.d ${CMAKE_SOURCE_DIR}/test/typed_sites_mt.c
    VERBATIM
    COMMENT "Building and running the typed-sites-mt test")
  if(TARGET liballocs-build)
    add_dependencies(typed-sites-mt liballocs-build)
  endif()
else()
  add_custom_target(typed-sites-mt
    COMMAND ${CMAKE_COMMAND} -E echo "[typed-sites-mt] ALASKA_REFCOUNT_FREE is ${ALASKA_REFCOUNT_FREE}, not typed: skipping.")
endif()
