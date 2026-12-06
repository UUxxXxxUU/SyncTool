cmake_minimum_required(VERSION 3.16)
project(SyncToolCopyTemplate LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "This template uses the Windows MSVC toolchain.")
endif()

add_executable(sync-copy-template main.cpp copy_and_verify.cpp)
set_target_properties(sync-copy-template PROPERTIES
    OUTPUT_NAME test
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
)
target_compile_options(sync-copy-template PRIVATE /utf-8 /W4)
