# typed-copy: under the typed free, a byte copy decrements only the destination words its
# object's type marks as pointers, and increments every handle it copies, as ever: IR check
# (the runtime's typed decrement in place of the module's scan), then a program built through
# allocscc copying over a pointer, over a long holding a handle's bits, into an untyped object,
# past an object's type and between a typed array's elements; the copies that leak (into an untyped
# object, past a type, a global, a locality page's object) are each warned of once, the last unless the locality check skipped (its
# object not moved in time). Skips unless ALASKA_REFCOUNT_FREE is typed.
if(ALASKA_REFCOUNT_FREE STREQUAL "typed")
  add_custom_target(typed-copy
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/typed_copy_ir.sh ${CMAKE_INSTALL_PREFIX} ${CMAKE_BINARY_DIR}/typed_copy_ir.d
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/allocscc_test.sh ${ALASKA_ENABLE_LIBALLOCS} ${CMAKE_INSTALL_PREFIX} "${ALASKA_LIBALLOCS_PREFIX}" ${CMAKE_BINARY_DIR}/typed_copy.d ${CMAKE_SOURCE_DIR}/test/typed_copy.c --untyped-lib ${CMAKE_SOURCE_DIR}/test/typed_copy.c
      --stderr-once "alaska: typed free: copies over objects without a type .*"
      --stderr-once "alaska: typed free: objects allocated with more bytes than their type .*"
      --stderr-once "alaska: typed free: copies over handles held outside alaska's heap .*"
      --stderr-once-unless "\\[typed_copy locality\\] .*: skipping\\." "alaska: typed free: copies into objects moved to a locality page .*"
    VERBATIM
    COMMENT "Building and running the typed-copy test")
  if(TARGET liballocs-build)
    add_dependencies(typed-copy liballocs-build)
  endif()
else()
  add_custom_target(typed-copy
    COMMAND ${CMAKE_COMMAND} -E echo "[typed-copy] ALASKA_REFCOUNT_FREE is ${ALASKA_REFCOUNT_FREE}, not typed: skipping.")
endif()
