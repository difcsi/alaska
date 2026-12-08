# no-strict-aliasing: alaska -fno-strict-aliasing keeps !tbaa for the refcount
# barriers, and the program still gets relaxed aliasing (one step, and -c then link).
add_custom_target(no-strict-aliasing
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" bash ${CMAKE_SOURCE_DIR}/test/no_strict_aliasing.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/no_strict_aliasing.c ${CMAKE_BINARY_DIR}
  COMMENT "Running the -fno-strict-aliasing driver test"
)
