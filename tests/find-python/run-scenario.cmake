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

# The same for configuring the project with <path> as PATH and the arguments that follow <starts>, always in the same build folder. Two settings
# must not matter: prefix/, where CMake's own searches look first, and CMAKE_FIND_APPBUNDLE, which limits them to macOS's application bundles.
function(expect_configure path outcome text starts)
  set(generator_args -G "${GENERATOR}")
  if(MAKE_PROGRAM)
    list(APPEND generator_args "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
  endif()
  expect("${outcome}" "${text}" "${starts}"
    "${CMAKE_COMMAND}" -E env "PATH=${path}" "CMAKE_PREFIX_PATH=${WORK_DIR}/prefix"
    "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_LIST_DIR}" -B "${WORK_DIR}/build" ${generator_args} "-DPYTHON_MODULE=${PYTHON_MODULE}"
    -DCMAKE_FIND_APPBUNDLE=ONLY ${ARGN})
endfunction()

# Makes the stand-in <name> for scenarios in which scripts/dev-setup.sh installs the tools. It does what the script asks of a Python: "-m venv"
# makes a folder whose Python is a link to this one, in bin/ and, for Windows, in Scripts/, and "-m pip" puts tools there that need the
# folder's Python, as the real ones do. Of its starts it writes down only these two. When the variable FAIL is "venv" or "pip", that one fails,
# pip only after it has put the tools there; when it is "tool", pip leaves one tool out.
function(installing_stand_in name)
  set(self "${WORK_DIR}/${name}")
  string(CONFIGURE [=[#!/bin/sh
case "$*" in
  *version_info*) echo True ;;
  *hashlib*) echo 0123456789abcdef ;;
  *_base_executable*) echo '@self@' ;;
  *" -m venv "*)
    echo "$*" >>'@WORK_DIR@/starts.txt'
    [ "$FAIL" != venv ] || exit 1
    mkdir -p "$4/bin" && ln -s bin "$4/Scripts" && ln -s '@self@' "$4/bin/python3" && ln -s python3 "$4/bin/python" ;;
  *" -m pip "*)
    echo "$*" >>'@WORK_DIR@/starts.txt'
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
# What the setup script asks each Python that it tries, with the minimum of the build, and what it starts to install the tools, with exactly
# these options of pip.
string(REPLACE "." ", " version_info "${MINIMUM}")
set(question "-I -c import sys; print(sys.version_info >= (${version_info}))\n")
get_filename_component(requirements "${SETUP_SCRIPT}/../../deps/requirements-tools.txt" ABSOLUTE)
set(venv "-I -m venv ${tools}\n")
set(pip "-I -m pip install --quiet --no-input --disable-pip-version-check --require-hashes --only-binary :all: -r ${requirements}\n")
stand_in(prefix/bin/python3 "Python 3.14.0" 0)

if(SCENARIO STREQUAL "first")
  # The first folder with either name counts, because on Windows a virtual environment may hold python without python3; in one folder,
  # python3 comes first, but python on Windows.
  stand_in(one/python "Python 3.11.0" 0)
  stand_in(two/python "Python 3.12.0" 0)
  stand_in(two/python3 "Python 3.14.0" 0)
  expect_configure("${one}:${two}" succeeds "Python of the tests: ${one}/python (3.11.0)" "one/python --version\n")
  # When PATH changes, as it does when the setup script has made a new tools folder, an existing build folder follows.
  expect_configure("${two}:${one}" succeeds "The project uses ${two}/python3" "two/python3 --version\n")
  expect_configure("${two}:${one}" succeeds "Python of the tests: ${two}/python (3.12.0)" "two/python --version\n" -DCMAKE_HOST_WIN32=ON)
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
elseif(SCENARIO STREQUAL "given")
  # A path given with -D takes the place of the search. It is checked too, and the explanation names the setting instead of PATH.
  stand_in(one/python3 "Python 3.14.0" 0)
  stand_in(two/python3.9 "Python 3.9.6" 0)
  expect_configure("${one}" fails
    "but the one that found names, ${two}/python3.9, is Python 3.9.6. Name another one with -Dfound=<path>, or remove the setting with -Ufound."
    "two/python3.9 --version\n" "-Dfound=${two}/python3.9")
  expect_configure("${one}" succeeds "The project uses ${one}/python3" "one/python3 --version\n" -Ufound)
elseif(SCENARIO STREQUAL "setup_script")
  # The setup script makes the tools folder's Python with the one that the variable PYTHON names, so it refuses one that the build, which
  # needs Python ${MINIMUM} or newer, would refuse, and takes no other one in its place.
  stand_in(one/python3 "False" 0)
  expect(fails "dev-setup: Python ${MINIMUM} or newer is required (set PYTHON to its path; now it is ${one}/python3)" "one/python3 ${question}"
    "${CMAKE_COMMAND}" -E env --unset=GITHUB_ACTIONS "PYTHON=${one}/python3" "BAYAN_TOOLS_DIR=${WORK_DIR}/tools" "${SETUP_SCRIPT}" --no-qt)
  # Without PYTHON it takes the first python3 on PATH that is new enough, or else the first such python. Here it is the third python3, after
  # one that is too old and a program that is no Python and only ends with success.
  stand_in(one/python "True" 0)
  stand_in(two/python3 "" 0)
  installing_stand_in(three/python3)
  expect_setup("${one}:${two}:${WORK_DIR}/three" "" succeeds "dev-setup: tools in ${tools}/bin:"
    "one/python3 ${question}two/python3 ${question}${venv}${pip}")
elseif(SCENARIO STREQUAL "setup_failure")
  # When Python cannot make the tools folder, pip fails, or a tool does not run afterwards, the setup script fails too and does not mark the
  # folder as complete.
  installing_stand_in(one/python3)
  expect_setup("${one}" venv fails "dev-setup: installing the tools into ${tools} failed" "${venv}")
  foreach(fail IN ITEMS pip tool)
    expect_setup("${one}" ${fail} fails "dev-setup: installing the tools into ${tools} failed" "${venv}${pip}")
    if(EXISTS "${tools}/.complete")
      message(FATAL_ERROR "The folder is marked as complete, although this failed: ${fail}")
    endif()
  endforeach()
  # The next run starts over.
  expect_setup("${one}" "" succeeds "dev-setup: tools in ${tools}/bin:" "${venv}${pip}")
elseif(SCENARIO STREQUAL "setup_repair")
  installing_stand_in(one/python3)
  installing_stand_in(two/python3)
  expect_setup("${one}" "" succeeds "dev-setup: tools in ${tools}/bin:" "${venv}${pip}")
  # Running the setup script again does nothing ...
  expect_setup("${one}" "" succeeds "dev-setup: tools in ${tools}/bin:" "")
  # ... unless the Python that the tools folder was made from is gone. PATH begins with that folder, as in a shell with the environment loaded.
  file(REMOVE "${one}/python3")
  expect_setup("${tools}/bin:${two}" "" succeeds "dev-setup: tools in ${tools}/bin:" "${venv}${pip}")
  # ... or a tool is missing in a folder that is marked as complete, as an earlier version of the script left it when pip had failed. Now the
  # first Python on PATH is the one in the very folder that has to be made anew.
  foreach(tool IN ITEMS cmake ninja clang-format clang-tidy)
    file(REMOVE "${tools}/bin/${tool}")
    expect_setup("${tools}/bin:${two}" "" succeeds "dev-setup: tools in ${tools}/bin:" "${venv}${pip}")
  endforeach()
elseif(SCENARIO STREQUAL "setup_windows")
  # The setup script as on Windows, with a stand-in for uname. There it takes python before python3, as the build does.
  stand_in(windows/uname "MINGW64_NT-10.0" 0)
  stand_in(one/python3 "True" 0)
  installing_stand_in(one/python)
  installing_stand_in(two/python)
  expect_setup("${WORK_DIR}/windows:${one}" "" succeeds "dev-setup: tools in ${tools}/Scripts:" "windows/uname -s\n${venv}${pip}")
  # The Pythons in the tools folder are programs there, not links: when the Python that they start is gone, they are still found, and fail only
  # then. With the environment loaded they come first on PATH, and the next one there makes the folder anew.
  set(launcher "tools/tools-0123456789abcdef/Scripts/python")
  file(REMOVE "${WORK_DIR}/${launcher}" "${WORK_DIR}/${launcher}3")
  stand_in(${launcher} "No Python at ${one}/python" 103)
  stand_in(${launcher}3 "No Python at ${one}/python" 103)
  expect_setup("${WORK_DIR}/windows:${tools}/Scripts:${two}" "" succeeds "dev-setup: tools in ${tools}/Scripts:"
    "windows/uname -s\n${launcher} ${question}${launcher} --version\n${venv}${pip}")
else()
  message(FATAL_ERROR "No expectation for scenario '${SCENARIO}'")
endif()
message(STATUS "Scenario '${SCENARIO}': outcome and explanation as expected")
