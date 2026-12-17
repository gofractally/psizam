# ── psizam tests ───────────────────────────────────────────────────────────────

configure_file(wasm_config.hpp.in ${CMAKE_CURRENT_BINARY_DIR}/wasm_config.hpp)
include_directories(${CMAKE_CURRENT_BINARY_DIR})

if(PSIZAM_ENABLE_FUZZ_TESTS)
   add_subdirectory(fuzz)
endif()

enable_testing()

add_executable(psizam_proper_tail_tests proper_tail_tests.cpp)
target_link_libraries(psizam_proper_tail_tests PRIVATE psizam psizam-exec Catch2::Catch2)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(psizam_proper_tail_tests PRIVATE psizam-llvm)
endif()
target_compile_definitions(psizam_proper_tail_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   PROPER_TAIL_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail.wasm"
   PROPER_TAIL_LARGE_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail_large.wasm"
   PROPER_TAIL_IMPORT_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail_import.wasm")
add_test(NAME psizam_proper_tail_tests COMMAND psizam_proper_tail_tests)
set_tests_properties(psizam_proper_tail_tests PROPERTIES TIMEOUT 60 LABELS "execution;resource;abi")
# WABT removes opt-in switches when proposals become enabled by default.
# Keep compiling the required fixtures; an unsupported opcode must still fail.
find_program(PSIZAM_WAT2WASM wat2wasm REQUIRED)
find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
execute_process(COMMAND "${PSIZAM_WAT2WASM}" --help
   OUTPUT_VARIABLE _wat2wasm_help RESULT_VARIABLE _wat2wasm_help_result)
if(NOT _wat2wasm_help_result EQUAL 0)
   message(FATAL_ERROR "Cannot inspect wat2wasm feature switches: ${PSIZAM_WAT2WASM}")
endif()
set(PSIZAM_WAT2WASM_FEATURE_FLAGS)
foreach(_flag --enable-tail-call --enable-relaxed-simd)
   if(_wat2wasm_help MATCHES "${_flag}([ \r\n]|$)")
      list(APPEND PSIZAM_WAT2WASM_FEATURE_FLAGS "${_flag}")
   endif()
endforeach()
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/proper_tail.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" ${PSIZAM_WAT2WASM_FEATURE_FLAGS}
      "${CMAKE_CURRENT_SOURCE_DIR}/proper_tail.wat" -o "${CMAKE_CURRENT_BINARY_DIR}/proper_tail.wasm"
   DEPENDS proper_tail.wat VERBATIM)
add_custom_target(psizam_proper_tail_fixture DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/proper_tail.wasm")
add_dependencies(psizam_proper_tail_tests psizam_proper_tail_fixture)
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_large.wasm" "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_import.wasm"
   COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/generate_proper_tail_large.py"
      "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_large.wat" "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_import.wat"
   COMMAND "${PSIZAM_WAT2WASM}" ${PSIZAM_WAT2WASM_FEATURE_FLAGS}
      "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_large.wat" -o "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_large.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" ${PSIZAM_WAT2WASM_FEATURE_FLAGS}
      "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_import.wat" -o "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_import.wasm"
   DEPENDS generate_proper_tail_large.py VERBATIM)
add_custom_target(psizam_proper_tail_large_fixture DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_large.wasm" "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_import.wasm")
add_dependencies(psizam_proper_tail_tests psizam_proper_tail_large_fixture)
add_subdirectory(validation)

add_executable(psizam_compile_reactor_test compile_reactor_test.cpp)
target_link_libraries(psizam_compile_reactor_test PRIVATE psizam psizam-exec)
add_test(NAME psizam_compile_reactor_test COMMAND psizam_compile_reactor_test)
set_tests_properties(psizam_compile_reactor_test PROPERTIES TIMEOUT 30)

# ── Spec tests ─────────────────────────────────────────────────────────────────

set(WASM_TESTSUITE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/spec/testsuite)
find_program(WAST2JSON wast2json)

if(PSIZAM_ENABLE_SPEC_TESTS AND NOT WAST2JSON)
   message(FATAL_ERROR "wast2json not found. Install wabt: https://github.com/WebAssembly/wabt")
endif()

set(SPEC_TESTS)

# wast2json features: match --enable-all *except* --enable-compact-imports, a
# WABT-specific non-standard multi-import encoding that psizam's parser does
# not accept. Newer testsuite .wast files rely on most of the other features.
#
# Probe each flag against the installed wast2json — older wabt builds reject
# unknown flags entirely (whole invocation fails), which used to make the
# "missing wast2json features" failure cascade through the whole spec-test
# build and block everything else. Drop unsupported flags so the build only
# loses the .wast files that genuinely need them.
execute_process(COMMAND ${WAST2JSON} --help OUTPUT_VARIABLE _wast2json_help ERROR_QUIET)
set(WAST2JSON_FEATURES "")
foreach(_feat
      enable-exceptions
      enable-threads
      enable-function-references
      enable-tail-call
      enable-annotations
      enable-code-metadata
      enable-gc
      enable-memory64
      enable-multi-memory
      enable-extended-const
      enable-relaxed-simd
      enable-custom-page-sizes
      enable-wide-arithmetic)
   if(_wast2json_help MATCHES "--${_feat}( |\n)")
      list(APPEND WAST2JSON_FEATURES "--${_feat}")
   else()
      message(STATUS "wast2json: skipping unsupported flag --${_feat}")
   endif()
endforeach()
set(SPEC_TEST_HELPER ${CMAKE_CURRENT_SOURCE_DIR}/spec_test_helpers.sh)

macro(add_spec_test_impl name source)
   list(APPEND SPEC_TESTS ${CMAKE_CURRENT_SOURCE_DIR}/spec/${name}_tests.cpp)
   # Generated .json. wast2json can fail on .wast files using features the
   # installed wabt doesn't support (e.g. memory64 alignment values too large
   # for older wabts). The helper script tolerates failure by emitting an
   # empty .json so downstream targets can detect "regen unavailable" and
   # fall back to the existing checked-in *_tests.cpp without taking the
   # whole build down.
   add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/spec/${name}.json
      COMMAND ${SPEC_TEST_HELPER} wast2json ${WAST2JSON} ${WAST2JSON_FEATURES} --no-check ${source} ${CMAKE_CURRENT_BINARY_DIR}/spec/${name}.json
      WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/wasms
      DEPENDS ${source} ${SPEC_TEST_HELPER}
   )
   # _tests.cpp regen: re-runs only when .json is non-empty (wast2json
   # succeeded). Empty json means we keep the checked-in cpp.
   add_custom_command(OUTPUT ${CMAKE_CURRENT_SOURCE_DIR}/spec/${name}_tests.cpp
      COMMAND ${SPEC_TEST_HELPER} gen_tests $<TARGET_FILE:spec_test_generator> ${CMAKE_CURRENT_BINARY_DIR}/spec/${name}.json ${CMAKE_BINARY_DIR}/wasms ${CMAKE_CURRENT_SOURCE_DIR}/spec/${name}_tests.cpp
      DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/spec/${name}.json spec_test_generator ${SPEC_TEST_HELPER})
endmacro()

macro(add_spec_test name)
   add_spec_test_impl(${name} ${WASM_TESTSUITE_DIR}/${name}.wast)
endmacro()

if(PSIZAM_ENABLE_SPEC_TESTS)

foreach(testcase address align binary binary-leb128 block br br_if br_table call_indirect
                 call comments const conversions custom data
                 elem bulk memory_init memory_fill memory_copy table_init table_copy
                 endianness f32 f32_bitwise f32_cmp f64 f64_bitwise f64_cmp
                 fac float_exprs float_literals float_memory float_misc forward
                 func func_ptrs global i32 i64 if int_exprs int_literals labels left-to-right
                 load local_get local_set local_tee loop memory
                 memory_redundancy memory_grow memory_size memory_trap names nop return
                 select stack start store switch
                 table_get table_set table_grow table_size table_fill
                 token traps type
                 unreachable unreached-invalid unwind
                 utf8-custom-section-id utf8-import-field utf8-import-module
                 )
   add_spec_test(${testcase})
endforeach()


# Tail-call tests moved into the testsuite root. Regenerate both assertions and
# fixtures from the same pinned source, as for the other spec tests.
foreach(testcase return_call return_call_indirect)
   if(EXISTS ${WASM_TESTSUITE_DIR}/${testcase}.wast)
      add_spec_test(${testcase})
   elseif(EXISTS ${WASM_TESTSUITE_DIR}/proposals/tail-call/${testcase}.wast)
      add_spec_test_impl(${testcase} ${WASM_TESTSUITE_DIR}/proposals/tail-call/${testcase}.wast)
   else()
      message(FATAL_ERROR "Missing tail-call spec source: ${testcase}.wast")
   endif()
endforeach()

add_spec_test_impl(e_block ${CMAKE_CURRENT_SOURCE_DIR}/spec/extra/block.wast)
add_spec_test_impl(e_function ${CMAKE_CURRENT_SOURCE_DIR}/spec/extra/function.wast)
add_spec_test_impl(e_globals ${CMAKE_CURRENT_SOURCE_DIR}/spec/extra/globals.wast)
add_spec_test_impl(e_locals ${CMAKE_CURRENT_SOURCE_DIR}/spec/extra/locals.wast)
add_spec_test_impl(e_module ${CMAKE_CURRENT_SOURCE_DIR}/spec/extra/module.wast)
add_spec_test_impl(e_table ${CMAKE_CURRENT_SOURCE_DIR}/spec/extra/table.wast)
add_spec_test_impl(e_simd ${CMAKE_CURRENT_SOURCE_DIR}/spec/extra/simd.wast)

add_executable(psizam_spec_tests main.cpp ${SPEC_TESTS})
set(SCALAR_SPEC_SOURCES ${SPEC_TESTS})
target_link_libraries(psizam_spec_tests psizam psizam-exec Catch2::Catch2)
target_include_directories(psizam_spec_tests PUBLIC
   ${CMAKE_CURRENT_SOURCE_DIR}
   ${CMAKE_CURRENT_SOURCE_DIR}/../include
   ${CMAKE_CURRENT_BINARY_DIR}/spec
)
target_compile_definitions(psizam_spec_tests PUBLIC CATCH_CONFIG_NO_POSIX_SIGNALS)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(psizam_spec_tests psizam-llvm)
endif()
catch_discover_tests(psizam_spec_tests)

set(SPEC_TESTS)
set(SIMD_TESTS
    simd_address simd_align simd_bit_shift simd_bitwise simd_boolean simd_const
    simd_conversions
    simd_f32x4 simd_f32x4_arith simd_f32x4_cmp simd_f32x4_pmin_pmax simd_f32x4_rounding
    simd_f64x2 simd_f64x2_arith simd_f64x2_cmp simd_f64x2_pmin_pmax simd_f64x2_rounding
    simd_i8x16_arith simd_i8x16_arith2 simd_i8x16_cmp simd_i8x16_sat_arith
    simd_i16x8_arith simd_i16x8_arith2 simd_i16x8_cmp simd_i16x8_extadd_pairwise_i8x16
    simd_i16x8_extmul_i8x16 simd_i16x8_q15mulr_sat_s simd_i16x8_sat_arith
    simd_i32x4_arith simd_i32x4_arith2 simd_i32x4_cmp simd_i32x4_dot_i16x8
    simd_i32x4_extadd_pairwise_i16x8 simd_i32x4_extmul_i16x8
    simd_i32x4_trunc_sat_f32x4 simd_i32x4_trunc_sat_f64x2
    simd_i64x2_arith simd_i64x2_arith2 simd_i64x2_cmp simd_i64x2_extmul_i32x4
    simd_int_to_int_extend simd_lane simd_load
    simd_load8_lane simd_load16_lane simd_load32_lane simd_load64_lane
    simd_load_extend simd_load_splat simd_load_zero
    simd_splat simd_store
    simd_store8_lane simd_store16_lane simd_store32_lane simd_store64_lane
    simd_select simd_linking
    i16x8_relaxed_q15mulr_s i32x4_relaxed_trunc i8x16_relaxed_swizzle
    relaxed_dot_product relaxed_laneselect relaxed_madd_nmadd relaxed_min_max
)
# SIMD tests — regenerate both .wasm and _tests.cpp from the testsuite .wast.
# Previously the _tests.cpp was checked-in-only; a submodule bump produced
# .wasm files whose bytes no longer matched the stale .cpp assertions,
# manifesting as ~784 bogus failures. Treat SIMD the same as normal spec
# tests so the generated sources stay in lockstep with the submodule.
foreach(testcase ${SIMD_TESTS})
   list(APPEND SPEC_TESTS ${CMAKE_CURRENT_SOURCE_DIR}/spec/${testcase}_tests.cpp)
   # Locate .wast — testsuite root or proposals/relaxed-simd/
   set(_simd_wast "")
   set(_simd_extra_flags "")
   if(EXISTS ${WASM_TESTSUITE_DIR}/${testcase}.wast)
      set(_simd_wast ${WASM_TESTSUITE_DIR}/${testcase}.wast)
   elseif(EXISTS ${WASM_TESTSUITE_DIR}/proposals/relaxed-simd/${testcase}.wast)
      set(_simd_wast ${WASM_TESTSUITE_DIR}/proposals/relaxed-simd/${testcase}.wast)
      set(_simd_extra_flags --enable-relaxed-simd)
   endif()
   if(_simd_wast)
      # wast2json produces .json + side-effect .wasm files in wasms/.
      # Helper tolerates wabt feature-unsupport by emitting an empty .json.
      add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/spec/${testcase}.json
         COMMAND ${SPEC_TEST_HELPER} wast2json ${WAST2JSON} ${WAST2JSON_FEATURES} ${_simd_extra_flags} --no-check ${_simd_wast} ${CMAKE_CURRENT_BINARY_DIR}/spec/${testcase}.json
         WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/wasms
         DEPENDS ${_simd_wast} ${SPEC_TEST_HELPER}
         COMMENT "Generating SIMD wasms: ${testcase}"
      )
      # Regenerate _tests.cpp from .json. Empty json → leave checked-in cpp.
      add_custom_command(OUTPUT ${CMAKE_CURRENT_SOURCE_DIR}/spec/${testcase}_tests.cpp
         COMMAND ${SPEC_TEST_HELPER} gen_tests $<TARGET_FILE:spec_test_generator> ${CMAKE_CURRENT_BINARY_DIR}/spec/${testcase}.json ${CMAKE_BINARY_DIR}/wasms ${CMAKE_CURRENT_SOURCE_DIR}/spec/${testcase}_tests.cpp
         DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/spec/${testcase}.json spec_test_generator ${SPEC_TEST_HELPER}
      )
      list(APPEND SIMD_WASM_MARKERS ${CMAKE_CURRENT_BINARY_DIR}/spec/${testcase}.json)
   endif()
endforeach()

if(SIMD_WASM_MARKERS)
   add_custom_target(simd_test_wasms DEPENDS ${SIMD_WASM_MARKERS})
endif()

add_executable(psizam_simd_tests main.cpp ${SPEC_TESTS})
target_link_libraries(psizam_simd_tests psizam psizam-exec Catch2::Catch2)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(psizam_simd_tests psizam-llvm)
endif()
target_include_directories(psizam_simd_tests PUBLIC
   ${CMAKE_CURRENT_SOURCE_DIR}
   ${CMAKE_CURRENT_SOURCE_DIR}/../include
   ${CMAKE_CURRENT_BINARY_DIR}/spec
)
target_compile_definitions(psizam_simd_tests PUBLIC CATCH_CONFIG_NO_POSIX_SIGNALS)
if(TARGET simd_test_wasms)
   add_dependencies(psizam_simd_tests simd_test_wasms)
endif()
catch_discover_tests(psizam_simd_tests)

option(PSIZAM_ENABLE_AOT_SPEC_TESTS "Build saved-PZAM LLVM O2 spec executables" OFF)
if(PSIZAM_ENABLE_AOT_SPEC_TESTS)
   add_library(psizam_aot_spec_support STATIC aot_spec_backend.cpp)
   target_link_libraries(psizam_aot_spec_support PUBLIC psizam psizam-exec)
   foreach(suite scalar simd smoke)
      if(suite STREQUAL "scalar")
         set(_aot_sources ${SCALAR_SPEC_SOURCES})
      elseif(suite STREQUAL "simd")
         set(_aot_sources ${SPEC_TESTS})
      else()
         set(_aot_sources aot_spec_smoke.cpp)
      endif()
      add_executable(psizam_${suite}_aot_o2_tests main.cpp ${_aot_sources})
      target_link_libraries(psizam_${suite}_aot_o2_tests PRIVATE psizam_aot_spec_support Catch2::Catch2)
      target_include_directories(psizam_${suite}_aot_o2_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/spec)
      target_compile_definitions(psizam_${suite}_aot_o2_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS PSIZAM_TEST_AOT_O2)
      add_executable(psizam_${suite}_jit1_pzam_tests main.cpp ${_aot_sources})
      target_link_libraries(psizam_${suite}_jit1_pzam_tests PRIVATE psizam_aot_spec_support Catch2::Catch2)
      target_include_directories(psizam_${suite}_jit1_pzam_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/spec)
      target_compile_definitions(psizam_${suite}_jit1_pzam_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS PSIZAM_TEST_JIT1_PZAM)
   endforeach()
endif()

endif(PSIZAM_ENABLE_SPEC_TESTS)

# ── Unit tests ─────────────────────────────────────────────────────────────────

add_executable(unit_tests main.cpp
   unity_batch_1.cpp
   unity_batch_2.cpp
   unity_batch_3.cpp
   unity_batch_4.cpp
   unity_batch_5.cpp
   unity_batch_6.cpp
   unity_batch_7.cpp
)
target_link_libraries(unit_tests psizam psizam-exec Catch2::Catch2)
target_compile_definitions(unit_tests PUBLIC CATCH_CONFIG_NO_POSIX_SIGNALS)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(unit_tests psizam-llvm)
endif()

# ── JIT2 tests ─────────────────────────────────────────────────────────────────

add_executable(jit2_tests main.cpp
   jit2_basic_tests.cpp
   backend_tests.cpp
   instantiation_tests.cpp
   psizam_max_nested_structures_tests.cpp
   host_functions_tests.cpp
   implementation_limits_tests.cpp
)
target_link_libraries(jit2_tests psizam psizam-exec Catch2::Catch2)
target_include_directories(jit2_tests PUBLIC
   ${CMAKE_CURRENT_SOURCE_DIR}
   ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_compile_definitions(jit2_tests PUBLIC CATCH_CONFIG_NO_POSIX_SIGNALS)

add_executable(jit2_load_test ${CMAKE_CURRENT_SOURCE_DIR}/../tests/jit2_load_test.cpp)
target_link_libraries(jit2_load_test psizam psizam-exec)

# ── fp_mode differential tests (interpreter-only) ─────────────────────────────

add_executable(fp_mode_differential_tests main.cpp
   fp_mode_differential_tests.cpp
)
target_link_libraries(fp_mode_differential_tests psizam psizam-exec Catch2::Catch2)
target_include_directories(fp_mode_differential_tests PUBLIC
   ${CMAKE_CURRENT_SOURCE_DIR}
   ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_compile_definitions(fp_mode_differential_tests PUBLIC CATCH_CONFIG_NO_POSIX_SIGNALS)
catch_discover_tests(fp_mode_differential_tests)

add_executable(compile_time ${CMAKE_CURRENT_SOURCE_DIR}/../tests/compile_time.cpp)
target_link_libraries(compile_time psizam psizam-exec)

add_executable(sha_verify ${CMAKE_CURRENT_SOURCE_DIR}/../tests/sha_verify.cpp)
target_link_libraries(sha_verify psizam psizam-exec)

add_executable(spec_test_generator ${CMAKE_CURRENT_SOURCE_DIR}/spec_test_generator/spec_test_generator.cpp)

catch_discover_tests(unit_tests)

# ── Debug trap tests ──────────────────────────────────────────────────────────

add_executable(psizam_debug_tests main.cpp
   debug_trap_tests.cpp
)
target_link_libraries(psizam_debug_tests psizam psizam-exec psizam-debug Catch2::Catch2)
target_include_directories(psizam_debug_tests PUBLIC
   ${CMAKE_CURRENT_SOURCE_DIR}
   ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_compile_definitions(psizam_debug_tests PUBLIC
   CATCH_CONFIG_NO_POSIX_SIGNALS
   PSIZAM_DEBUG_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/debug_fixtures"
)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(psizam_debug_tests psizam-llvm)
endif()
catch_discover_tests(psizam_debug_tests)

# Standalone helper exercised by the scripted lldb/gdb attach test. Must be
# its own executable so the debugger can single-step into it clean.
add_executable(psizam_debug_attach_helper
   debug_fixtures/attach_helper.cpp
)
target_link_libraries(psizam_debug_attach_helper PRIVATE
   psizam psizam-exec psizam-debug
)

# ── Compliance / differential tests ───────────────────────────────────────────

add_executable(psizam_compliance_tests main.cpp
   compliance/differential_tests.cpp
   compliance/pzam_cache_tests.cpp
   compliance/pzam_metadata_tests.cpp
   compliance/pzam_typed_tests.cpp
   compliance/pzam_attestation_tests.cpp
   compliance/wit_tests.cpp
   compliance/memory64_tests.cpp
   compliance/wasi_path_tests.cpp
   exception_handling_tests.cpp
)
target_link_libraries(psizam_compliance_tests psizam psizam-exec Catch2::Catch2)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(psizam_compliance_tests psizam-llvm)
endif()
target_include_directories(psizam_compliance_tests PUBLIC
   ${CMAKE_CURRENT_SOURCE_DIR}
   ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_compile_definitions(psizam_compliance_tests PUBLIC CATCH_CONFIG_NO_POSIX_SIGNALS)
catch_discover_tests(psizam_compliance_tests)

# ── Component / CType tests ───────────────────────────────────────────────────

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/wit-golden")
add_executable(component_tests main.cpp
   component_tests.cpp
   golden_gen.cpp
)
target_link_libraries(component_tests psizam psizam-exec Catch2::Catch2)
target_include_directories(component_tests PUBLIC
   ${CMAKE_CURRENT_SOURCE_DIR}
   ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_compile_definitions(component_tests PUBLIC
   CATCH_CONFIG_NO_POSIX_SIGNALS
   GOLDEN_DIR="${CMAKE_CURRENT_BINARY_DIR}/wit-golden"
)
catch_discover_tests(component_tests)

# ── Composition tests ────────────────────────────────────────────────────────

add_executable(composition_tests main.cpp
   composition_tests.cpp
)
target_link_libraries(composition_tests psizam psizam-exec Catch2::Catch2)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(composition_tests psizam-llvm)
endif()
target_include_directories(composition_tests PUBLIC
   ${CMAKE_CURRENT_SOURCE_DIR}
   ${CMAKE_CURRENT_SOURCE_DIR}/../include
   ${CMAKE_CURRENT_SOURCE_DIR}/../examples/composition
)
target_compile_definitions(composition_tests PUBLIC
   CATCH_CONFIG_NO_POSIX_SIGNALS
   COMPOSITION_WASM_DIR="${PSIZAM_BINARY_DIR}/examples/composition"
)
if(NOT TARGET composition_provider_guest OR NOT TARGET composition_consumer_guest)
   message(FATAL_ERROR
      "composition_tests and runtime_parity_tests require WASM fixtures from examples/composition. "
      "Install wasi-sdk or set -DPSIZAM_WASI_SDK=/path/to/wasi-sdk.")
endif()
add_dependencies(composition_tests composition_provider_guest composition_consumer_guest)
catch_discover_tests(composition_tests)

# ── Runtime parity tests ─────────────────────────────────────────────────────
# Reproduces composition_tests's scenarios through psizam::runtime's public
# API. Acceptance gate for psizam-runtime-api-maturation Track A.

add_executable(runtime_parity_tests main.cpp
   runtime_parity_tests.cpp
)
target_link_libraries(runtime_parity_tests psizam psizam-exec Catch2::Catch2)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(runtime_parity_tests psizam-llvm)
endif()
target_include_directories(runtime_parity_tests PUBLIC
   ${CMAKE_CURRENT_SOURCE_DIR}
   ${CMAKE_CURRENT_SOURCE_DIR}/../include
   ${CMAKE_CURRENT_SOURCE_DIR}/../examples/composition
)
target_compile_definitions(runtime_parity_tests PUBLIC
   CATCH_CONFIG_NO_POSIX_SIGNALS
   COMPOSITION_WASM_DIR="${PSIZAM_BINARY_DIR}/examples/composition"
)
add_dependencies(runtime_parity_tests composition_provider_guest composition_consumer_guest)
catch_discover_tests(runtime_parity_tests)

add_executable(mem64_debug compliance/mem64_debug.cpp)
target_link_libraries(mem64_debug psizam psizam-exec)
target_include_directories(mem64_debug PUBLIC
   ${CMAKE_CURRENT_SOURCE_DIR}
   ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

# Composition benchmark
add_executable(bench_composition bench_composition.cpp)
target_link_libraries(bench_composition psizam psizam-exec)
target_include_directories(bench_composition PRIVATE
   ${PSIZAM_SOURCE_DIR}/examples/composition)
target_compile_definitions(bench_composition PRIVATE
   COMPOSITION_WASM_DIR="${PSIZAM_BINARY_DIR}/examples/composition")
if(TARGET psizam-llvm)
   target_link_libraries(bench_composition psizam-llvm)
   target_compile_definitions(bench_composition PRIVATE PSIZAM_ENABLE_LLVM_BACKEND)
endif()
if(TARGET psizam-llvm-jit)
   target_link_libraries(bench_composition psizam-llvm-jit)
endif()

# Exercise the public compile API with and without the optional LLVM dependency.
add_executable(psizam_pzam_compile_tests pzam_compile_tests.cpp)
target_link_libraries(psizam_pzam_compile_tests PRIVATE psizam psizam-exec Catch2::Catch2)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(psizam_pzam_compile_tests PRIVATE psizam-llvm)
endif()
target_compile_definitions(psizam_pzam_compile_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS)
add_test(NAME pzam_compile_api COMMAND psizam_pzam_compile_tests)
set_tests_properties(pzam_compile_api PROPERTIES TIMEOUT 60 LABELS "execution;quick;resource")

if(PSIZAM_ENABLE_LLVM)
   set(_physical_batch_wat "(module (memory 1)\n")
   foreach(_psizam_physical_function RANGE 1 1024)
      string(APPEND _physical_batch_wat "(func)\n")
   endforeach()
   string(APPEND _physical_batch_wat "(func (result i32) i32.const 0 memory.grow))\n")
   file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/aot-physical-batch.wat" "${_physical_batch_wat}")
   add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/aot-physical-batch.wasm"
      COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_BINARY_DIR}/aot-physical-batch.wat"
         -o "${CMAKE_CURRENT_BINARY_DIR}/aot-physical-batch.wasm"
      DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/aot-physical-batch.wat" VERBATIM)
   add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/aot-physical.wasm"
      COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/aot_physical.wat"
         -o "${CMAKE_CURRENT_BINARY_DIR}/aot-physical.wasm"
      DEPENDS aot_physical.wat VERBATIM)
   add_executable(psizam_aot_physical_tests aot_physical_tests.cpp
      "${CMAKE_CURRENT_BINARY_DIR}/aot-physical.wasm"
      "${CMAKE_CURRENT_BINARY_DIR}/aot-physical-batch.wasm")
   target_compile_definitions(psizam_aot_physical_tests PRIVATE
      PSIZAM_AOT_PHYSICAL_WASM="${CMAKE_CURRENT_BINARY_DIR}/aot-physical.wasm"
      PSIZAM_AOT_PHYSICAL_BATCH_WASM="${CMAKE_CURRENT_BINARY_DIR}/aot-physical-batch.wasm")
   target_link_libraries(psizam_aot_physical_tests PRIVATE psizam psizam-exec psizam-llvm-aot Catch2::Catch2)
   psizam_llvm_include_directories(psizam_aot_physical_tests PRIVATE)
   add_test(NAME psizam_aot_physical_tests COMMAND psizam_aot_physical_tests)
   set_tests_properties(psizam_aot_physical_tests PROPERTIES TIMEOUT 60 LABELS "execution;compiler;resource")
endif()

add_executable(psizam_pzam_format_tests pzam_format_tests.cpp)
target_link_libraries(psizam_pzam_format_tests PRIVATE psizam Catch2::Catch2)
target_compile_definitions(psizam_pzam_format_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS)
add_test(NAME pzam_format COMMAND psizam_pzam_format_tests)

if(TARGET psizam_runtime_resource)
   add_test(NAME wit_resource_integration COMMAND psizam_runtime_resource)
   set_tests_properties(wit_resource_integration PROPERTIES TIMEOUT 30)
endif()

# Small trap-entry regression target; does not require building the full suite.
add_executable(psizam_signal_tests main.cpp signals_tests.cpp entry_stack_cache_tests.cpp canonical_call_slots_tests.cpp)
target_link_libraries(psizam_signal_tests PRIVATE psizam psizam-exec Catch2::Catch2)
target_compile_definitions(psizam_signal_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS)
add_test(NAME psizam_signal_tests COMMAND psizam_signal_tests)
set_tests_properties(psizam_signal_tests PROPERTIES TIMEOUT 30 LABELS "execution;quick;calls")

add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/thread-stack.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/thread_stack.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/thread-stack.wasm"
   DEPENDS thread_stack.wat VERBATIM)
add_executable(psizam_thread_stack_tests thread_stack_tests.cpp
   "${CMAKE_CURRENT_BINARY_DIR}/thread-stack.wasm")
target_link_libraries(psizam_thread_stack_tests PRIVATE psizam psizam-exec Catch2::Catch2)
target_compile_definitions(psizam_thread_stack_tests PRIVATE
   PSIZAM_THREAD_STACK_WASM="${CMAKE_CURRENT_BINARY_DIR}/thread-stack.wasm")
add_test(NAME psizam_thread_stack_tests COMMAND psizam_thread_stack_tests)
set_tests_properties(psizam_thread_stack_tests PROPERTIES TIMEOUT 30 LABELS "execution;quick;calls")
add_executable(psizam_thread_stack_compile_only thread_stack_compile_only.cpp)
target_compile_definitions(psizam_thread_stack_compile_only PRIVATE PSIZAM_COMPILE_ONLY)
target_link_libraries(psizam_thread_stack_compile_only PRIVATE psizam)
add_test(NAME psizam_thread_stack_compile_only COMMAND psizam_thread_stack_compile_only)

# Focused service-entry / import regressions, also usable as a standalone benchmark.
find_program(PSIZAM_CALL_WAT2WASM wat2wasm REQUIRED)
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/call-boundary.wasm"
   COMMAND "${PSIZAM_CALL_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/../benchmarks/call-boundary/calls.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/call-boundary.wasm"
   DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../benchmarks/call-boundary/calls.wat" VERBATIM)
add_custom_target(psizam_call_fixture DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/call-boundary.wasm")
add_executable(psizam_call_boundary_tests ../benchmarks/call-boundary/calls.cpp)
add_dependencies(psizam_call_boundary_tests psizam_call_fixture)
target_link_libraries(psizam_call_boundary_tests PRIVATE psizam psizam-exec)
set(_call_modes jit1 jit2)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(psizam_call_boundary_tests PRIVATE psizam-llvm)
   list(APPEND _call_modes llvm)
endif()
foreach(_mode IN LISTS _call_modes)
   foreach(_policy none gas timeout)
      add_test(NAME calls.${_mode}.${_policy} COMMAND psizam_call_boundary_tests
         ${_mode} "${CMAKE_CURRENT_BINARY_DIR}/call-boundary.wasm" ${_policy} check)
      set_tests_properties(calls.${_mode}.${_policy} PROPERTIES LABELS "execution;quick;calls" TIMEOUT 60)
   endforeach()
endforeach()

set(call_test_target psizam_call_boundary_tests)
set(call_test_wasm "${CMAKE_CURRENT_BINARY_DIR}/call-boundary.wasm")
include("${CMAKE_CURRENT_SOURCE_DIR}/../benchmarks/call-boundary/aot-tests.cmake")

# Public facade resource enforcement, including the module start section.
set(runtime_release_dir "${CMAKE_CURRENT_BINARY_DIR}/runtime-release")
file(MAKE_DIRECTORY "${runtime_release_dir}")
set(runtime_release_fixtures)
foreach(fixture start spin spin-start import nonfunction-import)
   add_custom_command(OUTPUT "${runtime_release_dir}/${fixture}.wasm"
      COMMAND "${PSIZAM_CALL_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/runtime-release/${fixture}.wat"
         -o "${runtime_release_dir}/${fixture}.wasm"
      DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime-release/${fixture}.wat" VERBATIM)
   list(APPEND runtime_release_fixtures "${runtime_release_dir}/${fixture}.wasm")
endforeach()
add_executable(psizam_runtime_release_tests main.cpp runtime_release_tests.cpp ${runtime_release_fixtures})
target_link_libraries(psizam_runtime_release_tests PRIVATE psizam psizam-exec Catch2::Catch2)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(psizam_runtime_release_tests PRIVATE psizam-llvm)
endif()
target_compile_definitions(psizam_runtime_release_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   RUNTIME_RELEASE_DIR="${runtime_release_dir}")
add_test(NAME runtime_release COMMAND psizam_runtime_release_tests)
set_tests_properties(runtime_release PROPERTIES LABELS "execution;quick;release;resource" TIMEOUT 60)

# Backtrace cleanup must preserve both halves of a SIMD helper return value.
add_executable(psizam_jit1_backtrace_tests main.cpp jit1_backtrace_tests.cpp)
target_link_libraries(psizam_jit1_backtrace_tests PRIVATE psizam psizam-exec Catch2::Catch2)
target_compile_definitions(psizam_jit1_backtrace_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   JIT1_BACKTRACE_WASM="${CMAKE_CURRENT_BINARY_DIR}/jit1-backtrace.wasm")
find_program(PSIZAM_BACKTRACE_WAT2WASM wat2wasm REQUIRED)
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/jit1-backtrace.wasm"
   COMMAND "${PSIZAM_BACKTRACE_WAT2WASM}" ${PSIZAM_WAT2WASM_FEATURE_FLAGS}
      "${CMAKE_CURRENT_SOURCE_DIR}/jit1-backtrace.wat" -o "${CMAKE_CURRENT_BINARY_DIR}/jit1-backtrace.wasm"
   DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/jit1-backtrace.wat" VERBATIM)
add_custom_target(psizam_jit1_backtrace_fixture DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/jit1-backtrace.wasm")
add_dependencies(psizam_jit1_backtrace_tests psizam_jit1_backtrace_fixture)
add_test(NAME execution.jit1-backtrace COMMAND psizam_jit1_backtrace_tests)
set_tests_properties(execution.jit1-backtrace PROPERTIES LABELS "execution;quick" TIMEOUT 30)

# Optional embedder growth policy must be applied before table storage is chosen.
foreach(fixture table-growth-limit table-growth-unbounded)
   add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${fixture}.wasm"
      COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/${fixture}.wat"
         -o "${CMAKE_CURRENT_BINARY_DIR}/${fixture}.wasm"
      DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${fixture}.wat" VERBATIM)
endforeach()
set(table_tail_fixtures)
foreach(TABLE_TAIL_SIZE 255 1023 4095)
   math(EXPR TABLE_TAIL_LAST "${TABLE_TAIL_SIZE} - 1")
   configure_file(table-tail.wat.in "table-tail-${TABLE_TAIL_SIZE}.wat" @ONLY)
   add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/table-tail-${TABLE_TAIL_SIZE}.wasm"
      COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_BINARY_DIR}/table-tail-${TABLE_TAIL_SIZE}.wat"
         -o "${CMAKE_CURRENT_BINARY_DIR}/table-tail-${TABLE_TAIL_SIZE}.wasm"
      DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/table-tail-${TABLE_TAIL_SIZE}.wat" VERBATIM)
   list(APPEND table_tail_fixtures "${CMAKE_CURRENT_BINARY_DIR}/table-tail-${TABLE_TAIL_SIZE}.wasm")
endforeach()
add_executable(psizam_table_limit_tests main.cpp table_growth_limit_tests.cpp ${table_tail_fixtures}
   "${CMAKE_CURRENT_BINARY_DIR}/table-growth-limit.wasm"
   "${CMAKE_CURRENT_BINARY_DIR}/table-growth-unbounded.wasm")
target_sources(psizam_pzam_compile_tests PRIVATE ${table_tail_fixtures})
target_compile_definitions(psizam_pzam_compile_tests PRIVATE TABLE_TAIL_DIR="${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(psizam_table_limit_tests PRIVATE psizam psizam-exec Catch2::Catch2)
target_compile_definitions(psizam_table_limit_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   TABLE_TAIL_DIR="${CMAKE_CURRENT_BINARY_DIR}"
   TABLE_LIMIT_WASM="${CMAKE_CURRENT_BINARY_DIR}/table-growth-limit.wasm"
   TABLE_UNBOUNDED_WASM="${CMAKE_CURRENT_BINARY_DIR}/table-growth-unbounded.wasm")
add_test(NAME execution.table-growth-policy COMMAND psizam_table_limit_tests)
set_tests_properties(execution.table-growth-policy PROPERTIES LABELS "execution;quick;resource" TIMEOUT 30)

foreach(fixture byte-stack byte-stack-eh)
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${fixture}.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" ${PSIZAM_WAT2WASM_FEATURE_FLAGS} --enable-exceptions
      "${CMAKE_CURRENT_SOURCE_DIR}/${fixture}.wat" -o "${CMAKE_CURRENT_BINARY_DIR}/${fixture}.wasm"
   DEPENDS ${fixture}.wat VERBATIM)
endforeach()
add_executable(psizam_byte_stack_tests main.cpp byte_stack_tests.cpp
   "${CMAKE_CURRENT_BINARY_DIR}/byte-stack.wasm"
   "${CMAKE_CURRENT_BINARY_DIR}/byte-stack-eh.wasm")
target_link_libraries(psizam_byte_stack_tests PRIVATE psizam psizam-exec Catch2::Catch2)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(psizam_byte_stack_tests PRIVATE psizam-llvm-aot)
endif()
target_compile_definitions(psizam_byte_stack_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   BYTE_STACK_WASM="${CMAKE_CURRENT_BINARY_DIR}/byte-stack.wasm"
   BYTE_STACK_EH_WASM="${CMAKE_CURRENT_BINARY_DIR}/byte-stack-eh.wasm")
add_test(NAME execution.byte-stack COMMAND psizam_byte_stack_tests)
set_tests_properties(execution.byte-stack PROPERTIES LABELS "execution;quick;resource" TIMEOUT 120)
# Differential fixtures: results and trap behavior must match JIT1 everywhere.
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/engine-parity.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/engine-parity.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/engine-parity.wasm"
   DEPENDS engine-parity.wat VERBATIM)
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-float.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" --enable-relaxed-simd
      "${CMAKE_CURRENT_SOURCE_DIR}/engine-parity-float.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-float.wasm"
   DEPENDS engine-parity-float.wat VERBATIM)
# One vector stays live while 65536 more are created: with 16-bit operand ids
# a later vector would alias the first.
string(REPEAT "i32.const 9 i32x4.splat drop\n" 65536 _wide_simd_body)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-simd.wat"
   "(module (func (export \"wide\") (param i32) (result i32)\n"
   "local.get 0 i32x4.splat\n${_wide_simd_body}"
   "i32.const 1000 i32x4.splat i32x4.add i32x4.extract_lane 1))\n")
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-simd.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-simd.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-simd.wasm"
   DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-simd.wat" VERBATIM)
# Many conditional branches into a wide loop: far more IR than source bytes.
string(REPEAT "local.get 0 br_if 0\n" 300 _wide_loop_branches)
string(REPEAT "i32.const 3 i32.mul i32.add\n" 23 _wide_loop_fold)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-loop.wat"
   "(module (func (export \"wide-loop\") (param i32) (result i32)\n"
   "i32.const 1 i32.const 2 i32.const 3 i32.const 4 i32.const 5 i32.const 6\n"
   "i32.const 7 i32.const 8 i32.const 9 i32.const 10 i32.const 11 i32.const 12\n"
   "(loop (param i32 i32 i32 i32 i32 i32 i32 i32 i32 i32 i32 i32) (result i32)\n"
   "i32.const 100 i32.const 200 i32.const 300 i32.const 400 i32.const 500 i32.const 600\n"
   "i32.const 700 i32.const 800 i32.const 900 i32.const 1000 i32.const 1100 i32.const 1200\n"
   "${_wide_loop_branches}${_wide_loop_fold})))\n")
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-loop.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-loop.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-loop.wasm"
   DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-loop.wat" VERBATIM)
add_executable(psizam_engine_parity_tests main.cpp engine_parity_tests.cpp
   "${CMAKE_CURRENT_BINARY_DIR}/engine-parity.wasm"
   "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-float.wasm"
   "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-loop.wasm"
   "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-simd.wasm")
target_link_libraries(psizam_engine_parity_tests PRIVATE psizam psizam-exec Catch2::Catch2)
if(PSIZAM_ENABLE_LLVM)
   # The cold AOT entry point saves and reloads through the native artifact
   # layer, whose build identity normally comes from the embedder.
   file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-build/psizam-native-build.hpp"
      "#define PSIZAM_NATIVE_BUILD_ID \"engine-parity-tests\"\n")
   target_sources(psizam_engine_parity_tests PRIVATE "${PROJECT_SOURCE_DIR}/src/native_artifact.cpp")
   target_include_directories(psizam_engine_parity_tests PRIVATE
      "${CMAKE_CURRENT_BINARY_DIR}/engine-parity-build")
   target_link_libraries(psizam_engine_parity_tests PRIVATE psizam-llvm-aot)
endif()
target_compile_definitions(psizam_engine_parity_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   ENGINE_PARITY_WASM="${CMAKE_CURRENT_BINARY_DIR}/engine-parity.wasm"
   ENGINE_PARITY_FLOAT_WASM="${CMAKE_CURRENT_BINARY_DIR}/engine-parity-float.wasm"
   ENGINE_PARITY_WIDE_LOOP_WASM="${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-loop.wasm"
   ENGINE_PARITY_WIDE_SIMD_WASM="${CMAKE_CURRENT_BINARY_DIR}/engine-parity-wide-simd.wasm")
add_test(NAME execution.engine-parity COMMAND psizam_engine_parity_tests)
add_executable(psizam_wide_arithmetic_tests main.cpp wide_arithmetic_tests.cpp)
target_link_libraries(psizam_wide_arithmetic_tests PRIVATE psizam psizam-exec Catch2::Catch2)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(psizam_wide_arithmetic_tests PRIVATE psizam-llvm)
endif()
target_compile_definitions(psizam_wide_arithmetic_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS)
add_test(NAME execution.wide-arithmetic COMMAND psizam_wide_arithmetic_tests)
set_tests_properties(execution.wide-arithmetic PROPERTIES LABELS "execution;quick" TIMEOUT 120)
set_tests_properties(execution.engine-parity PROPERTIES LABELS "execution;quick" TIMEOUT 120)
if(PSIZAM_ENABLE_LLVM)
   foreach(bits 32 64)
      add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/private-atomics-${bits}.wasm"
         COMMAND "${PSIZAM_WAT2WASM}" --enable-threads "${CMAKE_CURRENT_SOURCE_DIR}/private-atomics-${bits}.wat"
            -o "${CMAKE_CURRENT_BINARY_DIR}/private-atomics-${bits}.wasm"
         DEPENDS "private-atomics-${bits}.wat" VERBATIM)
   endforeach()
   add_executable(psizam_private_atomic_tests main.cpp private_atomic_tests.cpp
      "${CMAKE_CURRENT_BINARY_DIR}/private-atomics-32.wasm"
      "${CMAKE_CURRENT_BINARY_DIR}/private-atomics-64.wasm")
   target_link_libraries(psizam_private_atomic_tests PRIVATE psizam psizam-exec psizam-llvm-aot Catch2::Catch2)
   target_compile_definitions(psizam_private_atomic_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
      PRIVATE_ATOMICS_32_WASM="${CMAKE_CURRENT_BINARY_DIR}/private-atomics-32.wasm"
      PRIVATE_ATOMICS_64_WASM="${CMAKE_CURRENT_BINARY_DIR}/private-atomics-64.wasm")
   add_test(NAME execution.private-atomics COMMAND psizam_private_atomic_tests)
   set_tests_properties(execution.private-atomics PROPERTIES LABELS "execution;quick;resource" TIMEOUT 120)
endif()

# Proper guest ABI coverage shared by x86 and AArch64 JIT2 implementations.
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_returns.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" ${PSIZAM_WAT2WASM_FEATURE_FLAGS} --enable-exceptions
      "${CMAKE_CURRENT_SOURCE_DIR}/proper_tail_returns.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_returns.wasm"
   DEPENDS proper_tail_returns.wat VERBATIM)
add_executable(psizam_proper_tail_jit2_tests proper_tail_jit2_tests.cpp
   "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_returns.wasm")
target_link_libraries(psizam_proper_tail_jit2_tests PRIVATE psizam psizam-exec Catch2::Catch2)
target_compile_definitions(psizam_proper_tail_jit2_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   PROPER_TAIL_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail.wasm"
   PROPER_TAIL_LARGE_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail_large.wasm"
   PROPER_TAIL_RETURNS_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail_returns.wasm")
add_dependencies(psizam_proper_tail_jit2_tests psizam_proper_tail_fixture psizam_proper_tail_large_fixture)
add_test(NAME psizam_proper_tail_jit2_tests COMMAND psizam_proper_tail_jit2_tests)
set_tests_properties(psizam_proper_tail_jit2_tests PROPERTIES TIMEOUT 120 LABELS "execution;resource;abi")

# What a host function is handed of an instance's memory is compared with the
# memory, and a pointer outside has a type of its own on every engine; so has
# an exhausted stack.
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/host-memory.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/host-memory.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/host-memory.wasm"
   DEPENDS host-memory.wat VERBATIM)
add_executable(psizam_host_memory_tests main.cpp host_memory_tests.cpp
   "${CMAKE_CURRENT_BINARY_DIR}/host-memory.wasm")
target_link_libraries(psizam_host_memory_tests PRIVATE psizam psizam-exec Catch2::Catch2)
target_compile_definitions(psizam_host_memory_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   HOST_MEMORY_WASM="${CMAKE_CURRENT_BINARY_DIR}/host-memory.wasm")
add_test(NAME execution.host-memory COMMAND psizam_host_memory_tests)
set_tests_properties(execution.host-memory PROPERTIES TIMEOUT 120 LABELS "execution;quick")

# Every ordinary C++ host continuation must retain a quota reservation even
# when its guest caller used a proper tail call. Finite diagnostic, not timing.
add_executable(psizam_host_tail_reentry_tests host_tail_reentry_tests.cpp)
target_link_libraries(psizam_host_tail_reentry_tests PRIVATE psizam psizam-exec Catch2::Catch2)
target_compile_definitions(psizam_host_tail_reentry_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   PROPER_TAIL_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail.wasm")
add_dependencies(psizam_host_tail_reentry_tests psizam_proper_tail_fixture)
add_test(NAME psizam_host_tail_reentry_tests COMMAND psizam_host_tail_reentry_tests)
set_tests_properties(psizam_host_tail_reentry_tests PROPERTIES TIMEOUT 60 LABELS "execution;resource;abi")

if(PSIZAM_ENABLE_LLVM)
   # Correctness matrix reuses identical guest fixtures and state assertions.
   add_executable(psizam_proper_tail_llvm_tests proper_tail_jit2_tests.cpp
      "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_returns.wasm")
   target_link_libraries(psizam_proper_tail_llvm_tests PRIVATE psizam psizam-exec psizam-llvm Catch2::Catch2)
   target_compile_definitions(psizam_proper_tail_llvm_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
      PSIZAM_TEST_LLVM_TAIL
      PROPER_TAIL_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail.wasm"
      PROPER_TAIL_LARGE_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail_large.wasm"
      PROPER_TAIL_RETURNS_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail_returns.wasm")
   add_dependencies(psizam_proper_tail_llvm_tests psizam_proper_tail_fixture psizam_proper_tail_large_fixture)
   add_test(NAME psizam_proper_tail_llvm_tests COMMAND psizam_proper_tail_llvm_tests)
   set_tests_properties(psizam_proper_tail_llvm_tests PROPERTIES TIMEOUT 180 LABELS "execution;resource;abi;llvm")

   set(_tail_aot_batch "(module (import \"env\" \"sample\" (func))\n")
   foreach(_tail_aot_index RANGE 0 1024)
      string(APPEND _tail_aot_batch "(func return_call 0)\n")
   endforeach()
   string(APPEND _tail_aot_batch ")\n")
   file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_aot_batch.wat" "${_tail_aot_batch}")
   foreach(_tail_aot_fixture proper_tail_import_only proper_tail_aot_batch)
      if(_tail_aot_fixture STREQUAL "proper_tail_import_only")
         set(_tail_aot_wat "${CMAKE_CURRENT_SOURCE_DIR}/${_tail_aot_fixture}.wat")
      else()
         set(_tail_aot_wat "${CMAKE_CURRENT_BINARY_DIR}/${_tail_aot_fixture}.wat")
      endif()
      add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${_tail_aot_fixture}.wasm"
         COMMAND "${PSIZAM_WAT2WASM}" ${PSIZAM_WAT2WASM_FEATURE_FLAGS} "${_tail_aot_wat}"
            -o "${CMAKE_CURRENT_BINARY_DIR}/${_tail_aot_fixture}.wasm"
         DEPENDS "${_tail_aot_wat}" VERBATIM)
   endforeach()
   add_executable(psizam_proper_tail_aot_tests proper_tail_aot_tests.cpp
      "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_import_only.wasm"
      "${CMAKE_CURRENT_BINARY_DIR}/proper_tail_aot_batch.wasm")
   target_link_libraries(psizam_proper_tail_aot_tests PRIVATE psizam psizam-exec psizam-llvm-aot Catch2::Catch2)
   target_compile_definitions(psizam_proper_tail_aot_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
      PROPER_TAIL_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail.wasm"
      PROPER_TAIL_IMPORT_ONLY_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail_import_only.wasm"
      PROPER_TAIL_AOT_BATCH_WASM="${CMAKE_CURRENT_BINARY_DIR}/proper_tail_aot_batch.wasm")
   add_dependencies(psizam_proper_tail_aot_tests psizam_proper_tail_fixture)
   add_test(NAME psizam_proper_tail_aot_tests COMMAND psizam_proper_tail_aot_tests)
   set_tests_properties(psizam_proper_tail_aot_tests PROPERTIES TIMEOUT 180 LABELS "compiler;resource;abi;llvm")
endif()

# Lazy worker initialization must preserve serial compile policy.
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/jit-worker-policy.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/jit-worker-policy.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/jit-worker-policy.wasm"
   DEPENDS jit-worker-policy.wat VERBATIM)
add_executable(psizam_jit_worker_policy_tests jit_worker_policy_tests.cpp
   "${CMAKE_CURRENT_BINARY_DIR}/jit-worker-policy.wasm")
target_link_libraries(psizam_jit_worker_policy_tests PRIVATE psizam psizam-exec Catch2::Catch2)
target_compile_definitions(psizam_jit_worker_policy_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   JIT_WORKER_POLICY_WASM="${CMAKE_CURRENT_BINARY_DIR}/jit-worker-policy.wasm")
add_test(NAME psizam_jit_worker_policy_tests COMMAND psizam_jit_worker_policy_tests)
set_tests_properties(psizam_jit_worker_policy_tests PROPERTIES TIMEOUT 60 LABELS "execution;quick;policy")
# Frame-bound metadata must describe actual native slots, not logical Wasm bytes.
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/native-frame-metadata.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" --enable-exceptions
      "${CMAKE_CURRENT_SOURCE_DIR}/native-frame-metadata.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/native-frame-metadata.wasm"
   DEPENDS native-frame-metadata.wat VERBATIM)
add_executable(psizam_native_frame_metadata_tests native_frame_metadata_tests.cpp
   "${CMAKE_CURRENT_BINARY_DIR}/native-frame-metadata.wasm")
target_link_libraries(psizam_native_frame_metadata_tests PRIVATE psizam psizam-exec Catch2::Catch2)
target_compile_definitions(psizam_native_frame_metadata_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   NATIVE_FRAME_METADATA_WASM="${CMAKE_CURRENT_BINARY_DIR}/native-frame-metadata.wasm")
add_test(NAME psizam_native_frame_metadata_tests COMMAND psizam_native_frame_metadata_tests)
set_tests_properties(psizam_native_frame_metadata_tests PROPERTIES TIMEOUT 60 LABELS "execution;resource;abi")


# The retained memory16-v1 contract is opt-in. Its writable padding is part of
# instance state, while bulk operations and host pointers remain logical64KiB.
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/memory16.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" --enable-threads "${CMAKE_CURRENT_SOURCE_DIR}/memory16.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/memory16.wasm"
   DEPENDS memory16.wat VERBATIM)
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/memory16_host.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/memory16_host.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/memory16_host.wasm"
   DEPENDS memory16_host.wat VERBATIM)
add_executable(psizam_memory16_tests main.cpp memory16_tests.cpp
   "${CMAKE_CURRENT_BINARY_DIR}/memory16.wasm"
   "${CMAKE_CURRENT_BINARY_DIR}/memory16_host.wasm")
target_link_libraries(psizam_memory16_tests PRIVATE psizam psizam-exec Catch2::Catch2)
if(PSIZAM_ENABLE_LLVM)
   target_link_libraries(psizam_memory16_tests PRIVATE psizam-llvm)
endif()
target_compile_definitions(psizam_memory16_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   PSIZAM_MEMORY16_FIXTURE="${CMAKE_CURRENT_BINARY_DIR}/memory16.wasm"
   PSIZAM_MEMORY16_HOST_FIXTURE="${CMAKE_CURRENT_BINARY_DIR}/memory16_host.wasm")
add_test(NAME execution.memory16 COMMAND psizam_memory16_tests)
set_tests_properties(execution.memory16 PROPERTIES TIMEOUT 300 LABELS "execution;memory16;resource")

add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/memory16-cli.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/memory16_cli.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/memory16-cli.wasm"
   DEPENDS memory16_cli.wat VERBATIM)
add_executable(psizam_memory16_cli_artifact memory16_cli_artifact.cpp
   "${CMAKE_CURRENT_BINARY_DIR}/memory16-cli.wasm")
target_link_libraries(psizam_memory16_cli_artifact PRIVATE psizam psizam-exec)
set(_memory16_cli_llvm)
if(PSIZAM_ENABLE_LLVM)
   set(_memory16_cli_llvm --llvm)
endif()
add_test(NAME memory16_cli
   COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/memory16_cli_test.py"
      --wasi "$<TARGET_FILE:psizam-wasi>" --compile "$<TARGET_FILE:pzam-compile>"
      --artifact "$<TARGET_FILE:psizam_memory16_cli_artifact>"
      --wasm "${CMAKE_CURRENT_BINARY_DIR}/memory16-cli.wasm" ${_memory16_cli_llvm})
set_tests_properties(memory16_cli PROPERTIES TIMEOUT 300 LABELS "execution;memory16;cli")

# What the runner gives a module: --argv0, --env-clear, --env, --max-call-depth,
# --psibase-abort.
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/wasi-cli.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/wasi_cli.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/wasi-cli.wasm"
   DEPENDS wasi_cli.wat VERBATIM)
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/wasi-depth.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/wasi_depth.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/wasi-depth.wasm"
   DEPENDS wasi_depth.wat VERBATIM)
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/wasi-abort.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${CMAKE_CURRENT_SOURCE_DIR}/wasi_abort.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/wasi-abort.wasm"
   DEPENDS wasi_abort.wat VERBATIM)
add_custom_target(psizam_wasi_cli_fixture ALL DEPENDS
   "${CMAKE_CURRENT_BINARY_DIR}/wasi-cli.wasm" "${CMAKE_CURRENT_BINARY_DIR}/wasi-depth.wasm"
   "${CMAKE_CURRENT_BINARY_DIR}/wasi-abort.wasm")
add_test(NAME wasi_cli
   COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/wasi_cli_test.py"
      --wasi "$<TARGET_FILE:psizam-wasi>" --wasm "${CMAKE_CURRENT_BINARY_DIR}/wasi-cli.wasm"
      --depth-wasm "${CMAKE_CURRENT_BINARY_DIR}/wasi-depth.wasm"
      --abort-wasm "${CMAKE_CURRENT_BINARY_DIR}/wasi-abort.wasm")
set_tests_properties(wasi_cli PROPERTIES TIMEOUT 120 LABELS "execution;wasi;cli")

# Binary marker emission is independent of the deferred Rust p16 toolchain.
set(PSIZAM_MEMORY16_SDK_CC "" CACHE FILEPATH "Wasm C compiler for memory16 marker emission checks")
if(NOT PSIZAM_MEMORY16_SDK_CC AND EXISTS "${PSIZAM_WASI_SDK}/bin/clang")
   set(PSIZAM_MEMORY16_SDK_CC "${PSIZAM_WASI_SDK}/bin/clang")
endif()
if(PSIZAM_MEMORY16_SDK_CC)
   add_test(NAME memory16_sdk_emission
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/memory16_sdk_test.py"
         "${PSIZAM_MEMORY16_SDK_CC}" "${PROJECT_SOURCE_DIR}/include/psizam/memory16.h")
   set_tests_properties(memory16_sdk_emission PROPERTIES TIMEOUT 120 LABELS "compiler;memory16;sdk")
endif()
