# heap-promote: exercise the Yukon stack-to-heap promotion pass in all three
# modes (off / promote-all / heap-hints). The program self-checks and exits
# non-zero on mismatch, so any divergence fails the target.
add_custom_target(heap-promote
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/heap_hints.c -o ${CMAKE_BINARY_DIR}/heap_hints_off
  COMMAND ${CMAKE_BINARY_DIR}/heap_hints_off
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 --stack-promote ${CMAKE_SOURCE_DIR}/test/heap_hints.c -o ${CMAKE_BINARY_DIR}/heap_hints_all
  COMMAND ${CMAKE_BINARY_DIR}/heap_hints_all
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 --heap-hints ${CMAKE_SOURCE_DIR}/test/heap_hints.txt ${CMAKE_SOURCE_DIR}/test/heap_hints.c -o ${CMAKE_BINARY_DIR}/heap_hints_hinted
  COMMAND ${CMAKE_BINARY_DIR}/heap_hints_hinted
  COMMENT "Building and running the stack-to-heap promotion test (off/all/hinted)"
)
