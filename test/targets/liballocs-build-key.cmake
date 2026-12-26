# liballocs-build-key: tools/liballocs.sh builds a tree again when it was edited, and refuses one
# git cannot describe, whose edits it would never see. On a stub tree; needs no liballocs.
add_custom_target(liballocs-build-key
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/liballocs_build_key.sh ${CMAKE_BINARY_DIR}/liballocs_build_key.d
  VERBATIM
  COMMENT "Running the liballocs-build-key test"
)
