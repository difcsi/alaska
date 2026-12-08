# refcount-copy: handle copies the optimizer turns into integer stores (InstCombine's
# i64 struct copies) and vector stores (the loop and SLP vectorisers) are counted:
# exact refcounts, and the copied-to slots alone keep the children alive. Masked
# vector stores (a conditional copy loop on AVX2 hosts) are counted, and an integer
# store tagged as a non-pointer scalar is not (IR checks), but under
# --refcount-int-stores, where handles kept in uintptr_t are counted too.
add_custom_target(refcount-copy
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_int_copy.c -o ${CMAKE_BINARY_DIR}/refcount_int_copy
  COMMAND ${CMAKE_BINARY_DIR}/refcount_int_copy
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_vector_copy.c -o ${CMAKE_BINARY_DIR}/refcount_vector_copy
  COMMAND ${CMAKE_BINARY_DIR}/refcount_vector_copy
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_masked_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_masked_ir.ll ${CMAKE_BINARY_DIR}
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.ll ${CMAKE_BINARY_DIR}
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 --refcount-int-stores ${CMAKE_SOURCE_DIR}/test/refcount_uintptr_copy.c -o ${CMAKE_BINARY_DIR}/refcount_uintptr_copy
  COMMAND ${CMAKE_BINARY_DIR}/refcount_uintptr_copy
  COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.ll ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the handle-copy tests"
)
