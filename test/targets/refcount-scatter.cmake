# refcount-scatter: a scatter of handles is counted lane by lane, in order, and one into a
# local array not at all. The scatters are IR, so that every host has them.
add_custom_target(refcount-scatter
  COMMAND ${LLVM_TOOLS_BINARY_DIR}/llvm-as ${CMAKE_SOURCE_DIR}/test/refcount_scatter.ll -o ${CMAKE_BINARY_DIR}/refcount_scatter_ir.bc
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_scatter.c ${CMAKE_BINARY_DIR}/refcount_scatter_ir.bc -o ${CMAKE_BINARY_DIR}/refcount_scatter
  COMMAND ${CMAKE_BINARY_DIR}/refcount_scatter
  COMMENT "Building and running the scatter refcount test"
)
