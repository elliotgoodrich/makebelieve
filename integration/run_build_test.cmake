# Black-box test of `makebelieve build`: builds every output once, copying
# each to an output directory - including one whose command reads another
# through the mount, and one in a subdirectory - then exits. Checks that a
# second run builds nothing, as the builds are kept; that a failing build
# fails the run, built once however many read it, while the rest are still
# copied; that directory outputs build at once; that outputs set to
# `%build = requested` are built only for what reads them, and not copied; and
# that an output directory
# that is not empty, or `--output` left out, is refused. Every build appends a
# line to a log of its own outside the source directory - its own, as builds
# run at once and appends to one file can be lost - which is how the test
# counts them.
#
# Expected -D variables:
#   MAKEBELIEVE_EXE   the built makebelieve binary
#   WORK_DIR          scratch directory this script owns exclusively

include("${CMAKE_CURRENT_LIST_DIR}/require_built.cmake")
require_built("${MAKEBELIEVE_EXE}")

set(SRC "${WORK_DIR}/src")
set(BUILD_DIR "${WORK_DIR}/out")
set(LOG "${WORK_DIR}/builds")

# How long one run may take before it counts as a hang.
set(RUN_TIMEOUT 120)

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${SRC}")
file(WRITE "${SRC}/input.txt" "input\n")
file(WRITE "${SRC}/build.cmake" [=[
file(APPEND "${LOG}/${NAME}.log" "${NAME}\n")
file(READ "${IN}" content)
file(WRITE "${OUT}" "${NAME}: ${content}")
]=])

set(MANIFEST
  "@/middle.txt = run cmake -DLOG=${LOG} -DNAME=middle -DIN=input.txt -DOUT=%out -P build.cmake\n"
  "@/sub/top.txt = run cmake -DLOG=${LOG} -DNAME=top -DIN=@/middle.txt -DOUT=%out -P build.cmake\n")
file(WRITE "${SRC}/build.makebelieve" ${MANIFEST})

set(FAILURES "")

# Runs `makebelieve build` from the source directory with the remaining
# arguments, setting `rc` and `error` in the caller.
function(run_build)
  execute_process(COMMAND "${MAKEBELIEVE_EXE}" build ${ARGN}
                  WORKING_DIRECTORY "${SRC}"
                  RESULT_VARIABLE result ERROR_VARIABLE stderr OUTPUT_QUIET
                  TIMEOUT ${RUN_TIMEOUT})
  set(rc "${result}" PARENT_SCOPE)
  set(error "${stderr}" PARENT_SCOPE)
endfunction()

# Fails, naming `stage`, unless `file` beneath `dir` holds `expected`.
function(expect_file stage dir file expected)
  if(NOT EXISTS "${dir}/${file}")
    set(FAILURES "${FAILURES};${stage}: ${file} was not copied" PARENT_SCOPE)
    return()
  endif()
  file(READ "${dir}/${file}" value)
  string(REPLACE "\r\n" "\n" value "${value}")
  if(NOT value STREQUAL "${expected}")
    set(FAILURES
        "${FAILURES};${stage}: ${file} held '${value}', expected '${expected}'"
        PARENT_SCOPE)
  endif()
endfunction()

# Fails, naming `stage`, unless the builds so far are the list `expected`, in
# any order, as outputs are copied - and so built - several at once.
function(expect_builds stage expected)
  set(builds "")
  file(GLOB logs "${LOG}/*.log")
  foreach(log IN LISTS logs)
    file(STRINGS "${log}" lines)
    list(APPEND builds ${lines})
  endforeach()
  list(SORT builds)
  list(SORT expected)
  if(NOT builds STREQUAL expected)
    set(FAILURES
        "${FAILURES};${stage}: builds were '${builds}', expected '${expected}'"
        PARENT_SCOPE)
  endif()
endfunction()

# The first run builds both, and copies them out.
run_build("${BUILD_DIR}" --output "${WORK_DIR}/first")
if(NOT rc EQUAL 0)
  list(APPEND FAILURES "first run failed (${rc}): ${error}")
endif()
expect_file("first run" "${WORK_DIR}/first" middle.txt "middle: input\n")
expect_file("first run" "${WORK_DIR}/first" sub/top.txt "top: middle: input\n")
expect_builds("first run" "middle;top")
if(EXISTS "${BUILD_DIR}/mount")
  list(APPEND FAILURES "first run left its mountpoint behind")
endif()

# The next run, with options after the directory, builds nothing.
run_build("${BUILD_DIR}" "--output=${WORK_DIR}/second" -j 1)
if(NOT rc EQUAL 0)
  list(APPEND FAILURES "second run failed (${rc}): ${error}")
endif()
expect_file("second run" "${WORK_DIR}/second" sub/top.txt "top: middle: input\n")
expect_builds("second run" "middle;top")

# An output directory with something in it is refused.
run_build("${BUILD_DIR}" --output "${WORK_DIR}/first")
if(rc EQUAL 0)
  list(APPEND FAILURES "a run into a directory that is not empty succeeded")
endif()

# As is one inside the source directory.
run_build("${BUILD_DIR}" --output "${SRC}/dist")
if(rc EQUAL 0 OR EXISTS "${SRC}/dist")
  list(APPEND FAILURES "a run into the source directory was not refused")
endif()

# And leaving out --output is a usage error.
run_build("${BUILD_DIR}")
if(rc EQUAL 0 OR NOT error MATCHES "usage:")
  list(APPEND FAILURES "a run without --output was not a usage error: ${error}")
endif()

# A failing build fails the run, naming it, but the rest are still copied -
# and it is built once, not again when its own copy, a copy of it, or a
# command reading it opens it. One at a time, so each of those opens it after
# it failed, rather than joining its build.
file(WRITE "${SRC}/build.makebelieve" ${MANIFEST}
  "@/broken.txt = run cmake -DLOG=${LOG} -DNAME=broken -DIN=missing.txt -DOUT=%out -P build.cmake\n"
  "@/broken-copy.txt = copy @/broken.txt\n"
  "@/broken-reader.txt = run cmake -DLOG=${LOG} -DNAME=broken-reader -DIN=@/broken.txt -DOUT=%out -P build.cmake\n")
run_build("${BUILD_DIR}" --output "${WORK_DIR}/failing" -j 1)
if(rc EQUAL 0)
  list(APPEND FAILURES "a run with a failing build succeeded")
endif()
if(NOT error MATCHES "@/broken.txt")
  list(APPEND FAILURES "a failing build was not named: ${error}")
endif()
expect_file("failing build" "${WORK_DIR}/failing" sub/top.txt "top: middle: input\n")
expect_builds("failing build" "middle;top;broken;broken-reader")

# Directory outputs build at once, up to -j, though nothing inside one can be
# listed until it is built: each of these waits for the other to start, and
# gives up after a while, so they fail if built one after the other.
set(MARKS "${WORK_DIR}/marks")
file(MAKE_DIRECTORY "${MARKS}")
file(WRITE "${SRC}/meet.cmake" [=[
file(WRITE "${MARKS}/${NAME}" "")
foreach(attempt RANGE 1 400)
  if(EXISTS "${MARKS}/${OTHER}")
    file(WRITE "${OUT}/file.txt" "${NAME}\n")
    return()
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 0.05)
endforeach()
message(FATAL_ERROR "${NAME} never met ${OTHER}")
]=])
file(WRITE "${SRC}/build.makebelieve"
  "@/left/** = run cmake -DMARKS=${MARKS} -DNAME=left -DOTHER=right -DOUT=%out -P meet.cmake\n"
  "@/right/** = run cmake -DMARKS=${MARKS} -DNAME=right -DOTHER=left -DOUT=%out -P meet.cmake\n")
run_build("${BUILD_DIR}" --output "${WORK_DIR}/directories" -j 2)
if(NOT rc EQUAL 0)
  list(APPEND FAILURES "directory outputs did not build at once (${rc}): ${error}")
endif()
expect_file("directory outputs" "${WORK_DIR}/directories" left/file.txt "left\n")
expect_file("directory outputs" "${WORK_DIR}/directories" right/file.txt "right\n")

# An output set to `%build = requested` is built only if another reads it, and
# is copied in neither case - nor is a directory holding nothing else.
file(REMOVE_RECURSE "${LOG}")
file(MAKE_DIRECTORY "${LOG}")
file(WRITE "${SRC}/build.makebelieve"
  "!log = run cmake -DLOG=${LOG} -DNAME=$name -DIN=%in -DOUT=%out -P build.cmake\n"
  "    %build = requested\n"
  "@/requested/deep/read.txt = !log input.txt\n"
  "    name = read\n"
  "@/requested/unread.txt = !log input.txt\n"
  "    name = unread\n"
  "@/requested/dir/** = run cmake -DLOG=${LOG} -DNAME=dir -DIN=input.txt -DOUT=%out/file.txt -P build.cmake\n"
  "    %build = requested\n"
  "@/eager.txt = !log @/requested/deep/read.txt\n"
  "    name = eager\n"
  "    %build = default\n")
run_build("${BUILD_DIR}" --output "${WORK_DIR}/requested")
if(NOT rc EQUAL 0)
  list(APPEND FAILURES "a run with requested-only outputs failed (${rc}): ${error}")
endif()
expect_file("requested-only outputs" "${WORK_DIR}/requested" eager.txt "eager: read: input\n")
expect_builds("requested-only outputs" "read;eager")
if(EXISTS "${WORK_DIR}/requested/requested")
  list(APPEND FAILURES "requested-only outputs, or their directories, were copied")
endif()

if(FAILURES)
  list(REMOVE_ITEM FAILURES "")
  string(JOIN "\n  - " joined ${FAILURES})
  message(FATAL_ERROR "makebelieve build test failed:\n  - ${joined}")
endif()
message(STATUS "makebelieve build test passed")
