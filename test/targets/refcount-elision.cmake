# refcount-elision: soundness gate for the compiler's reference-count barrier
# elisions (Tier 1 non-handle stores, Tier 2 self-copies). Builds linked lists that
# mix real child handles (whose inc must be kept) with non-handle fields (whose inc
# is elided), churns the allocator to reuse any wrongly-freed slot, and re-verifies
# integrity. The program self-checks and exits non-zero on any corruption / premature
# free / leak / crash. (It uses the COMPILER-inserted store barriers, so it exercises
# the elision passes themselves.)
add_custom_target(refcount-elision
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_elision.c -o ${CMAKE_BINARY_DIR}/refcount_elision
  COMMAND ${CMAKE_BINARY_DIR}/refcount_elision
  COMMENT "Building and running the refcount barrier-elision soundness test"
)
