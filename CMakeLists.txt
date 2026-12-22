cmake_minimum_required(VERSION 3.15.3)

project(Compiler LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(Compiler
    Compile.cpp
    front-end/Lexer.cpp
)

# Compile.cpp includes the header-only optimizer and can exceed the COFF section limit.
if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(Compiler PRIVATE -Wa,-mbig-obj)
endif()

target_include_directories(Compiler PRIVATE

    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/front-end"
)
