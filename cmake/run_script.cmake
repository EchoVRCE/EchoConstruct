# Runs a build script with today's CMake rules: cmake -DSCRIPT=<file> [-D...] -P cmake/run_script.cmake
# Without a version, CMake before 4.0 drops empty list elements, so the same script would read a file differently.
cmake_minimum_required(VERSION 3.25)
include("${SCRIPT}")
