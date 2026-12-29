# escape-handles: a library function declared, or registered, to take handles gets the handle,
# not the object's address.
add_custom_target(escape-handles
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/escape_calls.sh ${CMAKE_INSTALL_PREFIX} alaska ${CMAKE_SOURCE_DIR}/test/escape_handles.c ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the escape-handles test"
)
