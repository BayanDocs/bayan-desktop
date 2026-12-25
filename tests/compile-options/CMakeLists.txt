# Fixture for the tests of the compile-options check in cmake/BayanCompilerOptions.cmake (see run-scenario.cmake). It is configured, never
# built. Next to targets that pass in every scenario, SCENARIO "accepted" defines a target of every kind that compiles code, each of which
# gets bayan::compile_options in a way that counts, "refused" defines one target for each way of leaving the options out that the check
# must see, and "subdirs" calls the deprecated subdirs(), which the module refuses.
cmake_minimum_required(VERSION 3.25...4.4)
project(compile_options_fixture LANGUAGES CXX)

include("${OPTIONS_MODULE}")

# The targets' only source. Nothing is compiled: the check reads how the targets are defined.
set(source "${CMAKE_CURRENT_BINARY_DIR}/empty.cpp")
file(WRITE "${source}" "")

# Makes <target> take the compile options and, unless OPTIONS_ONLY is given, the compile definitions of <owner>, in the way that Qt's
# _qt_internal_copy_dependency_properties (Qt6CoreMacros.cmake) gives the object libraries of a target's resources and of a static plugin's
# initializer the settings of the target they belong to.
function(take_settings_of target owner)
  set_property(TARGET "${target}" APPEND PROPERTY COMPILE_OPTIONS "$<TARGET_PROPERTY:${owner},COMPILE_OPTIONS>")
  if(NOT "OPTIONS_ONLY" IN_LIST ARGN)
    set_property(TARGET "${target}" APPEND PROPERTY COMPILE_DEFINITIONS "$<TARGET_PROPERTY:${owner},COMPILE_DEFINITIONS>")
  endif()
endfunction()

# In every scenario, and never named by the check: a static library with the options, and the kinds of target that the check leaves alone,
# a library that compiles nothing (INTERFACE), one that the project does not build (IMPORTED) and a custom target.
add_library(with_options STATIC "${source}")
target_link_libraries(with_options PRIVATE bayan::compile_options)
add_library(header_only INTERFACE)
add_library(prebuilt STATIC IMPORTED)
add_custom_target(tool COMMAND "${CMAKE_COMMAND}" -E true)

if(SCENARIO STREQUAL "accepted")
  # Every other kind of target that compiles code, with the options.
  add_executable(executable_with_options "${source}")
  add_library(shared_with_options SHARED "${source}")
  add_library(module_with_options MODULE "${source}")
  add_library(object_with_options OBJECT "${source}")
  foreach(target IN ITEMS executable_with_options shared_with_options module_with_options object_with_options)
    target_link_libraries(${target} PRIVATE bayan::compile_options)
  endforeach()
  # Linked under the library's own name rather than its alias, and PUBLIC rather than PRIVATE.
  add_library(by_own_name STATIC "${source}")
  target_link_libraries(by_own_name PUBLIC bayan_compile_options)
  # Object libraries that take every compile setting of a target that passes: one that links the options, or another such object library.
  add_library(takes_settings OBJECT "${source}")
  take_settings_of(takes_settings with_options)
  add_library(takes_settings_of_object OBJECT "${source}")
  take_settings_of(takes_settings_of_object takes_settings)
  # A library that subdirectory/CMakeLists.txt links with the options, from a directory other than its own.
  add_library(linked_from_subdirectory STATIC "${source}")
elseif(SCENARIO STREQUAL "refused")
  # Every kind of target that compiles code, without the options.
  add_executable(no_options_executable "${source}")
  add_library(no_options_static STATIC "${source}")
  add_library(no_options_shared SHARED "${source}")
  add_library(no_options_module MODULE "${source}")
  add_library(no_options_object OBJECT "${source}")
  # The options only for the targets that link this one, or only in one configuration.
  add_library(interface_only STATIC "${source}")
  target_link_libraries(interface_only INTERFACE bayan::compile_options)
  add_library(conditional STATIC "${source}")
  target_link_libraries(conditional PRIVATE "$<$<CONFIG:Release>:bayan::compile_options>")
  # Object libraries that take the settings of a target without the options, or only the compile options of one with them; and a static
  # library that takes another target's settings instead of linking the options, which only an object library may do.
  add_library(takes_settings_of_refused OBJECT "${source}")
  take_settings_of(takes_settings_of_refused no_options_static)
  add_library(takes_options_only OBJECT "${source}")
  take_settings_of(takes_options_only with_options OPTIONS_ONLY)
  add_library(static_takes_settings STATIC "${source}")
  take_settings_of(static_takes_settings with_options)
  # Settings that a generator expression holds count only under its condition, so they do not count, however they are written: the
  # options in a list inside a generator expression, which CMake hands back split at every semicolon; an owner's compile options
  # referenced inside another generator expression, in either of the review's two forms, or in a list inside one; and an owner's compile
  # definitions in a list inside one. In each list the setting comes third, so that the check must carry the depth of the generator
  # expression across items. Each of these object libraries takes the rest of the owner's settings as a whole item.
  add_library(link_in_list_expression STATIC "${source}")
  target_link_libraries(link_in_list_expression PRIVATE "$<$<CONFIG:Release>:fixture_a;fixture_b;bayan::compile_options;fixture_c>")
  foreach(target IN ITEMS options_nested_in_condition options_nested_in_never options_in_list_expression)
    add_library(${target} OBJECT "${source}")
    set_property(TARGET ${target} APPEND PROPERTY COMPILE_DEFINITIONS "$<TARGET_PROPERTY:with_options,COMPILE_DEFINITIONS>")
  endforeach()
  set_property(TARGET options_nested_in_condition APPEND PROPERTY COMPILE_OPTIONS
    "$<$<CONFIG:Debug>:$<TARGET_PROPERTY:with_options,COMPILE_OPTIONS>>")
  set_property(TARGET options_nested_in_never APPEND PROPERTY COMPILE_OPTIONS "$<0:$<TARGET_PROPERTY:with_options,COMPILE_OPTIONS>>")
  set_property(TARGET options_in_list_expression APPEND PROPERTY COMPILE_OPTIONS
    "$<$<CONFIG:Release>:-DX;-DY;$<TARGET_PROPERTY:with_options,COMPILE_OPTIONS>;-DZ>")
  add_library(definitions_in_list_expression OBJECT "${source}")
  set_property(TARGET definitions_in_list_expression APPEND PROPERTY COMPILE_OPTIONS "$<TARGET_PROPERTY:with_options,COMPILE_OPTIONS>")
  set_property(TARGET definitions_in_list_expression APPEND PROPERTY COMPILE_DEFINITIONS
    "$<$<CONFIG:Release>:X;Y;$<TARGET_PROPERTY:with_options,COMPILE_DEFINITIONS>;Z>")
  # Two object libraries that take each other's settings, so that neither gets them from anywhere.
  add_library(takes_settings_of_each_other_a OBJECT "${source}")
  add_library(takes_settings_of_each_other_b OBJECT "${source}")
  take_settings_of(takes_settings_of_each_other_a takes_settings_of_each_other_b)
  take_settings_of(takes_settings_of_each_other_b takes_settings_of_each_other_a)
  # A target that a call deferred to the end of the top-level directory makes, scheduled after this file included the module: the check
  # still sees it, because it runs after such calls.
  cmake_language(DEFER CALL add_library made_by_a_later_deferred_call STATIC "${source}")
elseif(NOT SCENARIO STREQUAL "subdirs")
  message(FATAL_ERROR "unknown scenario '${SCENARIO}'")
endif()

if(SCENARIO STREQUAL "subdirs")
  # The deprecated subdirs() configures its folders only after the top-level directory's deferred calls, the check among them, which
  # would see them before they make any target, so the module refuses it.
  subdirs(subdirectory)
else()
  # The check looks into every directory of the project.
  add_subdirectory(subdirectory)
endif()
