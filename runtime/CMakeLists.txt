# add_link_options("-fuse-ld=lld")

set(WARNINGS "-Wall -Werror -Wno-multichar -Wno-unused -Wno-unused-function -Wno-attributes -Wno-unused-command-line-argument ")

# Compile the runtime with some special flags
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -gdwarf-4 ${WARNINGS} ")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -gdwarf-4 ${WARNINGS} -std=c++2a -Wsign-compare -Wno-deprecated -fno-exceptions -Wno-ctad-maybe-unsupported -Wno-reorder -fno-rtti -Wno-invalid-offsetof ")



set(CMAKE_C_FLAGS_DEBUG "-O0")
set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")



set(CMAKE_C_FLAGS_RELEASE "-O3")
set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE}")


set(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)



# Do NOT link libc++ implicitly. This just makes it easier to port to new hardware or embedded environments
list(REMOVE_ITEM CMAKE_CXX_IMPLICIT_LINK_LIBRARIES stdc++)
add_definitions(-D_REENTRANT)



include_directories(
	include/
)

install(FILES include/alaska.h DESTINATION include)


# The alaska library is broken up into two parts: the core, and the runtime.
# The core provides the main structures and functions to manage the alaska state.
# The runtime provides a binding that applications link against.



##########################################################################################
# This defines the core

set(CORE_SOURCES
	core/HandleTable.cpp
	core/Runtime.cpp
	core/Logger.cpp
	core/Heap.cpp
  core/ThreadCache.cpp
	core/SizeClass.cpp
  core/HugeObjectAllocator.cpp
  core/HandleCallees.cpp

  core/HeapPage.cpp
  core/SizedPage.cpp
  core/LocalityPage.cpp
  core/Localizer.cpp
  core/InternalOperators.cpp

  core/Utils.cpp

  # Measurement-only runtime event counters + exit-time dump (storage is always
  # compiled; the increment call sites are gated on ALASKA_ENABLE_EVENT_COUNTERS).
  core/EventCounters.cpp

  # liballoc is a simple, small, malloc implementation that we embed
  # so alaska can temporially allocate objects w/o implementing a non-handle
  # allocator as well
  core/liballoc.c

	# C++ glue stuff, since we don't link against libc++ in the core library.
	core/glue.cpp
)

# The cycle collector (GC) is its own feature, layered on reference counting;
# only build it when cycle collection is enabled.
if(ALASKA_ENABLE_CYCLE_COLLECTION)
  list(APPEND CORE_SOURCES core/CycleCollector.cpp)
endif()



add_library(alaska_core_objects OBJECT ${CORE_SOURCES})
set_property(TARGET alaska_core_objects PROPERTY POSITION_INDEPENDENT_CODE ON)
target_compile_options(alaska_core_objects PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-nostdinc++>)
# target_compile_options(alaska_core_objects PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-nostdlib++ -nostdinc++>)




add_library(alaska_core SHARED $<TARGET_OBJECTS:alaska_core_objects>)
# add_library(alaska_core SHARED ${CORE_SOURCES})


set_target_properties(alaska_core PROPERTIES LINKER_LANGUAGE C)
set_target_properties(alaska_core PROPERTIES SOVERSION ${ALASKA_VERSION})

# Keep the runtime's own global operator new/delete (InternalOperators.cpp)
# local, so libalaska_core does not interpose the application's operator new.
target_link_options(alaska_core PRIVATE
  "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/alaska_core.map")
set_target_properties(alaska_core PROPERTIES
  LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/alaska_core.map")

target_link_libraries(alaska_core dl pthread)




install(
  TARGETS alaska_core
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
  PRIVATE_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})


# A static copy of the above library.
add_library(alaska_core_static STATIC $<TARGET_OBJECTS:alaska_core_objects>)
set_target_properties(alaska_core_static PROPERTIES OUTPUT_NAME "alaska_core")
install(
  TARGETS alaska_core_static
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
  PRIVATE_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})




# The HTLB simulator is only built and installed when the simulator is enabled.
# Guarding it keeps `cmake --install` working when ALASKA_HTLB_SIM is OFF (the
# alaska runtime only links alaska_sim under the same option, see below).
if(ALASKA_HTLB_SIM)
  add_library(alaska_sim SHARED
    sim/HTLB.cpp
    sim/TLB.cpp
    sim/StatisticsManager.cpp
  )
  install(
    TARGETS alaska_sim
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    PRIVATE_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

  install(FILES
    include/alaska/sim/HTLB.hpp
    include/alaska/sim/TLB.hpp
    include/alaska/sim/StatisticsManager.hpp
    DESTINATION include/alaska/sim)
endif(ALASKA_HTLB_SIM)



##########################################################################################
# This defines the runtime that compiled code is linked against
if(NOT ALASKA_CORE_ONLY) # -----------------------------------------------------------------------------------

  find_library(LIBUNWIND_LIBRARIES NAMES unwind )
  message(STATUS "UNWIND: ${LIBUNWIND_LIBRARIES}")

  set(SOURCES
    rt/init.cpp
    rt/halloc.cpp
    rt/compat.c
    rt/barrier.cpp
    rt/liballocs_export.cpp
  )

  # Reference counting runtime (and its cycle-collection entry points) is only
  # compiled into libalaska when the feature is enabled. The concurrent
  # collector's side bitmaps (present/hazard) live alongside it.
  if(ALASKA_ENABLE_REFCOUNT)
    list(APPEND SOURCES rt/refcount.cpp)
    list(APPEND SOURCES rt/gc_bitmaps.cpp)
  endif()


if(ALASKA_HTLB_SIM)
  list(APPEND SOURCES rt/sim.cpp)
endif(ALASKA_HTLB_SIM)

  # libalaska's liballocs allocator: C, so it can include liballocs' headers, which only it sees.
  # The rest of what liballocs.h includes is where liballocs.pc says, in the tree as installed;
  # system includes, so their warnings are not ours.
  if(ALASKA_ENABLE_LIBALLOCS)
    list(APPEND SOURCES rt/liballocs_allocator.c rt/liballocs_halloc.cpp)
    set_source_files_properties(rt/liballocs_allocator.c PROPERTIES
      INCLUDE_DIRECTORIES "${ALASKA_LIBALLOCS_PREFIX}/include"
      COMPILE_OPTIONS "-isystem;${ALASKA_LIBALLOCS_PREFIX}/contrib/libsystrap/contrib/librunt/include;-isystem;${ALASKA_LIBALLOCS_PREFIX}/contrib/libmallochooks/include;-isystem;${ALASKA_LIBALLOCS_PREFIX}/contrib/liballocstool/include")
  endif()

  # The typed free's bitmap of a uniqtype: C, for uniqtype-defs.h; libalaska's, like its
  # free path.
  if(ALASKA_REFCOUNT_FREE STREQUAL "typed")
    list(APPEND SOURCES rt/typed_layout.c)
    set_source_files_properties(rt/typed_layout.c PROPERTIES
      INCLUDE_DIRECTORIES "${ALASKA_LIBALLOCS_PREFIX}/contrib/liballocstool/include")
  endif()

  add_library(alaska SHARED ${SOURCES})
  if(TARGET liballocs-build)
    add_dependencies(alaska liballocs-build)
  endif()

  target_include_directories(alaska PUBLIC include/)
  set_target_properties(alaska PROPERTIES LINKER_LANGUAGE C)
  set_target_properties(alaska PROPERTIES SOVERSION ${ALASKA_VERSION})
  target_link_libraries(alaska alaska_core dl pthread ${LIBUNWIND_LIBRARIES})
  if(ALASKA_ENABLE_LIBALLOCS)
    # liballocs keeps pointers to __alaska_heap_allocator (in its bigallocs, and once found):
    # libalaska must never be unloaded under it.
    target_link_options(alaska PRIVATE "-Wl,-z,nodelete")
  endif()

  # target_compile_options(alaska PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-nostdlib++ -nostdinc++>)
  target_compile_options(alaska PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-nostdinc++>)

if(ALASKA_HTLB_SIM)
   target_link_libraries(alaska alaska_sim)
endif(ALASKA_HTLB_SIM)

  install(
    TARGETS alaska
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    PRIVATE_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})



  function(add_bitcode name)
    cmake_parse_arguments(
      SRC        # prefix of output variables
      ""         # Boolean arguments
      ""         # Single value arguments
      "SOURCES"  # multi value arguments
      ${ARGN}    # arguments of the function to parse, here we take the all original ones
    )

    add_library(${name}_native STATIC ${SRC_SOURCES})

    target_compile_options(${name}_native PRIVATE -O3)
    target_include_directories(${name}_native PUBLIC include/)
    set_target_properties(${name}_native
      PROPERTIES LINKER_LANGUAGE C
      PUBLIC_HEADER "${HEADER_FILES}"
      PRIVATE_HEADER "${PRIVATE_HEADER_FILES}")
    if(ALASKA_ENABLE_COMPILER)
      llvmir_attach_bc_target(
          TARGET  ${name}_bitcodes
          DEPENDS ${name}_native)
      llvmir_attach_link_target(
          TARGET  ${name}
          DEPENDS ${name}_bitcodes
          OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR})

      install(FILES ${CMAKE_CURRENT_BINARY_DIR}/${name}.bc DESTINATION ${CMAKE_INSTALL_LIBDIR})

      set_property(TARGET ${name} PROPERTY EXCLUDE_FROM_ALL OFF)
    endif(ALASKA_ENABLE_COMPILER)
  endfunction(add_bitcode)



  set(SRC_FILES extra/lifetime.c)
  add_library(lifetimemalloc SHARED ${SRC_FILES})
  target_link_libraries(lifetimemalloc dl)

  add_bitcode(alaska_translate SOURCES core/translate.cpp)
  add_bitcode(alaska_compat SOURCES rt/compat.c)
  add_bitcode(alaska_stub SOURCES
      stub/net.c
      stub/dtoa.c
      stub/obstack.c
      stub/stub.c
      stub/memcpy.c
  )


  # Force the whole translate object into libalaska so alaska_translate (and the
  # other translate.cpp entry points) are *exported* runtime symbols rather than
  # on-demand archive members the linker drops when nothing references them. The
  # compiler still lowers/inlines its own inserted alaska_translate calls (via
  # alaska_translate.bc); exposing the symbol additionally lets out-of-band callers
  # (tests, tools, liballocs glue) invoke alaska_translate directly and resolve it
  # at link time against -lalaska.
  #
  # Use raw GNU-ld --whole-archive rather than $<LINK_LIBRARY:WHOLE_ARCHIVE,...>,
  # which requires CMake >= 3.24 (the project's floor is 3.13). Reference the archive
  # by path ($<TARGET_FILE:...>) so the flags stay adjacent to it, and add an explicit
  # build-order dependency since we link the file rather than the target name.
  target_link_libraries(alaska
    -Wl,--whole-archive
    "$<TARGET_FILE:alaska_translate_native>"
    -Wl,--no-whole-archive)
  add_dependencies(alaska alaska_translate_native)

endif(NOT ALASKA_CORE_ONLY) # ---------------------------------------------------------------------------------



if(ALASKA_YUKON)
  add_library(yukon SHARED
    yukon/yukon.cpp
  )

  target_include_directories(yukon PUBLIC include/)
  set_target_properties(yukon PROPERTIES LINKER_LANGUAGE C)
  set_target_properties(yukon PROPERTIES SOVERSION ${ALASKA_VERSION})
  target_link_libraries(yukon alaska_core_static dl pthread ${LIBUNWIND_LIBRARIES})
  target_compile_options(yukon PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-nostdlib++ -nostdinc++>)

  install(
    TARGETS yukon
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    PRIVATE_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})


endif(ALASKA_YUKON)


if (ALASKA_ENABLE_TESTING)

	find_package(GTest)

	IF (${GTest_FOUND})
   MESSAGE(STATUS "Found Google Test.")
	ELSE (${GTest_FOUND})
		MESSAGE(STATUS "Could not locate Google Test - Installing with FetchContent.")
		include(FetchContent)
    include(FetchContent)
		if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.24")
			FetchContent_Declare(
			googletest
			  URL https://github.com/google/googletest/archive/03597a01ee50ed33e9dfd640b249b4be3799d395.zip
			  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
			)
		else()
			FetchContent_Declare(
			googletest
			  URL https://github.com/google/googletest/archive/03597a01ee50ed33e9dfd640b249b4be3799d395.zip
			)
		endif()
		# For Windows: Prevent overriding the parent project's compiler/linker settings
		set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
		set(INSTALL_GTEST OFF)

		FetchContent_MakeAvailable(googletest)
	ENDIF (${GTest_FOUND})



  enable_testing()
  include(GoogleTest)


	add_executable(
		alaska_test
		test/runtime_test.cpp
		test/pagemanager_test.cpp
		test/heap_test.cpp
		test/sizeclass_test.cpp
		test/magazine_test.cpp
		test/threadcache_test.cpp
		test/hugeobject_test.cpp
    test/sizedalloc_test.cpp
    test/object_allocator_test.cpp
    test/exact_size_test.cpp
    # alaska_object_requested_size, which exact_size_test asks
    rt/liballocs_export.cpp
	)

	# The cycle collector test only makes sense when cycle collection is built.
	if(ALASKA_ENABLE_CYCLE_COLLECTION)
		target_sources(alaska_test PRIVATE test/cycle_test.cpp)
	endif()

	# The typed free's bitmap of a uniqtype; the test makes uniqtypes by hand.
	if(ALASKA_REFCOUNT_FREE STREQUAL "typed")
		target_sources(alaska_test PRIVATE test/typed_layout_test.cpp rt/typed_layout.c)
		set_source_files_properties(test/typed_layout_test.cpp rt/typed_layout.c PROPERTIES
			INCLUDE_DIRECTORIES "${ALASKA_LIBALLOCS_PREFIX}/contrib/liballocstool/include")
	endif()

	# The reuse cache is gated on refcount (see ThreadCache); its test needs the same.
	if(ALASKA_ENABLE_REFCOUNT)
		target_sources(alaska_test PRIVATE test/reusecache_test.cpp)
	endif()

	# The handle-table TLB *simulator* tests depend on alaska::sim (rt/sim.cpp,
	# packaged as alaska_sim), which is only compiled when ALASKA_HTLB_SIM is ON.
	# Compiling/linking them unconditionally left alaska_test with undefined
	# references to alaska::sim::HTLB / L1HTLB whenever the simulator was off
	# (the default), breaking `cmake --build`/`--install` of the whole runtime.
	if(ALASKA_HTLB_SIM)
		target_sources(alaska_test PRIVATE
			test/handle_ptr_test.cpp
			test/htlb_sim_test.cpp
			test/locality_page_test.cpp)
	endif()

	target_link_libraries(
		alaska_test
		GTest::gtest_main
    GTest::gmock
		alaska_core_static dl pthread
	)

	if(ALASKA_HTLB_SIM)
		target_link_libraries(alaska_test alaska_sim)
	endif()

	gtest_discover_tests(alaska_test)

endif(ALASKA_ENABLE_TESTING)
