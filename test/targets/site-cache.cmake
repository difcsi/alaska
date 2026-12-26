# site-cache: an allocation site in a dlopened library is typed from its constructor on, and a
# library loaded where another was unloaded gets its own types, not the other's. Skips when
# ALASKA_ENABLE_LIBALLOCS is off; self-checks otherwise.
add_custom_target(site-cache
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/site_cache.sh ${ALASKA_ENABLE_LIBALLOCS} ${CMAKE_INSTALL_PREFIX} "${ALASKA_LIBALLOCS_PREFIX}" ${CMAKE_BINARY_DIR}/site_cache.d
  VERBATIM
  COMMENT "Building and running the site-cache test"
)
if(TARGET liballocs-build)
  add_dependencies(site-cache liballocs-build)
endif()
