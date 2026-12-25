# Generated statically-recompiled game code library (128 C chunks + tables)
if(EXISTS "${CMAKE_SOURCE_DIR}/generated/sources.cmake")
    include("${CMAKE_SOURCE_DIR}/generated/sources.cmake")

    if(EXISTS "${CMAKE_SOURCE_DIR}/generated/recomp_aems.c")
        list(APPEND BP_GENERATED_SOURCES "${CMAKE_SOURCE_DIR}/generated/recomp_aems.c")
        set_source_files_properties("${CMAKE_SOURCE_DIR}/generated/recomp_aems.c" PROPERTIES COMPILE_FLAGS "-O3")
    endif()
    # Profiled hot game chunks: audio DSP/mixer, render/dispatch, physics/jobs, CRT
    foreach(_hot_chunk recomp_064.c recomp_073.c recomp_085.c recomp_086.c recomp_087.c recomp_088.c recomp_092.c recomp_100.c)
        if(EXISTS "${CMAKE_SOURCE_DIR}/generated/${_hot_chunk}")
            set_source_files_properties("${CMAKE_SOURCE_DIR}/generated/${_hot_chunk}" PROPERTIES COMPILE_FLAGS "-O3")
        endif()
    endforeach()

    add_library(bp_game_recomp STATIC ${BP_GENERATED_SOURCES})
    target_include_directories(bp_game_recomp PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/cpu"
        "${CMAKE_SOURCE_DIR}/generated"
    )
    target_compile_options(bp_game_recomp PRIVATE
        -O2
        -Wno-unused-label
        -Wno-unused-variable
        -Wno-parentheses-equality
    )
endif()

add_library(bp_runtime_cpu STATIC
    cpu/memory.cpp
    cpu/dispatch.cpp
)
target_include_directories(bp_runtime_cpu PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/cpu"
    "${CMAKE_SOURCE_DIR}/generated"
)
target_compile_options(bp_runtime_cpu PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)

find_package(SDL3 REQUIRED)

add_library(bp_runtime_video STATIC
    video/webcam_avfoundation.mm
)
target_include_directories(bp_runtime_video PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/cpu"
    "${CMAKE_CURRENT_SOURCE_DIR}/win32"
    "${CMAKE_CURRENT_SOURCE_DIR}/video"
)
target_link_libraries(bp_runtime_video PUBLIC
    bp_runtime_cpu
    "-framework AVFoundation"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework Foundation"
)
target_compile_options(bp_runtime_video PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
set_source_files_properties(video/webcam_avfoundation.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")

add_library(bp_runtime_win32 STATIC
    win32/vfs.cpp
    win32/kernel32.cpp
    win32/user32_gdi.cpp
    win32/advapi_shell_com.cpp
    win32/winmm_net.cpp
)
target_include_directories(bp_runtime_win32 PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/cpu"
    "${CMAKE_CURRENT_SOURCE_DIR}/win32"
    "${CMAKE_CURRENT_SOURCE_DIR}/video"
)
target_link_libraries(bp_runtime_win32 PUBLIC bp_runtime_cpu bp_runtime_video SDL3::SDL3 "-framework Security")
target_compile_options(bp_runtime_win32 PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)

add_library(bp_runtime_d3d9 STATIC
    d3d9/d3dx_hlsl_to_msl.cpp
    d3d9/d3d9_metal.mm
)
target_include_directories(bp_runtime_d3d9 PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/cpu"
    "${CMAKE_CURRENT_SOURCE_DIR}/win32"
    "${CMAKE_CURRENT_SOURCE_DIR}/d3d9"
)
target_link_libraries(bp_runtime_d3d9 PUBLIC
    bp_runtime_cpu
    SDL3::SDL3
    "-framework Metal"
    "-framework QuartzCore"
    "-framework Foundation"
    "-framework CoreGraphics"
    "-framework ImageIO"
)
target_compile_options(bp_runtime_d3d9 PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)
set_source_files_properties(d3d9/d3d9_metal.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")

add_library(bp_runtime_audio STATIC
    audio/dsound_coreaudio.mm
)
target_include_directories(bp_runtime_audio PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/cpu"
    "${CMAKE_CURRENT_SOURCE_DIR}/win32"
)
target_link_libraries(bp_runtime_audio PUBLIC
    bp_runtime_cpu
    "-framework AudioToolbox"
    "-framework CoreAudio"
    "-framework Foundation"
)
target_compile_options(bp_runtime_audio PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)

add_library(bp_runtime_input STATIC
    input/input_sdl.cpp
)
target_include_directories(bp_runtime_input PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/cpu"
    "${CMAKE_CURRENT_SOURCE_DIR}/win32"
)
target_link_libraries(bp_runtime_input PUBLIC
    bp_runtime_cpu
    SDL3::SDL3
)
target_compile_options(bp_runtime_input PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)

if(TARGET bp_game_recomp)
    add_executable(BurnoutParadise
        launcher/main.cpp
        launcher/macos_dialogs.mm
    )
    set_source_files_properties(launcher/macos_dialogs.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
    target_link_libraries(BurnoutParadise PRIVATE
        bp_game_recomp
        bp_runtime_d3d9
        bp_runtime_audio
        bp_runtime_input
        bp_runtime_video
        bp_runtime_win32
        bp_runtime_cpu
        SDL3::SDL3
        "-framework Metal"
        "-framework QuartzCore"
        "-framework AudioToolbox"
        "-framework CoreAudio"
        "-framework AVFoundation"
        "-framework CoreMedia"
        "-framework CoreVideo"
        "-framework Foundation"
        "-framework Security"
        "-framework Cocoa"
    )
endif()
