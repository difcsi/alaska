# refcount-memcpy-call: copies through calls to memcpy, memmove, mempcpy and bcopy
# (kept calls with -fno-builtin; __memcpy_chk and kin with _FORTIFY_SOURCE), which
# reach the refcount passes wrapped in statepoints, are counted.
add_custom_target(refcount-memcpy-call
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 -fno-builtin ${CMAKE_SOURCE_DIR}/test/refcount_memcpy_call.c -o ${CMAKE_BINARY_DIR}/refcount_memcpy_call
  COMMAND ${CMAKE_BINARY_DIR}/refcount_memcpy_call
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O2 -D_FORTIFY_SOURCE=2 ${CMAKE_SOURCE_DIR}/test/refcount_memcpy_call.c -o ${CMAKE_BINARY_DIR}/refcount_memcpy_call
  COMMAND ${CMAKE_BINARY_DIR}/refcount_memcpy_call
  COMMENT "Building and running the libc copy-call refcount test"
)
