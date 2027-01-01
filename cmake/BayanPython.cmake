# The Python that runs the project's Python tests: the first python3 or python on PATH, folder by folder. With the environment that
# scripts/dev-setup.sh prints, as in CI, that is the one in the tools folder, which the setup script made from the Python that it chose and
# checked, so the build uses the same interpreter, and nothing has to name it a second time.
#
# Use bayan_find_python() instead of find_package(Python3 ...). CMake's own search also looks in other places, such as Windows' registry and
# macOS's frameworks, passes over an interpreter that is too old without a word, and runs small programs with each one that it tries. This
# one asks a single interpreter for its version and runs nothing else with it.

include_guard(GLOBAL)

# Sets <variable> to the path of that Python. Stops the configuration when there is none, or when it does not run or is older than <minimum>.
function(bayan_find_python variable minimum)
  # NO_CACHE: an existing build folder follows when PATH changes, for example to a new tools folder.
  find_program(${variable} NAMES python3 python NAMES_PER_DIR PATHS ENV PATH NO_DEFAULT_PATH NO_CACHE)
  set(python "${${variable}}")
  set(problem "")
  if(NOT python)
    set(problem "there is no python3 or python on PATH")
  else()
    execute_process(COMMAND "${python}" --version RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
    string(STRIP "${output}" output)
    if(NOT output MATCHES "^Python ([0-9]+[0-9.]*)")
      set(problem "the first one on PATH, ${python}, does not run: ${output} (${result})")
    elseif(CMAKE_MATCH_1 VERSION_LESS minimum)
      set(problem "the first one on PATH, ${python}, is ${output}")
    endif()
  endif()
  if(problem)
    message(FATAL_ERROR "The tests need Python ${minimum} or newer, but ${problem}. Run scripts/dev-setup.sh and load the environment it prints, which puts a suitable one first.")
  endif()
  message(STATUS "Python of the tests: ${python} (${CMAKE_MATCH_1})")
  set(${variable} "${python}" PARENT_SCOPE)
endfunction()
