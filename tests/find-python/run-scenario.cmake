# Checks which Python the build takes, with stand-ins for Python: small shell scripts that give one answer, whatever they are asked. Run by
# CTest on Linux and macOS (see tests/CMakeLists.txt). Most scenarios configure the project in this folder, which calls bayan_find_python()
# (cmake/BayanPython.cmake), with the folders one/ and two/ alone on PATH; the "setup" ones run scripts/dev-setup.sh, which makes the Python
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

# Makes the stand-in <name> for scenarios in which scripts/dev-setup.sh installs the tools. It does what the script asks of a Python: "-m venv"
# makes a folder whose Python is a link to this one, and "-m pip" puts tools there that need the folder's Python, as the real ones do. Of its
# starts it writes down only these two. When the variable FAIL is "venv" or "pip", that one fails, pip only after it has put the tools there;
# when it is "tool", pip leaves one tool out.
function(installing_stand_in name)
  set(self "${WORK_DIR}/${name}")
  string(CONFIGURE [=[#!/bin/sh
case "$*" in
  *hashlib*) echo 0123456789abcdef ;;
  *_base_executable*) echo '@self@' ;;
  *" -m venv "*)
    echo venv >>'@WORK_DIR@/starts.txt'
    [ "$FAIL" != venv ] || exit 1
    mkdir -p "$4/bin" && ln -s '@self@' "$4/bin/python3" && ln -s python3 "$4/bin/python" ;;
  *" -m pip "*)
    echo pip >>'@WORK_DIR@/starts.txt'
    for tool in cmake ninja clang-format clang-tidy; do
      printf '#!/bin/sh\nexec "%s" --version\n' "$0" >"${0%/*}/$tool" && chmod +x "${0%/*}/$tool"
    done
    [ "$FAIL" != tool ] || rm "${0%/*}/clang-tidy"
    [ "$FAIL" != pip ] ;;
esac
]=] content @ONLY)
  file(WRITE "${self}" "${content}")
  file(CHMOD "${self}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
endfunction()

# The same as expect() for the setup script, with <path> in front of PATH and <fail> as FAIL.
function(expect_setup path fail outcome text starts)
  expect("${outcome}" "${text}" "${starts}"
    "${CMAKE_COMMAND}" -E env --unset=GITHUB_ACTIONS --unset=PYTHON "PATH=${path}:$ENV{PATH}" "FAIL=${fail}" "BAYAN_TOOLS_DIR=${WORK_DIR}/tools"
    "${SETUP_SCRIPT}" --no-qt)
endfunction()

set(one "${WORK_DIR}/one")
set(two "${WORK_DIR}/two")
set(tools "${WORK_DIR}/tools/tools-0123456789abcdef")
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
elseif(SCENARIO STREQUAL "setup_failure")
  # When Python cannot make the tools folder, pip fails, or a tool does not run afterwards, the setup script fails too and does not mark the
  # folder as complete.
  installing_stand_in(one/python3)
  expect_setup("${one}" venv fails "dev-setup: installing the tools into ${tools} failed" "venv\n")
  foreach(fail IN ITEMS pip tool)
    expect_setup("${one}" ${fail} fails "dev-setup: installing the tools into ${tools} failed" "venv\npip\n")
    if(EXISTS "${tools}/.complete")
      message(FATAL_ERROR "The folder is marked as complete, although this failed: ${fail}")
    endif()
  endforeach()
  # The next run starts over.
  expect_setup("${one}" "" succeeds "dev-setup: tools in ${tools}/bin:" "venv\npip\n")
elseif(SCENARIO STREQUAL "setup_repair")
  installing_stand_in(one/python3)
  installing_stand_in(two/python3)
  expect_setup("${one}" "" succeeds "dev-setup: tools in ${tools}/bin:" "venv\npip\n")
  # Running the setup script again does nothing ...
  expect_setup("${one}" "" succeeds "dev-setup: tools in ${tools}/bin:" "")
  # ... unless the Python that the tools folder was made from is gone. PATH begins with that folder, as in a shell with the environment loaded.
  file(REMOVE "${one}/python3")
  expect_setup("${tools}/bin:${two}" "" succeeds "dev-setup: tools in ${tools}/bin:" "venv\npip\n")
  # ... or a tool is missing in a folder that is marked as complete, as an earlier version of the script left it when pip had failed. Now the
  # first Python on PATH is the one in the very folder that has to be made anew.
  foreach(tool IN ITEMS cmake ninja clang-format clang-tidy)
    file(REMOVE "${tools}/bin/${tool}")
    expect_setup("${tools}/bin:${two}" "" succeeds "dev-setup: tools in ${tools}/bin:" "venv\npip\n")
  endforeach()
else()
  message(FATAL_ERROR "No expectation for scenario '${SCENARIO}'")
endif()
message(STATUS "Scenario '${SCENARIO}': outcome and explanation as expected")
