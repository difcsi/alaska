# refcount-reclaim-notify: regression test for the stackscan reclaim with liballocs' free
# hook defined but hfree not interposed (liballocs without lifetime policies). The reclaim
# used to call the public hfree inside the barrier and deadlock on its own thread-cache
# lock. Exits non-zero (SIGALRM) if the barrier hangs.
add_custom_target(refcount-reclaim-notify
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/refcount_reclaim_notify.c -o ${CMAKE_BINARY_DIR}/refcount_reclaim_notify
  COMMAND ${CMAKE_BINARY_DIR}/refcount_reclaim_notify
  COMMENT "Building and running the reclaim-with-liballocs-hook regression test"
)
