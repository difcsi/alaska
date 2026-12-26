# typed-free: a free decrements only the words its object's type marks as pointers: not a long
# holding a handle's bits nor a char tail, every element of an array, a huge one's and a grown
# one's, a compacted one's; an untyped object's none, warned of once; nothing past a type that is
# no array, warned of once if a handle is there. Runs again with
# ALASKA_FREE_DEC_REREAD=1, whose drain scans in alaska_hfree_dec_children, not at the enqueue,
# and with ALASKA_NO_FREE_DEC_DEFER=1, whose free scans inline, on the freeing thread.
# Skips unless ALASKA_REFCOUNT_FREE is typed.
if(ALASKA_REFCOUNT_FREE STREQUAL "typed")
  add_custom_target(typed-free
    COMMAND bash ${CMAKE_SOURCE_DIR}/test/allocscc_test.sh ${ALASKA_ENABLE_LIBALLOCS} ${CMAKE_INSTALL_PREFIX} "${ALASKA_LIBALLOCS_PREFIX}" ${CMAKE_BINARY_DIR}/typed_free.d ${CMAKE_SOURCE_DIR}/test/typed_free.c --untyped-lib ${CMAKE_SOURCE_DIR}/test/typed_free.c
      --stderr-once "alaska: typed free: objects freed without a type .*"
      --stderr-once "alaska: typed free: objects allocated with more bytes than their type .*"
    COMMAND ${CMAKE_COMMAND} -E env ALASKA_FREE_DEC_REREAD=1 bash ${CMAKE_SOURCE_DIR}/test/allocscc_test.sh ${ALASKA_ENABLE_LIBALLOCS} ${CMAKE_INSTALL_PREFIX} "${ALASKA_LIBALLOCS_PREFIX}" ${CMAKE_BINARY_DIR}/typed_free_reread.d ${CMAKE_SOURCE_DIR}/test/typed_free.c --untyped-lib ${CMAKE_SOURCE_DIR}/test/typed_free.c
      --stderr-once "alaska: typed free: objects freed without a type .*"
      --stderr-once "alaska: typed free: objects allocated with more bytes than their type .*"
    COMMAND ${CMAKE_COMMAND} -E env ALASKA_NO_FREE_DEC_DEFER=1 bash ${CMAKE_SOURCE_DIR}/test/allocscc_test.sh ${ALASKA_ENABLE_LIBALLOCS} ${CMAKE_INSTALL_PREFIX} "${ALASKA_LIBALLOCS_PREFIX}" ${CMAKE_BINARY_DIR}/typed_free_inline.d ${CMAKE_SOURCE_DIR}/test/typed_free.c --untyped-lib ${CMAKE_SOURCE_DIR}/test/typed_free.c
      --stderr-once "alaska: typed free: objects freed without a type .*"
      --stderr-once "alaska: typed free: objects allocated with more bytes than their type .*"
    VERBATIM
    COMMENT "Building and running the typed-free test")
  if(TARGET liballocs-build)
    add_dependencies(typed-free liballocs-build)
  endif()
else()
  add_custom_target(typed-free
    COMMAND ${CMAKE_COMMAND} -E echo "[typed-free] ALASKA_REFCOUNT_FREE is ${ALASKA_REFCOUNT_FREE}, not typed: skipping.")
endif()
