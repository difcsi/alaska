# raw-holds: a stopped thread holding only an object's raw address (no handle on any stack, so no
# pin) keeps compaction from moving it, and once let go the object moves. raw-holds-mt is the
# multithreaded stress: mutators write and verify through raw addresses across barriers while
# compaction runs. Both self-check and exit non-zero on a move or corrupted data.
add_custom_target(raw-holds
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/raw_holds.c -o ${CMAKE_BINARY_DIR}/raw_holds
  COMMAND ${CMAKE_BINARY_DIR}/raw_holds
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/raw_holds_mt.c -o ${CMAKE_BINARY_DIR}/raw_holds_mt
  COMMAND ${CMAKE_BINARY_DIR}/raw_holds_mt
  COMMENT "Building and running the raw-address hold tests"
)
