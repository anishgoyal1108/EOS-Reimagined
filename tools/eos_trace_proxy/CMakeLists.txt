cmake_minimum_required(VERSION 3.20)
project(eos_trace_proxy LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "eos_trace_proxy builds only as a Windows x64 DLL")
endif()

enable_language(ASM_MASM)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(EOS_TRACE_HEADERS "${CMAKE_CURRENT_LIST_DIR}/../../include/eos" CACHE PATH
    "Directory containing the vendored EOS SDK headers")
set(EOS_TRACE_ORIGINAL_DLL "" CACHE FILEPATH
    "Launcher-verified genuine EOS DLL used to preserve exact exports/ordinals")
# Keep this fixed: wrapped calls load EOSSDKOriginal.dll in trace_runtime.cpp,
# and PE forwarders must target the exact same module.
set(EOS_TRACE_FORWARD_MODULE "EOSSDKOriginal")

set(generated_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(proxy_def "${generated_dir}/eos_trace_proxy.def")
set(proxy_anchors "${generated_dir}/forwarder_anchors.cpp")
set(proxy_stubs "${generated_dir}/trace_stubs.asm")
set(proxy_manifest "${generated_dir}/proxy-exports.json")
set(generator_args
    --headers "${EOS_TRACE_HEADERS}"
    --wrapped "${CMAKE_CURRENT_LIST_DIR}/wrapped_exports.txt"
    --output "${proxy_def}"
    --anchors "${proxy_anchors}"
    --stubs "${proxy_stubs}"
    --manifest "${proxy_manifest}"
    --forward-module "${EOS_TRACE_FORWARD_MODULE}")
if(EOS_TRACE_ORIGINAL_DLL)
    list(APPEND generator_args --original "${EOS_TRACE_ORIGINAL_DLL}")
endif()

file(GLOB eos_headers CONFIGURE_DEPENDS "${EOS_TRACE_HEADERS}/*.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${eos_headers}
    "${CMAKE_CURRENT_LIST_DIR}/wrapped_exports.txt"
    "${CMAKE_CURRENT_LIST_DIR}/scripts/generate_proxy_def.py"
    "${CMAKE_CURRENT_LIST_DIR}/scripts/pe.py")
if(EOS_TRACE_ORIGINAL_DLL)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${EOS_TRACE_ORIGINAL_DLL}")
endif()
file(MAKE_DIRECTORY "${generated_dir}")
execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/scripts/generate_proxy_def.py" ${generator_args}
    RESULT_VARIABLE generate_result
    COMMAND_ERROR_IS_FATAL ANY)

add_library(eos_trace_proxy SHARED
    src/proxy.cpp
    src/flush_policy.h
    src/trace_runtime.cpp
    src/trace_runtime.h
    "${proxy_anchors}"
    "${proxy_stubs}"
    "${proxy_def}")
target_compile_features(eos_trace_proxy PRIVATE cxx_std_17)
target_include_directories(eos_trace_proxy PRIVATE "${EOS_TRACE_HEADERS}/..")
target_link_libraries(eos_trace_proxy PRIVATE bcrypt)
target_compile_definitions(eos_trace_proxy PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:EOS_MONOLITHIC=1>
    $<$<COMPILE_LANGUAGE:CXX>:WIN32_LEAN_AND_MEAN>
    $<$<COMPILE_LANGUAGE:CXX>:NOMINMAX>
    $<$<COMPILE_LANGUAGE:CXX>:UNICODE>
    $<$<COMPILE_LANGUAGE:CXX>:_UNICODE>)
if(MSVC)
    target_compile_options(eos_trace_proxy PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:/W4>
        $<$<COMPILE_LANGUAGE:CXX>:/permissive->
        # A managed callback can cross this DLL as Windows structured unwinding. /EHa is required
        # for tick_scope and callback-context destructors to clear their thread-local/owned state.
        $<$<COMPILE_LANGUAGE:CXX>:/EHa>)
endif()
set_target_properties(eos_trace_proxy PROPERTIES
    OUTPUT_NAME "EOSSDK-Win64-Shipping"
    PREFIX ""
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin")
set_property(TARGET eos_trace_proxy APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/scripts/verify_exports.py")

if(EOS_TRACE_ORIGINAL_DLL)
    add_custom_command(TARGET eos_trace_proxy POST_BUILD
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/scripts/verify_exports.py"
            --proxy "$<TARGET_FILE:eos_trace_proxy>"
            --original "${EOS_TRACE_ORIGINAL_DLL}"
            --headers "${EOS_TRACE_HEADERS}"
            --wrapped "${CMAKE_CURRENT_LIST_DIR}/wrapped_exports.txt"
            --manifest "${proxy_manifest}"
            --forward-module "${EOS_TRACE_FORWARD_MODULE}"
            --json-report "${generated_dir}/export-parity.json"
        VERBATIM
        COMMENT "Verifying exact proxy/original export parity and PE routing")
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(eos_trace_flush_policy_tests tests/flush_policy_tests.cpp)
    target_compile_features(eos_trace_flush_policy_tests PRIVATE cxx_std_17)
    target_include_directories(eos_trace_flush_policy_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}/src")
    add_test(NAME eos_trace_proxy_flush_policy COMMAND eos_trace_flush_policy_tests)

    add_library(eos_trace_forwarder_smoke SHARED
        tests/forwarder_smoke.cpp tests/forwarder_smoke.def)
    if(NOT EOS_TRACE_ORIGINAL_DLL)
        add_library(eos_trace_fake_original SHARED tests/fake_original.cpp)
        target_include_directories(eos_trace_fake_original PRIVATE "${EOS_TRACE_HEADERS}/..")
        target_compile_definitions(eos_trace_fake_original PRIVATE EOS_BUILD_DLL=1 WIN32_LEAN_AND_MEAN NOMINMAX)
        set_target_properties(eos_trace_fake_original PROPERTIES
            OUTPUT_NAME "EOSSDKOriginal" PREFIX ""
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin")

        add_executable(eos_trace_copy_error_probe tests/copy_error_probe.cpp)
        target_include_directories(eos_trace_copy_error_probe PRIVATE "${EOS_TRACE_HEADERS}/..")
        target_compile_definitions(eos_trace_copy_error_probe PRIVATE EOS_MONOLITHIC=1 WIN32_LEAN_AND_MEAN NOMINMAX)
        add_dependencies(eos_trace_copy_error_probe eos_trace_proxy eos_trace_fake_original)

        add_executable(eos_trace_legacy_layout_probe tests/legacy_layout_probe.cpp)
        target_include_directories(eos_trace_legacy_layout_probe PRIVATE "${EOS_TRACE_HEADERS}/..")
        target_compile_definitions(eos_trace_legacy_layout_probe PRIVATE EOS_MONOLITHIC=1 WIN32_LEAN_AND_MEAN NOMINMAX)
        add_dependencies(eos_trace_legacy_layout_probe eos_trace_proxy eos_trace_fake_original)

        add_executable(eos_trace_m6_evidence_probe tests/m6_evidence_probe.cpp)
        target_include_directories(eos_trace_m6_evidence_probe PRIVATE "${EOS_TRACE_HEADERS}/..")
        target_compile_definitions(eos_trace_m6_evidence_probe PRIVATE EOS_MONOLITHIC=1 WIN32_LEAN_AND_MEAN NOMINMAX)
        add_dependencies(eos_trace_m6_evidence_probe eos_trace_proxy eos_trace_fake_original)

        add_test(NAME eos_trace_proxy_export_shape
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/tests/test_proxy_image.py"
                --proxy "$<TARGET_FILE:eos_trace_proxy>"
                --headers "${EOS_TRACE_HEADERS}"
                --wrapped "${CMAKE_CURRENT_LIST_DIR}/wrapped_exports.txt"
                --forward-module "${EOS_TRACE_FORWARD_MODULE}")
        add_test(NAME eos_trace_proxy_runtime_smoke
            COMMAND "$<TARGET_FILE:eos_trace_copy_error_probe>" "$<TARGET_FILE:eos_trace_proxy>")
        add_test(NAME eos_trace_proxy_legacy_layout
            COMMAND "$<TARGET_FILE:eos_trace_legacy_layout_probe>" "$<TARGET_FILE:eos_trace_proxy>")
        add_test(NAME eos_trace_proxy_paired_runtime
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/tests/test_paired_runtime.py"
                --probe "$<TARGET_FILE:eos_trace_copy_error_probe>"
                --proxy "$<TARGET_FILE:eos_trace_proxy>")
        add_test(NAME eos_trace_proxy_m6_evidence
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/tests/test_m6_evidence.py"
                --probe "$<TARGET_FILE:eos_trace_m6_evidence_probe>"
                --proxy "$<TARGET_FILE:eos_trace_proxy>")
    else()
        # Static PE inspection only: this test reads the launcher DLL's export
        # table and bytes but never loads or executes it.
        add_test(NAME eos_trace_proxy_original_export_parity
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/scripts/verify_exports.py"
                --proxy "$<TARGET_FILE:eos_trace_proxy>"
                --original "${EOS_TRACE_ORIGINAL_DLL}"
                --headers "${EOS_TRACE_HEADERS}"
                --wrapped "${CMAKE_CURRENT_LIST_DIR}/wrapped_exports.txt"
                --manifest "${proxy_manifest}"
                --forward-module "${EOS_TRACE_FORWARD_MODULE}"
                --json-report "${generated_dir}/export-parity.json")
    endif()
    add_test(NAME eos_trace_proxy_manifest_summary
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/tests/test_summarize.py")
    add_test(NAME eos_trace_proxy_manifest_independent_union
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_LIST_DIR}/tests/test_merge_capture_summaries.py")
    add_test(NAME eos_trace_proxy_pe_export_aliases
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/tests/test_pe_aliases.py")
    add_test(NAME eos_trace_proxy_native_forwarder_smoke
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/tests/test_forwarder_image.py"
            --image "$<TARGET_FILE:eos_trace_forwarder_smoke>")
endif()
