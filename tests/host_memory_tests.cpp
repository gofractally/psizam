// What a host function is handed of an instance's memory is compared with the
// memory before the function runs, and a pointer outside has a type of its
// own on every engine; so has an exhausted stack. A host tells both from a
// trap by type, without reading the text.
#include <catch2/catch.hpp>
#include <psizam/backend.hpp>
#include <psizam/host_function.hpp>

#include <cstdint>
#include <cstring>
#include <functional>
#include <span>
#include <string>

namespace {
using namespace psizam;
struct memory_options : default_options {
   uint32_t max_pages = 4;
   memory_options() { gas_metering = false; }
};
struct memory_host {
   uint32_t calls = 0;
   uint32_t span(std::span<const char> bytes) {
      ++calls;
      uint32_t sum = 0;
      for (char byte : bytes) sum += static_cast<unsigned char>(byte);
      return static_cast<uint32_t>(bytes.size()) + sum;
   }
   void fill(std::span<char> bytes) {
      ++calls;
      std::memset(bytes.data(), 0x5a, bytes.size());
   }
   uint64_t word(argument_proxy<uint64_t*> value) {
      ++calls;
      return *value;
   }
};
// The most derived type of what `f` throws, and its text.
std::string thrown(const std::function<void()>& f) {
   try { f(); }
   catch (const wasm_host_memory_exception& e) { return std::string("host-memory: ") + e.what(); }
   catch (const wasm_memory_exception& e) { return std::string("memory: ") + e.what(); }
   catch (const wasm_stack_overflow_exception& e) { return std::string("stack: ") + e.what(); }
   catch (const wasm_engine_exception& e) { return std::string("engine: ") + e.what(); }
   catch (const wasm_interpreter_exception& e) { return std::string("trap: ") + e.what(); }
   catch (const std::exception& e) { return std::string("other: ") + e.what(); }
   return "";
}
using functions = registered_host_functions<memory_host>;
// Once for all engines: the table is one per host type.
void register_functions() {
   static const bool registered = [] {
      functions::add<&memory_host::span>("env", "span");
      functions::add<&memory_host::fill>("env", "fill");
      functions::add<&memory_host::word>("env", "word");
      return true;
   }();
   (void)registered;
}
constexpr const char* span_outside = "host-memory: host span is outside linear memory";
constexpr const char* pointer_outside = "host-memory: host pointer is outside linear memory";
}

TEMPLATE_TEST_CASE("host memory: an argument outside the memory has a type of its own",
                   "[host-memory]", interpreter, jit, jit_profile, jit2) {
   register_functions();
   memory_host    host;
   wasm_allocator allocator;
   backend<functions, TestType, memory_options> vm(read_wasm(HOST_MEMORY_WASM), host, &allocator,
                                                   memory_options{});
   functions::resolve(vm.get_module());
   auto span = [&](uint32_t ptr, uint32_t len) {
      return vm.call_with_return(host, "env", "span", ptr, len)->to_ui32();
   };
   auto fill = [&](uint32_t ptr, uint32_t len) { vm.call(host, "env", "fill", ptr, len); };
   auto word = [&](uint32_t ptr) { return vm.call_with_return(host, "env", "word", ptr)->to_ui64(); };
   auto load = [&](uint32_t ptr) { return vm.call_with_return(host, "env", "load", ptr)->to_ui32(); };
   const uint32_t page = 65536;

   SECTION("inside the memory, to its last byte") {
      CHECK(span(0, page) == page);
      CHECK(span(page - 1, 1) == 1);
      fill(page - 4, 4);
      CHECK(load(page - 1) == 0x5a);
      CHECK(span(page - 4, 4) == 4 + 4 * 0x5a);
      CHECK(word(page - 8) == 0x5a5a5a5a00000000ull);
      CHECK(host.calls == 5);
   }
   SECTION("a span of no bytes is accepted wherever it points") {
      CHECK(span(0, 0) == 0);
      CHECK(span(page, 0) == 0);
      CHECK(span(page + 1, 0) == 0);
      CHECK(span(UINT32_MAX, 0) == 0);
      fill(UINT32_MAX, 0);
      CHECK(host.calls == 5);
   }
   SECTION("outside: the function is not entered, and it is not a wasm access out of bounds") {
      struct range { uint32_t ptr, len; };
      for (auto [ptr, len] : {range{page, 1}, range{page - 1, 2}, range{0, page + 1},
                              range{UINT32_MAX, 1}, range{1, UINT32_MAX},
                              range{UINT32_MAX, UINT32_MAX}, range{4 * page, 1},
                              range{0x80000000u, 0x80000000u}}) {
         INFO("span " << ptr << " " << len);
         CHECK(thrown([&] { span(ptr, len); }) == span_outside);
         CHECK(thrown([&] { fill(ptr, len); }) == span_outside);
      }
      for (uint32_t ptr : {page - 7, page - 1, page, page + 1, 0xfffffff8u, UINT32_MAX}) {
         INFO("word " << ptr);
         CHECK(thrown([&] { word(ptr); }) == pointer_outside);
      }
      CHECK(host.calls == 0);
      // A load in wasm at the same place is the other thing
      CHECK(thrown([&] { load(page); }).starts_with("memory: "));
      CHECK(thrown([&] { vm.call(host, "env", "store", UINT32_MAX, 1u); }).starts_with("memory: "));
      // and the instance is as usable as before
      CHECK(span(0, 4) == 4);
      CHECK(host.calls == 1);
   }
   SECTION("the memory as it is at the call") {
      CHECK(thrown([&] { span(page, page); }) == span_outside);
      CHECK(vm.call_with_return(host, "env", "grow", 1u)->to_ui32() == 1);
      CHECK(span(page, page) == page);
      CHECK(span(0, 2 * page) == 2 * page);
      CHECK(word(2 * page - 8) == 0);
      CHECK(thrown([&] { span(2 * page, 1); }) == span_outside);
      CHECK(thrown([&] { word(2 * page - 7); }) == pointer_outside);
      // No more than the module's maximum is ever the instance's
      CHECK(vm.call_with_return(host, "env", "grow", 2u)->to_ui32() == 2);
      CHECK(vm.call_with_return(host, "env", "grow", 1u)->to_ui32() == UINT32_MAX);
      CHECK(span(0, 4 * page) == 4 * page);
      CHECK(thrown([&] { span(0, 4 * page + 1); }) == span_outside);
   }
   SECTION("an exhausted stack and a trap are told apart") {
      CHECK(thrown([&] { vm.call_with_return(host, "env", "deep", 0u); }) == "stack: stack overflow");
      CHECK(thrown([&] { vm.call_with_return(host, "env", "trap"); }).starts_with("trap: "));
      CHECK(span(0, 4) == 4);
   }
}
