# Configures the compile-options fixture (CMakeLists.txt in this directory) for one scenario and checks the outcome. Run by CTest (see
# tests/CMakeLists.txt). "accepted" must configure and say that every target gets bayan::compile_options; "refused" must fail and name, one
# per line, exactly the targets listed below, none of those that pass in every scenario; "subdirs" must fail because it calls subdirs().

set(refused_targets
  no_options_executable no_options_static no_options_shared no_options_module no_options_object
  interface_only conditional takes_settings_of_refused takes_options_only static_takes_settings in_subdirectory
  link_in_list_expression options_nested_in_condition options_nested_in_never options_in_list_expression definitions_in_list_expression
  takes_settings_of_each_other_a takes_settings_of_each_other_b made_by_a_later_deferred_call)

file(REMOVE_RECURSE "${WORK_DIR}")
set(generator_args -G "${GENERATOR}")
if(MAKE_PROGRAM)
  list(APPEND generator_args "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
endif()
execute_process(
  COMMAND "${CMAKE_COMMAND}" -S "${FIXTURE_DIR}" -B "${WORK_DIR}" ${generator_args} "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}"
    "-DSCENARIO=${SCENARIO}" "-DOPTIONS_MODULE=${OPTIONS_MODULE}"
  RESULT_VARIABLE result
  OUTPUT_VARIABLE output
  ERROR_VARIABLE output)
message("${output}")

# The targets that the check names, each on a line of its own that starts with "- target '<name>'".
string(REGEX MATCHALL "- target '[^']+'" named "${output}")
list(TRANSFORM named REPLACE "^- target '([^']+)'$" "\\1")
list(SORT named)

if(SCENARIO STREQUAL "accepted")
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "Configuration failed, but every target of this scenario gets bayan::compile_options.")
  endif()
  if(named)
    message(FATAL_ERROR "The check named targets that get bayan::compile_options: ${named}")
  endif()
  if(NOT output MATCHES "Compiler options: OK")
    message(FATAL_ERROR "The output does not say that the check ran and passed (\"Compiler options: OK\").")
  endif()
elseif(SCENARIO STREQUAL "refused")
  if(result EQUAL 0)
    message(FATAL_ERROR "Configuration succeeded, but the compile-options check should have refused the targets: ${refused_targets}")
  endif()
  set(expected ${refused_targets})
  list(SORT expected)
  if(NOT named STREQUAL expected)
    message(FATAL_ERROR "The check named the targets\n  ${named}\nbut should have named exactly\n  ${expected}")
  endif()
elseif(SCENARIO STREQUAL "subdirs")
  if(result EQUAL 0)
    message(FATAL_ERROR "Configuration succeeded, but the module should have refused subdirs().")
  endif()
  if(NOT output MATCHES "subdirs\\(\\) is refused")
    message(FATAL_ERROR "The output does not say that subdirs() is refused.")
  endif()
else()
  message(FATAL_ERROR "No expectation for scenario '${SCENARIO}'")
endif()
message(STATUS "Scenario '${SCENARIO}': outcome and explanation as expected")
