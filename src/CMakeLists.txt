# The daemon needs a per-platform DirectoryTree, console-interrupt and virtual
# filesystem backend. Each has a -windows.cpp and a -linux.cpp; the source name
# is selected by the system name so the set stays in lock-step.
string(TOLOWER "${CMAKE_SYSTEM_NAME}" MAKEBELIEVE_PLATFORM)

# WinFsp backs the Windows virtual filesystem.
if(WIN32)
  cmake_host_system_information(RESULT _winfsp_install_dir
    QUERY WINDOWS_REGISTRY "HKLM/SOFTWARE/WinFsp"
    VALUE InstallDir VIEW 32)
  set(WINFSP_ROOT "${_winfsp_install_dir}"
      CACHE PATH "Root of the WinFsp installation (default: from the registry)")

  # WinFsp names one import library per architecture rather than one common
  # name, so the right one is chosen here instead of searched for.
  if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(WINFSP_ARCH x86)
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|arm64|aarch64)$")
    set(WINFSP_ARCH a64)
  else()
    set(WINFSP_ARCH x64)
  endif()

  find_path(WINFSP_INCLUDE_DIR winfsp/winfsp.h HINTS "${WINFSP_ROOT}/inc")
  find_library(WINFSP_LIBRARY "winfsp-${WINFSP_ARCH}" HINTS "${WINFSP_ROOT}/lib")
  if(NOT WINFSP_INCLUDE_DIR OR NOT WINFSP_LIBRARY)
    message(FATAL_ERROR
      "WinFsp not found. Install it or point -DWINFSP_ROOT at an existing installation.")
  endif()
endif()

# Split from the executable so that tests can link the daemon's guts directly
# rather than driving it through the binary.
add_library(makebelieve_core STATIC
  buildcache.cpp
  buildcoordinator.cpp
  buildpermits.cpp
  builddirectorytree.cpp
  consoleinterrupthandler-${MAKEBELIEVE_PLATFORM}.cpp
  dependencygraph.cpp
  dependencyindex.cpp
  directorytreeutil.cpp
  filesystemutil.cpp
  inmemorydirectorytree.cpp
  iocontext.cpp
  nativehandlepoller-${MAKEBELIEVE_PLATFORM}.cpp
  manifest.cpp
  openedfileutil-${MAKEBELIEVE_PLATFORM}.cpp
  osbuildprocesstracker-${MAKEBELIEVE_PLATFORM}.cpp
  path.cpp
  processinfo-${MAKEBELIEVE_PLATFORM}.cpp
  processutil-${MAKEBELIEVE_PLATFORM}.cpp
  processutil-common.cpp
  realdirectorytree-${MAKEBELIEVE_PLATFORM}.cpp
  shellrunner.cpp
  stringutil.cpp
  tracer.cpp
  unmountchannel-${MAKEBELIEVE_PLATFORM}.cpp
  unmountchannel-common.cpp
  virtualfilesystem-${MAKEBELIEVE_PLATFORM}.cpp
)
target_include_directories(makebelieve_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

target_include_directories(makebelieve_core SYSTEM PUBLIC
  $<$<PLATFORM_ID:Windows>:${WINFSP_INCLUDE_DIR}>
)

# Platform libraries and definitions as generator expressions, in the same
# spirit as the root CMakeLists selecting compiler flags: the Windows pieces
# fold in under PLATFORM_ID and evaluate to nothing elsewhere.
target_link_libraries(makebelieve_core PUBLIC
  Threads::Threads
  STDEXEC::stdexec
  boost_unordered
  $<$<PLATFORM_ID:Windows>:${WINFSP_LIBRARY}>  # FspFileSystemCreate and friends
  $<$<PLATFORM_ID:Windows>:Advapi32>           # SDDL, and FspLoad's registry read
  $<$<PLATFORM_ID:Windows>:Delayimp>           # the delay-load helper below
)

# winfsp-*.dll lives in WinFsp's own install directory, which is not on the
# loader's search path, so a normally-linked binary would fail to start rather
# than report that WinFsp is missing. Delay-loading it defers that to the first
# call, by which time FspLoad() has found and loaded the DLL through the
# registry.
target_link_options(makebelieve_core INTERFACE
  $<$<PLATFORM_ID:Windows>:/DELAYLOAD:winfsp-${WINFSP_ARCH}.dll>
)
# WIN32_LEAN_AND_MEAN trims <windows.h>; NOMINMAX drops its min/max macros,
# which otherwise clash with std::min/std::max. Set here so every TU reaching
# <windows.h> has them before the first include, without repeating the guards.
target_compile_definitions(makebelieve_core PUBLIC
  $<$<PLATFORM_ID:Windows>:UNICODE>
  $<$<PLATFORM_ID:Windows>:_UNICODE>
  $<$<PLATFORM_ID:Windows>:WIN32_LEAN_AND_MEAN>
  $<$<PLATFORM_ID:Windows>:NOMINMAX>
)

# Detours backs the Windows dependency tracer. Linked PRIVATE so its usage
# requirements - notably the raised _WIN32_WINNT detours.h needs - reach core's
# own translation units without leaking onto every test that links core; a
# static lib still forwards the .lib to the final link line.
target_link_libraries(makebelieve_core PRIVATE
  $<$<PLATFORM_ID:Windows>:detours>
  sqlite3
  xxhash
)

# The libfuse3 lookup is a configure-time command, not a value, so it cannot be
# a generator expression and stays behind a plain guard. It backs the Linux
# virtual filesystem and advertises, via pkg-config, both its versioned include
# dir (<fuse.h> lives under fuse3/) and the _FILE_OFFSET_BITS=64 it requires;
# linking the imported target PUBLIC propagates those to every TU sharing
# directorytree.hpp's off_t.
if(NOT WIN32)
  makebelieve_find_fuse3()
  target_link_libraries(makebelieve_core PUBLIC PkgConfig::FUSE3)
  target_compile_definitions(makebelieve_core PRIVATE FUSE_USE_VERSION=35)
endif()

makebelieve_apply_clang_tidy(makebelieve_core)

# The payload DLL makebelieve injects into a build command to trace its file
# reads. Windows-only. It lands beside makebelieve and the test binaries, where
# processutil looks for it at runtime.
if(WIN32)
  # stringutil.cpp is compiled in directly so the hook stays a self-contained
  # payload without pulling in makebelieve_core.
  add_library(makebelievehook SHARED makebelievehook.m.cpp stringutil.cpp)
  target_link_libraries(makebelievehook PRIVATE detours)
  # Required: DetourCreateProcessWithDllEx rewrites the target's import table to
  # reference ordinal #1 of the injected DLL, and the loader rejects the image if
  # nothing is exported there. DetourFinishHelperProcess is a real detours
  # function, so this just forwards to existing code.
  target_link_options(makebelievehook PRIVATE
    "/export:DetourFinishHelperProcess,@1,NONAME"
  )
  target_compile_definitions(makebelievehook PRIVATE UNICODE _UNICODE)
  makebelieve_apply_clang_tidy(makebelievehook)

  # Build the hook whenever core - and any binary linking it - is built, so the
  # DLL is beside the executable at runtime.
  add_dependencies(makebelieve_core makebelievehook)
endif()

add_executable(makebelieve makebelieve.m.cpp)
target_link_libraries(makebelieve PRIVATE makebelieve_core)
target_compile_definitions(makebelieve PRIVATE
  "MAKEBELIEVE_VERSION=\"${MAKEBELIEVE_VERSION}\"")
makebelieve_apply_clang_tidy(makebelieve)

if(BUILD_TESTING)
  # Waits for a filesystem change notification naming a file.
  add_executable(notifyprobe notifyprobe-${MAKEBELIEVE_PLATFORM}.m.cpp)
  makebelieve_apply_clang_tidy(notifyprobe)

  # Disables the <target>_NOT_BUILT placeholder of a test binary not built.
  function(makebelieve_discover_tests target)
    # Listing tests can exceed the default 5 seconds on a busy CI runner.
    gtest_discover_tests(${target} DISCOVERY_TIMEOUT 60 PROPERTIES TIMEOUT 30)
    if(MAKEBELIEVE_SKIP_UNBUILT_TESTS)
      set(skip_file "${CMAKE_CURRENT_BINARY_DIR}/${target}_skip_unbuilt.cmake")
      file(CONFIGURE OUTPUT "${skip_file}" CONTENT
        "set_tests_properties(${target}_NOT_BUILT PROPERTIES DISABLED TRUE)\n")
      set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${skip_file}")
    endif()
  endfunction()

  # Test doubles shared between test files, compiled once.
  add_library(makebelieve_testsupport STATIC testsupport.cpp testsupportutil.cpp)
  target_link_libraries(makebelieve_testsupport PUBLIC makebelieve_core GTest::gtest)

  function(makebelieve_add_test name)
    add_executable(${name}_test ${name}.t.cpp)
    target_link_libraries(${name}_test PRIVATE
      makebelieve_testsupport
      GTest::gtest_main
    )
    makebelieve_discover_tests(${name}_test)
  endfunction()

  makebelieve_add_test(buildcache)
  makebelieve_add_test(buildcoordinator)
  makebelieve_add_test(builddirectorytree)
  makebelieve_add_test(dependencygraph)
  makebelieve_add_test(dependencyindex)
  makebelieve_add_test(filesystemutil)
  makebelieve_add_test(input)
  makebelieve_add_test(manifest)
  makebelieve_add_test(osbuildprocesstracker)
  makebelieve_add_test(path)
  makebelieve_add_test(pathmap)
  makebelieve_add_test(processutil)
  makebelieve_add_test(realdirectorytree)
  makebelieve_add_test(scopeguard)
  makebelieve_add_test(shellrunner)
  makebelieve_add_test(tracer)
  makebelieve_add_test(inmemorydirectorytree)
  makebelieve_add_test(buildqueue)
  makebelieve_add_test(iocontext)
  makebelieve_add_test(linkednode)
  makebelieve_add_test(nativehandlepoller)
  makebelieve_add_test(directorytreeutil)
  makebelieve_add_test(virtualfilesystem)
  makebelieve_add_test(unmountchannel)
  if(WIN32)
    makebelieve_add_test(tracingenvironment)
    # These run commands, which load the hook, so relink them when it changes.
    foreach(name builddirectorytree osbuildprocesstracker processutil shellrunner)
      set_property(TARGET ${name}_test APPEND PROPERTY
        LINK_DEPENDS $<TARGET_FILE:makebelievehook>)
    endforeach()
  endif()

  add_executable(consoleinterrupthandler_test consoleinterrupthandler.t.cpp)
  target_link_libraries(consoleinterrupthandler_test PRIVATE
    makebelieve_core
    GTest::gtest
  )
  makebelieve_discover_tests(consoleinterrupthandler_test)
endif()

if(MAKEBELIEVE_BUILD_BENCHMARKS)
  # Not registered with ctest: a benchmark is run by hand, from an optimized
  # build.
  function(makebelieve_add_benchmark name)
    add_executable(${name}_benchmark ${name}.b.cpp)
    target_link_libraries(${name}_benchmark PRIVATE
      makebelieve_core
      benchmark::benchmark_main
    )
  endfunction()

  makebelieve_add_benchmark(iocontext)
  makebelieve_add_benchmark(outputread)
  makebelieve_add_benchmark(path)
endif()
