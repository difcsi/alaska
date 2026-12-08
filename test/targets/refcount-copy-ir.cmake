# refcount-copy-ir: a byte copy is counted before it is made, both ends' handles held
# past it (IR check).
add_custom_target(refcount-copy-ir
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_copy_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_copy_ir.c ${CMAKE_BINARY_DIR}
  COMMENT "Checking the byte-copy refcount barrier order"
)
