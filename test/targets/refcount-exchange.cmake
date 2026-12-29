# refcount-exchange: a handle an exchange or a compare-and-swap puts into the heap is counted, and
# the one it replaces dropped, in every form clang writes them; threads swapping objects while the
# collector runs lose none. Built at -O0 and at -O3.
add_custom_target(refcount-exchange
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O0 ${CMAKE_SOURCE_DIR}/test/refcount_exchange.c -o ${CMAKE_BINARY_DIR}/refcount_exchange
  COMMAND ${CMAKE_BINARY_DIR}/refcount_exchange
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_exchange.c -o ${CMAKE_BINARY_DIR}/refcount_exchange
  COMMAND ${CMAKE_BINARY_DIR}/refcount_exchange
  COMMENT "Building and running the exchange and compare-and-swap refcount test"
)
