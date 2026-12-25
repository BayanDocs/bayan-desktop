# Compiler settings shared by every target of bayan-desktop: strict warnings (errors by default), hardening, and optional sanitizers.
# Targets opt in by linking bayan::compile_options, and the configuration fails if one does not (bayan_compile_options_check below).
# Third-party headers (Qt) are included as system headers, so their warnings are not ours to fix.

include_guard(GLOBAL)

option(BAYAN_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
set(BAYAN_SANITIZERS "" CACHE STRING "Sanitizers to build with (GCC and Clang only), as a semicolon-separated list such as address;undefined")

add_library(bayan_compile_options INTERFACE)
add_library(bayan::compile_options ALIAS bayan_compile_options)
target_compile_features(bayan_compile_options INTERFACE cxx_std_20)

# Qt settings that turn common mistakes into compile errors: no implicit conversions between QString and 8-bit strings (which hide encoding bugs), no deprecated Qt API, no narrowing conversions in signal connections.
target_compile_definitions(bayan_compile_options INTERFACE
  QT_NO_CAST_FROM_ASCII
  QT_NO_CAST_TO_ASCII
  QT_NO_CAST_FROM_BYTEARRAY
  QT_NO_URL_CAST_FROM_STRING
  QT_NO_NARROWING_CONVERSIONS_IN_CONNECT
  QT_NO_FOREACH
  QT_USE_QSTRINGBUILDER
  QT_DISABLE_DEPRECATED_UP_TO=0x060C00
)

if(MSVC)
  target_compile_options(bayan_compile_options INTERFACE
    /W4 /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor /external:anglebrackets /external:W0
    # Hardening: extra security checks and Control Flow Guard.
    /sdl /guard:cf
    $<$<BOOL:${BAYAN_WARNINGS_AS_ERRORS}>:/WX>
  )
  # The linker does not get /WX: with Ninja, CMake embeds manifests itself and passes /MANIFEST:NO together with /MANIFESTUAC:NO, which
  # always makes the linker warn (LNK4075).
  target_link_options(bayan_compile_options INTERFACE
    /guard:cf /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT /CETCOMPAT
  )
  if(BAYAN_SANITIZERS)
    message(FATAL_ERROR "BAYAN_SANITIZERS is supported with GCC and Clang only")
  endif()
else()
  target_compile_options(bayan_compile_options INTERFACE
    -Wall -Wextra -Wpedantic
    -Wconversion -Wsign-conversion -Wshadow -Wnon-virtual-dtor -Wold-style-cast -Wcast-align -Woverloaded-virtual
    -Wdouble-promotion -Wformat=2 -Wimplicit-fallthrough
    $<$<CXX_COMPILER_ID:GNU>:-Wduplicated-cond -Wduplicated-branches -Wlogical-op>
    $<$<BOOL:${BAYAN_WARNINGS_AS_ERRORS}>:-Werror>
    # Hardening: stack protection, and bounds checks in the standard library containers.
    -fstack-protector-strong
    $<$<PLATFORM_ID:Linux>:-fstack-clash-protection>
  )
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    target_compile_options(bayan_compile_options INTERFACE -fcf-protection=full)
  endif()
  if(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    target_compile_definitions(bayan_compile_options INTERFACE _LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST)
  else()
    target_compile_definitions(bayan_compile_options INTERFACE _GLIBCXX_ASSERTIONS)
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(bayan_compile_options INTERFACE LINKER:-z,relro LINKER:-z,now LINKER:-z,noexecstack)
  endif()

  if(BAYAN_SANITIZERS)
    list(JOIN BAYAN_SANITIZERS "," sanitizer_list)
    target_compile_options(bayan_compile_options INTERFACE
      -fsanitize=${sanitizer_list} -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(bayan_compile_options INTERFACE -fsanitize=${sanitizer_list})
  else()
    # Checked versions of C library functions in optimized builds (the sanitizers do their own checking). Level 3 needs glibc; Apple's C library supports level 2.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      set(fortify_level 3)
    else()
      set(fortify_level 2)
    endif()
    target_compile_options(bayan_compile_options INTERFACE
      $<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=${fortify_level}>)
  endif()
endif()

# Every executable and library that the project builds gets these settings (FU-24's second follow-up, DESK-HYGIENE), so that a target that
# leaves them out fails the configuration rather than depending on review. At the end of the configuration, bayan_compile_options_check()
# names, in every directory of the project, each executable and each static, shared, module or object library whose LINK_LIBRARIES does not
# hold bayan::compile_options (or bayan_compile_options) as an item of its own: a link that is INTERFACE only, which gives the settings to
# the targets that link this one but not to the target itself, or one inside a generator expression, which can leave them out, does not
# count. Interface libraries, which compile nothing, imported targets, which the project does not build, and custom targets are left alone.
# One other way counts, for object libraries only: taking the compile options and the compile definitions of one target that passes, through
# $<TARGET_PROPERTY:<owner>,COMPILE_OPTIONS> and $<TARGET_PROPERTY:<owner>,COMPILE_DEFINITIONS>, as Qt gives the object libraries of a
# target's resources and of a static plugin's initializer the settings of the target they belong to. tests/compile-options/ tests the check.

# Collects every directory of the project, starting at <dir>.
function(_bayan_compile_options_directories dir out_var)
  set(result "${dir}")
  get_property(children DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
  foreach(child IN LISTS children)
    _bayan_compile_options_directories("${child}" grandchildren)
    list(APPEND result ${grandchildren})
  endforeach()
  set(${out_var} "${result}" PARENT_SCOPE)
endfunction()

# Sets <out_var> to an empty string if <target> gets these settings, and otherwise to why it does not. <seen> lists the object libraries
# whose settings led to <target>, so that object libraries that take each other's settings fail instead of recursing for ever.
function(_bayan_compile_options_problem target seen out_var)
  get_target_property(items "${target}" LINK_LIBRARIES)
  if(items AND ("bayan::compile_options" IN_LIST items OR "bayan_compile_options" IN_LIST items))
    set(${out_var} "" PARENT_SCOPE)
    return()
  endif()
  set(${out_var} "does not link bayan::compile_options" PARENT_SCOPE)
  get_target_property(type "${target}" TYPE)
  if(NOT type STREQUAL "OBJECT_LIBRARY" OR target IN_LIST seen)
    return()
  endif()
  get_target_property(options "${target}" COMPILE_OPTIONS)
  string(REGEX MATCHALL "\\$<TARGET_PROPERTY:[^,<>$]+,COMPILE_OPTIONS>" copied "${options}")
  list(LENGTH copied count)
  if(NOT count EQUAL 1)
    return()
  endif()
  string(REGEX REPLACE "^\\$<TARGET_PROPERTY:([^,<>$]+),COMPILE_OPTIONS>$" "\\1" owner "${copied}")
  get_target_property(definitions "${target}" COMPILE_DEFINITIONS)
  if(NOT definitions OR NOT "$<TARGET_PROPERTY:${owner},COMPILE_DEFINITIONS>" IN_LIST definitions)
    set(${out_var} "takes the compile options of '${owner}' but not its compile definitions" PARENT_SCOPE)
    return()
  endif()
  if(NOT TARGET "${owner}")
    set(${out_var} "takes its compile settings from '${owner}', which is not a target" PARENT_SCOPE)
    return()
  endif()
  get_target_property(aliased "${owner}" ALIASED_TARGET)
  if(aliased)
    set(owner "${aliased}")
  endif()
  list(APPEND seen "${target}")
  _bayan_compile_options_problem("${owner}" "${seen}" owner_problem)
  if(owner_problem)
    set(${out_var} "takes its compile settings from '${owner}', which ${owner_problem}" PARENT_SCOPE)
  else()
    set(${out_var} "" PARENT_SCOPE)
  endif()
endfunction()

# Runs at the end of the configuration (scheduled below), in every project that includes this file: bayan-desktop and the stand-in SDK of
# tests/engine-sdk.
function(bayan_compile_options_check)
  _bayan_compile_options_directories("${CMAKE_SOURCE_DIR}" directories)
  set(problems "")
  foreach(dir IN LISTS directories)
    file(RELATIVE_PATH where "${CMAKE_SOURCE_DIR}" "${dir}")
    if(where STREQUAL "")
      set(where ".")
    endif()
    get_property(targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(target IN LISTS targets)
      get_target_property(type "${target}" TYPE)
      if(type MATCHES "^(EXECUTABLE|STATIC_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY|OBJECT_LIBRARY)$")
        _bayan_compile_options_problem("${target}" "" problem)
        if(problem)
          list(APPEND problems "target '${target}' (${type} in ${where}) ${problem}")
        endif()
      endif()
    endforeach()
  endforeach()
  if(problems)
    list(JOIN problems "\n  - " problem_text)
    message(FATAL_ERROR "Every executable and library that the project builds must get the project's warnings, hardening and sanitizers: "
      "link it with target_link_libraries(<target> PRIVATE bayan::compile_options), not only as INTERFACE and not inside a generator "
      "expression (cmake/BayanCompilerOptions.cmake). These do not:\n  - ${problem_text}")
  endif()
  message(STATUS "Compiler options: OK (every executable and library gets bayan::compile_options)")
endfunction()

cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL bayan_compile_options_check)
