# refcount-union-copy: a pointer that shares its word with another member of any type is
# counted when it is copied through a local whose other member is read, and the copy is right;
# copies that hold no such pointer are left as they are (IR check).
add_custom_target(refcount-union-copy
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_union_copy.c -o ${CMAKE_BINARY_DIR}/refcount_union_copy
  COMMAND ${CMAKE_BINARY_DIR}/refcount_union_copy
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/whole_pointers_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/whole_pointers_ir.ll ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the union copy refcount test"
)
