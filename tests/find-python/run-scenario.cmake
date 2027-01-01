# Checks which Python the build takes, with stand-ins for Python: small shell scripts that give one answer, whatever they are asked. Run by
# CTest on Linux and macOS (see tests/CMakeLists.txt). Most scenarios configure the project in this folder, which calls bayan_find_python()
# (cmake/BayanPython.cmake), with the folders one/ and two/ alone on PATH; "setup_script" runs scripts/dev-setup.sh, which makes the Python
# that comes first there. Each stand-in writes its name and its arguments into starts.txt when it is started, so that a scenario also shows
# that no other Python ran, and none of them with a program of CMake's.

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}/one" "${WORK_DIR}/two")

# Makes the stand-in <name>, which prints <answer> and ends with the exit code <code>.
function(stand_in name answer code)
  file(WRITE "${WORK_DIR}/${name}" "#!/bin/sh\necho \"${name} $*\" >>'${WORK_DIR}/starts.txt'\necho '${answer}'\nexit ${code}\n")
  file(CHMOD "${WORK_DIR}/${name}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
endfunction()

# Runs the command that follows <starts> and checks that it ends as <outcome> says ("succeeds" or "fails"), that it prints <text>, line breaks
# aside, and that it starts exactly the stand-ins in <starts>.
function(expect outcome text starts)
  file(WRITE "${WORK_DIR}/starts.txt" "")
  execute_process(COMMAND ${ARGN} RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
  message("${output}")
  if(result EQUAL 0)
    set(actual "succeeds")
  else()
    set(actual "fails")
  endif()
  if(NOT actual STREQUAL outcome)
    message(FATAL_ERROR "The command ${actual}, but it should not.")
  endif()
  string(REGEX REPLACE "[ \n]+" " " output "${output}")
  string(FIND "${output}" "${text}" position)
  if(position EQUAL -1)
    message(FATAL_ERROR "The output should say: ${text}")
  endif()
  file(READ "${WORK_DIR}/starts.txt" actual)
  if(NOT actual STREQUAL starts)
    message(FATAL_ERROR "These stand-ins were started:\n${actual}but only these should have been:\n${starts}")
  endif()
endfunction()

# The same for configuring the project with <path> as PATH, always in the same build folder. prefix/ is where CMake's searches look first.
function(expect_configure path outcome text starts)
  set(generator_args -G "${GENERATOR}")
  if(MAKE_PROGRAM)
    list(APPEND generator_args "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
  endif()
  expect("${outcome}" "${text}" "${starts}"
    "${CMAKE_COMMAND}" -E env "PATH=${path}" "CMAKE_PREFIX_PATH=${WORK_DIR}/prefix"
    "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_LIST_DIR}" -B "${WORK_DIR}/build" ${generator_args} "-DPYTHON_MODULE=${PYTHON_MODULE}")
endfunction()

set(one "${WORK_DIR}/one")
set(two "${WORK_DIR}/two")
stand_in(prefix/bin/python3 "Python 3.14.0" 0)

if(SCENARIO STREQUAL "first")
  # The first folder with either name counts, because on Windows a virtual environment may hold python without python3; in one folder,
  # python3 comes first.
  stand_in(one/python "Python 3.11.0" 0)
  stand_in(two/python "Python 2.7.18" 0)
  stand_in(two/python3 "Python 3.14.0" 0)
  expect_configure("${one}:${two}" succeeds "Python of the tests: ${one}/python (3.11.0)" "one/python --version\n")
  # When PATH changes, as it does when the setup script has made a new tools folder, an existing build folder follows.
  expect_configure("${two}:${one}" succeeds "The project uses ${two}/python3" "two/python3 --version\n")
elseif(SCENARIO STREQUAL "too_old")
  stand_in(one/python3 "Python 3.9.6" 0)
  stand_in(two/python3 "Python 3.14.0" 0)
  expect_configure("${one}:${two}" fails
    "need Python 3.11 or newer, but the first one on PATH, ${one}/python3, is Python 3.9.6. Run scripts/dev-setup.sh" "one/python3 --version\n")
elseif(SCENARIO STREQUAL "missing")
  expect_configure("${one}:${two}" fails "need Python 3.11 or newer, but there is no python3 or python on PATH. Run scripts/dev-setup.sh" "")
elseif(SCENARIO STREQUAL "broken")
  stand_in(one/python3 "no interpreter" 1)
  stand_in(two/python3 "Python 3.14.0" 0)
  expect_configure("${one}:${two}" fails
    "but the first one on PATH, ${one}/python3, does not run: no interpreter (1). Run scripts/dev-setup.sh" "one/python3 --version\n")
elseif(SCENARIO STREQUAL "setup_script")
  # The setup script makes the tools folder's Python with the one that the variable PYTHON names, so it refuses one that the build, which
  # needs Python ${MINIMUM} or newer, would refuse, and takes no other one in its place.
  stand_in(one/python3 "Python 3.9.6" 1)
  string(REPLACE "." ", " version_info "${MINIMUM}")
  expect(fails "dev-setup: Python ${MINIMUM} or newer is required (set PYTHON to its path; now it is ${one}/python3)"
    "one/python3 -I -c import sys; sys.exit(sys.version_info < (${version_info}))\n"
    "${CMAKE_COMMAND}" -E env --unset=GITHUB_ACTIONS "PYTHON=${one}/python3" "BAYAN_TOOLS_DIR=${WORK_DIR}/tools" "${SETUP_SCRIPT}" --no-qt)
else()
  message(FATAL_ERROR "No expectation for scenario '${SCENARIO}'")
endif()
message(STATUS "Scenario '${SCENARIO}': outcome and explanation as expected")
