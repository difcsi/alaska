# refcount-huge-children: regression test for huge-object dec-on-free. A huge container
# (no Mapping -- the raw backing pointer is returned) full of handles used to leak its
# children's refcounts on free because the dec-on-free scan keyed its base/size on the
# Mapping. Fills a huge handle array, frees it, and checks each child (kept live by a
# second array) dropped exactly one reference. Exits non-zero if any child was not dec'd.
add_custom_target(refcount-huge-children
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_huge_children.c -o ${CMAKE_BINARY_DIR}/refcount_huge_children
  COMMAND ${CMAKE_BINARY_DIR}/refcount_huge_children
  COMMENT "Building and running the huge-object dec-on-free regression test"
)
