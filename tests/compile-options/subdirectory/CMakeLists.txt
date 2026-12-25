# A subdirectory of the compile-options fixture (../CMakeLists.txt): its library gets bayan::compile_options in scenario "accepted" only.
add_library(in_subdirectory STATIC "${source}")
if(SCENARIO STREQUAL "accepted")
  target_link_libraries(in_subdirectory PRIVATE bayan::compile_options)
  # A link made from another directory than the target's, which CMake records between ::@(…) markers in the target's LINK_LIBRARIES.
  target_link_libraries(linked_from_subdirectory PRIVATE bayan::compile_options)
endif()
