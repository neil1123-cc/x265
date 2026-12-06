# vim: syntax=cmake

check_symbol_exists(__rdtsc "intrin.h" HAVE_RDTSC)
# add X86 assembly files
if(X86)
enable_language(ASM_NASM)

if(MSVC_IDE)
    set(NASM_SRC checkasm-a.obj)
    add_custom_command(
        OUTPUT checkasm-a.obj
        COMMAND ${NASM_EXECUTABLE}
        ARGS ${NASM_FLAGS} ${CMAKE_CURRENT_SOURCE_DIR}/checkasm-a.asm -o checkasm-a.obj
        DEPENDS checkasm-a.asm)
else()
    set(NASM_SRC checkasm-a.asm)
endif()
endif(X86)

# add ARM assembly files
if(ARM OR CROSS_COMPILE_ARM)
    enable_language(ASM)
    set(NASM_SRC checkasm-arm.S)
    add_custom_command(
        OUTPUT checkasm-arm.obj
        COMMAND ${CMAKE_CXX_COMPILER}
        ARGS ${NASM_FLAGS} ${CMAKE_CURRENT_SOURCE_DIR}/checkasm-arm.S -o checkasm-arm.obj
        DEPENDS checkasm-arm.S)
endif(ARM OR CROSS_COMPILE_ARM)

# add PowerPC assembly files
if(POWER)
    set(NASM_SRC)
endif(POWER)

# add LoongArch64 assembly files
if(LOONGARCH64)
    enable_language(ASM)
    set(NASM_SRC checkasm-loongarch64.S)
    add_custom_command(
        OUTPUT checkasm-loongarch64.obj
        COMMAND ${CMAKE_CXX_COMPILER}
        ARGS ${NASM_FLAGS} ${CMAKE_CURRENT_SOURCE_DIR}/checkasm-loongarch64.S -o checkasm-loongarch64.obj
        DEPENDS checkasm-loongarch64.S)
endif(LOONGARCH64)

add_executable(TestBench ${NASM_SRC}
    testbench.cpp testharness.h
    pixelharness.cpp pixelharness.h
    mbdstharness.cpp mbdstharness.h
    ipfilterharness.cpp ipfilterharness.h
    intrapredharness.cpp intrapredharness.h
    mcstfharness.cpp mcstfharness.h
    paramharness.cpp
    headersharness.cpp
    seiharness.cpp
    frameharness.cpp
    ratecontrolharness.cpp
    motionharness.cpp
    ringmemharness.cpp
    threadingharness.cpp
    fileioharness.cpp)

target_link_libraries(TestBench x265-static ${PLATFORM_LIBS})
if(X265_CXX20_WARNING_OPTIONS)
    target_compile_options(TestBench PRIVATE ${X265_CXX20_WARNING_TARGET_OPTIONS})
endif()
if(HAVE_RDTSC)
    target_compile_definitions(TestBench PRIVATE HAVE_RDTSC=1)
endif()
if(LINKER_OPTIONS)
    if(EXTRA_LIB)
        list(APPEND LINKER_OPTIONS "-L..")
    endif(EXTRA_LIB)
    string(REPLACE ";" " " LINKER_OPTION_STR "${LINKER_OPTIONS}")
    set_target_properties(TestBench PROPERTIES LINK_FLAGS "${LINKER_OPTION_STR}")
endif()

if(ENABLE_CLI AND ENABLE_LSMASH)
    add_executable(Mp4Test mp4harness.cpp)
    target_include_directories(Mp4Test PRIVATE ${LSMASH_INCLUDE_DIRS})
    target_link_libraries(Mp4Test x265-static ${PLATFORM_LIBS})
    if(LINKER_OPTIONS)
        set_target_properties(Mp4Test PROPERTIES LINK_FLAGS "${LINKER_OPTION_STR}")
    endif()
endif()

if(ENABLE_CLI AND WIN32)
    add_executable(OutputStagingTest outputstagingharness.cpp)
    target_compile_options(OutputStagingTest PRIVATE ${X265_EXCEPTION_OPTIONS})
    target_link_libraries(OutputStagingTest x265-static ${PLATFORM_LIBS})
    if(LINKER_OPTIONS)
        set_target_properties(OutputStagingTest PROPERTIES LINK_FLAGS "${LINKER_OPTION_STR}")
    endif()
endif()

if(ENABLE_CLI AND ENABLE_VPYSYNTH)
    add_executable(VPYTest vpyharness.cpp ../input/vpy.cpp)
    target_include_directories(VPYTest PRIVATE ${VAPOURSYNTH_INCLUDE_DIR} ../input)
    target_link_libraries(VPYTest x265-static ${PLATFORM_LIBS})
    if(LINKER_OPTIONS)
        set_target_properties(VPYTest PROPERTIES LINK_FLAGS "${LINKER_OPTION_STR}")
    endif()
    add_library(VPYInterruptMock SHARED mock_vsscript_interrupt.cpp)
    target_include_directories(VPYInterruptMock PRIVATE ${VAPOURSYNTH_INCLUDE_DIR})
    target_compile_definitions(VPYInterruptMock PRIVATE VS_CORE_EXPORTS)
    target_link_libraries(VPYInterruptMock ${PLATFORM_LIBS})
endif()
