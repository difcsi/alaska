# escape-varargs: a library call to a varargs function returning a value (printf's shape)
# is not a statepoint, yet the object it gets the address of stays held while it runs.
add_custom_target(escape-varargs
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/escape_calls.sh ${CMAKE_INSTALL_PREFIX} alaska ${CMAKE_SOURCE_DIR}/test/escape_varargs.c ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the escape-varargs test"
)
