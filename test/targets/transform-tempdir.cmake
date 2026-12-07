# transform-tempdir: alaska-transform must remove its temporary directory
# (a copy of the bitcode per pass), on success and on failure.
add_custom_target(transform-tempdir
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/transform_tempdir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/computed_goto.c ${CMAKE_BINARY_DIR}
  COMMENT "Checking that alaska-transform removes its temporary directory"
)
