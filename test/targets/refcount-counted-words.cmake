# refcount-counted-words: with ALASKA_REFCOUNT_FREE=counted a free drops the references the
# object's stores counted, through reallocs and moves, and no word that only looks like one.
add_custom_target(refcount-counted-words
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_counted_words.c -o ${CMAKE_BINARY_DIR}/refcount_counted_words
  COMMAND ${CMAKE_BINARY_DIR}/refcount_counted_words
  COMMENT "Building and running the counted words test"
)
