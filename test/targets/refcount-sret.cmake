# refcount-sret: a value a call returns through sret into heap memory (C++17 `new V(make())`,
# a member initialized with make()) is counted, once; into a stack temporary, not at all.
add_custom_target(refcount-sret
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska++ -std=c++17 -O1 ${CMAKE_SOURCE_DIR}/test/refcount_sret.cpp -o ${CMAKE_BINARY_DIR}/refcount_sret
  COMMAND ${CMAKE_BINARY_DIR}/refcount_sret
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska++ -std=c++17 -O3 ${CMAKE_SOURCE_DIR}/test/refcount_sret.cpp -o ${CMAKE_BINARY_DIR}/refcount_sret
  COMMAND ${CMAKE_BINARY_DIR}/refcount_sret
  COMMENT "Building and running the refcount sret test"
)
