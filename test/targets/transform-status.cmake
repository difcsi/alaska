# transform-status: alaska-transform and the alaska driver must fail when a
# step fails (a non-bitcode input, a program defining a runtime name), not
# leave the untransformed bitcode behind and exit 0.
add_custom_target(transform-status
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/transform_status.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_BINARY_DIR}
  COMMENT "Checking that a failed alaska-transform step fails"
)
