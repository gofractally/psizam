#pragma once

// psizam/wasmtime_backend.hpp — wasmtime as a psizam execution engine.
//
// Built only with PSIZAM_ENABLE_WASMTIME. The engine is the pinned psizam
// Wasmtime fork (Cranelift) behind a Rust shim (wasmtime/shim); this header is the
// C++ side. Host functions are bound with templates: each one gets its own
// entry point that unpacks its arguments statically, so there is no per-call
// type dispatch on the C++ side.
//
// What is deterministic here: float results (positive canonical NaN, fixed
// relaxed-SIMD behaviour), memory and table limits, and the accepted proposal
// set, which is stated in full. What is not yet: the stack-overflow point,
// which is wasmtime's native-stack limit until the psizam fork adds the
// logical byte counter. Admission (psizam's validator and limits) is the
// embedder's job and happens before a module reaches this engine.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace psizam::wasmtime {

namespace abi {
   extern "C" {
   struct PzwtEngine;
   struct PzwtModule;
   struct PzwtCancel;
   struct PzwtStore;
   struct PzwtContext;
   struct PzwtLinker;
   struct PzwtInstance;
   struct PzwtFunc;
   struct PzwtInterrupter;

   struct PzwtOperatorCost {
      const char* name;
      size_t      name_len;
      uint8_t     cost;
   };
   struct PzwtConfig {
      uint32_t features;
      uint32_t float_profile;
      uint64_t max_wasm_stack;
      uint64_t native_stack;
      uint8_t  epoch_interruption;
      uint8_t  memory16;
      uint32_t pool_instances;
      uint32_t pool_table_elements;
      uint32_t backtrace_max_frames;
      uint8_t  backtrace;
      uint8_t  backtrace_details;
      uint8_t  debug_info;
      uint8_t  fuel;
      const PzwtOperatorCost* operator_costs;
      size_t                  operator_costs_len;
   };
   struct PzwtError {
      int32_t status;
      int32_t trap_code;
      char*   message;
   };
   struct PzwtLimits {
      uint64_t max_memory_bytes;
      uint64_t max_table_elements;
   };
   // Matches wasmtime's ValRaw: 16 bytes, 16-aligned, little-endian payload.
   union alignas(16) PzwtValue {
      int32_t  i32;
      int64_t  i64;
      uint32_t f32;
      uint64_t f64;
      uint8_t  v128[16];
   };
   using PzwtHostFn = int32_t (*)(void* env, PzwtContext*, void* host, uint8_t* memory,
                                  size_t memory_len, uint8_t memory16, PzwtValue* values);
   struct PzwtImport {
      const char*    module;
      size_t         module_len;
      const char*    name;
      size_t         name_len;
      const uint8_t* params;
      size_t         params_len;
      const uint8_t* results;
      size_t         results_len;
      PzwtHostFn     callback;
      void*          env;
      uint8_t        needs_memory;
   };
   // Strings are UTF-8, not NUL-terminated, null when absent, and only valid
   // during the sink call.
   struct PzwtFrame {
      uint32_t    func_index;
      uint32_t    line;
      uint32_t    column;
      uint8_t     has_module_offset;
      uint64_t    module_offset;
      const char* func_name;
      size_t      func_name_len;
      const char* file;
      size_t      file_len;
   };
   using PzwtFrameSink = void (*)(void*, const PzwtFrame*);

   const char* pzwt_identity();
   void        pzwt_string_free(char*);
   PzwtEngine* pzwt_engine_new(const PzwtConfig*, PzwtError*);
   void        pzwt_engine_delete(PzwtEngine*);
   using PzwtOperatorCostSink = void (*)(void*, const char* name, size_t name_len, uint8_t by_size,
                                         uint8_t cost);
   uint8_t     pzwt_engine_operator_costs(const PzwtEngine*, PzwtOperatorCostSink, void*);
   int32_t     pzwt_wat_to_wasm(const char*, size_t, void (*)(void*, const uint8_t*, size_t), void*,
                                PzwtError*);
   PzwtCancel* pzwt_cancel_new();
   void        pzwt_cancel_set(const PzwtCancel*);
   void        pzwt_cancel_delete(PzwtCancel*);
   PzwtModule* pzwt_module_new(const PzwtEngine*, const uint8_t*, size_t, const PzwtCancel*,
                               PzwtError*);
   PzwtModule* pzwt_module_new_metered(const PzwtEngine*, const uint8_t*, size_t, const uint32_t*,
                                       size_t, const PzwtCancel*, PzwtError*);
   int32_t     pzwt_module_serialize(const PzwtModule*, void (*)(void*, const uint8_t*, size_t),
                                     void*, PzwtError*);
   PzwtModule* pzwt_module_deserialize(const PzwtEngine*, const uint8_t*, size_t, PzwtError*);
   uint64_t    pzwt_module_memory_pages(const PzwtModule*);
   void        pzwt_module_delete(PzwtModule*);
   PzwtStore*  pzwt_store_new(const PzwtEngine*, void* host, const PzwtLimits*);
   PzwtContext* pzwt_store_context(PzwtStore*);
   void         pzwt_store_delete(PzwtStore*);
   PzwtInterrupter* pzwt_store_interrupter(PzwtStore*);
   void             pzwt_interrupter_fire(const PzwtInterrupter*);
   void             pzwt_interrupter_delete(PzwtInterrupter*);
   void        pzwt_context_memory(PzwtContext*, uint8_t** base, size_t* len);
   void        pzwt_context_memory_storage(PzwtContext*, uint8_t** base, size_t* len);
   void        pzwt_context_set_stack(PzwtContext*, uint32_t bytes);
   uint32_t    pzwt_context_stack(PzwtContext*);
   uint8_t     pzwt_context_fuel(PzwtContext*, uint64_t* fuel);
   uint8_t     pzwt_context_set_fuel(PzwtContext*, uint64_t fuel);
   void        pzwt_context_backtrace(PzwtContext*, PzwtFrameSink, void*);
   void        pzwt_context_failure_backtrace(PzwtContext*, PzwtFrameSink, void*);
   PzwtLinker* pzwt_linker_new(const PzwtEngine*, const PzwtImport*, size_t, PzwtError*);
   void        pzwt_linker_delete(PzwtLinker*);
   PzwtInstance* pzwt_instantiate(PzwtContext*, const PzwtLinker*, const PzwtModule*, PzwtError*);
   void          pzwt_instance_delete(PzwtInstance*);
   PzwtFunc* pzwt_instance_func(PzwtContext*, const PzwtInstance*, const char* name, size_t name_len,
                                uint8_t* params, size_t* params_len, uint8_t* results,
                                size_t* results_len, size_t capacity);
   void      pzwt_func_delete(PzwtFunc*);
   int32_t   pzwt_call(PzwtContext*, const PzwtFunc*, PzwtValue*, size_t, PzwtError*);
   int32_t   pzwt_call_entry(PzwtContext*, const PzwtInstance*, uint32_t, const uint64_t*, size_t,
                             uint32_t*, PzwtError*);
   uint8_t   pzwt_instance_has_entry(const PzwtInstance*, uint32_t);
   }
}  // namespace abi

// ── errors ──────────────────────────────────────────────────────────────────

struct error : std::runtime_error {
   using std::runtime_error::runtime_error;
};

enum class trap_kind : int32_t {
   other                     = 0,
   stack_overflow            = 1,
   memory_out_of_bounds      = 2,
   table_out_of_bounds       = 3,
   indirect_call_to_null     = 4,
   bad_signature             = 5,
   integer_overflow          = 6,
   integer_division_by_zero  = 7,
   bad_conversion_to_integer = 8,
   unreachable               = 9,
   interrupt                 = 10,
   heap_misaligned           = 11,
   atomic_wait_non_shared    = 12,
   // The instance used up its fuel (engine_options::fuel).
   out_of_fuel               = 13,
};

// No instance could be created, and no wasm ran: the module does not link, or
// the runtime's instance pool has no free slot or cannot hold this module.
struct instantiation_error : error {
   using error::error;
};

// A compilation was abandoned because its compile_cancel was set. Nothing is
// wrong with the module: nothing was produced, and it can be compiled again.
struct compile_cancelled : error {
   using error::error;
};

struct trap : error {
   trap_kind kind;
   trap(trap_kind kind, const std::string& what) : error(what), kind(kind) {}
};

// A host function was handed a pointer/length that is not inside linear memory.
struct host_memory_error : error {
   using error::error;
};

// ── options ─────────────────────────────────────────────────────────────────

namespace feature {
   inline constexpr uint32_t simd                    = 1u << 0;
   inline constexpr uint32_t relaxed_simd            = 1u << 1;
   inline constexpr uint32_t bulk_memory             = 1u << 2;
   inline constexpr uint32_t reference_types         = 1u << 3;
   inline constexpr uint32_t multi_value             = 1u << 4;
   inline constexpr uint32_t threads                 = 1u << 5;
   inline constexpr uint32_t tail_call               = 1u << 6;
   inline constexpr uint32_t sign_extension          = 1u << 7;
   inline constexpr uint32_t saturating_float_to_int = 1u << 8;
}

// Both profiles are deterministic. They differ only in relaxed madd/nmadd:
// performance fuses (one rounding), strict follows the WebAssembly
// deterministic profile (two roundings). The fork's compiler emits either
// form; no module is rewritten for it.
// Numbered as psizam::float_profile is.
enum class float_profile : uint32_t { strict = 0, performance = 1 };

// The exports a service is entered through. Each has a fixed signature, which
// a module that exports it must match exactly or it is not compiled:
//
//    start              (i64)
//    called             (i64, i64, i64, i32, i32)
//    serve              (i32, i32)
//    processTransaction (i32, i32)
//    recv               (i32, i32)
//    close              (i32, i32)
//    psibase_alloc      (i32) -> i32
//
// Only psibase_alloc returns a value. Numbered as the shim numbers them.
enum class entry_point : uint32_t
{
   start               = 0,
   called              = 1,
   serve               = 2,
   process_transaction = 3,
   recv                = 4,
   close               = 5,
   alloc               = 6,
};

inline std::string_view entry_point_name(entry_point which)
{
   constexpr std::string_view names[] = {"start", "called", "serve",        "processTransaction",
                                         "recv",  "close",  "psibase_alloc"};
   return names[static_cast<uint32_t>(which)];
}

// One entry of the table of costs a counting engine counts by
// (engine_options::fuel): the engine's name for the entry, and its cost. An
// entry is an operator's (`I32Load`, `MemoryFill`: what one execution of it
// counts) or a cost by size (`memory_fill_per_byte`: what each byte, element
// or page counts besides). runtime::operator_costs lists every name.
struct operator_cost {
   std::string name;
   uint8_t     cost = 0;

   friend bool operator==(const operator_cost&, const operator_cost&) = default;
};

// The whole table a runtime counts by, in the engine's order.
struct operator_cost_table {
   std::vector<operator_cost> operators;
   std::vector<operator_cost> by_size;

   friend bool operator==(const operator_cost_table&, const operator_cost_table&) = default;
};

struct engine_options {
   uint32_t      features = feature::simd | feature::relaxed_simd | feature::bulk_memory |
                            feature::sign_extension | feature::saturating_float_to_int;
   float_profile fp       = float_profile::performance;
   // Native stack wasmtime allows wasm frames per entry. Zero keeps wasmtime's
   // default, or half of native_stack when that is set.
   uint64_t max_wasm_stack = 0;
   // If nonzero, the outermost call into wasm on a thread runs on a dedicated
   // native stack of this many bytes. Use it with compile_metered: size it so
   // the byte budget always runs out first, and the overflow point then never
   // depends on native frame sizes or on the calling thread's stack.
   uint64_t native_stack       = 0;
   bool     epoch_interruption = true;
   // Force memory16-v1 with the p32 ABI for untagged modules. Valid module
   // declarations select their own profile even when this override is false.
   bool     memory16           = false;
   // If nonzero, instances take their memory and table from this many
   // preallocated slots; a slot stays warm for the module that last used it,
   // so creating an instance of a recently used module maps nothing. Creating
   // an instance then fails with `error` (never a trap, and before any wasm
   // runs) when no slot is free or the module does not fit a slot, for
   // example a memory16 module. Keep a second runtime without a pool for
   // those; compiled modules move between the two with serialize/load.
   uint32_t pool_instances      = 0;
   uint32_t pool_table_elements = 20000;
   // The three debugging aids below are off by default, and none of them
   // changes what a module computes. Each is a property of the engine: a
   // module::serialize artifact only loads into a runtime whose
   // backtrace_details and debug_info match the one that compiled it.
   //
   // Capture wasm backtraces: instance::backtrace() from a host function, and
   // instance::failure_backtrace() after a call that threw. When false, both
   // return no frames and a failing call walks no stack. When true, every
   // failing call records up to backtrace_max_frames frames. The text of a
   // trap's what() is the same either way: it never lists frames.
   bool backtrace = false;
   // Also resolve each frame to a source file and line from the module's
   // DWARF. Needs backtrace; a runtime asked for details without it fails to
   // construct. Modules then keep their DWARF for as long as they are loaded.
   bool backtrace_details = false;
   // The most frames one backtrace holds, innermost first. A stack overflow
   // can be thousands of frames deep; this bounds what resolving them costs.
   // Must be nonzero when backtrace is set.
   uint32_t backtrace_max_frames = 512;
   // Translate each module's DWARF to native debug information and register
   // its compiled code with gdb/lldb through the GDB JIT interface
   // (__jit_debug_descriptor), so a debugger attached to this process sees
   // wasm functions and their source lines. Compilation is slower and the
   // registered image is a second copy of the module's code.
   bool debug_info = false;
   // The compiled code counts what it executes (wasmtime's fuel: one for each
   // wasm instruction but nop, drop, block and loop), and an instance traps
   // with trap_kind::out_of_fuel when what it was given is used up
   // (instance::set_fuel; an instance begins with all there is). It looks at
   // what is left at the head of a loop and at the entry of a function, so a
   // call can end having used a little more than it was given, and then has
   // none left. The count is of the module's instructions alone, the same on
   // every machine: a host function costs what it takes itself
   // (instance::charge_fuel).
   // A property of the engine, like the debugging aids above: the code of a
   // module is other code, and a module::serialize artifact only loads into a
   // runtime that counts as the one that compiled it did. Off, nothing is
   // counted and nothing is other than in an engine without this option.
   bool fuel = false;
   // With fuel: the entries of the engine's table of costs that are to be
   // other than the engine's own. Every entry not named here keeps the
   // engine's own cost, and with none named the runtime counts as it did
   // before there was this option. A runtime given entries is another engine
   // than one given none, also where each is given the cost it had: a
   // module::serialize artifact only loads into a runtime given the same
   // table. Entries without fuel, a name the engine does not have and a name
   // given twice make the runtime's constructor throw.
   // Like every other count here this is the embedder's rule, not psizam's:
   // psizam only hands the table to the engine.
   std::vector<operator_cost> operator_costs = {};
};

// One wasm frame of a backtrace.
struct frame {
   // Index in the module's function index space (imports come first).
   uint32_t function_index = 0;
   // From the module's name section, exactly as written there (not
   // demangled). Empty if the module does not name the function.
   std::string function_name;
   // Offset of the frame's instruction from the start of the module binary
   // handed in. No module is rewritten before it is compiled.
   std::optional<uint64_t> module_offset;
   // Source position from the module's DWARF: only with backtrace_details,
   // and only where the DWARF covers the instruction. Otherwise empty and 0.
   std::string file;
   uint32_t    line   = 0;
   uint32_t    column = 0;
};

struct instance_limits {
   uint64_t max_memory_bytes   = uint64_t(512) * 65536;
   uint64_t max_table_elements = 8192;
};

// ── value mapping ───────────────────────────────────────────────────────────

namespace detail {
   inline constexpr uint8_t type_i32 = 0, type_i64 = 1, type_f32 = 2, type_f64 = 3;

   [[noreturn]] inline void raise(abi::PzwtError& e)
   {
      std::string message = e.message ? e.message : "wasmtime error";
      abi::pzwt_string_free(e.message);
      if (e.status == 1)
         throw trap(static_cast<trap_kind>(e.trap_code), message);
      if (e.status == 4)
         throw compile_cancelled(message);
      throw error(message);
   }

   inline void collect_frame(void* out, const abi::PzwtFrame* f)
   {
      auto& frames = *static_cast<std::vector<frame>*>(out);
      frames.push_back({f->func_index, std::string(f->func_name, f->func_name_len),
                        f->has_module_offset ? std::optional<uint64_t>(f->module_offset)
                                             : std::nullopt,
                        std::string(f->file, f->file_len), f->line, f->column});
   }

   struct memory_view {
      uint8_t* base;
      size_t   size;
      bool     memory16 = false;
   };

   // How one C++ parameter or result maps onto wasm values.
   template <typename T, typename = void>
   struct value_traits;

   template <typename T>
   struct value_traits<T, std::enable_if_t<std::is_integral_v<T> && sizeof(T) <= 4>> {
      static constexpr std::array<uint8_t, 1> types{type_i32};
      static T    load(const abi::PzwtValue* v, memory_view) { return static_cast<T>(v->i32); }
      static void store(abi::PzwtValue* v, T x) { v->i64 = 0; v->i32 = static_cast<int32_t>(x); }
   };
   template <typename T>
   struct value_traits<T, std::enable_if_t<std::is_integral_v<T> && sizeof(T) == 8>> {
      static constexpr std::array<uint8_t, 1> types{type_i64};
      static T    load(const abi::PzwtValue* v, memory_view) { return static_cast<T>(v->i64); }
      static void store(abi::PzwtValue* v, T x) { v->i64 = static_cast<int64_t>(x); }
   };
   template <>
   struct value_traits<float> {
      static constexpr std::array<uint8_t, 1> types{type_f32};
      static float load(const abi::PzwtValue* v, memory_view)
      {
         float x;
         std::memcpy(&x, &v->f32, 4);
         return x;
      }
      static void store(abi::PzwtValue* v, float x) { v->i64 = 0; std::memcpy(&v->f32, &x, 4); }
   };
   template <>
   struct value_traits<double> {
      static constexpr std::array<uint8_t, 1> types{type_f64};
      static double load(const abi::PzwtValue* v, memory_view)
      {
         double x;
         std::memcpy(&x, &v->f64, 8);
         return x;
      }
      static void store(abi::PzwtValue* v, double x) { std::memcpy(&v->f64, &x, 8); }
   };
   // A span is (i32 pointer, i32 length) into the caller's linear memory.
   // Ordinary mode accepts an empty span wherever it points. Memory16 checks
   // the complete logical range, including a zero-length range's start.
   template <typename T, std::size_t Extent>
   struct value_traits<std::span<T, Extent>,
                       std::enable_if_t<Extent == std::dynamic_extent && alignof(T) == 1>> {
      static constexpr std::array<uint8_t, 2> types{type_i32, type_i32};
      static std::span<T> load(const abi::PzwtValue* v, memory_view m)
      {
         uint64_t ptr   = static_cast<uint32_t>(v[0].i32);
         uint64_t count = static_cast<uint32_t>(v[1].i32);
         if (count == 0)
         {
            if (m.memory16 && ptr > m.size)
               throw host_memory_error("host span is outside linear memory");
            return {};
         }
         if (ptr > m.size || count > (m.size - ptr) / sizeof(T))
            throw host_memory_error("host span is outside linear memory");
         return {reinterpret_cast<T*>(m.base + ptr), static_cast<size_t>(count)};
      }
   };

   // Whether loading a T looks at linear memory. Spans do; a value_traits
   // specialization for another pointer-like type says so with
   // `static constexpr bool reads_memory = true`.
   template <typename T>
   inline constexpr bool reads_memory =
       requires { requires value_traits<T>::reads_memory; } || value_traits<T>::types.size() > 1;

   template <typename... Args>
   constexpr auto param_types()
   {
      std::array<uint8_t, (value_traits<std::decay_t<Args>>::types.size() + ... + 0)> out{};
      size_t                                                                       n = 0;
      auto append = [&](const auto& types) {
         for (auto t : types)
            out[n++] = t;
      };
      (append(value_traits<std::decay_t<Args>>::types), ...);
      return out;
   }

   template <typename R>
   constexpr auto result_types()
   {
      if constexpr (std::is_void_v<R>)
         return std::array<uint8_t, 0>{};
      else
         return value_traits<R>::types;
   }

   // What a store carries as its host pointer: the user's host object plus the
   // state a host call needs to re-enter the store and to carry an exception
   // across the wasm frames, which C++ cannot unwind through.
   struct store_state {
      void*              host    = nullptr;
      abi::PzwtContext*  active  = nullptr;
      std::exception_ptr pending = nullptr;
   };

   template <typename Host, auto Fn, typename R, typename... Args>
   struct thunk {
      static constexpr auto params  = param_types<Args...>();
      static constexpr auto results = result_types<R>();
      // Only functions with a pointer argument need linear memory looked up.
      static constexpr bool needs_memory = (reads_memory<std::decay_t<Args>> || ...);

      static int32_t invoke(void*, abi::PzwtContext* context, void* host, uint8_t* memory,
                            size_t memory_len, uint8_t memory16, abi::PzwtValue* values) noexcept
      {
         auto* state = static_cast<store_state*>(host);
         auto* saved = std::exchange(state->active, context);
         int32_t status = 0;
         try
         {
            memory_view m{memory, memory_len, memory16 != 0};
            size_t      slot = 0;
            // Braced initialization fixes left-to-right evaluation, so each
            // argument reads the slots that follow the previous one.
            std::tuple<std::decay_t<Args>...> args{load<Args>(values, slot, m)...};
            auto& self = *static_cast<Host*>(state->host);
            // By-value parameters are moved into the call, so move-only
            // argument types work; reference parameters bind to the tuple.
            if constexpr (std::is_void_v<R>)
               std::apply([&](auto&... a) { (self.*Fn)(static_cast<Args&&>(a)...); }, args);
            else
               value_traits<R>::store(
                   values, std::apply([&](auto&... a) {
                      return (self.*Fn)(static_cast<Args&&>(a)...);
                   }, args));
         }
         catch (...)
         {
            state->pending = std::current_exception();
            status         = 1;
         }
         state->active = saved;
         return status;
      }

     private:
      template <typename A>
      static std::decay_t<A> load(const abi::PzwtValue* values, size_t& slot, memory_view m)
      {
         using traits = value_traits<std::decay_t<A>>;
         auto at      = slot;
         slot += traits::types.size();
         return traits::load(values + at, m);
      }
   };

   template <typename Host, auto Fn, typename R, typename C, typename... Args>
   abi::PzwtImport make_import(R (C::*)(Args...), std::string_view module, std::string_view name)
   {
      using T = thunk<Host, Fn, R, Args...>;
      return {module.data(),    module.size(),    name.data(),         name.size(),
              T::params.data(), T::params.size(), T::results.data(),   T::results.size(),
              &T::invoke,       nullptr,          T::needs_memory};
   }
}  // namespace detail

// Assembles WebAssembly text into a binary module.
inline std::vector<uint8_t> assemble(std::string_view wat)
{
   std::vector<uint8_t> out;
   abi::PzwtError       e{};
   auto sink = [](void* self, const uint8_t* data, size_t size) {
      static_cast<std::vector<uint8_t>*>(self)->assign(data, data + size);
   };
   if (abi::pzwt_wat_to_wasm(wat.data(), wat.size(), sink, &out, &e))
      detail::raise(e);
   return out;
}

// What this build compiles a module into: the wasmtime version, the shim's
// module rewriting, and the target. Include it, with the module's own hash and
// the engine_options used, in any key under which module::serialize output is
// stored.
inline std::string_view build_identity()
{
   return abi::pzwt_identity();
}

// ── compile_cancel ──────────────────────────────────────────────────────────

// Lets one thread abandon a compilation another thread is in. Compiling is
// not bounded by the size of the module, so whoever has stopped waiting calls
// cancel(); the compilation then throws compile_cancelled soon afterwards.
// Once set it stays set: use a new one for the next compilation. It must
// outlive the compilations it was given to.
class compile_cancel {
  public:
   compile_cancel() : p_(abi::pzwt_cancel_new()) {}
   // From any thread, any number of times.
   void                   cancel() const noexcept { abi::pzwt_cancel_set(p_.get()); }
   const abi::PzwtCancel* get() const noexcept { return p_.get(); }

  private:
   struct deleter {
      void operator()(abi::PzwtCancel* p) const noexcept { abi::pzwt_cancel_delete(p); }
   };
   std::unique_ptr<abi::PzwtCancel, deleter> p_;
};

// ── module ──────────────────────────────────────────────────────────────────

class module {
   std::shared_ptr<abi::PzwtModule> ptr_;
   template <typename>
   friend class runtime;
   template <typename>
   friend class instance;
   explicit module(abi::PzwtModule* p) : ptr_(p, abi::pzwt_module_delete) {}

  public:
   // The compiled artifact. Valid only for the same wasmtime version, target
   // and engine options; key any cache on all three.
   std::vector<uint8_t> serialize() const
   {
      std::vector<uint8_t> out;
      abi::PzwtError       e{};
      auto sink = [](void* self, const uint8_t* data, size_t size) {
         static_cast<std::vector<uint8_t>*>(self)->assign(data, data + size);
      };
      if (abi::pzwt_module_serialize(ptr_.get(), sink, &out, &e))
         detail::raise(e);
      return out;
   }

   // How many 64 KiB pages an instance of the module has when it is made,
   // before anything of the module runs: the least size its memory
   // declares, and 0 for a module without a memory. The module's own
   // number: the same for a module that was compiled and for one that was
   // loaded from its artifact, and known before an instance is made.
   uint64_t memory_pages() const { return abi::pzwt_module_memory_pages(ptr_.get()); }
};

// ── runtime: engine plus the host functions modules may import ──────────────

template <typename Host>
class runtime {
   std::shared_ptr<abi::PzwtEngine>       engine_;
   std::vector<std::pair<std::string, std::string>> names_;
   std::vector<abi::PzwtImport>           imports_;
   mutable std::shared_ptr<abi::PzwtLinker> linker_;
   template <typename>
   friend class instance;

   const abi::PzwtLinker* linker() const
   {
      if (!linker_)
      {
         abi::PzwtError e{};
         auto imports = imports_;
         for (size_t i = 0; i < imports.size(); ++i)
         {
            imports[i].module     = names_[i].first.data();
            imports[i].module_len = names_[i].first.size();
            imports[i].name       = names_[i].second.data();
            imports[i].name_len   = names_[i].second.size();
         }
         auto* p = abi::pzwt_linker_new(engine_.get(), imports.data(), imports.size(), &e);
         if (!p)
            detail::raise(e);
         linker_.reset(p, abi::pzwt_linker_delete);
      }
      return linker_.get();
   }

  public:
   explicit runtime(const engine_options& options = {})
   {
      abi::PzwtConfig config{options.features, static_cast<uint32_t>(options.fp),
                             options.max_wasm_stack ? options.max_wasm_stack
                                                    : options.native_stack / 2,
                             options.native_stack, options.epoch_interruption, options.memory16,
                             options.pool_instances, options.pool_table_elements,
                             options.backtrace_max_frames, options.backtrace,
                             options.backtrace_details, options.debug_info, options.fuel,
                             nullptr, 0};
      std::vector<abi::PzwtOperatorCost> costs;
      costs.reserve(options.operator_costs.size());
      for (const auto& entry : options.operator_costs)
         costs.push_back({entry.name.data(), entry.name.size(), entry.cost});
      if (!costs.empty())
      {
         config.operator_costs     = costs.data();
         config.operator_costs_len = costs.size();
      }
      abi::PzwtError  e{};
      auto*           p = abi::pzwt_engine_new(&config, &e);
      if (!p)
         detail::raise(e);
      engine_.reset(p, abi::pzwt_engine_delete);
   }

   // The whole table of costs this runtime counts by, every entry the engine
   // has: the engine's own, with the entries of engine_options::operator_costs
   // as they were given. Nothing in a runtime made without
   // engine_options::fuel.
   std::optional<operator_cost_table> operator_costs() const
   {
      operator_cost_table out;
      auto sink = [](void* self, const char* name, size_t name_len, uint8_t by_size, uint8_t cost) {
         auto& table = *static_cast<operator_cost_table*>(self);
         (by_size ? table.by_size : table.operators).push_back({std::string(name, name_len), cost});
      };
      if (!abi::pzwt_engine_operator_costs(engine_.get(), sink, &out))
         return std::nullopt;
      return out;
   }

   // Makes a member function of Host importable as module.name. The wasm
   // signature is derived from the C++ one.
   template <auto Fn>
   runtime& add(std::string_view module, std::string_view name)
   {
      names_.emplace_back(std::string(module), std::string(name));
      imports_.push_back(detail::make_import<Host, Fn>(Fn, module, name));
      linker_.reset();
      return *this;
   }

   // Builds the import table now. Call once the host functions are added and
   // before instances are created from several threads.
   void link() const { (void)linker(); }

   // Compiles wasm (binary or text). Validation here is wasmtime's; the
   // embedder's own admission rules must already have passed.
   // With a `cancel`, the compilation throws compile_cancelled soon after
   // another thread sets it.
   wasmtime::module compile(std::span<const uint8_t> wasm,
                            const compile_cancel*    cancel = nullptr) const
   {
      abi::PzwtError e{};
      auto*          p = abi::pzwt_module_new(engine_.get(), wasm.data(), wasm.size(),
                                              cancel ? cancel->get() : nullptr, &e);
      if (!p)
         detail::raise(e);
      return module(p);
   }
   wasmtime::module compile(std::string_view wat, const compile_cancel* cancel = nullptr) const
   {
      return compile(std::span(reinterpret_cast<const uint8_t*>(wat.data()), wat.size()), cancel);
   }

   // Compiles a binary module with deterministic stack accounting. `costs`
   // holds the byte cost of each defined function, in order, as psizam's
   // validator computes them (see wasmtime_admission.hpp). Instances of the
   // result overflow at exactly the point psizam's engines do, whatever the
   // native frame sizes are; set the budget with instance::set_stack_remaining.
   wasmtime::module compile_metered(std::span<const uint8_t>  wasm,
                                    std::span<const uint32_t> costs,
                                    const compile_cancel*     cancel = nullptr) const
   {
      abi::PzwtError e{};
      auto* p = abi::pzwt_module_new_metered(engine_.get(), wasm.data(), wasm.size(), costs.data(),
                                             costs.size(), cancel ? cancel->get() : nullptr, &e);
      if (!p)
         detail::raise(e);
      return module(p);
   }

   // Trusts the bytes: wasmtime does not validate machine code it loads.
   wasmtime::module load(std::span<const uint8_t> artifact) const
   {
      abi::PzwtError e{};
      auto* p = abi::pzwt_module_deserialize(engine_.get(), artifact.data(), artifact.size(), &e);
      if (!p)
         detail::raise(e);
      return module(p);
   }
};

// Stops one instance from any thread. Takes effect at the instance's next loop
// iteration or function entry; a host function in progress finishes first.
// The instance must not be used again afterwards.
class interrupter {
   std::shared_ptr<abi::PzwtInterrupter> ptr_;
   template <typename>
   friend class instance;
   explicit interrupter(abi::PzwtInterrupter* p) : ptr_(p, abi::pzwt_interrupter_delete) {}

  public:
   void fire() const { abi::pzwt_interrupter_fire(ptr_.get()); }
};

// ── instance ────────────────────────────────────────────────────────────────

template <typename Host>
class instance {
   std::unique_ptr<detail::store_state>                              state_;
   std::unique_ptr<abi::PzwtStore, void (*)(abi::PzwtStore*)>        store_;
   std::unique_ptr<abi::PzwtInstance, void (*)(abi::PzwtInstance*)>  instance_;

   [[noreturn]] void fail(abi::PzwtError& e)
   {
      if (e.status == 2)
         std::rethrow_exception(std::exchange(state_->pending, nullptr));
      detail::raise(e);
   }

  public:
   instance(const runtime<Host>& rt, const module& m, Host& host, const instance_limits& limits = {})
       : state_(std::make_unique<detail::store_state>()),
         store_(nullptr, abi::pzwt_store_delete),
         instance_(nullptr, abi::pzwt_instance_delete)
   {
      state_->host = &host;
      abi::PzwtLimits l{limits.max_memory_bytes, limits.max_table_elements};
      store_.reset(abi::pzwt_store_new(rt.engine_.get(), state_.get(), &l));
      state_->active = abi::pzwt_store_context(store_.get());
      abi::PzwtError e{};
      auto* p = abi::pzwt_instantiate(state_->active, rt.linker(), m.ptr_.get(), &e);
      if (!p)
      {
         if (e.status != 1 && e.status != 2)
         {
            std::string message = e.message ? e.message : "wasmtime could not create the instance";
            abi::pzwt_string_free(e.message);
            throw instantiation_error(message);
         }
         fail(e);
      }
      instance_.reset(p);
   }

   // An export bound once: the signature is checked here, not per call.
   template <typename Signature>
   class function;
   template <typename R, typename... Args>
   class function<R(Args...)> {
      instance*                                               owner_;
      std::unique_ptr<abi::PzwtFunc, void (*)(abi::PzwtFunc*)> func_;
      friend class instance;
      function(instance* owner, abi::PzwtFunc* f) : owner_(owner), func_(f, abi::pzwt_func_delete) {}

     public:
      R operator()(Args... args) const
      {
         constexpr size_t n =
             std::max<size_t>({size_t(1), detail::param_types<Args...>().size(),
                               detail::result_types<R>().size()});
         abi::PzwtValue values[n];
         size_t         slot = 0;
         auto put = [&](auto x) {
            detail::value_traits<decltype(x)>::store(values + slot, x);
            slot += detail::value_traits<decltype(x)>::types.size();
         };
         (put(args), ...);
         abi::PzwtError e{};
         if (abi::pzwt_call(owner_->state_->active, func_.get(), values, n, &e))
            owner_->fail(e);
         if constexpr (!std::is_void_v<R>)
            return detail::value_traits<R>::load(values, {});
      }
   };

   template <typename Signature>
   function<Signature> bind(std::string_view name)
   {
      return bind_impl(name, static_cast<Signature*>(nullptr));
   }

   template <typename R = void, typename... Args>
   R call(std::string_view name, Args... args)
   {
      return bind<R(Args...)>(name)(args...);
   }

   // Whether the module exports the entry point.
   bool has_entry(entry_point which) const
   {
      return abi::pzwt_instance_has_entry(instance_.get(), static_cast<uint32_t>(which)) != 0;
   }

   // Enters the instance through an entry point with one argument for each
   // of its parameters, in order; an i32 parameter takes the low half of its
   // argument. Nothing is looked up by name and no type is examined: the
   // entry points were found, and their signatures checked, when the module
   // was compiled or loaded. Throws `error` if the module does not export the
   // entry point, or if the arguments are not as many as its parameters.
   // Returns what the entry point returns: psibase_alloc's pointer, 0 for
   // the others.
   uint32_t enter(entry_point which, std::span<const uint64_t> args)
   {
      abi::PzwtError e{};
      uint32_t       result = 0;
      const auto     status =
          abi::pzwt_call_entry(state_->active, instance_.get(), static_cast<uint32_t>(which),
                               args.data(), args.size(), &result, &e);
      if (status == 3)
         throw error("no callable export named " + std::string(entry_point_name(which)));
      if (status == 4)
         throw error("export " + std::string(entry_point_name(which)) +
                     " does not take the given arguments");
      if (status)
         fail(e);
      return result;
   }
   uint32_t enter(entry_point which, std::initializer_list<uint64_t> args)
   {
      return enter(which, std::span<const uint64_t>(args.begin(), args.size()));
   }

   // Calls the instance's psibase_alloc(size): where the instance made room
   // for `size` bytes. The pointer is the instance's word and is not checked
   // here: the caller compares the range with the memory before it writes.
   uint32_t alloc(uint32_t size) { return enter(entry_point::alloc, {uint64_t{size}}); }

   // Calls an export by name, checking only its parameters and discarding
   // whatever it returns. For exports that are not entry points.
   template <typename... Args>
   void call_discarding_results(std::string_view name, Args... args)
   {
      constexpr auto want_params = detail::param_types<Args...>();
      uint8_t        params[32], results[32];
      size_t         nparams = 0, nresults = 0;
      std::unique_ptr<abi::PzwtFunc, void (*)(abi::PzwtFunc*)> f(
          abi::pzwt_instance_func(state_->active, instance_.get(), name.data(), name.size(), params,
                                  &nparams, results, &nresults, 32),
          abi::pzwt_func_delete);
      if (!f)
         throw error("no callable export named " + std::string(name));
      if (nparams != want_params.size() ||
          !std::equal(want_params.begin(), want_params.end(), params))
         throw error("export " + std::string(name) + " does not take the given arguments");
      abi::PzwtValue values[32]{};
      size_t         slot = 0;
      auto put = [&](auto x) {
         detail::value_traits<decltype(x)>::store(values + slot, x);
         slot += detail::value_traits<decltype(x)>::types.size();
      };
      (put(args), ...);
      abi::PzwtError e{};
      if (abi::pzwt_call(state_->active, f.get(), values, 32, &e))
         fail(e);
   }

   // Runs the module's start function, if it has one. Only needed for a module
   // compiled with compile_metered, whose start function is held back until
   // the host has set a stack budget; otherwise it already ran.
   void run_start()
   {
      uint8_t params[32], results[32];
      size_t  nparams = 0, nresults = 0;
      static constexpr std::string_view name = "psizam:start";
      std::unique_ptr<abi::PzwtFunc, void (*)(abi::PzwtFunc*)> f(
          abi::pzwt_instance_func(state_->active, instance_.get(), name.data(), name.size(), params,
                                  &nparams, results, &nresults, 32),
          abi::pzwt_func_delete);
      if (!f)
         return;
      abi::PzwtValue values[1]{};
      abi::PzwtError e{};
      if (abi::pzwt_call(state_->active, f.get(), values, 1, &e))
         fail(e);
   }

   std::span<char> memory()
   {
      uint8_t* base = nullptr;
      size_t   size = 0;
      abi::pzwt_context_memory(state_->active, &base, &size);
      return {reinterpret_cast<char*>(base), size};
   }

   // Complete mutable state for trusted snapshots/restores. In memory16 this
   // includes the writable padding (131086 bytes total); memory() and host
   // pointer arguments still expose only the logical 65536 bytes. The span
   // must not outlive this instance or be used while Wasm is running.
   std::span<char> memory_storage()
   {
      uint8_t* base = nullptr;
      size_t   size = 0;
      abi::pzwt_context_memory_storage(state_->active, &base, &size);
      return {reinterpret_cast<char*>(base), size};
   }

   // Stack bytes wasm may still use, for a module compiled with
   // compile_metered. The counter is not reset between calls: set it before
   // each top-level call. Without stack accounting, set does nothing and
   // stack_remaining returns UINT32_MAX.
   void     set_stack_remaining(uint32_t bytes) { abi::pzwt_context_set_stack(state_->active, bytes); }
   uint32_t stack_remaining() { return abi::pzwt_context_stack(state_->active); }

   // The fuel the instance has left: inside a host function it called, what
   // remained when it made the call; otherwise what the last call left of the
   // value last set. Nothing in a runtime made without engine_options::fuel.
   // Like the stack budget it is not reset between calls.
   std::optional<uint64_t> fuel()
   {
      uint64_t left = 0;
      if (!abi::pzwt_context_fuel(state_->active, &left))
         return std::nullopt;
      return left;
   }
   // What the instance may use from here on. Does nothing in a runtime that
   // counts no fuel.
   void set_fuel(uint64_t fuel) { abi::pzwt_context_set_fuel(state_->active, fuel); }
   // For a host function this instance called: takes `amount` from what the
   // instance has left. False if it has less; it then has none. What that
   // means is the host function's to say: one that returns goes back to wasm
   // that stops at the next place it looks at its fuel (the head of a loop,
   // the entry of a function), which may be never; one that must stop the
   // instance throws. In a runtime that counts no fuel nothing is taken and
   // the answer is true.
   bool charge_fuel(uint64_t amount)
   {
      uint64_t left = 0;
      if (!abi::pzwt_context_fuel(state_->active, &left))
         return true;
      abi::pzwt_context_set_fuel(state_->active, left >= amount ? left - amount : 0);
      return left >= amount;
   }

   // The wasm frames of this instance now on the calling thread's stack,
   // innermost first, at most engine_options::backtrace_max_frames. For use
   // inside a host function this instance called. Empty if the runtime was
   // made without engine_options::backtrace or the instance is not running.
   std::vector<frame> backtrace()
   {
      std::vector<frame> out;
      abi::pzwt_context_backtrace(state_->active, detail::collect_frame, &out);
      return out;
   }

   // The wasm frames that were on the stack when the most recent call into
   // this instance failed: where it trapped, or from where the host function
   // that threw was called. Innermost first, at most
   // engine_options::backtrace_max_frames. Every call into the instance
   // clears it first, so it is empty if the most recent call succeeded, if
   // there has been none, or if the runtime was made without
   // engine_options::backtrace. This is the only place the frames of a
   // failure appear; the exception's text does not list them.
   std::vector<frame> failure_backtrace()
   {
      std::vector<frame> out;
      abi::pzwt_context_failure_backtrace(state_->active, detail::collect_frame, &out);
      return out;
   }

   interrupter make_interrupter() { return interrupter(abi::pzwt_store_interrupter(store_.get())); }

  private:
   template <typename R, typename... Args>
   function<R(Args...)> bind_impl(std::string_view name, R (*)(Args...))
   {
      constexpr auto want_params  = detail::param_types<Args...>();
      constexpr auto want_results = detail::result_types<R>();
      uint8_t params[32], results[32];
      size_t  nparams = 0, nresults = 0;
      auto*   f = abi::pzwt_instance_func(state_->active, instance_.get(), name.data(), name.size(),
                                          params, &nparams, results, &nresults, 32);
      if (!f)
         throw error("no callable export named " + std::string(name));
      function<R(Args...)> bound(this, f);
      if (nparams != want_params.size() || nresults != want_results.size() ||
          !std::equal(want_params.begin(), want_params.end(), params) ||
          !std::equal(want_results.begin(), want_results.end(), results))
         throw error("export " + std::string(name) + " does not have the requested signature");
      return bound;
   }
};

}  // namespace psizam::wasmtime
