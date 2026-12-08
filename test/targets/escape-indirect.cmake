# escape-indirect: a call through a function pointer gives a library the object's address
# and holds the object while it runs, and still gives code alaska compiled the handle.
add_custom_target(escape-indirect
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/escape_calls.sh ${CMAKE_INSTALL_PREFIX} alaska ${CMAKE_SOURCE_DIR}/test/escape_indirect.c ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the escape-indirect test"
)
