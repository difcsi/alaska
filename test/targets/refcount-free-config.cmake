# refcount-free-config: ALASKA_REFCOUNT_FREE=typed is refused without liballocs or without the
# tbaa store design, and an unknown value is refused. Configures scratch dirs; any build.
add_custom_target(refcount-free-config
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_free_config.sh ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR}
  COMMENT "Checking ALASKA_REFCOUNT_FREE configure errors")
