# copy-inc-handle: the refcount scan after a memcpy incs each copied handle exactly once while
# compaction moves objects around it, and the compiler hands it the destination's handle.
add_custom_target(copy-inc-handle
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/copy_inc_handle.c -o ${CMAKE_BINARY_DIR}/copy_inc_handle
  COMMAND ${CMAKE_BINARY_DIR}/copy_inc_handle
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/copy_inc_handle.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/copy_inc_handle.c ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the copy-inc handle test"
)
