# localize-structure: localize_structure() on a binary tree returns with the tree intact (the walk's
# queue is sized by a capacity scale, not a depth). Self-checks.
add_custom_target(localize-structure
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/localize_structure.c -o ${CMAKE_BINARY_DIR}/localize_structure
  COMMAND ${CMAKE_BINARY_DIR}/localize_structure
  COMMENT "Building and running the localize_structure test"
)
