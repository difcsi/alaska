# refcount-vector-inc: an integer vector store tests its words for handles once (one
# reduction of the lanes against the handle prefilter) before it increments them (IR
# check), under --refcount-int-stores, where every store design counts them.
add_custom_target(refcount-vector-inc
  COMMAND ${CMAKE_COMMAND} -E env ALASKA_REFCOUNT_INT_STORES=1 bash ${CMAKE_SOURCE_DIR}/test/refcount_vector_inc_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/refcount_vector_inc_ir.ll ${CMAKE_BINARY_DIR}
  COMMENT "Checking the integer vector store's handle test"
)
