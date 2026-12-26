# forced-collect: alaska_collect_cycles() frees a garbage cycle called right after the cycle's last
# outside reference goes, in a deferred-RC build too (the logged decrement applied first), and
# leaves what only the caller's stack holds; under the typed free it keeps the cycle, untyped here. Self-checks.
add_custom_target(forced-collect
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/forced_collect.c -o ${CMAKE_BINARY_DIR}/forced_collect
  COMMAND ${CMAKE_BINARY_DIR}/forced_collect
  COMMENT "Building and running the forced cycle collection test"
)
