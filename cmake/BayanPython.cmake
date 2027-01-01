# The Python that runs the project's Python tests: the first python3 or python on PATH, folder by folder. With the environment that
# scripts/dev-setup.sh prints, as in CI, that is the one in the tools folder, which the setup script made from the Python that it chose and
# checked, so the build uses the same interpreter, and nothing has to name it a second time.
#
# Use bayan_find_python() instead of find_package(Python3 ...). CMake's own search also looks in other places, such as Windows' registry and
# macOS's frameworks, passes over an interpreter that is too old without a word, and runs small programs with each one that it tries. This
# one asks a single interpreter for its version and runs nothing else with it.

include_guard(GLOBAL)

# Sets <variable> to the path of that Python. Stops the configuration when there is none, or when it does not run or is older than <minimum>.
# A path that <variable> has already, for example from -D<variable>=<path>, takes the place of the search and is checked like any other.
function(bayan_find_python variable minimum)
  if(DEFINED ${variable})
    set(which "the one that ${variable} names")
    set(advice "Name another one with -D${variable}=<path>, or remove the setting with -U${variable}.")
  else()
    set(which "the first one on PATH")
    set(advice "Run scripts/dev-setup.sh and load the environment it prints, which puts a suitable one first.")
  endif()
  set(names python3 python)
  if(CMAKE_HOST_WIN32)
    # There, a virtual environment's python3.exe can be a bare copy, which takes its library from whatever installation Windows finds, while
    # its python.exe always starts the Python that the environment was made from.
    set(names python python3)
  endif()
  # Only programs count: on macOS, CMake would look for the application bundles python3.app and python.app in all of PATH first.
  set(CMAKE_FIND_APPBUNDLE NEVER)
  # NO_CACHE: an existing build folder follows when PATH changes, for example to a new tools folder.
  find_program(${variable} NAMES ${names} NAMES_PER_DIR PATHS ENV PATH NO_DEFAULT_PATH NO_CACHE)
  set(python "${${variable}}")
  set(problem "")
  if(NOT python)
    set(problem "there is no python3 or python on PATH")
  else()
    execute_process(COMMAND "${python}" --version RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
    string(STRIP "${output}" output)
    if(NOT output MATCHES "^Python ([0-9]+[0-9.]*)")
      set(problem "${which}, ${python}, does not run: ${output} (${result})")
    elseif(CMAKE_MATCH_1 VERSION_LESS minimum)
      set(problem "${which}, ${python}, is ${output}")
    endif()
  endif()
  if(problem)
    message(FATAL_ERROR "The tests need Python ${minimum} or newer, but ${problem}. ${advice}")
  endif()
  message(STATUS "Python of the tests: ${python} (${CMAKE_MATCH_1})")
  set(${variable} "${python}" PARENT_SCOPE)
endfunction()
