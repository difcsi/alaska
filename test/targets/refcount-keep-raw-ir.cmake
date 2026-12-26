# refcount-keep-raw-ir: on refcount builds keep-raw keeps a region only if no store into
# it can put a handle there, and the kept region takes no refcount barrier (IR check), in
# every store design and under --refcount-int-stores; under stack promotion the address of a
# stack object can be one.
add_custom_target(refcount-keep-raw-ir
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/refcount_keep_raw_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_keep_raw_ir.ll ${CMAKE_BINARY_DIR}
  COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_keep_raw_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_keep_raw_ir.ll ${CMAKE_BINARY_DIR}
  COMMAND ${CMAKE_COMMAND} -E env ALASKA_STACK_PROMOTE=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_keep_raw_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_keep_raw_promote_ir.ll ${CMAKE_BINARY_DIR}
  COMMENT "Checking which regions keep-raw keeps on refcount builds"
)
