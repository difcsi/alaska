# escape-invoke: a library call in a try block (an invoke) gets the object's address, not
# its handle, and the object stays held while the library runs.
add_custom_target(escape-invoke
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/escape_calls.sh ${CMAKE_INSTALL_PREFIX} alaska++ ${CMAKE_SOURCE_DIR}/test/escape_invoke.cpp ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the escape-invoke test"
)
