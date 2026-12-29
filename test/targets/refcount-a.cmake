# refcount-a: store design a (ALASKA_REFCOUNT_STORE_DESIGN=a), where an integer store that
# can put a handle in the heap increments it and !tbaa only decides the decrement. IR
# checks: which barriers integer and masked stores take (also under
# --refcount-int-stores), an integer vector store's one handle test without the flag, and
# a "long" store of a possible handle keeps its region off libc. Built without
# --refcount-int-stores, a handle kept in a uintptr_t field or copied as one survives the
# runtime's decrements. Skipped in the other designs.
if(ALASKA_REFCOUNT_STORE_DESIGN STREQUAL "a")
  add_custom_target(refcount-a
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-a/stores_ir.ll ${CMAKE_BINARY_DIR}
    COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-a/stores_ir.ll ${CMAKE_BINARY_DIR}
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_masked_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-a/masked_ir.ll ${CMAKE_BINARY_DIR}
    COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_masked_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-a/masked_ir.ll ${CMAKE_BINARY_DIR}
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_vector_inc_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_vector_inc_ir.ll ${CMAKE_BINARY_DIR}
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_keep_raw_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-a/keep_raw_ir.ll ${CMAKE_BINARY_DIR}
    COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_int_handle.c -o ${CMAKE_BINARY_DIR}/refcount_int_handle_a
    COMMAND ${CMAKE_BINARY_DIR}/refcount_int_handle_a
    COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_uintptr_copy.c -o ${CMAKE_BINARY_DIR}/refcount_uintptr_copy_a
    COMMAND ${CMAKE_BINARY_DIR}/refcount_uintptr_copy_a
    COMMENT "Checking store design a")
else()
  add_custom_target(refcount-a
    COMMAND ${CMAKE_COMMAND} -E echo "[refcount-a] the store design is ${ALASKA_REFCOUNT_STORE_DESIGN}, not a: skipping.")
endif()
