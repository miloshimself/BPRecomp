add_executable(bp_recomp
    src/pe_image.cpp
    src/cfg_analyzer.cpp
    src/lifter.cpp
    src/lifter_fpu.cpp
    src/lifter_simd.cpp
    src/emitter.cpp
    src/main.cpp
)

target_include_directories(bp_recomp PRIVATE src)
target_link_libraries(bp_recomp PRIVATE capstone)
target_compile_options(bp_recomp PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)

add_executable(bp_recomp_aems
    src/pe_image.cpp
    src/cfg_analyzer.cpp
    src/lifter.cpp
    src/lifter_fpu.cpp
    src/lifter_simd.cpp
    src/aems_recomp.cpp
)
target_include_directories(bp_recomp_aems PRIVATE src)
target_link_libraries(bp_recomp_aems PRIVATE capstone z)
target_compile_options(bp_recomp_aems PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
