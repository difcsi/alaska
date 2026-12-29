# typed-collect: the cycle collector follows only the words an object's type marks as pointers:
# a typed cycle is freed, one through an untyped object is not, and a long holding a live
# handle's bits is no edge, so that handle survives with its count unchanged; a word
# past an object's type is none either; an object's type need not have been asked for before. The edges this loses are warned of once. Runs with
# ALASKA_RECLAIM_TRACE=1, its lines in run.stderr. Skips unless ALASKA_REFCOUNT_FREE is typed.
if(ALASKA_REFCOUNT_FREE STREQUAL "typed")
  add_custom_target(typed-collect
    COMMAND ${CMAKE_COMMAND} -E env ALASKA_RECLAIM_TRACE=1 bash ${CMAKE_SOURCE_DIR}/test/allocscc_test.sh ${ALASKA_ENABLE_LIBALLOCS} ${CMAKE_INSTALL_PREFIX} "${ALASKA_LIBALLOCS_PREFIX}" ${CMAKE_BINARY_DIR}/typed_collect.d ${CMAKE_SOURCE_DIR}/test/typed_collect.c --untyped-lib ${CMAKE_SOURCE_DIR}/test/typed_collect.c
      --stderr-once "alaska: typed free: the cycle collector follows no handle out of an object without a type.*"
      --stderr-once "alaska: typed free: objects allocated with more bytes than their type .*"
    VERBATIM
    COMMENT "Building and running the typed-collect test")
  if(TARGET liballocs-build)
    add_dependencies(typed-collect liballocs-build)
  endif()
else()
  add_custom_target(typed-collect
    COMMAND ${CMAKE_COMMAND} -E echo "[typed-collect] ALASKA_REFCOUNT_FREE is ${ALASKA_REFCOUNT_FREE}, not typed: skipping.")
endif()
