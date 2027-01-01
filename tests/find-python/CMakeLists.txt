# A project that only looks for Python. run-scenario.cmake, next to this file, configures it.
cmake_minimum_required(VERSION 3.25...4.4)
project(find_python_fixture LANGUAGES NONE)
include("${PYTHON_MODULE}")
bayan_find_python(found 3.11)
message(STATUS "The project uses ${found}")
