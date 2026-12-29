# refcount-tbaa: store design tbaa (ALASKA_REFCOUNT_STORE_DESIGN=tbaa), where an integer
# store is counted unless its !tbaa names a non-pointer scalar. IR checks: which barriers
# integer and masked stores take, also under --refcount-int-stores. Skipped in the other
# designs.
if(ALASKA_REFCOUNT_STORE_DESIGN STREQUAL "tbaa")
  add_custom_target(refcount-tbaa
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-tbaa/stores_ir.ll ${CMAKE_BINARY_DIR}
    COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-tbaa/stores_ir.ll ${CMAKE_BINARY_DIR}
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_masked_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-tbaa/masked_ir.ll ${CMAKE_BINARY_DIR}
    COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_masked_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-tbaa/masked_ir.ll ${CMAKE_BINARY_DIR}
    COMMENT "Checking store design tbaa")
else()
  add_custom_target(refcount-tbaa
    COMMAND ${CMAKE_COMMAND} -E echo "[refcount-tbaa] the store design is ${ALASKA_REFCOUNT_STORE_DESIGN}, not tbaa: skipping.")
endif()
