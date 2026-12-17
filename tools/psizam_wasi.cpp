#include <psizam/backend.hpp>
#include <psizam/detail/wasi_host.hpp>

#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#ifdef __APPLE__
#include <crt_externs.h>
#define environ (*_NSGetEnviron())
#endif

using namespace psizam;
using namespace psizam::detail;

// The engine takes its limit of nested calls from the options type. 251 is
// the default it has without one; a compiler that runs as a module (clang)
// needs more for all but the smallest source file.
struct wasi_runtime_options {
   uint32_t max_call_depth = 251;
};

int main(int argc, char** argv) {
   if (argc < 2) {
      std::cerr << "Usage: psizam-wasi [--memory16] [--dir=guest:host ...] [--backend=interpreter|jit|jit2|llvm] [--max-call-depth=N] <module.wasm> [args...]\n";
      return 1;
   }

   std::string backend_str = "interpreter";
   bool memory16 = false;
   wasi_runtime_options options;
   std::string wasm_file;
   std::vector<std::pair<std::string, std::string>> dirs;
   std::vector<std::string> wasm_args;

   // Parse options
   int i = 1;
   for (; i < argc; i++) {
      std::string arg = argv[i];
      if (arg == "--memory16") {
         memory16 = true;
      } else if (arg.starts_with("--dir=")) {
         auto val = arg.substr(6);
         auto colon = val.find(':');
         if (colon != std::string::npos)
            dirs.push_back({val.substr(0, colon), val.substr(colon + 1)});
         else
            dirs.push_back({val, val});
      } else if (arg.starts_with("--backend=")) {
         backend_str = arg.substr(10);
      } else if (arg.starts_with("--max-call-depth=")) {
         auto value = std::string_view(arg).substr(17);
         auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), options.max_call_depth);
         if (error != std::errc{} || end != value.data() + value.size() || options.max_call_depth == 0) {
            std::cerr << "Error: --max-call-depth must be a positive 32-bit integer\n";
            return 1;
         }
      } else if (arg == "--") {
         i++;
         break;
      } else if (!arg.starts_with("-")) {
         break;
      } else {
         std::cerr << "Unknown option: " << arg << "\n";
         return 1;
      }
   }

   if (i >= argc) {
      std::cerr << "Error: no wasm file specified\n";
      return 1;
   }

   wasm_file = argv[i++];

   // Collect wasm args (argv[0] = wasm filename)
   wasm_args.push_back(wasm_file);
   for (; i < argc; i++)
      wasm_args.push_back(argv[i]);

   // Default preopens if none specified
   if (dirs.empty()) {
      dirs.push_back({".", "."});
   }

   // Read the wasm module
   auto code = read_wasm(wasm_file);
   if (memory16 && !read_execution_profile(code))
      append_execution_profile(code, memory16_p32_v1);

   // Set up WASI host
   wasi_host wasi;
   wasi.psizam_memory16 = is_memory16_profile(read_execution_profile(code));
   wasi.args = std::move(wasm_args);

   // Pass through host environment
   if (environ) {
      for (char** e = environ; *e; e++)
         wasi.env.push_back(*e);
   }

   // Add preopened directories
   for (auto& [guest, host] : dirs)
      wasi.add_preopen(guest, host);

   // Set up host function table with WASI functions
   host_function_table table;
   register_wasi(table);

   // Allocator for wasm linear memory
   wasm_allocator wa;

   try {
      if (backend_str == "interpreter") {
         using backend_t = backend<std::nullptr_t, interpreter, wasi_runtime_options>;
         backend_t bkend(code, std::move(table), &wasi, &wa, options);
         bkend.call(&wasi, "_start");
      } else if (backend_str == "jit") {
         using backend_t = backend<std::nullptr_t, jit, wasi_runtime_options>;
         backend_t bkend(code, std::move(table), &wasi, &wa, options);
         bkend.call(&wasi, "_start");
      } else if (backend_str == "jit2") {
         using backend_t = backend<std::nullptr_t, jit2, wasi_runtime_options>;
         backend_t bkend(code, std::move(table), &wasi, &wa, options);
         bkend.call(&wasi, "_start");
#ifdef PSIZAM_ENABLE_LLVM_BACKEND
      } else if (backend_str == "llvm") {
         using backend_t = backend<std::nullptr_t, jit_llvm, wasi_runtime_options>;
         backend_t bkend(code, std::move(table), &wasi, &wa, options);
         bkend.call(&wasi, "_start");
#endif
      } else {
         std::cerr << "Error: unknown backend '" << backend_str << "'\n";
         std::cerr << "Supported: interpreter, jit, jit2"
#ifdef PSIZAM_ENABLE_LLVM_BACKEND
                   << ", llvm"
#endif
                   << "\n";
         return 1;
      }
   } catch (const wasi_host::wasi_exit_exception& e) {
      return e.code;
   } catch (const psizam::exception& e) {
      std::cerr << "psizam error: " << e.what() << " : " << e.detail() << "\n";
      return 1;
   } catch (const std::exception& e) {
      std::cerr << "Error: " << e.what() << "\n";
      return 1;
   }

   return wasi.exit_code;
}
