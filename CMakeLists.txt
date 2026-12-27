# Require CMake 3.20+ and define the OSTUnpacker project with C and C++ support
cmake_minimum_required(VERSION 3.20)
project(OSTUnpacker VERSION 0.1.0 LANGUAGES C CXX)

# Enforce C++17 across all targets
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Export compile_commands.json for editors and static analysis tools
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Include the shared core library, command-line tool, and desktop GUI app
add_subdirectory(core)
add_subdirectory(cli)
add_subdirectory(desktop)