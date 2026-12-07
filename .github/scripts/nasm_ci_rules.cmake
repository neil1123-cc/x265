if((WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux") AND CMAKE_GENERATOR STREQUAL "Ninja" AND ASM_DIALECT STREQUAL "_NASM")
    find_program(X265_NASM_PYTHON NAMES python python3 REQUIRED NO_CACHE)
    set(launcher "${CMAKE_CURRENT_LIST_DIR}/cache_nasm.py")
    string(REPLACE " <SOURCE>" " --reproducible -MD <DEP_FILE> -MT <DEP_TARGET> <SOURCE>"
        rule "${CMAKE_ASM_NASM_COMPILE_OBJECT}")
    set(CMAKE_ASM_NASM_COMPILE_OBJECT "\"${X265_NASM_PYTHON}\" \"${launcher}\" ${rule}")
endif()
