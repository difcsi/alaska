# refcount-reclaim-reuse: regression test for a handle-reuse fault in the reclamation
# path -- an explicitly hfree'd refcount-0 handle was left in the GC nullcount set, so a
# later allocation that recycled its mapping slot could be reclaimed while live. Builds
# and explicitly tears down linked lists across rounds (recycling slots while the
# background collector runs) and self-checks integrity; exits non-zero on corruption.
add_custom_target(refcount-reclaim-reuse
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_reclaim_reuse.c -o ${CMAKE_BINARY_DIR}/refcount_reclaim_reuse
  COMMAND ${CMAKE_BINARY_DIR}/refcount_reclaim_reuse
  COMMENT "Building and running the refcount reclamation handle-reuse regression test"
)
