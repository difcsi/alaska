# notify-hold: an object whose address halloc, hrealloc or hfree hands liballocs stays in place
# while liballocs has it, even with the thread parked in a trapped system call (the test stands in
# for liballocs and systrap), and moves after. Self-checks and exits non-zero on a move during a
# notification or no move after.
add_custom_target(notify-hold
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/notify_hold.c -o ${CMAKE_BINARY_DIR}/notify_hold
  COMMAND ${CMAKE_BINARY_DIR}/notify_hold
  COMMENT "Building and running the notify-hold test"
)
