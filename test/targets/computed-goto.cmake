# computed-goto: a loop whose latch is an indirectbr (computed goto), whose
# backedge place-safepoints cannot split. It must build and run (at -O3 and
# -O0), and its latch must still poll.
add_custom_target(computed-goto
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/computed_goto.c -o ${CMAKE_BINARY_DIR}/computed_goto
  COMMAND ${CMAKE_BINARY_DIR}/computed_goto
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O0 ${CMAKE_SOURCE_DIR}/test/computed_goto.c -o ${CMAKE_BINARY_DIR}/computed_goto
  COMMAND ${CMAKE_BINARY_DIR}/computed_goto
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/computed_goto.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_SOURCE_DIR}/test/computed_goto.c ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the computed-goto loop test"
)
