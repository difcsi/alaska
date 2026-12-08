# refcount-copy: handle copies the optimizer turns into integer stores (InstCombine's
# i64 struct copies) and vector stores (the loop and SLP vectorisers) are counted:
# exact refcounts, and the copied-to slots alone keep the children alive. Their
# barriers go in before -O3, as markers, which the IR check follows through -O3 to
# the lowered barriers.
add_custom_target(refcount-copy
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_int_copy.c -o ${CMAKE_BINARY_DIR}/refcount_int_copy
  COMMAND ${CMAKE_BINARY_DIR}/refcount_int_copy
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_vector_copy.c -o ${CMAKE_BINARY_DIR}/refcount_vector_copy
  COMMAND ${CMAKE_BINARY_DIR}/refcount_vector_copy
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_mark_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_mark_ir.c ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the handle-copy tests"
)
