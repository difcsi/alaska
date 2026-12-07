# keep-raw: exercise the keep-raw optimization for non-escaping malloc/calloc.
# Keep-raw is ON by default; the test also builds a --no-keep-raw baseline. The
# program self-checks and exits non-zero on mismatch, so any divergence between
# the two builds fails the target -- keeping non-escaping objects raw must be
# transparent.
add_custom_target(keep-raw
  COMMAND bash ${CMAKE_SOURCE_DIR}/test/keep_raw_events.sh ${CMAKE_INSTALL_PREFIX}/bin/alaska ${CMAKE_SOURCE_DIR}/test/keep_raw.c ${CMAKE_BINARY_DIR}
  COMMENT "Building and running the keep-raw non-escaping malloc test (off/on)"
)
