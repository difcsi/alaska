# refcount-copy: handle copies the optimizer turns into vector stores (the loop and SLP
# vectorisers) and integer stores (InstCombine's i64 struct copies) are counted: exact
# refcounts, and the copied-to slots alone keep the children alive. The pointer store
# design counts no integer store: there the integer copy is built with
# --refcount-int-stores, which counts every one in any design, as for the handles kept in
# uintptr_t. Masked vector stores (a conditional copy loop on AVX2 hosts) are counted;
# which stores take which barrier: IR checks.
set(_refcount_copy_flag)
set(_refcount_copy_ir)
if(ALASKA_REFCOUNT_STORE_DESIGN STREQUAL "pointer")
  set(_refcount_copy_flag --refcount-int-stores)
  set(_refcount_copy_ir
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_pointer_ir.ll ${CMAKE_BINARY_DIR})
endif()
add_custom_target(refcount-copy
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${_refcount_copy_flag} ${CMAKE_SOURCE_DIR}/test/refcount_int_copy.c -o ${CMAKE_BINARY_DIR}/refcount_int_copy
  COMMAND ${CMAKE_BINARY_DIR}/refcount_int_copy
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_vector_copy.c -o ${CMAKE_BINARY_DIR}/refcount_vector_copy
  COMMAND ${CMAKE_BINARY_DIR}/refcount_vector_copy
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_masked_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_masked_ir.ll ${CMAKE_BINARY_DIR}
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.ll ${CMAKE_BINARY_DIR}
  ${_refcount_copy_ir}
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 --refcount-int-stores ${CMAKE_SOURCE_DIR}/test/refcount_uintptr_copy.c -o ${CMAKE_BINARY_DIR}/refcount_uintptr_copy
  COMMAND ${CMAKE_BINARY_DIR}/refcount_uintptr_copy
  COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_masked_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_masked_ir.ll ${CMAKE_BINARY_DIR}
  COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.ll ${CMAKE_BINARY_DIR}
  COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_pointer_ir.ll ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the handle-copy tests"
)
