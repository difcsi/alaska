# cxx-string: build and run test/cxx_string.cpp (std::string, whose libstdc++ calls
# an always_inline member the library doesn't export) with alaska++, -O0 and -O3.
add_custom_target(cxx-string
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska++ -O0 ${CMAKE_SOURCE_DIR}/test/cxx_string.cpp -o ${CMAKE_BINARY_DIR}/cxx_string
  COMMAND ${CMAKE_BINARY_DIR}/cxx_string
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska++ -O3 ${CMAKE_SOURCE_DIR}/test/cxx_string.cpp -o ${CMAKE_BINARY_DIR}/cxx_string
  COMMAND ${CMAKE_BINARY_DIR}/cxx_string
  COMMENT "Building and running the cxx-string test"
)
