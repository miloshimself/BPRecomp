cmake_minimum_required(VERSION 3.24)
project(BurnoutParadiseRecomp LANGUAGES C CXX OBJC OBJCXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Homebrew prefix on Apple Silicon
if(APPLE AND EXISTS "/opt/homebrew")
    list(APPEND CMAKE_PREFIX_PATH "/opt/homebrew")
    include_directories(SYSTEM "/opt/homebrew/include")
    link_directories("/opt/homebrew/lib")
endif()

option(BP_BUILD_RECOMPILER "Build the x86-to-C static recompiler tool" ON)
option(BP_BUILD_RUNTIME    "Build the native macOS runtime and game target" ON)
option(BP_BUILD_TOOLS      "Build analysis and asset inspection tools" ON)

if(BP_BUILD_TOOLS)
    add_executable(profile_x86 tools/profile_x86.cpp)
    target_link_libraries(profile_x86 PRIVATE capstone)
endif()

if(APPLE)
    add_executable(verify_shaders
        tools/verify_shaders.mm
        runtime/d3d9/d3dx_hlsl_to_msl.cpp
    )
    target_include_directories(verify_shaders PRIVATE runtime/d3d9)
    target_link_libraries(verify_shaders PRIVATE
        z
        "-framework Metal"
        "-framework Foundation"
    )
    set_source_files_properties(tools/verify_shaders.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
endif()

if(BP_BUILD_RECOMPILER AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/recompiler/CMakeLists.txt")
    add_subdirectory(recompiler)
endif()

if(BP_BUILD_RUNTIME AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/CMakeLists.txt")
    add_subdirectory(runtime)
endif()
