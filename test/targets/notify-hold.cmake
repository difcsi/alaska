# notify-hold: an object whose trailer halloc or hrealloc is about to write stays in place while
# liballocs is asked for its site's type, even with the thread parked in a trapped system call (the
# test stands in for liballocs and systrap), and moves after. Self-checks and exits non-zero if the
# type does not end up in the object's trailer, or on no move after. Skips when
# ALASKA_ENABLE_LIBALLOCS is off.
add_custom_target(notify-hold
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/notify_hold.c -o ${CMAKE_BINARY_DIR}/notify_hold
  COMMAND ${CMAKE_BINARY_DIR}/notify_hold
  COMMENT "Building and running the notify-hold test"
)
