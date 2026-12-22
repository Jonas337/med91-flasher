cmake_minimum_required(VERSION 3.25)

# 32-bit J2534 helper for Windows (see src/link/private/j2534_bridge.hpp).
# A separate project because one CMake build cannot target x64 and x86 at once.
cmake_policy(SET CMP0091 NEW)
project(med91-j2534-bridge LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "The J2534 helper has to be built with a 32-bit Windows toolchain.")
endif()

get_filename_component(MED9_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

add_executable(med91-j2534-bridge WIN32
    "${MED9_ROOT}/src/core/result.cpp"
    "${MED9_ROOT}/src/link/private/echo_ring.cpp"
    "${MED9_ROOT}/src/link/private/j2534_api.cpp"
    "${MED9_ROOT}/src/link/private/j2534_bridge.cpp"
    "${MED9_ROOT}/src/link/private/j2534_bridge_main.cpp"
    "${MED9_ROOT}/src/link/private/j2534_can_port.cpp"
    "${MED9_ROOT}/src/link/private/j2534_library_win.cpp"
)
target_include_directories(med91-j2534-bridge PRIVATE
    "${MED9_ROOT}/src/core"
    "${MED9_ROOT}/src/link"
)
set_target_properties(med91-j2534-bridge PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    MSVC_RUNTIME_LIBRARY "MultiThreaded"
)
if(MSVC)
    target_compile_options(med91-j2534-bridge PRIVATE
        /W4 /WX /utf-8 /permissive- /Zc:__cplusplus "/d1trimfile:${MED9_ROOT}/")
    target_link_options(med91-j2534-bridge PRIVATE /DEBUG:NONE /INCREMENTAL:NO)
else()
    target_compile_options(med91-j2534-bridge PRIVATE -Wall -Wextra -Werror)
    target_link_options(med91-j2534-bridge PRIVATE -static -municode -s)
endif()
