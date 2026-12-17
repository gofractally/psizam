// Globals at high indexes.
//
// A global lives at the base of the globals plus index * sizeof(init_expr),
// which is index * 48. A code generator that adds that offset as an immediate
// has several instruction forms to choose from by the size of the number. On
// aarch64 they are: up to 4,095 (index 85 and below), a multiple of 4,096
// (indexes 256, 512, ...), and everything else, where the number is loaded into
// a scratch register first. jit2 on aarch64 loaded it into the register that
// held the base (gofractally/psizam#10), so every global from index 86 on,
// multiples of 256 excepted, was read and written at another address.
//
// The indexes below sit on both sides of each of those lines, with their
// neighbours, so a write that lands on the wrong global is seen as well. Every
// global starts with a value of its own and is given another one of its own.

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <string>
#include <vector>

#include <catch2/catch.hpp>

#include <psizam/backend.hpp>

#include "utils.hpp"

using namespace psizam;
using namespace psizam::detail;

namespace {

using bytes = std::vector<uint8_t>;

constexpr uint32_t global_count = 4100;
const uint32_t     tested_globals[] = {0, 1, 84, 85, 86, 87, 254, 255, 256, 257, 258, 4095, 4096, 4097, 4098};

void put_u32(bytes& out, uint32_t v) {
   do {
      uint8_t b = v & 0x7f;
      v >>= 7;
      if (v)
         b |= 0x80;
      out.push_back(b);
   } while (v);
}

void put_s64(bytes& out, int64_t v) {
   for (;;) {
      uint8_t b = v & 0x7f;
      v >>= 7; // arithmetic shift
      if ((v == 0 && !(b & 0x40)) || (v == -1 && (b & 0x40))) {
         out.push_back(b);
         return;
      }
      out.push_back(b | 0x80);
   }
}

template <typename T>
void put_raw(bytes& out, const T& v) {
   const auto* p = reinterpret_cast<const uint8_t*>(&v);
   out.insert(out.end(), p, p + sizeof(T));
}

void put_name(bytes& out, const std::string& s) {
   put_u32(out, static_cast<uint32_t>(s.size()));
   out.insert(out.end(), s.begin(), s.end());
}

void put_section(bytes& out, uint8_t id, const bytes& body) {
   out.push_back(id);
   put_u32(out, static_cast<uint32_t>(body.size()));
   out.insert(out.end(), body.begin(), body.end());
}

// One struct per value type: the type's code, a constant expression for a
// value, the value global i starts with, the value it is given, and how a
// value is read from a result.
struct i32_globals {
   using value = uint32_t;
   static constexpr uint8_t type = 0x7f;
   static value initial(uint32_t i) { return 0x5A000000u + i; }
   static value changed(uint32_t i) { return 0xC3000000u + i; }
   static void  put_const(bytes& out, value v) {
      out.push_back(0x41);
      put_s64(out, static_cast<int32_t>(v));
   }
   template <typename R>
   static value result(const R& r) { return r->to_ui32(); }
};

struct i64_globals {
   using value = uint64_t;
   static constexpr uint8_t type = 0x7e;
   static value initial(uint32_t i) { return UINT64_C(0x5A5A5A5A00000000) + i; }
   static value changed(uint32_t i) { return UINT64_C(0xC3C3C3C300000000) + i; }
   static void  put_const(bytes& out, value v) {
      out.push_back(0x42);
      put_s64(out, static_cast<int64_t>(v));
   }
   template <typename R>
   static value result(const R& r) { return r->to_ui64(); }
};

struct f32_globals {
   using value = float;
   static constexpr uint8_t type = 0x7d;
   static value initial(uint32_t i) { return static_cast<float>(i) + 0.5f; }
   static value changed(uint32_t i) { return -static_cast<float>(i) - 0.25f; }
   static void  put_const(bytes& out, value v) {
      out.push_back(0x43);
      put_raw(out, v);
   }
   template <typename R>
   static value result(const R& r) { return r->to_f32(); }
};

struct f64_globals {
   using value = double;
   static constexpr uint8_t type = 0x7c;
   static value initial(uint32_t i) { return static_cast<double>(i) + 0.5; }
   static value changed(uint32_t i) { return -static_cast<double>(i) - 0.25; }
   static void  put_const(bytes& out, value v) {
      out.push_back(0x44);
      put_raw(out, v);
   }
   template <typename R>
   static value result(const R& r) { return r->to_f64(); }
};

struct v128_globals {
   using value = v128_t;
   static constexpr uint8_t type = 0x7b;
   static value initial(uint32_t i) {
      return make_v128_i64(UINT64_C(0x1111111100000000) + i, UINT64_C(0x2222222200000000) + i);
   }
   static value changed(uint32_t i) {
      return make_v128_i64(UINT64_C(0x3333333300000000) + i, UINT64_C(0x4444444400000000) + i);
   }
   static void put_const(bytes& out, value v) {
      out.push_back(0xfd);
      out.push_back(0x0c);
      put_raw(out, v);
   }
   template <typename R>
   static value result(const R& r) { return r->to_v128(); }
};

// (module
//   (memory 1)
//   (global (mut T) (T.const initial(0)))        ;; global_count of them, or
//   ...                                          ;; (global T ...) if not is_mutable
//   (func (export "get_K") (result T) (global.get K))                   ;; for each K tested
//   (func (export "set_K") (param T) (global.set K (local.get 0))))     ;; if is_mutable
template <typename G>
bytes globals_module(bool is_mutable) {
   const uint32_t tested = static_cast<uint32_t>(std::size(tested_globals));
   bytes          out    = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};

   bytes types = {0x02, 0x60, 0x00, 0x01, G::type, 0x60, 0x01, G::type, 0x00};
   put_section(out, 1, types);

   bytes functions;
   put_u32(functions, is_mutable ? 2 * tested : tested);
   for (uint32_t i = 0; i < tested; ++i) {
      functions.push_back(0x00);
      if (is_mutable)
         functions.push_back(0x01);
   }
   put_section(out, 3, functions);

   put_section(out, 5, bytes{0x01, 0x00, 0x01});

   bytes globals;
   put_u32(globals, global_count);
   for (uint32_t i = 0; i < global_count; ++i) {
      globals.push_back(G::type);
      globals.push_back(is_mutable ? 0x01 : 0x00);
      G::put_const(globals, G::initial(i));
      globals.push_back(0x0b);
   }
   put_section(out, 6, globals);

   bytes    exports;
   uint32_t function = 0;
   put_u32(exports, is_mutable ? 2 * tested : tested);
   for (uint32_t k : tested_globals) {
      put_name(exports, "get_" + std::to_string(k));
      exports.push_back(0x00);
      put_u32(exports, function++);
      if (is_mutable) {
         put_name(exports, "set_" + std::to_string(k));
         exports.push_back(0x00);
         put_u32(exports, function++);
      }
   }
   put_section(out, 7, exports);

   bytes code;
   put_u32(code, is_mutable ? 2 * tested : tested);
   for (uint32_t k : tested_globals) {
      bytes get = {0x00, 0x23};
      put_u32(get, k);
      get.push_back(0x0b);
      put_u32(code, static_cast<uint32_t>(get.size()));
      code.insert(code.end(), get.begin(), get.end());
      if (is_mutable) {
         bytes set = {0x00, 0x20, 0x00, 0x24};
         put_u32(set, k);
         set.push_back(0x0b);
         put_u32(code, static_cast<uint32_t>(set.size()));
         code.insert(code.end(), set.begin(), set.end());
      }
   }
   put_section(out, 10, code);
   return out;
}

template <typename Backend, typename G>
void check_globals() {
   using backend_t = psizam::backend<std::nullptr_t, Backend>;
   auto get        = [](backend_t& bkend, uint32_t k) {
      return G::result(bkend.call_with_return("env", "get_" + std::to_string(k)));
   };

   {
      bytes     code = globals_module<G>(false);
      backend_t bkend(code, get_wasm_allocator());
      for (uint32_t k : tested_globals) {
         INFO("global " << k << ", not mutable");
         CHECK(get(bkend, k) == G::initial(k));
      }
   }

   {
      bytes     code = globals_module<G>(true);
      backend_t bkend(code, get_wasm_allocator());
      for (uint32_t k : tested_globals) {
         INFO("global " << k << ", before any is set");
         CHECK(get(bkend, k) == G::initial(k));
      }
      for (uint32_t set : tested_globals) {
         bkend.call("env", "set_" + std::to_string(set), G::changed(set));
         // Every tested global holds what was last written to it and nothing else.
         for (uint32_t k : tested_globals) {
            INFO("global " << k << ", after global " << set << " is set");
            CHECK(get(bkend, k) == (k <= set ? G::changed(k) : G::initial(k)));
         }
      }
   }
}

} // namespace

BACKEND_TEST_CASE("Globals at high indexes: i32", "[global_index]") { check_globals<TestType, i32_globals>(); }
BACKEND_TEST_CASE("Globals at high indexes: i64", "[global_index]") { check_globals<TestType, i64_globals>(); }
BACKEND_TEST_CASE("Globals at high indexes: f32", "[global_index]") { check_globals<TestType, f32_globals>(); }
BACKEND_TEST_CASE("Globals at high indexes: f64", "[global_index]") { check_globals<TestType, f64_globals>(); }
BACKEND_TEST_CASE("Globals at high indexes: v128", "[global_index]") { check_globals<TestType, v128_globals>(); }
