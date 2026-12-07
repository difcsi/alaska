# disable-tracking: alaska-transform refuses --disable-tracking on a refcount build
# (without pin tracking and safepoints the collector frees objects in use), naming
# the cause and the alternative; without refcounting the flag still works.
add_custom_target(disable-tracking
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/disable_tracking.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/sanity.c ${CMAKE_BINARY_DIR}
  COMMENT "Checking that --disable-tracking is refused on refcount builds"
)
