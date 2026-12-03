find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_program(PSIZAM_WAT2WASM wat2wasm REQUIRED)

set(_parity_wat "${CMAKE_CURRENT_BINARY_DIR}/float-parity.wat")
set(_parity_wasm "${CMAKE_CURRENT_BINARY_DIR}/float-parity.wasm")
set(_parity_names "${CMAKE_CURRENT_BINARY_DIR}/float_parity_ops.hpp")
add_custom_command(OUTPUT "${_parity_wat}" "${_parity_names}"
   COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/gen_float_parity.py"
           "${_parity_wat}" "${_parity_names}"
   DEPENDS gen_float_parity.py VERBATIM)
add_custom_command(OUTPUT "${_parity_wasm}"
   COMMAND "${PSIZAM_WAT2WASM}" --enable-relaxed-simd "${_parity_wat}" -o "${_parity_wasm}"
   DEPENDS "${_parity_wat}" VERBATIM)

add_executable(psizam_wasmtime_backend_tests
   wasmtime_backend_tests.cpp
   "${_parity_wasm}" "${_parity_names}")
target_include_directories(psizam_wasmtime_backend_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
   "${PROJECT_SOURCE_DIR}/tests")
target_link_libraries(psizam_wasmtime_backend_tests PRIVATE
   psizam psizam-exec psizam-wasmtime Catch2::Catch2)
target_compile_definitions(psizam_wasmtime_backend_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   FLOAT_PARITY_WASM="${_parity_wasm}"
   DEBUG_FIXTURE_WASM="${CMAKE_CURRENT_SOURCE_DIR}/debug_fixture.wasm")
add_test(NAME execution.wasmtime-backend COMMAND psizam_wasmtime_backend_tests)
set_tests_properties(execution.wasmtime-backend PROPERTIES LABELS "execution;quick;wasmtime" TIMEOUT 300)

# A handled signal sent to the process must not reach the engine's own
# threads (gofractally/psizam#9). A program of its own: the outcome depends on
# the signal mask of every thread in the process.
add_executable(psizam_wasmtime_signal_delivery_test signal_delivery_test.cpp)
target_link_libraries(psizam_wasmtime_signal_delivery_test PRIVATE psizam psizam-exec psizam-wasmtime)
add_test(NAME execution.wasmtime-signal-delivery COMMAND psizam_wasmtime_signal_delivery_test)
set_tests_properties(execution.wasmtime-signal-delivery PROPERTIES LABELS "execution;quick;wasmtime" TIMEOUT 60)

# Runs module files on psizam's JIT2 and on wasmtime and compares every call.
# Not a registered test: it needs a corpus (for example from `wasm-tools smith`).
# With --admission-only it executes nothing and reports modules psizam admits and
# wasmtime refuses; gen_admission_corpus.py writes a corpus for that and
# run_admission_corpus.py batches it and groups what comes back.
add_executable(psizam_wasmtime_differential_fuzz differential_fuzz.cpp)
target_link_libraries(psizam_wasmtime_differential_fuzz PRIVATE psizam psizam-exec psizam-wasmtime)

# Every module of the structured corpus (one deliberate twist each, about
# 8,000 modules) that psizam admits under a strict host's options must compile
# on wasmtime: a module one engine accepts and the other refuses is a split
# between nodes. The three accepted exceptions are size limits that psizam's
# parser leaves to its host (gofractally/psibase#2262).
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_test(NAME execution.admission-corpus
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_admission_corpus.py
                   --tool $<TARGET_FILE:psizam_wasmtime_differential_fuzz>
                   --generate ${CMAKE_CURRENT_SOURCE_DIR}/gen_admission_corpus.py
                   --dir ${CMAKE_CURRENT_BINARY_DIR}/admission-corpus --check
                   --expect typeform/func-1001-params
                   --expect body/locals-50001 --expect body/locals-1000000)
  set_tests_properties(execution.admission-corpus PROPERTIES LABELS "execution;quick;wasmtime" TIMEOUT 300)
endif()

# One fixture and byte oracle for the native and Wasmtime implementations.
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/memory16-parity.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" --enable-threads "${PROJECT_SOURCE_DIR}/tests/memory16.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/memory16-parity.wasm"
   DEPENDS "${PROJECT_SOURCE_DIR}/tests/memory16.wat" VERBATIM)
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/memory16-host-bytes.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${PROJECT_SOURCE_DIR}/tests/memory16_host_bytes.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/memory16-host-bytes.wasm"
   DEPENDS "${PROJECT_SOURCE_DIR}/tests/memory16_host_bytes.wat" VERBATIM)
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/memory16-host-start.wasm"
   COMMAND "${PSIZAM_WAT2WASM}" "${PROJECT_SOURCE_DIR}/tests/memory16_host_start.wat"
      -o "${CMAKE_CURRENT_BINARY_DIR}/memory16-host-start.wasm"
   DEPENDS "${PROJECT_SOURCE_DIR}/tests/memory16_host_start.wat" VERBATIM)
add_executable(psizam_wasmtime_memory16_tests memory16_parity_tests.cpp
   "${CMAKE_CURRENT_BINARY_DIR}/memory16-parity.wasm"
   "${CMAKE_CURRENT_BINARY_DIR}/memory16-host-bytes.wasm"
   "${CMAKE_CURRENT_BINARY_DIR}/memory16-host-start.wasm")
target_include_directories(psizam_wasmtime_memory16_tests PRIVATE "${PROJECT_SOURCE_DIR}/tests")
target_link_libraries(psizam_wasmtime_memory16_tests PRIVATE psizam psizam-exec psizam-wasmtime Catch2::Catch2)
target_compile_definitions(psizam_wasmtime_memory16_tests PRIVATE CATCH_CONFIG_NO_POSIX_SIGNALS
   MEMORY16_PARITY_WASM="${CMAKE_CURRENT_BINARY_DIR}/memory16-parity.wasm"
   MEMORY16_PARITY_HOST_WASM="${CMAKE_CURRENT_BINARY_DIR}/memory16-host-bytes.wasm"
   MEMORY16_PARITY_START_WASM="${CMAKE_CURRENT_BINARY_DIR}/memory16-host-start.wasm")
add_test(NAME execution.wasmtime-memory16 COMMAND psizam_wasmtime_memory16_tests)
set_tests_properties(execution.wasmtime-memory16 PROPERTIES TIMEOUT 300 LABELS "execution;wasmtime;memory16;resource")

# Measures what deterministic stack accounting costs per wasm call. Not a
# registered test.
add_executable(psizam_wasmtime_stack_meter_bench stack_meter_bench.cpp)
target_link_libraries(psizam_wasmtime_stack_meter_bench PRIVATE psizam psizam-exec psizam-wasmtime)

# Measures the cost of entering an instance: an export called by name, a
# handle bound once, and an entry point. Not a registered test.
add_executable(psizam_wasmtime_entry_call_bench entry_call_bench.cpp)
target_link_libraries(psizam_wasmtime_entry_call_bench PRIVATE psizam psizam-exec psizam-wasmtime)
