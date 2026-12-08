# refcount-provenance-ir: an untagged or char-tagged integer store whose value is built
# from narrow integers, non-pointer loads and non-handle constants (a packed pair of int)
# is not counted; one that can copy a handle is (IR check), and under
# --refcount-int-stores every one is.
add_custom_target(refcount-provenance-ir
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_provenance_ir.ll ${CMAKE_BINARY_DIR}
  COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_tbaa_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_provenance_ir.ll ${CMAKE_BINARY_DIR}
  COMMENT "Checking which packed integer stores the refcount barriers count"
)
