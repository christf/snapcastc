cmake_minimum_required(VERSION 3.31)
option(WITH_FUZZING "Build libFuzzer harnesses (requires clang)" OFF)
option(WITH_MSAN "Enable MemorySanitizer (requires clang)" OFF)
option(WITH_COVERAGE "Enable clang source-based coverage instrumentation" OFF)
if(WITH_FUZZING OR WITH_MSAN OR WITH_COVERAGE)
	set(CMAKE_C_COMPILER clang)
endif()
project(snapcast C)

if((WITH_FUZZING OR WITH_MSAN OR WITH_COVERAGE) AND NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
	message(FATAL_ERROR "WITH_FUZZING, WITH_MSAN and WITH_COVERAGE require clang; reconfigure with -DCMAKE_C_COMPILER=clang or disable them")
endif()

option(WITH_ASAN "Enable ASAN (address sanitizer)" OFF)
option(WITH_STRICT_WARNINGS "Compile with strict warnings as errors" ON)
option(WITH_HARDENING "Enable compiler and linker hardening flags" ON)

find_path(JSON_C_INCLUDE_DIR NAMES json-c/json.h HINTS ${_JSON_C_INCLUDE_DIRS})
find_library(JSON_C_LIBRARIES NAMES json-c HINTS ${_JSON_C_LIBRARY_DIRS})

set(JSON_C_CFLAGS_OTHER "${_JSON_C_CFLAGS_OTHER}" CACHE STRING "Additional compiler flags for json-c")
set(JSON_C_LDFLAGS_OTHER "${_JSON_C_LDFLAGS_OTHER}" CACHE STRING "Additional linker flags for json-c")
find_package(ALSA REQUIRED)

find_library(FLAC_LIBRARIES NAMES FLAC)
if(NOT FLAC_LIBRARIES)
	message(FATAL_ERROR "libFLAC not found - install libflac-dev")
endif()

link_libraries (m)
link_libraries (soxr)
link_libraries (opus)
link_libraries (rubberband)
link_libraries (${FLAC_LIBRARIES})

if (ALSA_FOUND)
	include_directories(${ALSA_INCLUDE_DIRS})
endif(ALSA_FOUND)

# find_package_handle_standard_args(JSON_C REQUIRED_VARS JSON_C_LIBRARIES JSON_C_INCLUDE_DIR)
# mark_as_advanced(JSON_C_INCLUDE_DIR JSON_C_LIBRARIES JSON_C_CFLAGS_OTHER JSON_C_LDFLAGS_OTHER)


if (WITH_ASAN AND WITH_MSAN)
	message(FATAL_ERROR "WITH_ASAN and WITH_MSAN are mutually exclusive")
endif ()

if (WITH_STRICT_WARNINGS)
	add_compile_options(-Wall -Wextra -Wformat=2 -Wno-format-nonliteral -Wstrict-prototypes -Wsign-compare -Wtype-limits
		-Wimplicit-fallthrough -Wreturn-type -Wunused-variable -Wunused-parameter -Wundef -Werror)
endif (WITH_STRICT_WARNINGS)

if (WITH_HARDENING AND NOT WITH_ASAN AND NOT WITH_MSAN AND NOT WITH_FUZZING)
	add_compile_options(-fstack-protector-strong -fstack-clash-protection -fPIE)
	add_link_options(-pie -Wl,-z,relro,-z,now,-z,noexecstack)
	# dpkg-buildflags (deb builds) inject -D_FORTIFY_SOURCE via CFLAGS; a second
	# definition is a redefinition error under -Werror
	if (NOT CMAKE_BUILD_TYPE STREQUAL "Debug" AND NOT CMAKE_C_FLAGS MATCHES "_FORTIFY_SOURCE")
		add_compile_definitions(_FORTIFY_SOURCE=3)
	endif ()
endif (WITH_HARDENING AND NOT WITH_ASAN AND NOT WITH_MSAN AND NOT WITH_FUZZING)

if (WITH_ASAN)
	add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
	add_link_options(-fsanitize=address)
endif (WITH_ASAN)

if (WITH_MSAN)
	add_compile_definitions(FUZZ_MSAN=1)
	add_compile_options(-fsanitize=memory -fsanitize-memory-track-origins=2 -fno-omit-frame-pointer -g)
	add_link_options(-fsanitize=memory)
endif (WITH_MSAN)

if (WITH_FUZZING)
	if (WITH_MSAN)
		set(FUZZ_SANITIZERS "fuzzer,memory,undefined")
		set(FUZZ_ENGINE_SANITIZERS "memory,undefined")
	else ()
		set(FUZZ_SANITIZERS "fuzzer,address,undefined")
		set(FUZZ_ENGINE_SANITIZERS "address,undefined")
	endif ()
	add_compile_options(-fsanitize=fuzzer-no-link,${FUZZ_ENGINE_SANITIZERS} -fno-omit-frame-pointer -g)
	add_link_options(-fsanitize=${FUZZ_ENGINE_SANITIZERS})
endif (WITH_FUZZING)

if (WITH_COVERAGE)
	add_compile_options(-fprofile-instr-generate -fcoverage-mapping)
	add_link_options(-fprofile-instr-generate -fcoverage-mapping)
endif (WITH_COVERAGE)

set(CMAKE_MODULE_PATH ${snapcastc_SOURCE_DIR})

add_subdirectory(src)
if (WITH_FUZZING)
	add_subdirectory(fuzz)
endif (WITH_FUZZING)
