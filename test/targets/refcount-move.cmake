# refcount-move: a reference moved between heap slots (the new one taken, then the old one
# dropped) never shows a count below the references held, in an eager or a deferred-RC
# build, and its decrements are applied in time. Exits non-zero otherwise.
add_custom_target(refcount-move
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_move.c -o ${CMAKE_BINARY_DIR}/refcount_move
  COMMAND ${CMAKE_BINARY_DIR}/refcount_move
  COMMENT "Building and running the refcount reference-move test"
)
