# refcount-free-store: a handle freed while still stored, then overwritten by a new allocation
# after a barrier, leaves the new one counted once (its slot isn't recycled under the store's
# decrement). Exits non-zero otherwise.
add_custom_target(refcount-free-store
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_free_store.c -o ${CMAKE_BINARY_DIR}/refcount_free_store
  COMMAND ${CMAKE_BINARY_DIR}/refcount_free_store
  COMMENT "Building and running the refcount free-then-store test"
)
