# refcount-a-provenance: in store design a, an untagged or char-tagged integer store whose
# value is built from narrow integers, non-pointer loads and non-handle constants (a
# packed pair of int) only increments; one that can copy a handle decrements too (IR
# check), and under --refcount-int-stores every one does. Skipped in the other designs.
if(ALASKA_REFCOUNT_STORE_DESIGN STREQUAL "a")
  add_custom_target(refcount-a-provenance
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-a/provenance_ir.ll ${CMAKE_BINARY_DIR}
    COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount-a/provenance_ir.ll ${CMAKE_BINARY_DIR}
    COMMENT "Checking which packed integer stores the refcount barriers decrement")
else()
  add_custom_target(refcount-a-provenance
    COMMAND ${CMAKE_COMMAND} -E echo "[refcount-a-provenance] the store design is ${ALASKA_REFCOUNT_STORE_DESIGN}, not a: skipping.")
endif()
