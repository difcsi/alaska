# refcount-stack-outparam: a store through an out-parameter into the caller's uninitialised stack
# slot (a pointer, and a struct copied out) neither decrements the stale handle the slot held nor
# counts the new one. Exits non-zero otherwise.
add_custom_target(refcount-stack-outparam
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_stack_outparam.c -o ${CMAKE_BINARY_DIR}/refcount_stack_outparam
  COMMAND ${CMAKE_BINARY_DIR}/refcount_stack_outparam
  COMMENT "Building and running the refcount stack out-parameter test"
)
