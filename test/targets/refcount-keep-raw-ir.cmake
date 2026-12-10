# refcount-keep-raw-ir: on refcount builds keep-raw keeps a region only if no store into
# it can put a handle there, increment-only ("long") stores included, and the kept
# region takes no refcount barrier (IR check).
add_custom_target(refcount-keep-raw-ir
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_keep_raw_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_keep_raw_ir.ll ${CMAKE_BINARY_DIR}
  COMMENT "Checking which regions keep-raw keeps on refcount builds"
)
