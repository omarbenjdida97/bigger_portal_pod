cmake_minimum_required(VERSION 3.20)
project(bigger_portal_pod_fix C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(MT_PLATFORM "windows-x64")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    set(MT_PLATFORM "linux-x64")
elseif(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    set(MT_PLATFORM "macos-arm64")
else()
    message(FATAL_ERROR "Not validated for this target")
endif()

add_library(mod SHARED src/mod.c)
target_include_directories(mod PRIVATE include)

if(MSVC)
    target_compile_options(mod PRIVATE /W3 /experimental:c11atomics)
elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(mod PRIVATE -Wall -Wextra)
else()
    message(FATAL_ERROR "Unsupported C compiler")
endif()

if(WIN32)
    target_link_libraries(mod PRIVATE kernel32)
endif()

set_target_properties(mod PROPERTIES
    PREFIX ""
    OUTPUT_NAME "mod"
    C_VISIBILITY_PRESET hidden
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/stage/bin/${MT_PLATFORM}"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/stage/bin/${MT_PLATFORM}"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/stage/bin/${MT_PLATFORM}"
)

configure_file(mod.toml "${CMAKE_BINARY_DIR}/stage/mod.toml" COPYONLY)
