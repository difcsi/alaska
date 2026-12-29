# atomic-rmw: atomic read-modify-writes and compare-and-swaps through a handle, whose address
# must be translated. Self-checks and exits non-zero on a wrong result (a missing translation
# faults). Built at -O0, at -O3, and with a translation at each access (no hoisting).
add_custom_target(atomic-rmw
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O0 ${CMAKE_SOURCE_DIR}/test/atomic_rmw.c -o ${CMAKE_BINARY_DIR}/atomic_rmw
  COMMAND ${CMAKE_BINARY_DIR}/atomic_rmw
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/atomic_rmw.c -o ${CMAKE_BINARY_DIR}/atomic_rmw
  COMMAND ${CMAKE_BINARY_DIR}/atomic_rmw
  COMMAND ${CMAKE_COMMAND} -E env ALASKA_NO_STRICT_ALIAS=1 "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/atomic_rmw.c -o ${CMAKE_BINARY_DIR}/atomic_rmw
  COMMAND ${CMAKE_BINARY_DIR}/atomic_rmw
  COMMENT "Building and running the atomic read-modify-write test"
)
