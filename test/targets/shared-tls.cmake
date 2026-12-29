# shared-tls: a shared library's thread-local variables link, and each thread has its
# own, when the library is loaded at start and by dlopen.
add_custom_target(shared-tls
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/shared_tls.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the shared-library thread-local test"
)
