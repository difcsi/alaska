# free-foreign: compiled code frees memory libc allocated (asprintf's), which leaked, and gets its
# size from malloc_usable_size, which was 0. Exits non-zero on a leak or a wrong size.
add_custom_target(free-foreign
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/free_foreign.c -o ${CMAKE_BINARY_DIR}/free_foreign
  COMMAND ${CMAKE_BINARY_DIR}/free_foreign
  COMMENT "Building and running the test of freeing memory libc allocated"
)
