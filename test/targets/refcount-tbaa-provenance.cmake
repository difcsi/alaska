# refcount-tbaa-provenance: in store design tbaa, an untagged or char-tagged integer store
# whose value is built from narrow integers, non-pointer loads and non-handle constants (a
# packed pair of int) takes no barrier; one that can copy a handle is counted (IR check),
# and under --refcount-int-stores every one is. Skipped in the other designs.
if(ALASKA_REFCOUNT_STORE_DESIGN STREQUAL "tbaa")
  add_custom_target(refcount-tbaa-provenance
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-tbaa/provenance_ir.ll ${CMAKE_BINARY_DIR}
    COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-tbaa/provenance_ir.ll ${CMAKE_BINARY_DIR}
    COMMENT "Checking which packed integer stores the refcount barriers count")
else()
  add_custom_target(refcount-tbaa-provenance
    COMMAND ${CMAKE_COMMAND} -E echo "[refcount-tbaa-provenance] the store design is ${ALASKA_REFCOUNT_STORE_DESIGN}, not tbaa: skipping.")
endif()
