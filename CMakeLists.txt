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

find_program(LLVM_CONFIG_EXECUTABLE NAMES llvm-config)
set(CGUARD_LLVM_INCLUDE_HINTS "")
set(CGUARD_LLVM_LIB_HINTS "")
if(LLVM_CONFIG_EXECUTABLE)
    execute_process(
        COMMAND ${LLVM_CONFIG_EXECUTABLE} --includedir
        OUTPUT_VARIABLE CGUARD_LLVM_INCLUDEDIR
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    execute_process(
        COMMAND ${LLVM_CONFIG_EXECUTABLE} --libdir
        OUTPUT_VARIABLE CGUARD_LLVM_LIBDIR
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(CGUARD_LLVM_INCLUDEDIR)
        list(APPEND CGUARD_LLVM_INCLUDE_HINTS "${CGUARD_LLVM_INCLUDEDIR}")
    endif()
    if(CGUARD_LLVM_LIBDIR)
        list(APPEND CGUARD_LLVM_LIB_HINTS "${CGUARD_LLVM_LIBDIR}")
    endif()
endif()

find_program(CLANG_EXECUTABLE clang)
set(CGUARD_CLANG_RESOURCE_DIR "")
if(CLANG_EXECUTABLE)
    execute_process(
        COMMAND ${CLANG_EXECUTABLE} -print-resource-dir
        OUTPUT_VARIABLE CGUARD_CLANG_RESOURCE_DIR
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
endif()

find_path(LIBCLANG_INCLUDE_DIR
    NAMES clang-c/Index.h
    HINTS ${CGUARD_LLVM_INCLUDE_HINTS}
)
find_library(LIBCLANG_LIBRARY
    NAMES clang libclang
    HINTS ${CGUARD_LLVM_LIB_HINTS}
)

if(NOT LIBCLANG_INCLUDE_DIR OR NOT LIBCLANG_LIBRARY)
    message(FATAL_ERROR
        "libclang not found (LIBCLANG_INCLUDE_DIR='${LIBCLANG_INCLUDE_DIR}', "
        "LIBCLANG_LIBRARY='${LIBCLANG_LIBRARY}'). "
        "Install libclang development headers and library.")
endif()

add_library(cguard_core STATIC
    src/analysis/alias/alias.c
    src/analysis/borrow/borrow.c
    src/analysis/dataflow/dataflow.c
    src/analysis/escape/escape.c
    src/analysis/interprocedural/summaries.c
    src/analysis/lifetime/lifetime.c
    src/analysis/memory_safety/detectors.c
    src/analysis/ownership/inference.c
    src/analysis/ownership/resources.c
    src/analysis/points_to/points_to.c
    src/analysis/points_to/points_to_build.c
    src/analysis/points_to/points_to_flow.c
    src/cfg/cfg.c
    src/cfg/callgraph.c
    src/cli/cli.c
    src/config/config.c
    src/contracts/contracts.c
    src/diagnostics/diagnostic.c
    src/diagnostics/contract_validation.c
    src/frontend/ast.c
    src/frontend/ast_extract.c
    src/frontend/frontend.c
    src/frontend/frontend_common.c
    src/frontend/ir_lower.c
    src/ir/ir_expr.c
    src/ir/ir_module.c
    src/ir/ir_stmt.c
    src/project/compile_commands.c
    src/project/incremental.c
    src/project/project.c
)
target_include_directories(cguard_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_include_directories(cguard_core
    SYSTEM PRIVATE
        ${LIBCLANG_INCLUDE_DIR}
)
target_compile_definitions(cguard_core
    PUBLIC
        CGUARD_VERSION="${PROJECT_VERSION}"
    PRIVATE
        _POSIX_C_SOURCE=200809L
        CGUARD_CLANG_RESOURCE_DIR="${CGUARD_CLANG_RESOURCE_DIR}"
)
target_link_libraries(cguard_core
    PUBLIC
        cguard_compile_options
    PRIVATE
        ${LIBCLANG_LIBRARY}
)

add_executable(cguard
    src/main.c
)
target_link_libraries(cguard
    PRIVATE
        cguard_core
)

if(BUILD_TESTING)
    add_executable(cguard_smoke_test tests/test_smoke.c)
    target_link_libraries(cguard_smoke_test PRIVATE cguard_compile_options)
    add_test(NAME cguard_smoke_test COMMAND cguard_smoke_test)

    add_executable(cguard_unit_cli_test tests/unit/test_cli.c)
    target_link_libraries(cguard_unit_cli_test PRIVATE cguard_core)
    target_compile_definitions(cguard_unit_cli_test PRIVATE _POSIX_C_SOURCE=200809L)
    add_test(NAME cguard_unit_cli_test COMMAND cguard_unit_cli_test)

    add_executable(cguard_unit_project_test tests/unit/test_project.c)
    target_link_libraries(cguard_unit_project_test PRIVATE cguard_core)
    target_compile_definitions(cguard_unit_project_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
    )
    add_test(NAME cguard_unit_project_test COMMAND cguard_unit_project_test)

    add_executable(cguard_unit_frontend_test tests/unit/test_frontend.c)
    target_link_libraries(cguard_unit_frontend_test PRIVATE cguard_core)
    target_compile_definitions(cguard_unit_frontend_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
    )
    add_test(NAME cguard_unit_frontend_test COMMAND cguard_unit_frontend_test)

    add_executable(cguard_unit_ir_test tests/unit/test_ir.c)
    target_link_libraries(cguard_unit_ir_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_ir_test COMMAND cguard_unit_ir_test)

    add_executable(cguard_unit_cfg_test tests/unit/test_cfg.c)
    target_link_libraries(cguard_unit_cfg_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_cfg_test COMMAND cguard_unit_cfg_test)

    add_executable(cguard_unit_callgraph_test tests/unit/test_callgraph.c)
    target_link_libraries(cguard_unit_callgraph_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_callgraph_test COMMAND cguard_unit_callgraph_test)

    add_executable(cguard_unit_worklist_test tests/unit/test_worklist.c)
    target_link_libraries(cguard_unit_worklist_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_worklist_test COMMAND cguard_unit_worklist_test)

    add_executable(cguard_unit_pointsto_test tests/unit/test_points_to.c)
    target_link_libraries(cguard_unit_pointsto_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_pointsto_test COMMAND cguard_unit_pointsto_test)

    add_executable(cguard_unit_pointsto_flow_test tests/unit/test_points_to_flow.c)
    target_link_libraries(cguard_unit_pointsto_flow_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_pointsto_flow_test COMMAND cguard_unit_pointsto_flow_test)

    add_executable(cguard_unit_alias_test tests/unit/test_alias.c)
    target_link_libraries(cguard_unit_alias_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_alias_test COMMAND cguard_unit_alias_test)

    add_executable(cguard_unit_resource_test tests/unit/test_resources.c)
    target_link_libraries(cguard_unit_resource_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_resource_test COMMAND cguard_unit_resource_test)

    add_executable(cguard_unit_ownership_test tests/unit/test_ownership.c)
    target_link_libraries(cguard_unit_ownership_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_ownership_test COMMAND cguard_unit_ownership_test)

    add_executable(cguard_unit_memory_safety_test tests/unit/test_memory_safety.c)
    target_link_libraries(cguard_unit_memory_safety_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_memory_safety_test COMMAND cguard_unit_memory_safety_test)

    add_executable(cguard_unit_summaries_test tests/unit/test_summaries.c)
    target_link_libraries(cguard_unit_summaries_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_summaries_test COMMAND cguard_unit_summaries_test)

    add_executable(cguard_unit_config_test tests/unit/test_config.c)
    target_link_libraries(cguard_unit_config_test PRIVATE cguard_core)
    target_compile_definitions(cguard_unit_config_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
    )
    add_test(NAME cguard_unit_config_test COMMAND cguard_unit_config_test)

    add_executable(cguard_unit_contracts_test tests/unit/test_contracts.c)
    target_link_libraries(cguard_unit_contracts_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_contracts_test COMMAND cguard_unit_contracts_test)

    add_executable(cguard_unit_contract_validation_test
        tests/unit/test_contract_validation.c)
    target_link_libraries(cguard_unit_contract_validation_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_contract_validation_test
        COMMAND cguard_unit_contract_validation_test)

    add_executable(cguard_unit_borrow_test tests/unit/test_borrow.c)
    target_link_libraries(cguard_unit_borrow_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_borrow_test COMMAND cguard_unit_borrow_test)

    add_executable(cguard_unit_lifetime_test tests/unit/test_lifetime.c)
    target_link_libraries(cguard_unit_lifetime_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_lifetime_test COMMAND cguard_unit_lifetime_test)

    add_executable(cguard_regression_summaries_test
        tests/regression/test_summaries_regression.c)
    target_link_libraries(cguard_regression_summaries_test PRIVATE cguard_core)
    target_compile_definitions(cguard_regression_summaries_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/regression/fixtures"
    )
    add_test(NAME cguard_regression_summaries_test
        COMMAND cguard_regression_summaries_test)

    add_executable(cguard_regression_memory_safety_test
        tests/regression/test_memory_safety_regression.c)
    target_link_libraries(cguard_regression_memory_safety_test PRIVATE cguard_core)
    target_compile_definitions(cguard_regression_memory_safety_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/regression/fixtures"
    )
    add_test(NAME cguard_regression_memory_safety_test
        COMMAND cguard_regression_memory_safety_test)

    add_executable(cguard_regression_contracts_test
        tests/regression/test_contracts_regression.c)
    target_link_libraries(cguard_regression_contracts_test PRIVATE cguard_core)
    target_compile_definitions(cguard_regression_contracts_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/regression/fixtures"
    )
    add_test(NAME cguard_regression_contracts_test
        COMMAND cguard_regression_contracts_test)

    add_executable(cguard_regression_borrow_test
        tests/regression/test_borrow_regression.c)
    target_link_libraries(cguard_regression_borrow_test PRIVATE cguard_core)
    target_compile_definitions(cguard_regression_borrow_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/regression/fixtures"
    )
    add_test(NAME cguard_regression_borrow_test
        COMMAND cguard_regression_borrow_test)

    add_executable(cguard_regression_lifetime_test
        tests/regression/test_lifetime_regression.c)
    target_link_libraries(cguard_regression_lifetime_test PRIVATE cguard_core)
    target_compile_definitions(cguard_regression_lifetime_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/regression/fixtures"
    )
    add_test(NAME cguard_regression_lifetime_test
        COMMAND cguard_regression_lifetime_test)

    add_executable(cguard_regression_escapes_test
        tests/regression/test_escapes_regression.c)
    target_link_libraries(cguard_regression_escapes_test PRIVATE cguard_core)
    target_compile_definitions(cguard_regression_escapes_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/regression/fixtures"
    )
    add_test(NAME cguard_regression_escapes_test
        COMMAND cguard_regression_escapes_test)

    add_executable(cguard_regression_incremental_test
        tests/regression/test_incremental_regression.c)
    target_link_libraries(cguard_regression_incremental_test PRIVATE cguard_core)
    target_compile_definitions(cguard_regression_incremental_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/regression/fixtures"
            _POSIX_C_SOURCE=200809L
    )
    add_test(NAME cguard_regression_incremental_test
        COMMAND cguard_regression_incremental_test)

    add_executable(cguard_regression_compat_test tests/regression/test_compat_regression.c)
    target_link_libraries(cguard_regression_compat_test PRIVATE cguard_core)
    target_compile_definitions(cguard_regression_compat_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/regression/fixtures"
    )
    add_test(NAME cguard_regression_compat_test COMMAND cguard_regression_compat_test)

    add_executable(cguard_regression_quality_test tests/regression/test_quality_regression.c)
    target_link_libraries(cguard_regression_quality_test PRIVATE cguard_core)
    target_compile_definitions(cguard_regression_quality_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/regression/fixtures"
    )
    add_test(NAME cguard_regression_quality_test COMMAND cguard_regression_quality_test)

    add_executable(cguard_unit_diagnostic_test tests/unit/test_diagnostic.c)
    target_link_libraries(cguard_unit_diagnostic_test PRIVATE cguard_core)
    add_test(NAME cguard_unit_diagnostic_test COMMAND cguard_unit_diagnostic_test)

    add_executable(cguard_bench_alias_test tests/benchmarks/test_alias_benchmark.c)
    target_link_libraries(cguard_bench_alias_test PRIVATE cguard_core)
    target_include_directories(cguard_bench_alias_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit)
    target_compile_definitions(cguard_bench_alias_test PRIVATE _POSIX_C_SOURCE=200809L)
    add_test(NAME cguard_bench_alias_test COMMAND cguard_bench_alias_test)

    add_executable(cguard_bench_context_test tests/benchmarks/test_context_benchmark.c)
    target_link_libraries(cguard_bench_context_test PRIVATE cguard_core)
    target_include_directories(cguard_bench_context_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit)
    target_compile_definitions(cguard_bench_context_test PRIVATE _POSIX_C_SOURCE=200809L)
    add_test(NAME cguard_bench_context_test COMMAND cguard_bench_context_test)

    add_executable(cguard_bench_real_project_test
        tests/benchmarks/test_real_project_benchmark.c)
    target_link_libraries(cguard_bench_real_project_test PRIVATE cguard_core)
    target_include_directories(cguard_bench_real_project_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit)
    target_compile_definitions(cguard_bench_real_project_test PRIVATE _POSIX_C_SOURCE=200809L)
    add_test(NAME cguard_bench_real_project_test COMMAND cguard_bench_real_project_test)

    add_executable(cguard_unit_frontend_ir_test tests/unit/test_frontend_ir.c)
    target_link_libraries(cguard_unit_frontend_ir_test PRIVATE cguard_core)
    target_compile_definitions(cguard_unit_frontend_ir_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
    )
    add_test(NAME cguard_unit_frontend_ir_test COMMAND cguard_unit_frontend_ir_test)

    add_executable(cguard_unit_incremental_test tests/unit/test_incremental.c)
    target_link_libraries(cguard_unit_incremental_test PRIVATE cguard_core)
    target_compile_definitions(cguard_unit_incremental_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
            _POSIX_C_SOURCE=200809L
    )
    add_test(NAME cguard_unit_incremental_test COMMAND cguard_unit_incremental_test)

    add_executable(cguard_integration_frontend_eval_test tests/integration/test_frontend_eval.c)
    target_link_libraries(cguard_integration_frontend_eval_test PRIVATE cguard_core)
    target_compile_definitions(cguard_integration_frontend_eval_test
        PRIVATE
            CGUARD_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
            CGUARD_TEST_BINARY_DIR="${CMAKE_CURRENT_BINARY_DIR}"
    )
    add_test(NAME cguard_integration_frontend_eval_test
        COMMAND cguard_integration_frontend_eval_test)
endif()
