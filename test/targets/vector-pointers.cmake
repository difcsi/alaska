# vector-pointers: gathers and scatters on objects behind handles access the objects (they used
# to fault on the handles), and those on global and stack arrays stay whole. The accesses are IR,
# so that every host has them.
add_custom_target(vector-pointers
  COMMAND ${LLVM_TOOLS_BINARY_DIR}/llvm-as ${CMAKE_SOURCE_DIR}/test/vector_pointers.ll -o ${CMAKE_BINARY_DIR}/vector_pointers_ir.bc
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/vector_pointers.c ${CMAKE_BINARY_DIR}/vector_pointers_ir.bc -o ${CMAKE_BINARY_DIR}/vector_pointers
  COMMAND ${CMAKE_BINARY_DIR}/vector_pointers
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 --stack-promote ${CMAKE_SOURCE_DIR}/test/vector_pointers.c ${CMAKE_BINARY_DIR}/vector_pointers_ir.bc -o ${CMAKE_BINARY_DIR}/vector_pointers
  COMMAND ${CMAKE_BINARY_DIR}/vector_pointers
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/vector_pointers.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_BINARY_DIR}/vector_pointers_ir.bc ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the gather and scatter test"
)
