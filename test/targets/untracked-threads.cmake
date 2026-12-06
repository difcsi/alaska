# untracked-threads: threads made by libc's pthread_create, not libalaska's, take part in barriers:
# a handle only such a thread holds is not reclaimed, one that blocks SIGUSR2 stops the GC (said
# once, by name), a thousand that come and go leave nothing behind, and one that blocks SIGUSR2 for
# a moment is waited for. Self-checking.
add_custom_target(untracked-threads
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/untracked_threads.c -o ${CMAKE_BINARY_DIR}/untracked_threads -ldl
  COMMAND ${CMAKE_BINARY_DIR}/untracked_threads hold
  COMMAND ${CMAKE_BINARY_DIR}/untracked_threads blocks
  COMMAND ${CMAKE_BINARY_DIR}/untracked_threads churn
  COMMAND ${CMAKE_BINARY_DIR}/untracked_threads moment
  COMMENT "Building and running the untracked-thread barrier tests"
)
