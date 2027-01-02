# 3.25 is the floor for standard 23: cxx_std_23 arrived in 3.20, and mapping it
# to MSVC's /std:c++latest (MSVC ships no stable /std:c++23) is reliable from
# 3.25 on.
cmake_minimum_required(VERSION 3.25)

set(MAKEBELIEVE_VERSION "0.0.0" CACHE STRING
  "Version being built: X.Y.Z or X.Y.Z-suffix, with or without a leading v")
string(REGEX REPLACE "^v" "" MAKEBELIEVE_VERSION "${MAKEBELIEVE_VERSION}")
if(NOT MAKEBELIEVE_VERSION MATCHES "^([0-9]+\\.[0-9]+\\.[0-9]+)(-[0-9A-Za-z.-]+)?$")
  message(FATAL_ERROR "MAKEBELIEVE_VERSION [${MAKEBELIEVE_VERSION}] is not a version")
endif()

# C only for SQLite, which ships as one C source file.
project(makebelieve
  VERSION "${CMAKE_MATCH_1}"
  DESCRIPTION "A demand-driven build system exposed as a filesystem"
  HOMEPAGE_URL "https://github.com/elliotgoodrich/makebelieve"
  LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Link the CRT statically, as a machine makebelieve is installed on may not have
# its DLLs. Shipping them beside the binaries would not do, as makebelievehook
# is loaded into other programs, which look for DLLs in their own directories.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Unused; makes a compiler update change every compile command for trimja.
string(MAKE_C_IDENTIFIER "${CMAKE_CXX_COMPILER_ID}_${CMAKE_CXX_COMPILER_VERSION}" _toolchain)
add_compile_definitions("TRIMJA_TOOLCHAIN=${_toolchain}")

option(ENABLE_CLANG_TIDY "Enable clang-tidy static analysis" OFF)
if(ENABLE_CLANG_TIDY)
  find_program(CLANG_TIDY_EXE NAMES "clang-tidy")
  if(NOT CLANG_TIDY_EXE)
    message(WARNING "clang-tidy not found. Static analysis will be skipped.")
  else()
    # Like TRIMJA_TOOLCHAIN, for .clang-tidy edits and clang-tidy updates.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS .clang-tidy)
    file(READ .clang-tidy _tidy_config)
    execute_process(COMMAND "${CLANG_TIDY_EXE}" --version
      OUTPUT_VARIABLE _tidy_version COMMAND_ERROR_IS_FATAL ANY)
    string(SHA256 _tidy_hash "${_tidy_version}${_tidy_config}")
    string(SUBSTRING "${_tidy_hash}" 0 12 _tidy_hash)
  endif()
endif()

find_package(Threads REQUIRED)

include(FetchContent)

# Fetch different versions into different directories to trigger trimja correctly.
function(makebelieve_fetch name)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "" "URL;URL_HASH" "")
  if(NOT ARG_URL OR NOT ARG_URL_HASH MATCHES "^[A-Za-z0-9_]+=([0-9a-fA-F]+)$")
    message(FATAL_ERROR "makebelieve_fetch(${name}) needs URL and URL_HASH")
  endif()
  string(SUBSTRING "${CMAKE_MATCH_1}" 0 12 _digest)
  FetchContent_Declare(${name}
    URL "${ARG_URL}"
    URL_HASH "${ARG_URL_HASH}"
    SOURCE_DIR "${FETCHCONTENT_BASE_DIR}/${name}-${_digest}"
    ${ARG_UNPARSED_ARGUMENTS}
  )
endfunction()

makebelieve_fetch(
  stdexec
  URL https://github.com/NVIDIA/stdexec/archive/042782fe6927a0754f812ce9a1e9cf924a742927.tar.gz
  URL_HASH SHA256=cac322f746a8752b44ad79dd314c23c4179920749afc0470f476cd937701c3df
  # A missing directory, so stdexec is only downloaded and its CMakeLists never runs, see https://cmake.org/cmake/help/latest/module/FetchContent.html#populating-content-without-adding-it-to-the-build
  SOURCE_SUBDIR do-not-configure
)
FetchContent_MakeAvailable(stdexec)
add_library(stdexec INTERFACE)
add_library(STDEXEC::stdexec ALIAS stdexec)
target_include_directories(stdexec SYSTEM INTERFACE "${stdexec_SOURCE_DIR}/include")
target_link_libraries(stdexec INTERFACE Threads::Threads)
# The MSVC conformance flags stdexec's own target sets (/Zc:preprocessor is
# already on for everything, below).
target_compile_options(stdexec INTERFACE
  $<$<CXX_COMPILER_ID:MSVC>:/Zc:__cplusplus>
  $<$<CXX_COMPILER_ID:MSVC>:/Zc:externConstexpr>
  $<$<CXX_COMPILER_ID:MSVC>:/bigobj>
  # stdexec marks its coroutine resume/destroy helpers __forceinline, and
  # optimised builds report each one MSVC declines to inline (C4714). It is a
  # code-generation warning, so the SYSTEM include above doesn't silence it.
  $<$<CXX_COMPILER_ID:MSVC>:/wd4714>
)

# SQLite, as its single-file amalgamation, holds the build cache's records.
# Declared before the warning and sanitizer flags below, so it gets neither: it
# is not our code, and an uninstrumented C object links into an instrumented
# binary whichever compiler built it.
makebelieve_fetch(
  sqlite3
  URL https://www.sqlite.org/2024/sqlite-amalgamation-3460100.zip
  URL_HASH SHA256=77823cb110929c2bcb0f5d48e4833b5c59a8a6e40cdea3936b99e199dbbe5784
)
FetchContent_MakeAvailable(sqlite3)
add_library(sqlite3 STATIC "${sqlite3_SOURCE_DIR}/sqlite3.c")
target_include_directories(sqlite3 SYSTEM INTERFACE "${sqlite3_SOURCE_DIR}")
target_compile_definitions(sqlite3 PRIVATE
  SQLITE_DQS=0
  SQLITE_DEFAULT_MEMSTATUS=0
  SQLITE_OMIT_DEPRECATED
  SQLITE_OMIT_LOAD_EXTENSION
)
target_compile_options(sqlite3 PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/W0,-w>)
target_link_libraries(sqlite3 INTERFACE Threads::Threads)

# xxHash names the build cache's stored outputs by their content. Header-only;
# only its header is used, so its CMakeLists never runs.
makebelieve_fetch(
  xxhash
  URL https://github.com/Cyan4973/xxHash/archive/refs/tags/v0.8.2.tar.gz
  URL_HASH SHA256=baee0c6afd4f03165de7a4e67988d16f0f2b257b51d0e3cb91909302a26a79c4
  SOURCE_SUBDIR do-not-configure
)
FetchContent_MakeAvailable(xxhash)
add_library(xxhash INTERFACE)
target_include_directories(xxhash SYSTEM INTERFACE "${xxhash_SOURCE_DIR}")

# Standalone Boost.Unordered provides the flat containers in one header.
makebelieve_fetch(
  boost_unordered
  URL https://codeload.github.com/MikePopoloski/boost_unordered/tar.gz/0c35831302a5730052582de15b31a71c2c52f1e4
  URL_HASH SHA256=be415a4dd69dfc993dffee4263fbeb95ecbaf6455e410248eb957e99ae5a8a37
  SOURCE_SUBDIR do-not-configure
)
FetchContent_MakeAvailable(boost_unordered)
add_library(boost_unordered INTERFACE)
target_include_directories(boost_unordered SYSTEM INTERFACE "${boost_unordered_SOURCE_DIR}")

enable_testing()

option(BUILD_TESTING "Build the tests." ON)
option(MAKEBELIEVE_SKIP_UNBUILT_TESTS "Skip unit tests whose binary wasn't built." OFF)
if(BUILD_TESTING)
  makebelieve_fetch(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
    URL_HASH SHA256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c
  )
  # Stops GoogleTest picking a CRT itself, so that it links the one chosen by
  # CMAKE_MSVC_RUNTIME_LIBRARY above. Mixing two is a hard link error on MSVC.
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  # Nothing uses GoogleMock, and building it compiles gtest-all.cc twice more.
  set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
  include(GoogleTest)
endif()

# Off by default, so that ordinary builds and CI neither download nor build
# Google Benchmark. Measure with a Release or RelWithDebInfo build: Debug
# builds here turn on the sanitizers too.
option(MAKEBELIEVE_BUILD_BENCHMARKS "Build the benchmarks." OFF)
if(MAKEBELIEVE_BUILD_BENCHMARKS)
  makebelieve_fetch(
    benchmark
    URL https://github.com/google/benchmark/archive/refs/tags/v1.9.1.tar.gz
    URL_HASH SHA256=32131c08ee31eeff2c8968d7e874f3cb648034377dfc32a4c377fa8796d84981
  )
  # Its own tests, and the GoogleTest-based ones, are not ours to run.
  set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(benchmark)
  # As for GoogleTest above, link the CRT this project builds with. Benchmark
  # has no switch like gtest_force_shared_crt, so its targets are pinned to it
  # directly.
  set_property(TARGET benchmark benchmark_main PROPERTY
    MSVC_RUNTIME_LIBRARY "${CMAKE_MSVC_RUNTIME_LIBRARY}")
endif()

set(CMAKE_COMPILE_WARNING_AS_ERROR ON)

add_compile_options(
  $<$<CXX_COMPILER_ID:MSVC>:/W4>
  $<$<CXX_COMPILER_ID:MSVC>:/utf-8>
  # MSVC's traditional preprocessor does not implement __VA_OPT__, which the
  # tracing macros are built on.
  $<$<CXX_COMPILER_ID:MSVC>:/Zc:preprocessor>
  $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall>
  $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wextra>
  $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wno-missing-field-initializers>
)

# MSBuild's /m (from `cmake --build --parallel`) only builds whole projects in
# parallel; /MP is what compiles a project's own sources concurrently. Ninja
# hands cl one source at a time, so it needs neither.
if(CMAKE_GENERATOR MATCHES "^Visual Studio")
  add_compile_options($<$<CXX_COMPILER_ID:MSVC>:/MP>)
endif()

# ASan/UBSan flags below are GCC/Clang syntax; skip on MSVC for now rather
# than wiring up MSVC's separate (and UBSan-less) /fsanitize=address. CONFIG
# (not CMAKE_BUILD_TYPE) is required here since Debug/Release is chosen at
# build time, not configure time, on multi-config generators like the
# Visual Studio one used on Windows.
set(ENABLE_SANITIZERS $<AND:$<CONFIG:Debug>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>)
add_compile_options($<${ENABLE_SANITIZERS}:-fsanitize=address,undefined>)
add_link_options(
  $<${ENABLE_SANITIZERS}:-fsanitize=address,undefined>
  $<${ENABLE_SANITIZERS}:-fno-omit-frame-pointer>
)

# Applied per-target by each experiment via this helper, not the global
# CMAKE_CXX_CLANG_TIDY variable, so it can't leak into fetched third-party
# sources once any experiment starts pulling those in.
function(makebelieve_apply_clang_tidy target)
  if(ENABLE_CLANG_TIDY AND CLANG_TIDY_EXE)
    set_target_properties(${target} PROPERTIES CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
    target_compile_definitions(${target} PRIVATE "TRIMJA_CLANG_TIDY=${_tidy_hash}")
    set_property(GLOBAL APPEND PROPERTY MAKEBELIEVE_TIDY_OBJECTS
      "$<TARGET_OBJECTS:${target}>")
  endif()
endfunction()

# Skips TESTS whose scripts exit 77 or print "NOT BUILT:" for a missing binary.
# The stamp makes trimja build all of TARGETS when any TARGETS or FILES change.
function(makebelieve_skip_if_not_built name)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "TESTS;TARGETS;FILES")
  if(NOT MAKEBELIEVE_SKIP_UNBUILT_TESTS)
    return()
  endif()
  set_tests_properties(${ARG_TESTS} PROPERTIES SKIP_RETURN_CODE 77)
  foreach(test IN LISTS ARG_TESTS)
    set_property(TEST ${test} APPEND PROPERTY SKIP_REGULAR_EXPRESSION "NOT BUILT: ")
  endforeach()
  set(stamp "${CMAKE_CURRENT_BINARY_DIR}/${name}.stamp")
  add_custom_command(OUTPUT "${stamp}"
    COMMAND "${CMAKE_COMMAND}" -E touch "${stamp}"
    DEPENDS ${ARG_TARGETS} ${ARG_FILES}
    VERBATIM)
  add_custom_target(${name}_inputs ALL DEPENDS "${stamp}")
endfunction()

# Sets VAR to where TARGET's executable is built, for passing to a test that
# makebelieve_skip_if_not_built skips. CMake 4.5 makes ctest refuse to start a
# test whose command names a target that wasn't built, before its script can
# skip, so with MAKEBELIEVE_SKIP_UNBUILT_TESTS the path is spelled out rather
# than given as $<TARGET_FILE:...>.
function(makebelieve_test_path var target)
  if(NOT MAKEBELIEVE_SKIP_UNBUILT_TESTS)
    set(${var} "$<TARGET_FILE:${target}>" PARENT_SCOPE)
    return()
  endif()
  foreach(property RUNTIME_OUTPUT_DIRECTORY OUTPUT_NAME SUFFIX)
    get_target_property(value ${target} ${property})
    if(value)
      message(FATAL_ERROR
        "makebelieve_test_path(${target}) can't follow its ${property}")
    endif()
  endforeach()
  get_target_property(directory ${target} BINARY_DIR)
  get_property(multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
  if(multi_config)
    string(APPEND directory "/$<CONFIG>")
  endif()
  set(${var} "${directory}/${target}${CMAKE_EXECUTABLE_SUFFIX}" PARENT_SCOPE)
endfunction()

# Like TRIMJA_TOOLCHAIN, for libfuse3 updates.
function(makebelieve_find_fuse3)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(FUSE3 REQUIRED IMPORTED_TARGET fuse3)
  set_property(TARGET PkgConfig::FUSE3 APPEND PROPERTY
    INTERFACE_COMPILE_DEFINITIONS "TRIMJA_FUSE3_VERSION=${FUSE3_VERSION}")
endfunction()

# Vendored Detours, as one shared static-library target (Windows-only). Added
# before src so makebelieve_core - which injects a Detours-built hook DLL to
# trace a build command's file reads - and the experiments below are all
# downstream of a single detours target rather than each rebuilding it.
if(WIN32)
  add_subdirectory(thirdparty/detours)
endif()

add_subdirectory(src)
add_subdirectory(packaging)

if(BUILD_TESTING)
  # Add experiments
  add_subdirectory(experiments/FUSE)
  add_subdirectory(experiments/FUSE_tracing)
  add_subdirectory(experiments/ProjFS)
  add_subdirectory(experiments/ETW_tracing)
  add_subdirectory(experiments/detours_tracing)

  makebelieve_test_path(makebelieve_path makebelieve)
  makebelieve_test_path(notifyprobe_path notifyprobe)
  # End integration test
  add_test(NAME makebelieve_integration
    COMMAND "${CMAKE_COMMAND}"
      "-DMAKEBELIEVE_EXE=${makebelieve_path}"
      "-DNOTIFY_PROBE_EXE=${notifyprobe_path}"
      "-DFIXTURE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/integration/fixture"
      "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/integration/work"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/integration/run_integration_test.cmake")
  set_tests_properties(makebelieve_integration PROPERTIES
    SKIP_REGULAR_EXPRESSION "SKIP:"
    TIMEOUT 90)

  # Builds that open each other's outputs through the mount
  add_test(NAME makebelieve_dependencies
    COMMAND "${CMAKE_COMMAND}"
      "-DMAKEBELIEVE_EXE=${makebelieve_path}"
      "-DFIXTURE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/integration/dependencies"
      "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/integration/dependencies-work"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/integration/run_dependency_test.cmake")
  set_tests_properties(makebelieve_dependencies PROPERTIES TIMEOUT 300)
  add_test(NAME makebelieve_dependencies_jobs_after_mountpoint
    COMMAND "${CMAKE_COMMAND}"
      "-DMAKEBELIEVE_EXE=${makebelieve_path}"
      "-DFIXTURE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/integration/dependencies"
      "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/integration/dependencies-jobs-after-work"
      -DJOBS_AFTER_MOUNTPOINT=ON
      -P "${CMAKE_CURRENT_SOURCE_DIR}/integration/run_dependency_test.cmake")
  set_tests_properties(makebelieve_dependencies_jobs_after_mountpoint PROPERTIES TIMEOUT 300)
  add_test(NAME makebelieve_dependencies_build_all
    COMMAND "${CMAKE_COMMAND}"
      "-DMAKEBELIEVE_EXE=${makebelieve_path}"
      "-DFIXTURE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/integration/dependencies"
      "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/integration/dependencies-build-all-work"
      -DBUILD_ALL=ON
      -P "${CMAKE_CURRENT_SOURCE_DIR}/integration/run_dependency_test.cmake")
  set_tests_properties(makebelieve_dependencies_build_all PROPERTIES TIMEOUT 300)

  # Builds kept from one run to the next
  add_test(NAME makebelieve_resume
    COMMAND "${CMAKE_COMMAND}"
      "-DMAKEBELIEVE_EXE=${makebelieve_path}"
      "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/integration/resume-work"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/integration/run_resume_test.cmake")
  set_tests_properties(makebelieve_resume PROPERTIES TIMEOUT 300)

  # Every output built once and copied out, without staying mounted
  add_test(NAME makebelieve_build
    COMMAND "${CMAKE_COMMAND}"
      "-DMAKEBELIEVE_EXE=${makebelieve_path}"
      "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/integration/build-work"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/integration/run_build_test.cmake")
  set_tests_properties(makebelieve_build PROPERTIES TIMEOUT 600)

  # Why builds fail, told without watching the mount
  add_test(NAME makebelieve_status
    COMMAND "${CMAKE_COMMAND}"
      "-DMAKEBELIEVE_EXE=${makebelieve_path}"
      "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/integration/status-work"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/integration/run_status_test.cmake")
  set_tests_properties(makebelieve_status PROPERTIES TIMEOUT 300)

  # Outputs run as programs rather than read
  add_executable(makebelieve_hello integration/executable/hello.m.cpp)
  makebelieve_apply_clang_tidy(makebelieve_hello)
  makebelieve_test_path(makebelieve_hello_path makebelieve_hello)
  add_test(NAME makebelieve_executable
    COMMAND "${CMAKE_COMMAND}"
      "-DMAKEBELIEVE_EXE=${makebelieve_path}"
      "-DHELLO_EXE=${makebelieve_hello_path}"
      "-DREPLACEMENT_EXE=${CMAKE_COMMAND}"
      "-DFIXTURE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/integration/executable"
      "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/integration/executable-work"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/integration/run_executable_test.cmake")
  set_tests_properties(makebelieve_executable PROPERTIES TIMEOUT 300)

  set(integration_targets makebelieve notifyprobe makebelieve_hello)
  if(WIN32)
    list(APPEND integration_targets makebelievehook)
  endif()
  file(GLOB_RECURSE integration_files "${CMAKE_CURRENT_SOURCE_DIR}/integration/*")
  makebelieve_skip_if_not_built(integration
    TESTS
      makebelieve_integration
      makebelieve_dependencies
      makebelieve_dependencies_jobs_after_mountpoint
      makebelieve_dependencies_build_all
      makebelieve_resume
      makebelieve_build
      makebelieve_status
      makebelieve_executable
    TARGETS ${integration_targets}
    FILES ${integration_files})
endif()

# Lints without linking: a link needs every object of the libraries it uses, so
# trimja would keep them all when any one changes.
if(ENABLE_CLANG_TIDY AND CLANG_TIDY_EXE)
  get_property(_tidy_objects GLOBAL PROPERTY MAKEBELIEVE_TIDY_OBJECTS)
  add_custom_target(clang_tidy DEPENDS ${_tidy_objects})
endif()
