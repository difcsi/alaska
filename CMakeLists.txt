string(ASCII 27 Esc)
set(Purple "${Esc}[35m")
set(Green "${Esc}[32m")
set(Red "${Esc}[31m")
set(ColorReset "${Esc}[m")

function(alaska_switch OPT DEFAULT)
  set(${OPT} ${DEFAULT} CACHE BOOL "")

  if(${OPT} MATCHES "ON|On|on|TRUE|true|1")
    add_compile_definitions(${OPT}=1)
    # set(${OPT} ON PARENT_SCOPE)
    message(STATUS "${Purple}OPTION${ColorReset} ${OPT} ${Green}ON${ColorReset}")
  elseif(${OPT} MATCHES "OFF|Off|off|FALSE|false|0")
    set(${OPT} OFF PARENT_SCOPE)
    message(STATUS "${Purple}OPTION${ColorReset} ${OPT} ${Red}OFF${ColorReset}")
  else()
    message(FATAL_ERROR "${OPT} must be either ON or OFF")
  endif()
endfunction()


function(alaska_option OPT DEFAULT)
  set(${OPT} ${DEFAULT} CACHE STRING "")
  add_compile_definitions(${OPT}=${${OPT}})
  message(STATUS "${Purple}OPTION${ColorReset} ${OPT} ${Green}${${OPT}}${ColorReset}")
endfunction()

function(alaska_option_nodef OPT DEFAULT)
  set(${OPT} ${DEFAULT} CACHE STRING "")
  message(STATUS "${Purple}OPTION${ColorReset} ${OPT} ${Green}${${OPT}}${ColorReset}")
endfunction()


alaska_switch(ALASKA_ENABLE_COMPILER   ON)
alaska_switch(ALASKA_ENABLE_TESTING    ON)
alaska_switch(ALASKA_ENABLE_LOGGING    OFF)
alaska_switch(ALASKA_CORE_ONLY         OFF)
alaska_switch(ALASKA_CORE_BITCODE      ON) # build translate.bc and stub.bc
alaska_option(ALASKA_LIBRARY_TYPE      SHARED) # build translate.bc and stub.bc

alaska_switch(ALASKA_YUKON             OFF)
alaska_switch(ALASKA_YUKON_NO_HARDWARE OFF)
alaska_switch(ALASKA_TRACING           OFF)
# The barrier thread writes faults.csv in the working directory.
alaska_switch(ALASKA_FAULT_LOG         OFF)
# How Mapping::invalidate() invalidates the HTLB entry on yukon: 0 = write
# CSR 0xc4, 1 = control store and fence, 2 = control store only, 3 = none.
alaska_option(ALASKA_YUKON_INVAL 0)

# The runtime services are independently gated so the presets can build any
# combination (see CMakePresets.json). A preset's cacheVariables land in the
# cache before these run, so alaska_switch picks them up and emits the -D.
#
#   ALASKA_ENABLE_REFCOUNT          reference counting: inc/dec passes, refcount
#                                   storage, nullcount map, stackscan reclamation.
#   ALASKA_ENABLE_CYCLE_COLLECTION  Bacon & Rajan cycle collector. Needs REFCOUNT.
#   ALASKA_ENABLE_ANCHORAGE         heap defragmentation (in-barrier compaction).
#   ALASKA_ENABLE_EVENT_COUNTERS    measurement-only event tallies (ALASKA_MEASURE=1).
#   ALASKA_ENABLE_CACHE_PROBE       simulated-cache probe on the refcount hot path
#                                   (ALASKA_PROBE=1); characterization builds only.
#   ALASKA_ENABLE_DEFER_RC          deferred (Levanoni-Petrank) increments, applied
#                                   in a batch at the barrier. Needs REFCOUNT.
#   ALASKA_ENABLE_REUSE_CACHE       Perceus-style reuse of freed handles. Needs REFCOUNT.
alaska_switch(ALASKA_ENABLE_REFCOUNT         ON)
alaska_switch(ALASKA_ENABLE_CYCLE_COLLECTION ON)
alaska_switch(ALASKA_ENABLE_ANCHORAGE        ON)
alaska_switch(ALASKA_ENABLE_EVENT_COUNTERS   OFF)
alaska_switch(ALASKA_ENABLE_CACHE_PROBE      OFF)
alaska_switch(ALASKA_ENABLE_DEFER_RC         OFF)
alaska_switch(ALASKA_ENABLE_REUSE_CACHE      OFF)

if(ALASKA_ENABLE_CYCLE_COLLECTION AND NOT ALASKA_ENABLE_REFCOUNT)
  message(FATAL_ERROR "ALASKA_ENABLE_CYCLE_COLLECTION requires ALASKA_ENABLE_REFCOUNT")
endif()
if(ALASKA_ENABLE_DEFER_RC AND NOT ALASKA_ENABLE_REFCOUNT)
  message(FATAL_ERROR "ALASKA_ENABLE_DEFER_RC requires ALASKA_ENABLE_REFCOUNT")
endif()
if(ALASKA_ENABLE_REUSE_CACHE AND NOT ALASKA_ENABLE_REFCOUNT)
  message(FATAL_ERROR "ALASKA_ENABLE_REUSE_CACHE requires ALASKA_ENABLE_REFCOUNT")
endif()

# dev-rc: a switch whose code is not ported yet is built as off (-D<OPT>=0),
# whatever was asked for. Each port task deletes its line below.
function(alaska_unported OPT)
  if(${OPT})
    message(WARNING "${OPT} was requested but is not ported to this runtime yet: building with it off")
  endif()
  get_directory_property(_defs COMPILE_DEFINITIONS)
  list(REMOVE_ITEM _defs "${OPT}=1")
  list(APPEND _defs "${OPT}=0")
  set_directory_properties(PROPERTIES COMPILE_DEFINITIONS "${_defs}")
  set(${OPT} OFF PARENT_SCOPE)
endfunction()
alaska_unported(ALASKA_ENABLE_REFCOUNT)          # dev-rc: unported — ALASKA_ENABLE_REFCOUNT is forced off until Task 7
alaska_unported(ALASKA_ENABLE_CYCLE_COLLECTION)  # dev-rc: unported — ALASKA_ENABLE_CYCLE_COLLECTION is forced off until Task 8
alaska_unported(ALASKA_ENABLE_DEFER_RC)          # dev-rc: unported — ALASKA_ENABLE_DEFER_RC is forced off until Task 9
alaska_unported(ALASKA_ENABLE_REUSE_CACHE)       # dev-rc: unported — ALASKA_ENABLE_REUSE_CACHE is forced off until Task 9
alaska_unported(ALASKA_ENABLE_ANCHORAGE)         # dev-rc: unported — ALASKA_ENABLE_ANCHORAGE is forced off until Task 10
alaska_unported(ALASKA_ENABLE_EVENT_COUNTERS)    # dev-rc: unported — ALASKA_ENABLE_EVENT_COUNTERS is forced off until Task 6
alaska_unported(ALASKA_ENABLE_CACHE_PROBE)       # dev-rc: unported — ALASKA_ENABLE_CACHE_PROBE is forced off until Task 6

# A service config (configs/config.<service>.cmake, picked by the preset via
# -DALASKA_CONFIG=...) may override ALASKA_SIZE_BITS, so its -D is emitted once,
# after the config.
alaska_option_nodef(ALASKA_SIZE_BITS 32)
alaska_option(CMAKE_BUILD_TYPE Release)
alaska_option_nodef(ALASKA_ENABLE_COMPONENTS "compiler;compiler-rts")

if(ALASKA_CONFIG)
  if(NOT EXISTS "${ALASKA_CONFIG}")
    message(FATAL_ERROR "ALASKA_CONFIG does not exist: ${ALASKA_CONFIG}")
  endif()
  message(STATUS "${Purple}CONFIG${ColorReset} ${Green}${ALASKA_CONFIG}${ColorReset}")
  include("${ALASKA_CONFIG}")
endif()
add_compile_definitions(ALASKA_SIZE_BITS=${ALASKA_SIZE_BITS})


alaska_option(ALASKA_REVISION unknown)

set(ALASKA_VERSION 2)


set(CMAKE_C_COMPILER_WORKS 1)
set(CMAKE_CXX_COMPILER_WORKS 1)


# Check if the build type is Release
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
  add_compile_definitions(ALASKA_ENABLE_LOGGING=1)
endif()



list(FIND ALASKA_ENABLE_COMPONENTS "compiler" INDEX)
if (NOT INDEX EQUAL -1)
  message(STATUS "compiler")
endif()


list(FIND ALASKA_ENABLE_COMPONENTS "compiler-rts" INDEX)
if (NOT INDEX EQUAL -1)
  message(STATUS "compiler-rts")
endif()


# -------------------------------------------------------------------------------------------

cmake_minimum_required(VERSION 3.13)
project(Alaska C CXX ASM)


if(CMAKE_C_COMPILER_ID STREQUAL "Clang")
  message(STATUS "Using Clang")
else()
  message(STATUS "Not using Clang. Disabling compilation of the Alaska Compiler because we cannot produce bitcode files with the current compiler")
  set(ALASKA_ENABLE_COMPILER FALSE)
endif()

add_compile_definitions("ALASKA_INSTALL_PREFIX=\"${CMAKE_INSTALL_PREFIX}\"")
add_definitions(-include "${CMAKE_CURRENT_SOURCE_DIR}/runtime/alaska/config.h")

set(CMAKE_INSTALL_LIBDIR ${CMAKE_INSTALL_PREFIX}/lib)
set(CMAKE_INSTALL_BINDIR ${CMAKE_INSTALL_PREFIX}/bin)
set(CMAKE_INSTALL_INCLUDEDIR ${CMAKE_INSTALL_PREFIX}/include)
set(CMAKE_INSTALL_RPATH "${CMAKE_INSTALL_LIBDIR}")
set(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)
# Ensure build-tree binaries use build-tree libraries (not stale installed ones).
set(CMAKE_BUILD_WITH_INSTALL_RPATH FALSE)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++2a -fPIC -g3 -Wno-unknown-warning-option -Wno-covered-switch-default ")
set(CMAKE_INSTALL_MESSAGE LAZY)
set(CMAKE_VERBOSE_MAKEFILE OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake")
include(LLVMIRUtil)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE INTERNAL "")
# https://discourse.nixos.org/t/get-clangd-to-find-standard-headers-in-nix-shell/11268/10
if(CMAKE_EXPORT_COMPILE_COMMANDS)
  set(CMAKE_CXX_STANDARD_INCLUDE_DIRECTORIES ${CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES})
endif(CMAKE_EXPORT_COMPILE_COMMANDS)


find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    set_property(GLOBAL PROPERTY RULE_LAUNCH_COMPILE "${CCACHE_PROGRAM}")
endif()



add_subdirectory(runtime)


if(ALASKA_ENABLE_COMPILER)
  # configure LLVM
  find_package(LLVM 21.1.0 REQUIRED CONFIG)

  set(LLVM_RUNTIME_OUTPUT_INTDIR ${CMAKE_BINARY_DIR}/${CMAKE_CFG_INTDIR}/)
  set(LLVM_LIBRARY_OUTPUT_INTDIR ${CMAKE_BINARY_DIR}/${CMAKE_CFG_INTDIR}/)


  list(APPEND CMAKE_MODULE_PATH "${LLVM_CMAKE_DIR}")
  include(HandleLLVMOptions)
  include(AddLLVM)
  add_subdirectory(compiler)
endif(ALASKA_ENABLE_COMPILER)


# sanity: build and run test/sanity.c with the installed alaska compiler
add_custom_target(sanity
  COMMAND ${CMAKE_INSTALL_PREFIX}/bin/alaska -O3 ${CMAKE_SOURCE_DIR}/test/sanity.c -o ${CMAKE_BINARY_DIR}/sanity
  COMMAND ${CMAKE_INSTALL_PREFIX}/bin/alaska     ${CMAKE_SOURCE_DIR}/test/sanity.c -o ${CMAKE_BINARY_DIR}/sanity
  COMMAND ${CMAKE_BINARY_DIR}/sanity
  COMMENT "Building and running sanity test"
)

# unit: run the compiler unit-test suite via tools/unittest.py
add_custom_target(unit
  COMMAND ${CMAKE_SOURCE_DIR}/tools/unittest.py --prefix ${CMAKE_INSTALL_PREFIX} --llvm ${LLVM_TOOLS_BINARY_DIR}
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
  COMMENT "Running compiler unit tests"
)
