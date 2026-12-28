cmake_minimum_required(VERSION 3.20)

project(cguard VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(CGUARD_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(CGUARD_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

add_library(cguard_compile_options INTERFACE)

if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(cguard_compile_options INTERFACE
        -Wall
        -Wextra
        -Wpedantic
    )

    if(CGUARD_WARNINGS_AS_ERRORS)
        target_compile_options(cguard_compile_options INTERFACE -Werror)
    endif()

    if(CGUARD_ENABLE_SANITIZERS)
        target_compile_options(cguard_compile_options INTERFACE
            -fsanitize=address,undefined
            -fno-omit-frame-pointer
        )
        target_link_options(cguard_compile_options INTERFACE
            -fsanitize=address,undefined
        )
    endif()
endif()

include(CTest)

if(BUILD_TESTING)
    add_executable(cguard_smoke_test tests/test_smoke.c)
    target_link_libraries(cguard_smoke_test PRIVATE cguard_compile_options)
    add_test(NAME cguard_smoke_test COMMAND cguard_smoke_test)
endif()
