# liballocs-queries: liballocs, preloaded, answers for alaska objects from libalaska's own
# allocator: alaska's, with base, exact size and the type of a site compiled with allocscc,
# after compaction and hrealloc too; a freed huge object leaves nothing behind, and the barrier
# never calls liballocs. Skips when ALASKA_ENABLE_LIBALLOCS is off; self-checks otherwise.
add_custom_target(liballocs-queries
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/liballocs_queries.sh ${ALASKA_ENABLE_LIBALLOCS} ${CMAKE_INSTALL_PREFIX} "${ALASKA_LIBALLOCS_PREFIX}" ${CMAKE_BINARY_DIR}/liballocs_queries.d
  VERBATIM
  COMMENT "Building and running the liballocs-queries test"
)
if(TARGET liballocs-build)
  add_dependencies(liballocs-queries liballocs-build)
endif()
