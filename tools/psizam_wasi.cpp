#include <psizam/backend.hpp>
#include <psizam/detail/wasi_host.hpp>

#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <optional>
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

// --psibase-abort: one host function beside WASI's, for a psibase program
// that is otherwise a plain WASI command (a service's schema generator):
//    psibase.abortMessage(pointer, length)   does not return
// The message goes to stderr with a newline and the tool exits with 1.
// Without the option the table holds WASI only, and a module that imports
// the function is refused as before.
struct psibase_host : wasi_host {
   void abort_message(uint32_t pointer, uint32_t length) {
      // (a copy first: a pointer outside the memory ends in the engine's
      // own error, as it does for a WASI function, with nothing written)
      std::string message(mem<char>(pointer, length), length);
      std::cerr << message << std::endl;
      exit_code = 1;
      throw wasi_exit_exception{1};
   }
};

template <auto Func, bool Memory16 = false>
native_value psibase_trampoline(void* host, native_value* args, char* memory) {
   using args_t = flatten_parameters_t<AUTO_PARAM_WORKAROUND(Func)>;
   using ret_t  = return_type_t<AUTO_PARAM_WORKAROUND(Func)>;
   auto* self   = static_cast<psibase_host*>(static_cast<wasi_host*>(host));
   self->memory = memory;
   return fast_trampoline_fwd_impl<Func, psibase_host, ret_t, args_t, Memory16>(
      self, args, memory, std::make_index_sequence<std::tuple_size_v<args_t>>{});
}

template <auto Func, bool Memory16 = false>
native_value psibase_trampoline_rev(void* host, native_value* args, char* memory) {
   using args_t = flatten_parameters_t<AUTO_PARAM_WORKAROUND(Func)>;
   using ret_t  = return_type_t<AUTO_PARAM_WORKAROUND(Func)>;
   auto* self   = static_cast<psibase_host*>(static_cast<wasi_host*>(host));
   self->memory = memory;
   return fast_trampoline_rev_impl<Func, psibase_host, ret_t, args_t, Memory16>(
      self, args, memory, std::make_index_sequence<std::tuple_size_v<args_t>>{});
}

void register_psibase_abort(host_function_table& table) {
   constexpr auto Func = &psibase_host::abort_message;
   using args_t = flatten_parameters_t<AUTO_PARAM_WORKAROUND(Func)>;
   using ret_t  = return_type_t<AUTO_PARAM_WORKAROUND(Func)>;
   using TC     = psizam::type_converter<psibase_host>;

   host_function_table::entry e;
   e.module_name    = "psibase";
   e.func_name      = "abortMessage";
   e.signature      = function_types_provider<TC, ret_t, args_t>(
      std::make_index_sequence<std::tuple_size_v<args_t>>{});
   e.trampoline     = &psibase_trampoline<Func>;
   e.rev_trampoline = &psibase_trampoline_rev<Func>;
   e.memory16_trampoline     = &memory16_host_call<&psibase_trampoline<Func, true>, void>;
   e.memory16_rev_trampoline = &memory16_host_call<&psibase_trampoline_rev<Func, true>, void>;
   table.add_entry(std::move(e));
}

int main(int argc, char** argv) {
   if (argc < 2) {
      std::cerr << "Usage: psizam-wasi [--memory16] [--dir=guest:host ...] [--backend=interpreter|jit|jit2|llvm] [--max-call-depth=N] [--env-clear] [--env NAME=VALUE ...] [--argv0 NAME] [--psibase-abort] <module.wasm> [args...]\n";
      return 1;
   }

   std::string backend_str = "interpreter";
   bool memory16 = false;
   wasi_runtime_options options;
   std::string wasm_file;
   std::vector<std::pair<std::string, std::string>> dirs;
   std::vector<std::string> wasm_args;
   // What the module is given beside its arguments. Without an option it is
   // the environment of this process and, as argv[0], the path the module
   // was read from: both are the host's, and a module whose output is meant
   // to depend on its inputs alone should see neither.
   bool env_clear = false;
   std::vector<std::string> env_set;
   std::optional<std::string> argv0;
   bool psibase_abort = false;

   // An option that takes a value: --name=VALUE, or --name VALUE.
   auto value_of = [&](const std::string& arg, std::string_view name, int& i) -> std::optional<std::string> {
      if (arg == name) {
         if (i + 1 >= argc) {
            std::cerr << "Error: " << name << " needs a value\n";
            std::exit(1);
         }
         return std::string(argv[++i]);
      }
      if (arg.size() > name.size() && arg.starts_with(name) && arg[name.size()] == '=')
         return arg.substr(name.size() + 1);
      return std::nullopt;
   };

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
      } else if (arg == "--env-clear") {
         env_clear = true;
      } else if (arg == "--psibase-abort") {
         psibase_abort = true;
      } else if (auto value = value_of(arg, "--env", i)) {
         auto equals = value->find('=');
         if (equals == std::string::npos || equals == 0) {
            std::cerr << "Error: --env takes NAME=VALUE\n";
            return 1;
         }
         env_set.push_back(std::move(*value));
      } else if (auto value = value_of(arg, "--argv0", i)) {
         argv0 = std::move(*value);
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

   // Collect wasm args (argv[0] = wasm filename, or the name --argv0 gives)
   wasm_args.push_back(argv0 ? *argv0 : wasm_file);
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

   // Set up WASI host (the object also holds the one function of
   // --psibase-abort; every WASI function sees it as the wasi_host it is)
   psibase_host host;
   wasi_host&   wasi = host;
   wasi.psizam_memory16 = is_memory16_profile(read_execution_profile(code));
   wasi.args = std::move(wasm_args);

   // The host's environment unless --env-clear, then every --env in the
   // order given. A name that is set again takes the place of the earlier
   // value, where that stood.
   if (environ && !env_clear) {
      for (char** e = environ; *e; e++)
         wasi.env.push_back(*e);
   }
   for (auto& entry : env_set) {
      std::string_view name = std::string_view(entry).substr(0, entry.find('=') + 1);
      bool            replaced = false;
      for (auto& existing : wasi.env) {
         if (std::string_view(existing).starts_with(name)) {
            existing = entry;
            replaced = true;
            break;
         }
      }
      if (!replaced)
         wasi.env.push_back(entry);
   }

   // Add preopened directories
   for (auto& [guest, host] : dirs)
      wasi.add_preopen(guest, host);

   // Set up host function table with WASI functions
   host_function_table table;
   register_wasi(table);
   if (psibase_abort)
      register_psibase_abort(table);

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
