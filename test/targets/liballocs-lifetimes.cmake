# liballocs-lifetimes: under the liballocs preload, an alaska object is freed when its last lifetime
# policy lets go of it, and not before: by the program's free, by the collector or by whoever
# detaches the last policy, for handles and huge objects, also after hrealloc. Skips when
# ALASKA_ENABLE_LIBALLOCS is off; self-checks otherwise.
if(ALASKA_ENABLE_LIBALLOCS)
  set(_lifetimes_preload "LD_PRELOAD=${ALASKA_LIBALLOCS_PREFIX}/lib/liballocs_preload.so")
endif()
add_custom_target(liballocs-lifetimes
  COMMAND ${CMAKE_COMMAND} -E env "LDFLAGS=-fuse-ld=bfd $ENV{LDFLAGS}" ${CMAKE_INSTALL_PREFIX}/bin/alaska -O2 ${CMAKE_SOURCE_DIR}/test/liballocs_lifetimes.c -o ${CMAKE_BINARY_DIR}/liballocs_lifetimes
  COMMAND ${CMAKE_COMMAND} -E env ALASKA_NO_COMPACT=1 ${_lifetimes_preload} ${CMAKE_BINARY_DIR}/liballocs_lifetimes
  VERBATIM
  COMMENT "Building and running the liballocs-lifetimes test"
)
if(TARGET liballocs-build)
  add_dependencies(liballocs-lifetimes liballocs-build)
endif()
