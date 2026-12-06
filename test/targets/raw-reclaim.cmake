# raw-reclaim: an object at refcount 0 that a stopped thread uses through its raw address alone
# (no handle on any stack) is not reclaimed by the GC, and once let go it is. Self-checks.
add_custom_target(raw-reclaim
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/raw_reclaim.c -o ${CMAKE_BINARY_DIR}/raw_reclaim
  COMMAND ${CMAKE_BINARY_DIR}/raw_reclaim
  COMMENT "Building and running the raw-address reclaim test"
)
