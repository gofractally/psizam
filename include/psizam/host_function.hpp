#pragma once

#include <psizam/allocator.hpp>
#include <psizam/detail/execution_interface.hpp>
#include <psizam/detail/function_traits.hpp>
#include <psizam/detail/argument_proxy.hpp>
#include <psizam/detail/span.hpp>
#include <psizam/utils.hpp>
#include <psizam/detail/wasm_stack.hpp>
#include <psizam/detail/signals.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace psizam {
   namespace detail {
      // The size in bytes of the linear memory at `memory` as it is now. The
      // allocator keeps it in the prefix page before the memory
      // (wasm_allocator::mem_size_offset), where the bounds checks of the
      // engines read it. No memory: no bytes.
      inline uint64_t host_memory_size(const char* memory) {
         uint64_t size = 0;
         if (memory)
            std::memcpy(&size, memory + wasm_allocator::mem_size_offset(), sizeof(size));
         return size;
      }

      // What a host function is handed of the instance's memory must be the
      // instance's: `count` elements of `elem` bytes at `ptr`, all of them
      // inside the memory. It is compared, not read: a pointer outside is a
      // wasm_host_memory_exception and is not mistaken for an access out of
      // bounds inside wasm, which the same fault in the guard pages would
      // be. Of no elements nothing is handed over, and where the pointer is
      // does not matter; a 16-bit memory refuses a pointer past its end
      // even then, as it did.
      inline void check_host_range(const char* memory, uint64_t ptr, uint64_t count, uint64_t elem,
                                   const char* what, bool memory16 = false) {
         if (count == 0 && !memory16)
            return;
         const uint64_t size = host_memory_size(memory);
         PSIZAM_ASSERT(ptr <= size && count <= (size - ptr) / elem, wasm_host_memory_exception, what);
      }
      inline constexpr const char* host_span_outside = "host span is outside linear memory";
      inline constexpr const char* host_pointer_outside = "host pointer is outside linear memory";
   }

   // Import detail types used in public template signatures and struct members
   using detail::execution_interface;
   using detail::operand_stack_elem;
   using detail::is_span_type_v;
   using detail::is_argument_proxy_type_v;
   using detail::argument_proxy;
   using detail::v128_const_t;
   using detail::flatten_parameters_t;
   using detail::return_type_t;

   // types for host functions to use
   typedef std::nullptr_t standalone_function_t;
   struct no_match_t {};
   struct invoke_on_all_t {};

   // ── wasm_type_traits: extension point for custom WASM-compatible types ────
   //
   // Libraries can specialize this trait to make their types work seamlessly
   // with psizam's host function system (fast trampoline, signature matching,
   // and the type converter).
   //
   // Requirements for a valid specialization:
   //   - is_wasm_type = true
   //   - wasm_type    = the underlying WASM-native type (int32_t, uint32_t, int64_t, uint64_t, float, double)
   //   - unwrap(T) -> wasm_type   (extract the underlying value)
   //   - wrap(wasm_type) -> T     (construct from the underlying value)
   //
   // Example (for a strong typedef library):
   //
   //   template<typename T, typename Tag>
   //   struct psizam::wasm_type_traits<my::strong_int<T, Tag>> {
   //      static constexpr bool is_wasm_type = true;
   //      using wasm_type = T;
   //      static constexpr T                    unwrap(my::strong_int<T, Tag> v) { return v.get(); }
   //      static constexpr my::strong_int<T, Tag> wrap(T v) { return my::strong_int<T, Tag>{v}; }
   //   };

   template<typename T, typename = void>
   struct wasm_type_traits {
      static constexpr bool is_wasm_type = false;
   };

   // Built-in: integral types (i32/i64)
   template<typename T>
   struct wasm_type_traits<T, std::enable_if_t<std::is_integral_v<T> && (sizeof(T) <= 8)>> {
      static constexpr bool is_wasm_type = true;
      using wasm_type = T;
      static constexpr T unwrap(T v) { return v; }
      static constexpr T wrap(T v) { return v; }
   };

   // Built-in: float (f32)
   template<>
   struct wasm_type_traits<float> {
      static constexpr bool is_wasm_type = true;
      using wasm_type = float;
      static constexpr float unwrap(float v) { return v; }
      static constexpr float wrap(float v) { return v; }
   };

   // Built-in: double (f64)
   template<>
   struct wasm_type_traits<double> {
      static constexpr bool is_wasm_type = true;
      using wasm_type = double;
      static constexpr double unwrap(double v) { return v; }
      static constexpr double wrap(double v) { return v; }
   };

   // Two-phase trait: safely checks if T is a custom wasm type (i.e. has a
   // wasm_type_traits specialization with a different wasm_type than T itself).
   // Avoids accessing ::wasm_type on the primary template (which lacks it).
   namespace detail {
      template<typename T, bool = wasm_type_traits<T>::is_wasm_type>
      struct is_custom_wasm_type_impl : std::false_type {};
      template<typename T>
      struct is_custom_wasm_type_impl<T, true>
         : std::bool_constant<!std::is_same_v<T, typename wasm_type_traits<T>::wasm_type>> {};
   }
   template<typename T>
   inline constexpr bool is_custom_wasm_type_v = detail::is_custom_wasm_type_impl<std::decay_t<T>>::value;

   template <typename Host_Type=standalone_function_t, typename Execution_Interface=execution_interface>
   struct running_context {
      using running_context_t = running_context<Execution_Interface>;
      inline explicit running_context(Host_Type* host, const Execution_Interface& ei) : host(host), interface(ei) {}
      inline explicit running_context(Host_Type* host, Execution_Interface&& ei) : host(host), interface(ei) {}

      inline void* access(wasm_ptr_t addr=0) const { return (char*)interface.get_memory() + addr; }

      inline Execution_Interface& get_interface() { return interface; }
      inline const Execution_Interface& get_interface() const { return interface; }

      inline decltype(auto) get_host() { return *host; }

      template <typename T, typename U>
      inline auto validate_pointer(U ptr, wasm_size_t len) const {
         return get_interface().template validate_pointer<T>(ptr, len);
      }

      template<typename T>
      inline auto validate_null_terminated_pointer(T ptr) const {
         return get_interface().validate_null_terminated_pointer(ptr);
      }

      // The compare of detail::check_host_range, for the arguments this
      // context converts. An interface of the embedder's own keeps its own
      // account of its memory and is not asked.
      inline void check_host_range(uint64_t ptr, uint64_t count, uint64_t elem, const char* what) const {
         if constexpr (std::is_same_v<Execution_Interface, execution_interface>)
            detail::check_host_range(static_cast<const char*>(interface.get_memory()), ptr, count, elem,
                                     what, interface._memory16);
      }

      Host_Type* host;
      Execution_Interface interface;
   };

   // Used to prevent base class overloads of from_wasm from being hidden.
   template<typename T>
   struct tag {};

#define PSIZAM_FROM_WASM_ADD_TAG(...) (__VA_ARGS__, ::psizam::tag<T> = {})

#define PSIZAM_FROM_WASM(TYPE, PARAMS) \
   template <typename T>                    \
   auto from_wasm PSIZAM_FROM_WASM_ADD_TAG PARAMS const -> std::enable_if_t<std::is_same_v<T, TYPE>, TYPE>

   template <typename Host, typename Execution_Interface=execution_interface>
   struct type_converter : public running_context<Host, Execution_Interface> {
      using base_type = running_context<Host, Execution_Interface>;
      using base_type::running_context;
      using base_type::get_host;

      // TODO clean this up and figure out a more elegant way to get this for the macro
      using elem_type = operand_stack_elem;

      PSIZAM_FROM_WASM(bool, (uint32_t value)) { return value ? 1 : 0; }
      uint32_t to_wasm(bool&& value) { return value ? 1 : 0; }
      template<typename T>
      no_match_t to_wasm(T&&);

      template <typename T>
      auto from_wasm(wasm_ptr_t ptr, wasm_size_t len, tag<T> = {}) const
         -> std::enable_if_t<is_span_type_v<T>, T> {
         this->check_host_range(ptr, len, sizeof(typename T::value_type), detail::host_span_outside);
         auto p = this->template validate_pointer<typename T::value_type>(ptr, len);
         return {static_cast<typename T::pointer>(p), len};
      }

      template <typename T>
      auto from_wasm(wasm_ptr_t ptr, wasm_size_t len, tag<T> = {}) const
         -> std::enable_if_t< is_argument_proxy_type_v<T> &&
                              is_span_type_v<typename T::proxy_type>, T> {
         this->check_host_range(ptr, len, sizeof(typename T::pointee_type), detail::host_span_outside);
         auto p = this->template validate_pointer<typename T::pointee_type>(ptr, len);
         return {p, len};
      }

      template <typename T>
      auto from_wasm(wasm_ptr_t ptr, tag<T> = {}) const
         -> std::enable_if_t< is_argument_proxy_type_v<T> &&
                              std::is_pointer_v<typename T::proxy_type>, T> {
         this->check_host_range(ptr, 1, sizeof(typename T::pointee_type), detail::host_pointer_outside);
         auto p = this->template validate_pointer<typename T::pointee_type>(ptr, 1);
         return {p};
      }

      template<typename T>
      inline decltype(auto) as_value(const elem_type& val) const {
         if constexpr (std::is_integral_v<T> && sizeof(T) == 4)
            return static_cast<T>(val.template get<i32_const_t>().data.ui);
         else if constexpr (std::is_integral_v<T> && sizeof(T) == 8)
            return static_cast<T>(val.template get<i64_const_t>().data.ui);
         else if constexpr (std::is_floating_point_v<T> && sizeof(T) == 4)
            return static_cast<T>(val.template get<f32_const_t>().data.f);
         else if constexpr (std::is_floating_point_v<T> && sizeof(T) == 8)
            return static_cast<T>(val.template get<f64_const_t>().data.f);
         else if constexpr (std::is_void_v<std::decay_t<std::remove_pointer_t<T>>>)
            return base_type::access(val.template get<i32_const_t>().data.ui);
         else if constexpr (is_custom_wasm_type_v<T>) {
            using traits = wasm_type_traits<std::decay_t<T>>;
            using W = typename traits::wasm_type;
            return traits::wrap(as_value<W>(val));
         }
         else
            return no_match_t{};
      }

      template <typename T>
      inline constexpr auto as_result(T&& val) const {
         if constexpr (std::is_integral_v<std::decay_t<T>> && sizeof(std::decay_t<T>) == 4)
            return i32_const_t{ static_cast<uint32_t>(val) };
         else if constexpr (std::is_integral_v<std::decay_t<T>> && sizeof(std::decay_t<T>) == 8)
            return i64_const_t{ static_cast<uint64_t>(val) };
         else if constexpr (std::is_floating_point_v<std::decay_t<T>> && sizeof(std::decay_t<T>) == 4)
            return f32_const_t{ static_cast<float>(val) };
         else if constexpr (std::is_floating_point_v<std::decay_t<T>> && sizeof(std::decay_t<T>) == 8)
            return f64_const_t{ static_cast<double>(val) };
         else if constexpr (std::is_void_v<std::decay_t<std::remove_pointer_t<std::decay_t<T>>>>)
            return i32_const_t{ static_cast<uint32_t>(reinterpret_cast<uintptr_t>(val) -
                                                      reinterpret_cast<uintptr_t>(this->access())) };
         else if constexpr (std::is_same_v<std::decay_t<T>, v128_t>)
            return v128_const_t{ val };
         else if constexpr (is_custom_wasm_type_v<T>)
            return as_result(wasm_type_traits<std::decay_t<T>>::unwrap(std::forward<T>(val)));
         else
            return no_match_t{};
      }
   };

   namespace detail {
      template<typename T>
      constexpr bool is_tag_v = false;
      template<typename T>
      constexpr bool is_tag_v<tag<T>> = true;

      template<typename Tuple, std::size_t... N>
      std::tuple<std::tuple_element_t<N, Tuple>...> tuple_select(std::index_sequence<N...>);

      template<typename T>
      using strip_tag = std::conditional_t<is_tag_v<std::tuple_element_t<std::tuple_size_v<T> - 1, T>>,
                                           decltype(tuple_select<T>(std::make_index_sequence<std::tuple_size_v<T> - 1>())),
                                           T>;

      template <class TC, typename T>
      using from_wasm_type_deducer_t = strip_tag<flatten_parameters_t<&TC::template from_wasm<T>>>;
      template <class TC, typename T>
      using to_wasm_type_deducer_t = decltype(std::declval<TC>().to_wasm(std::declval<T>()));

      template <std::size_t N, typename Type_Converter>
      inline constexpr const auto& pop_value(Type_Converter& tc) { return tc.get_interface().operand_from_back(N); }

      template <typename S, typename Type_Converter>
      constexpr bool has_as_value() {
         return !std::is_same_v<no_match_t, std::decay_t<decltype(
               std::declval<Type_Converter>().template as_value<S>(pop_value<0>(std::declval<Type_Converter&>())))>>;
      }

      template <typename S, typename Type_Converter>
      constexpr bool has_as_result() {
         return !std::is_same_v<no_match_t, std::decay_t<decltype(
               std::declval<Type_Converter>().template as_result<S>(std::declval<S&&>()))>>;
      }

      template <typename T, class Type_Converter>
      inline constexpr std::size_t value_operand_size() {
         if constexpr (has_as_value<T, Type_Converter>())
            return 1;
         else
            return std::tuple_size_v<from_wasm_type_deducer_t<Type_Converter, T>>;
      }

      template <typename T, class Type_Converter>
      static inline constexpr std::size_t value_operand_size_v = value_operand_size<T, Type_Converter>();

      template <typename Args, std::size_t I, class Type_Converter>
      inline constexpr std::size_t total_operands() {
         if constexpr (I >= std::tuple_size_v<Args>)
            return 0;
         else {
            constexpr std::size_t sz = value_operand_size_v<std::tuple_element_t<I, Args>, Type_Converter>;
            return sz + total_operands<Args, I+1, Type_Converter>();
         }
      }

      template <typename Args, class Type_Converter>
      static inline constexpr std::size_t total_operands_v = total_operands<Args, 0, Type_Converter>();

      template <typename S, typename Type_Converter>
      constexpr inline static bool has_from_wasm_v = PSIZAM_HAS_TEMPLATE_MEMBER_TY(Type_Converter, from_wasm<S>);

      template <typename S, typename Type_Converter>
      constexpr inline static bool has_to_wasm_v =
         !std::is_same_v<no_match_t, to_wasm_type_deducer_t<Type_Converter, S>>;

      template <typename Args, typename S, std::size_t At, class Type_Converter, std::size_t... Is>
      inline constexpr decltype(auto) create_value(Type_Converter& tc, std::index_sequence<Is...>) {
         constexpr std::size_t offset = total_operands_v<Args, Type_Converter> - 1;
         if constexpr (has_from_wasm_v<S, Type_Converter>) {
            using arg_types = from_wasm_type_deducer_t<Type_Converter, S>;
            return tc.template from_wasm<S>(tc.template as_value<std::tuple_element_t<Is, arg_types>>(pop_value<offset - (At + Is)>(tc))...);
         } else {
            static_assert(has_as_value<S, Type_Converter>(), "no type conversion found for type, define a from_wasm for this type");
            return tc.template as_value<S>(pop_value<offset - At>(tc));
         }
      }

      template <typename S, typename Type_Converter>
      inline constexpr std::size_t skip_amount() {
         if constexpr (has_as_value<S, Type_Converter>()) {
            return 1;
         } else {
            return std::tuple_size_v<from_wasm_type_deducer_t<Type_Converter, S>>;
         }
      }

      template <typename Args, std::size_t At, std::size_t Skip_Amt, class Type_Converter>
      inline constexpr auto get_values(Type_Converter& tc) {
         if constexpr (At >= std::tuple_size_v<Args>)
            return std::tuple<>{};
         else {
            using source_t = std::tuple_element_t<At, Args>;
            constexpr std::size_t skip_amt = skip_amount<source_t, Type_Converter>();
            using converted_t = decltype(create_value<Args, source_t, Skip_Amt>(tc, std::make_index_sequence<skip_amt>{}));
            auto tail = get_values<Args, At+1, Skip_Amt + skip_amt>(tc);
            return std::tuple_cat(std::tuple<converted_t>(create_value<Args, source_t, Skip_Amt>(tc, std::make_index_sequence<skip_amt>{})),
                                  std::move(tail));
         }
      }

      template <typename Type_Converter, typename T>
      constexpr auto resolve_result(Type_Converter& tc, T&& val) {
         if constexpr (has_to_wasm_v<T, Type_Converter>) {
            return tc.as_result(tc.to_wasm(std::forward<T>(val)));
         } else {
            return tc.as_result(std::forward<T>(val));
         }
      }

      template <bool Once, std::size_t Cnt, typename T, typename F>
      inline constexpr void invoke_on_impl(F&& fn) {
         if constexpr (Once && Cnt == 0) {
            std::invoke(fn);
         }
      }

      template <bool Once, std::size_t Cnt, typename T, typename F, typename Arg, typename... Args>
      inline constexpr void invoke_on_impl(F&& fn, const Arg& arg, const Args&... args) {
         if constexpr (Once) {
            if constexpr (Cnt == 0)
               std::invoke(fn, arg, args...);
         } else {
            if constexpr (std::is_same_v<T, Arg> || std::is_same_v<T, invoke_on_all_t>)
               std::invoke(fn, arg, args...);
            invoke_on_impl<Once, Cnt+1, T>(std::forward<F>(fn), args...);
         }
      }

      template <typename Precondition, typename Type_Converter, typename Args, std::size_t... Is>
      inline static void precondition_runner(Type_Converter& ctx, const Args& args, std::index_sequence<Is...>) {
         Precondition::condition(ctx, std::get<Is>(args)...);
      }

      template <std::size_t I, typename Preconditions, typename Type_Converter, typename Args>
      inline static void preconditions_runner(Type_Converter& ctx, const Args& args) {
         constexpr std::size_t args_size = std::tuple_size_v<Args>;
         constexpr std::size_t preconds_size = std::tuple_size_v<Preconditions>;
         if constexpr (I < preconds_size) {
            precondition_runner<std::tuple_element_t<I, Preconditions>>(ctx, args, std::make_index_sequence<args_size>{});
            preconditions_runner<I+1, Preconditions>(ctx, args);
         }
      }
   } //ns detail

   template <bool Once, typename T, typename F, typename... Args>
   void invoke_on(F&& func, const Args&... args) {
      detail::invoke_on_impl<Once, 0, T>(std::forward<F>(func), args...);
   }

#define PSIZAM_INVOKE_ON(TYPE, CONDITION) \
   psizam::invoke_on<false, TYPE>(CONDITION, args...);

#define PSIZAM_INVOKE_ON_ALL(CONDITION) \
   psizam::invoke_on<false, psizam::invoke_on_all_t>(CONDITION, args...);

#define PSIZAM_INVOKE_ONCE(CONDITION) \
   psizam::invoke_on<true, psizam::invoke_on_all_t>(CONDITION, args...);

#define PSIZAM_PRECONDITION(NAME, ...)                                       \
   struct NAME {                                                             \
      template <typename Type_Converter, typename... Args>                   \
      inline static decltype(auto) condition(Type_Converter& ctx, const Args&... args) { \
        __VA_ARGS__;                                                         \
      }                                                                      \
   };

   template <auto F, typename Preconditions, typename Type_Converter, typename Host, typename... Args>
   decltype(auto) invoke_impl(Type_Converter& tc, Host* host, Args&&... args) {
      if constexpr (std::is_same_v<Host, standalone_function_t>)
         return std::invoke(F, std::forward<Args>(args)...);
      else
         return std::invoke(F, host, std::forward<Args>(args)...);
   }

   template <auto F, typename Preconditions, typename Host, typename Args, typename Type_Converter, std::size_t... Is>
   decltype(auto) invoke_with_host_impl(Type_Converter& tc, Host* host, Args&& args, std::index_sequence<Is...>) {
      detail::preconditions_runner<0, Preconditions>(tc, args);
      return invoke_impl<F, Preconditions>(tc, host, std::get<Is>(std::forward<Args>(args))...);
   }

   template <auto F, typename Preconditions, typename Args, typename Type_Converter, typename Host, std::size_t... Is>
   decltype(auto) invoke_with_host(Type_Converter& tc, Host* host, std::index_sequence<Is...>) {
      constexpr std::size_t args_size = std::tuple_size_v<decltype(detail::get_values<Args, 0, 0>(tc))>;
      return invoke_with_host_impl<F, Preconditions>(tc, host, detail::get_values<Args, 0, 0>(tc), std::make_index_sequence<args_size>{});
   }

   template<typename Type_Converter, typename T>
   void maybe_push_result(Type_Converter& tc, T&& res, std::size_t trim_amt) {
      if constexpr (!std::is_same_v<std::decay_t<T>, maybe_void_t>) {
         tc.get_interface().trim_operands(trim_amt);
         tc.get_interface().push_operand(detail::resolve_result(tc, std::forward<T>(res)));
      } else {
         tc.get_interface().trim_operands(trim_amt);
      }
   }

   template <typename Cls, auto F, typename Preconditions, typename R, typename Args, typename Type_Converter, size_t... Is>
   auto create_function(std::index_sequence<Is...>) {
      return std::function<void(Cls*, Type_Converter& )>{ [](Cls* self, Type_Converter& tc) {
            maybe_push_result(tc, (invoke_with_host<F, Preconditions, Args>(tc, self, std::index_sequence<Is...>{}), maybe_void),
                              detail::total_operands_v<Args, Type_Converter>);
         }
      };
   }

   template<typename T>
   auto to_wasm_type();
   template<>
   constexpr auto to_wasm_type<i32_const_t>() { return types::i32; }
   template<>
   constexpr auto to_wasm_type<i64_const_t>() { return types::i64; }
   template<>
   constexpr auto to_wasm_type<f32_const_t>() { return types::f32; }
   template<>
   constexpr auto to_wasm_type<f64_const_t>() { return types::f64; }
   template<>
   constexpr auto to_wasm_type<v128_const_t>() { return types::v128; }

   // Fast trampoline support: bypass Type_Converter/operand_stack for host functions
   // whose parameters are simple scalars, span<T>, or argument_proxy<T*>.

   namespace detail {
      // Classify parameter types for fast trampoline eligibility

      // Simple scalar: i32/i64/f32/f64 or any type with a wasm_type_traits specialization — consumes 1 native_value
      template<typename T, typename = void>
      inline constexpr bool is_simple_wasm_type_v = false;
      template<typename T>
      inline constexpr bool is_simple_wasm_type_v<T, std::enable_if_t<
         !std::is_void_v<std::decay_t<T>> &&
         !std::is_reference_v<T> &&
         !std::is_pointer_v<T> &&
         wasm_type_traits<std::decay_t<T>>::is_wasm_type
      >> = true;

      template<typename T>
      inline constexpr bool is_simple_wasm_return_v =
         std::is_void_v<T> || is_simple_wasm_type_v<T>;

      // A type is fast-trampoline-eligible if it's a simple scalar, span, or argument_proxy
      template<typename T>
      inline constexpr bool is_fast_eligible_v =
         is_simple_wasm_type_v<T> || is_span_type_v<T> || is_argument_proxy_type_v<T>;

      // How many native_value slots a parameter consumes
      template<typename T, typename = void>
      inline constexpr std::size_t native_slot_count_v = 1;
      // span<T> consumes 2 slots (ptr + len)
      template<typename T>
      inline constexpr std::size_t native_slot_count_v<T, std::enable_if_t<is_span_type_v<T>>> = 2;
      // argument_proxy<span<T>> consumes 2 slots
      template<typename T>
      inline constexpr std::size_t native_slot_count_v<T, std::enable_if_t<
         is_argument_proxy_type_v<T> && is_span_type_v<typename T::proxy_type>>> = 2;

      // Total native_value slots for all args
      template<typename Tuple, std::size_t... Is>
      constexpr std::size_t total_native_slots_impl(std::index_sequence<Is...>) {
         return (native_slot_count_v<std::tuple_element_t<Is, Tuple>> + ... + 0);
      }
      template<typename Tuple>
      inline constexpr std::size_t total_native_slots_v =
         total_native_slots_impl<Tuple>(std::make_index_sequence<std::tuple_size_v<Tuple>>{});

      // Compute the starting native_value offset for parameter I
      template<typename Tuple, std::size_t I>
      constexpr std::size_t native_offset_of() {
         if constexpr (I == 0) return 0;
         else return native_offset_of<Tuple, I-1>() + native_slot_count_v<std::tuple_element_t<I-1, Tuple>>;
      }

      // Check all args are eligible
      template<typename Tuple, std::size_t... Is>
      constexpr bool all_fast_eligible_impl(std::index_sequence<Is...>) {
         return (is_fast_eligible_v<std::tuple_element_t<Is, Tuple>> && ...);
      }
      template<typename Tuple>
      constexpr bool all_fast_eligible_impl(std::index_sequence<>) { return true; }
      template<typename Tuple>
      inline constexpr bool all_fast_eligible_v =
         all_fast_eligible_impl<Tuple>(std::make_index_sequence<std::tuple_size_v<Tuple>>{});

      // Direct C ABI call safety: a type is safe for raw function pointer calls
      // when it can be passed as a register-width integer without conversion.
      // bool is excluded: C ABI passes bool as 1 byte, but WASM passes i32.
      // A value like 0x10000 has low byte 0, so C++ reads it as false.
      template<typename T>
      inline constexpr bool is_direct_call_safe_v =
         is_simple_wasm_type_v<T> && !std::is_same_v<std::decay_t<T>, bool>;

      template<typename T>
      inline constexpr bool is_direct_call_safe_return_v =
         std::is_void_v<T> || is_direct_call_safe_v<T>;

      template<typename Tuple, std::size_t... Is>
      constexpr bool all_direct_call_safe_impl(std::index_sequence<Is...>) {
         return (is_direct_call_safe_v<std::tuple_element_t<Is, Tuple>> && ...);
      }
      template<typename Tuple>
      constexpr bool all_direct_call_safe_impl(std::index_sequence<>) { return true; }
      template<typename Tuple>
      inline constexpr bool all_direct_call_safe_v =
         all_direct_call_safe_impl<Tuple>(std::make_index_sequence<std::tuple_size_v<Tuple>>{});

      // Read a native_value as the appropriate C++ type (scalars only)
      template<typename T>
      inline std::decay_t<T> read_native_arg(const native_value& v) {
         using D = std::decay_t<T>;
         using traits = wasm_type_traits<D>;
         using W = typename traits::wasm_type;
         if constexpr (std::is_same_v<W, float>)
            return traits::wrap(v.f32);
         else if constexpr (std::is_same_v<W, double>)
            return traits::wrap(v.f64);
         else if constexpr (sizeof(W) <= 4)
            return traits::wrap(static_cast<W>(v.i32));
         else
            return traits::wrap(static_cast<W>(v.i64));
      }

      // Read a parameter from native_value array at given offset, with memory base for span/proxy types.
      // Reversed=true when reading from a reverse-order buffer (JIT stack order):
      // multi-slot types (span, argument_proxy<span>) have their sub-fields reversed.
      template<typename T, bool Reversed = false, bool Memory16 = false>
      inline decltype(auto) read_fast_arg(native_value* args, std::size_t offset, char* memory) {
         if constexpr (is_simple_wasm_type_v<T>) {
            return read_native_arg<T>(args[offset]);
         } else if constexpr (is_span_type_v<T>) {
            using value_type = typename T::value_type;
            // In forward order: [offset]=ptr, [offset+1]=len
            // In reverse order: [offset]=len, [offset+1]=ptr (sub-fields are swapped on stack)
            constexpr std::size_t ptr_idx = Reversed ? 1 : 0;
            constexpr std::size_t len_idx = Reversed ? 0 : 1;
            wasm_ptr_t ptr = args[offset + ptr_idx].i32;
            wasm_size_t len = args[offset + len_idx].i32;
            check_host_range(memory, ptr, len, sizeof(value_type), host_span_outside, Memory16);
            if constexpr (Memory16)
               execution_interface{memory, nullptr, fp_mode::fast, true}.template validate_pointer<value_type>(ptr, len);
            void* addr = memory + ptr;
            if (!Memory16 && len > 0) {
               // Validate: touch last byte (same as execution_interface::validate_pointer)
               PSIZAM_ASSERT(len <= std::numeric_limits<wasm_size_t>::max() / (wasm_size_t)sizeof(value_type),
                             wasm_interpreter_exception, "length will overflow");
               volatile auto check = *(reinterpret_cast<const char*>(addr) + (len * sizeof(value_type)) - 1);
               ignore_unused_variable_warning(check);
            }
            return T{static_cast<typename T::pointer>(addr), len};
         } else if constexpr (is_argument_proxy_type_v<T>) {
            if constexpr (is_span_type_v<typename T::proxy_type>) {
               // argument_proxy<span<U>> — consumes 2 slots: ptr, len
               using pointee_type = typename T::pointee_type;
               constexpr std::size_t ptr_idx = Reversed ? 1 : 0;
               constexpr std::size_t len_idx = Reversed ? 0 : 1;
               wasm_ptr_t ptr = args[offset + ptr_idx].i32;
               wasm_size_t len = args[offset + len_idx].i32;
               check_host_range(memory, ptr, len, sizeof(pointee_type), host_span_outside, Memory16);
               if constexpr (Memory16)
                  execution_interface{memory, nullptr, fp_mode::fast, true}.template validate_pointer<pointee_type>(ptr, len);
               void* addr = memory + ptr;
               if (!Memory16 && len > 0) {
                  PSIZAM_ASSERT(len <= std::numeric_limits<wasm_size_t>::max() / (wasm_size_t)sizeof(pointee_type),
                                wasm_interpreter_exception, "length will overflow");
                  volatile auto check = *(reinterpret_cast<const char*>(addr) + (len * sizeof(pointee_type)) - 1);
                  ignore_unused_variable_warning(check);
               }
               return T{addr, len};
            } else {
               // argument_proxy<U*> — consumes 1 slot: ptr
               using pointee_type = typename T::pointee_type;
               wasm_ptr_t ptr = args[offset].i32;
               check_host_range(memory, ptr, 1, sizeof(pointee_type), host_pointer_outside, Memory16);
               if constexpr (Memory16)
                  execution_interface{memory, nullptr, fp_mode::fast, true}.template validate_pointer<pointee_type>(ptr, 1);
               void* addr = memory + ptr;
               // Validate single element
               if constexpr (!Memory16) {
                  volatile auto check = *(reinterpret_cast<const char*>(addr) + sizeof(pointee_type) - 1);
                  ignore_unused_variable_warning(check);
               }
               return T{addr};
            }
         }
      }

      // Write a return value into a native_value
      template<typename T>
      inline native_value write_native_result(T val) {
         using D = std::decay_t<T>;
         using traits = wasm_type_traits<D>;
         using W = typename traits::wasm_type;
         auto raw = traits::unwrap(val);
         if constexpr (std::is_same_v<W, float>) {
            native_value r{uint64_t{0}};
            r.f32 = raw;
            return r;
         } else if constexpr (std::is_same_v<W, double>) {
            native_value r{uint64_t{0}};
            r.f64 = raw;
            return r;
         } else if constexpr (sizeof(W) <= 4) {
            native_value r{uint64_t{0}};
            r.i32 = static_cast<uint32_t>(raw);
            return r;
         } else {
            native_value r{uint64_t{0}};
            r.i64 = static_cast<uint64_t>(raw);
            return r;
         }
      }
   } // ns detail

   namespace detail {
      // Keep C++ unwinding inside native host code. JIT1's dynamically aligned
      // import stubs cannot be described by the generic JIT frame registration.
      // The existing trap boundary safely restores the guest's native stack.
      template<auto Func, typename Cls>
      native_value memory16_host_call(Cls* host, native_value* args, char* memory) {
#ifndef PSIZAM_COMPILE_ONLY
         if (trap_jmp_ptr) {
            native_value result{uint64_t{0}};
            longjmp_on_exception([&] { result = Func(host, args, memory); });
            return result;
         }
#endif
         return Func(host, args, memory);
      }

      // Opt-in hook for hosts which consume raw integer offsets (e.g. WASI).
      // Every trampoline sets its actual mode; nested calls restore it.
      template<typename Cls, bool Memory16>
      struct host_memory16_scope {
         Cls* host;
         bool previous = false;
         explicit host_memory16_scope(Cls* host) : host(host) {
            if constexpr (requires { host->psizam_memory16; }) {
               previous = host->psizam_memory16;
               host->psizam_memory16 = Memory16;
            }
         }
         ~host_memory16_scope() {
            if constexpr (requires { host->psizam_memory16; })
               host->psizam_memory16 = previous;
         }
      };
   }

   // Extended fast trampoline type: includes memory pointer for span/proxy construction.
   template<typename Cls>
   using fast_host_trampoline_t = native_value(*)(Cls*, native_value*, char*);

   // Forward-order trampoline: args[0..] in parameter order
   template<auto F, typename Cls, typename R, typename Args, bool Memory16 = false, std::size_t... Is>
   native_value fast_trampoline_fwd_impl(Cls* host, native_value* args, char* memory, std::index_sequence<Is...>) {
      detail::host_memory16_scope<Cls, Memory16> mode{host};
      auto call = [&]() {
         if constexpr (std::is_same_v<Cls, standalone_function_t>)
            return std::invoke(F, detail::read_fast_arg<std::tuple_element_t<Is, Args>, false, Memory16>(
               args, detail::native_offset_of<Args, Is>(), memory)...);
         else
            return std::invoke(F, host, detail::read_fast_arg<std::tuple_element_t<Is, Args>, false, Memory16>(
               args, detail::native_offset_of<Args, Is>(), memory)...);
      };
      if constexpr (std::is_void_v<R>) {
         call();
         return native_value{uint64_t{0}};
      } else {
         return detail::write_native_result(call());
      }
   }

   // Reverse-order trampoline: args[0] = last WASM stack slot
   template<auto F, typename Cls, typename R, typename Args, bool Memory16 = false, std::size_t... Is>
   native_value fast_trampoline_rev_impl(Cls* host, native_value* args, char* memory, std::index_sequence<Is...>) {
      detail::host_memory16_scope<Cls, Memory16> mode{host};
      constexpr std::size_t total = detail::total_native_slots_v<Args>;
      auto call = [&]() {
         if constexpr (std::is_same_v<Cls, standalone_function_t>)
            return std::invoke(F, detail::read_fast_arg<std::tuple_element_t<Is, Args>, true, Memory16>(
               args, total - detail::native_offset_of<Args, Is>() - detail::native_slot_count_v<std::tuple_element_t<Is, Args>>, memory)...);
         else
            return std::invoke(F, host, detail::read_fast_arg<std::tuple_element_t<Is, Args>, true, Memory16>(
               args, total - detail::native_offset_of<Args, Is>() - detail::native_slot_count_v<std::tuple_element_t<Is, Args>>, memory)...);
      };
      if constexpr (std::is_void_v<R>) {
         call();
         return native_value{uint64_t{0}};
      } else {
         return detail::write_native_result(call());
      }
   }

   template<auto F, typename Cls, typename R, typename Args, bool Memory16 = false>
   native_value fast_trampoline_fwd(Cls* host, native_value* args, char* memory) {
      return fast_trampoline_fwd_impl<F, Cls, R, Args, Memory16>(host, args, memory,
         std::make_index_sequence<std::tuple_size_v<Args>>{});
   }

   template<auto F, typename Cls, typename R, typename Args, bool Memory16 = false>
   native_value fast_trampoline_rev(Cls* host, native_value* args, char* memory) {
      return fast_trampoline_rev_impl<F, Cls, R, Args, Memory16>(host, args, memory,
         std::make_index_sequence<std::tuple_size_v<Args>>{});
   }

   // Slow trampoline: handles host functions with custom from_wasm/to_wasm
   // conversions, pointer/reference parameters, or preconditions — the cases
   // the fast path skips. Reconstructs the operand stack from the native_value
   // array and runs through the full type_converter pipeline.
   //
   // Two variants exist for the two argument orders:
   //   _rev: args[0] = last WASM stack slot (used by jit, jit2)
   //   _fwd: args[0] = first WASM parameter  (used by jit_llvm)
   template<auto F, typename Cls, typename TC, typename R, typename Args, typename Preconditions, bool Memory16 = false>
   native_value slow_trampoline_rev(Cls* host, native_value* args, char* memory) {
      detail::host_memory16_scope<Cls, Memory16> mode{host};
      constexpr uint32_t total_slots = detail::total_native_slots_v<Args>;
      detail::operand_stack temp_stack;
      for (int32_t i = static_cast<int32_t>(total_slots) - 1; i >= 0; i--) {
         temp_stack.push(i64_const_t{args[i].i64});
      }
      execution_interface ei{memory, &temp_stack, fp_mode::fast, Memory16};
      TC tc{static_cast<Cls*>(host), std::move(ei)};

      if constexpr (std::is_void_v<R>) {
         invoke_with_host<F, Preconditions, Args>(
            tc, static_cast<Cls*>(host),
            std::make_index_sequence<std::tuple_size_v<Args>>{});
         return native_value{uint64_t{0}};
      } else {
         decltype(auto) result = invoke_with_host<F, Preconditions, Args>(
            tc, static_cast<Cls*>(host),
            std::make_index_sequence<std::tuple_size_v<Args>>{});
         auto wasm_result = detail::resolve_result(tc, std::forward<decltype(result)>(result));
         using WT = std::decay_t<decltype(wasm_result)>;
         native_value nv{uint64_t{0}};
         if constexpr (std::is_same_v<WT, i32_const_t>) nv.i32 = wasm_result.data.ui;
         else if constexpr (std::is_same_v<WT, i64_const_t>) nv.i64 = wasm_result.data.ui;
         else if constexpr (std::is_same_v<WT, f32_const_t>) nv.f32 = wasm_result.data.f;
         else if constexpr (std::is_same_v<WT, f64_const_t>) nv.f64 = wasm_result.data.f;
         return nv;
      }
   }

   template<auto F, typename Cls, typename TC, typename R, typename Args, typename Preconditions, bool Memory16 = false>
   native_value slow_trampoline_fwd(Cls* host, native_value* args, char* memory) {
      detail::host_memory16_scope<Cls, Memory16> mode{host};
      constexpr uint32_t total_slots = detail::total_native_slots_v<Args>;
      detail::operand_stack temp_stack;
      for (uint32_t i = 0; i < total_slots; i++) {
         temp_stack.push(i64_const_t{args[i].i64});
      }
      execution_interface ei{memory, &temp_stack, fp_mode::fast, Memory16};
      TC tc{static_cast<Cls*>(host), std::move(ei)};

      if constexpr (std::is_void_v<R>) {
         invoke_with_host<F, Preconditions, Args>(
            tc, static_cast<Cls*>(host),
            std::make_index_sequence<std::tuple_size_v<Args>>{});
         return native_value{uint64_t{0}};
      } else {
         decltype(auto) result = invoke_with_host<F, Preconditions, Args>(
            tc, static_cast<Cls*>(host),
            std::make_index_sequence<std::tuple_size_v<Args>>{});
         auto wasm_result = detail::resolve_result(tc, std::forward<decltype(result)>(result));
         using WT = std::decay_t<decltype(wasm_result)>;
         native_value nv{uint64_t{0}};
         if constexpr (std::is_same_v<WT, i32_const_t>) nv.i32 = wasm_result.data.ui;
         else if constexpr (std::is_same_v<WT, i64_const_t>) nv.i64 = wasm_result.data.ui;
         else if constexpr (std::is_same_v<WT, f32_const_t>) nv.f32 = wasm_result.data.f;
         else if constexpr (std::is_same_v<WT, f64_const_t>) nv.f64 = wasm_result.data.f;
         return nv;
      }
   }

   template <typename TC, typename T>
   constexpr auto to_wasm_type_v = to_wasm_type<decltype(detail::resolve_result(std::declval<TC&>(), std::declval<T>()))>();
   template <typename TC>
   constexpr auto to_wasm_type_v<TC, void> = types::ret_void;

   struct host_function {
      std::vector<value_type> params;
      std::vector<value_type> ret;
   };

   template<typename Func_type>
   inline bool operator==(const host_function& lhs, const Func_type& rhs) {
      return lhs.params.size() == rhs.param_types.size() &&
         std::equal(lhs.params.begin(), lhs.params.end(), rhs.param_types.data()) &&
         lhs.ret.size() == rhs.return_types.size() &&
         std::equal(lhs.ret.begin(), lhs.ret.end(), rhs.return_types.data());
   }

   template<typename TC, typename Args, std::size_t... Is>
   void get_args(value_type*& out, std::index_sequence<Is...>) {
      ((*out++ = to_wasm_type_v<TC, std::tuple_element_t<Is, Args>>), ...);
   }

   template<typename Type_Converter, typename T>
   void get_args(value_type*& out) {
      if constexpr (detail::has_from_wasm_v<T, Type_Converter>) {
         using args_tuple = detail::from_wasm_type_deducer_t<Type_Converter, T>;
         get_args<Type_Converter, args_tuple>(out, std::make_index_sequence<std::tuple_size_v<args_tuple>>());
      } else {
         *out++ = to_wasm_type_v<Type_Converter, T>;
      }
   }

   template <typename Type_Converter, typename Ret, typename Args, std::size_t... Is>
   host_function function_types_provider(std::index_sequence<Is...>) {
      host_function hf;
      hf.params.resize(detail::total_operands_v<Args, Type_Converter>);
#if (defined(__GNUC__) && !defined(__clang__))
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"      
      value_type* iter = hf.params.data();
      (get_args<Type_Converter, std::tuple_element_t<Is, Args>>(iter), ...);
#   pragma GCC diagnostic pop
#else
      value_type* iter = hf.params.data();
      (get_args<Type_Converter, std::tuple_element_t<Is, Args>>(iter), ...);
#endif
      if constexpr (to_wasm_type_v<Type_Converter, Ret> != types::ret_void) {
         hf.ret = { to_wasm_type_v<Type_Converter, Ret> };
      }
      return hf;
   }

   using host_func_pair = std::pair<std::string, std::string>;

   struct host_func_pair_hash {
      template <class T, class U>
      std::size_t operator()(const std::pair<T, U>& p) const {
         return std::hash<T>()(p.first) ^ std::hash<U>()(p.second);
      }
   };

   template <typename Cls, typename Execution_Interface=execution_interface, typename Type_Converter=type_converter<Cls, Execution_Interface>>
   struct registered_host_functions {
      using host_type_t           = Cls;
      using execution_interface_t = Execution_Interface;
      using type_converter_t      = Type_Converter;

      struct host_table_import {
         uint32_t initial_size;
         uint8_t  element_type = types::funcref;
      };
      struct host_global_import {
         uint8_t  content_type;
         uint8_t  mutability = 0;
         uint64_t value = 0;
      };
      struct host_memory_import {
         uint32_t initial_pages;
         uint32_t maximum_pages = 0;
         bool     has_maximum = false;
      };

      struct mappings {
         std::unordered_map<host_func_pair, uint32_t, host_func_pair_hash> named_mapping;
         std::vector<std::function<void(Cls*, Type_Converter&)>>           functions;
         std::vector<host_function>                                        host_functions;
         std::vector<fast_host_trampoline_t<Cls>>                          fast_fwd;  // forward order (interpreter)
         std::vector<fast_host_trampoline_t<Cls>>                          fast_rev;  // reverse order (JIT)
         std::vector<fast_host_trampoline_t<Cls>>                          memory16_fwd;
         std::vector<fast_host_trampoline_t<Cls>>                          memory16_rev;
         std::vector<void*>                                                raw_ptrs;  // raw C function pointers for direct JIT calls
         size_t                                                            current_index = 0;
         std::unordered_map<host_func_pair, host_table_import, host_func_pair_hash>  table_imports;
         std::unordered_map<host_func_pair, host_global_import, host_func_pair_hash> global_imports;
         std::unordered_map<host_func_pair, host_memory_import, host_func_pair_hash> memory_imports;

         template <auto F, typename R, typename Args, typename Preconditions>
         void add_mapping(const std::string& mod, const std::string& name) {
            named_mapping[{mod, name}] = current_index++;
            functions.push_back(
                  create_function<Cls, F, Preconditions, R, Args, Type_Converter>(
                     std::make_index_sequence<std::tuple_size_v<Args>>()));
            host_functions.push_back(
                  function_types_provider<Type_Converter, R, Args>(
                     std::make_index_sequence<std::tuple_size_v<Args>>()));
            // Generate fast trampolines for functions with eligible args and no preconditions
            if constexpr (detail::all_fast_eligible_v<Args> &&
                          detail::is_simple_wasm_return_v<R> &&
                          std::tuple_size_v<Preconditions> == 0) {
               fast_fwd.push_back(&fast_trampoline_fwd<F, Cls, R, Args>);
               fast_rev.push_back(&fast_trampoline_rev<F, Cls, R, Args>);
               memory16_fwd.push_back(&detail::memory16_host_call<&fast_trampoline_fwd<F, Cls, R, Args, true>, Cls>);
               memory16_rev.push_back(&detail::memory16_host_call<&fast_trampoline_rev<F, Cls, R, Args, true>, Cls>);
            } else {
               // Non-fast-eligible: the JIT path needs SOMETHING callable here
               // (otherwise _trampoline_ptrs[i] is null and the JIT-emitted
               // direct call jumps to 0). slow_trampoline_rev handles
               // pointer/reference params and returns by going through the full
               // type_converter pipeline.
               fast_fwd.push_back(&slow_trampoline_fwd<F, Cls, Type_Converter, R, Args, Preconditions>);
               fast_rev.push_back(&slow_trampoline_rev<F, Cls, Type_Converter, R, Args, Preconditions>);
               memory16_fwd.push_back(&detail::memory16_host_call<&slow_trampoline_fwd<F, Cls, Type_Converter, R, Args, Preconditions, true>, Cls>);
               memory16_rev.push_back(&detail::memory16_host_call<&slow_trampoline_rev<F, Cls, Type_Converter, R, Args, Preconditions, true>, Cls>);
            }
            // Store raw function pointer for direct JIT calls.
            // Only safe when all params are direct-call-safe (no bool, no pointers, no type conversion).
            if constexpr (std::is_same_v<Cls, standalone_function_t> &&
                          detail::all_direct_call_safe_v<Args> &&
                          detail::is_direct_call_safe_return_v<R> &&
                          std::tuple_size_v<Preconditions> == 0) {
               raw_ptrs.push_back(reinterpret_cast<void*>(F));
            } else {
               raw_ptrs.push_back(nullptr);
            }
         }

         static mappings& get() {
            static mappings instance;
            return instance;
         }
      };

      template <auto Func, typename... Preconditions>
      static void add(const std::string& mod, const std::string& name) {
         using args          = flatten_parameters_t<AUTO_PARAM_WORKAROUND(Func)>;
         using res           = return_type_t<AUTO_PARAM_WORKAROUND(Func)>;
         using preconditions = std::tuple<Preconditions...>;
         mappings::get().template add_mapping<Func, res, args, preconditions>(mod, name);
      }

      static void add_table(const std::string& mod, const std::string& name,
                            uint32_t initial_size, uint8_t element_type = types::funcref) {
         mappings::get().table_imports[{mod, name}] = {initial_size, element_type};
      }

      static void add_global(const std::string& mod, const std::string& name,
                             uint8_t content_type, uint64_t value = 0, uint8_t mutability = 0) {
         mappings::get().global_imports[{mod, name}] = {content_type, mutability, value};
      }

      static void add_memory(const std::string& mod, const std::string& name,
                             uint32_t initial_pages, uint32_t maximum_pages = 0, bool has_maximum = false) {
         mappings::get().memory_imports[{mod, name}] = {initial_pages, maximum_pages, has_maximum};
      }

      static void resolve(module& mod) {
         resolve_impl(mod);
      }

      template <typename Module>
      static void resolve_impl(Module& mod) {
         auto& imports          = mod.import_functions;
         auto& current_mappings = mappings::get();
         uint32_t func_import_idx = 0;
         for (std::size_t i = 0; i < mod.imports.size(); i++) {
            std::string mod_name =
                  std::string((char*)mod.imports[i].module_str.data(), mod.imports[i].module_str.size());
            std::string fn_name = std::string((char*)mod.imports[i].field_str.data(), mod.imports[i].field_str.size());
            switch (mod.imports[i].kind) {
               case external_kind::Function: {
                  PSIZAM_ASSERT(current_mappings.named_mapping.count({ mod_name, fn_name }), wasm_link_exception,
                                std::string("no mapping for imported function ") + fn_name);
                  imports[func_import_idx] = current_mappings.named_mapping[{ mod_name, fn_name }];
                  PSIZAM_ASSERT(current_mappings.host_functions[imports[func_import_idx]] == mod.types[mod.imports[i].type.func_t], wasm_link_exception, std::string("wrong type for imported function ") + fn_name);
                  func_import_idx++;
                  break;
               }
               case external_kind::Table: {
                  auto it = current_mappings.table_imports.find({ mod_name, fn_name });
                  if (it != current_mappings.table_imports.end()) {
                     // Find this table in the module's tables (it's among the first num_imported_tables)
                     uint32_t table_idx = 0;
                     uint32_t import_count = 0;
                     for (uint32_t j = 0; j < mod.imports.size() && j <= i; j++) {
                        if (mod.imports[j].kind == external_kind::Table) {
                           if (j == i) { table_idx = import_count; break; }
                           import_count++;
                        }
                     }
                     if (table_idx < mod.tables.size()) {
                        mod.tables[table_idx].limits.initial = it->second.initial_size;
                     }
                  }
                  break;
               }
               case external_kind::Global: {
                  auto it = current_mappings.global_imports.find({ mod_name, fn_name });
                  if (it != current_mappings.global_imports.end()) {
                     uint32_t global_idx = 0;
                     uint32_t import_count = 0;
                     for (uint32_t j = 0; j < mod.imports.size() && j <= i; j++) {
                        if (mod.imports[j].kind == external_kind::Global) {
                           if (j == i) { global_idx = import_count; break; }
                           import_count++;
                        }
                     }
                     if (global_idx < mod.globals.size()) {
                        // Set the init value and change the opcode so evaluate()
                        // returns the value directly instead of doing global.get.
                        mod.globals[global_idx].init.value.i64 = it->second.value;
                        switch (it->second.content_type) {
                           case types::i32: mod.globals[global_idx].init.opcode = opcodes::i32_const; break;
                           case types::i64: mod.globals[global_idx].init.opcode = opcodes::i64_const; break;
                           case types::f32: mod.globals[global_idx].init.opcode = opcodes::f32_const; break;
                           case types::f64: mod.globals[global_idx].init.opcode = opcodes::f64_const; break;
                           default: break;  // ref types etc. — leave as-is
                        }
                     }
                  }
                  break;
               }
               case external_kind::Memory: {
                  auto it = current_mappings.memory_imports.find({ mod_name, fn_name });
                  if (it != current_mappings.memory_imports.end()) {
                     uint32_t mem_idx = 0;
                     uint32_t import_count = 0;
                     for (uint32_t j = 0; j < mod.imports.size() && j <= i; j++) {
                        if (mod.imports[j].kind == external_kind::Memory) {
                           if (j == i) { mem_idx = import_count; break; }
                           import_count++;
                        }
                     }
                     if (mem_idx < mod.memories.size()) {
                        mod.memories[mem_idx].limits.initial = it->second.initial_pages;
                        if (it->second.has_maximum) {
                           mod.memories[mem_idx].limits.maximum = it->second.maximum_pages;
                           mod.memories[mem_idx].limits.flags   = true;
                        }
                     }
                  }
                  break;
               }
               case external_kind::Tag:
                  break; // accepted but no host action needed
            }
         }
      }

      void operator()(Cls* host, Execution_Interface ei, uint32_t index) {
         auto trampoline = mappings::get().fast_fwd[index];
         if (trampoline) {
            // Fast path: pop args into native_value array, call directly, push result.
            const auto& hf = mappings::get().host_functions[index];
            uint32_t num_params = hf.params.size();
            native_value args[num_params > 0 ? num_params : 1];
            // Pop from stack: top = last param. Store in forward order for fwd trampoline.
            for (uint32_t i = num_params; i > 0; --i) {
               auto el = ei.pop_operand();
               switch(hf.params[i - 1]) {
                case types::i32: args[i - 1] = native_value{(uint64_t)el.to_ui32()}; break;
                case types::i64: args[i - 1] = native_value{el.to_ui64()}; break;
                case types::f32: args[i - 1] = native_value{el.to_f32()}; break;
                case types::f64: args[i - 1] = native_value{el.to_f64()}; break;
                default: break;
               }
            }
            native_value result = trampoline(host, args, static_cast<char*>(ei.get_memory()));
            if (!hf.ret.empty()) {
               switch(hf.ret[0]) {
                case types::i32: ei.push_operand(i32_const_t{result.i32}); break;
                case types::i64: ei.push_operand(i64_const_t{result.i64}); break;
                case types::f32: ei.push_operand(f32_const_t{detail::canon_host_f32(result.f32, ei.fp())}); break;
                case types::f64: ei.push_operand(f64_const_t{detail::canon_host_f64(result.f64, ei.fp())}); break;
                default: break;
               }
            }
            return;
         }
         const auto& _func = mappings::get().functions[index];
         auto tc = Type_Converter{host, std::move(ei)};
         std::invoke(_func, host, tc);
      }

      // Fast path for JIT: args in reverse order (stack[0] = last param)
      static bool call_fast_rev(Cls* host, uint32_t index, native_value* args, char* memory, native_value& result) {
         auto trampoline = mappings::get().fast_rev[index];
         if (trampoline) {
            result = trampoline(host, args, memory);
            return true;
         }
         return false;
      }

      // Fast path for interpreter: args in forward order (args[0] = first param)
      static bool call_fast_fwd(Cls* host, uint32_t index, native_value* args, char* memory, native_value& result) {
         auto trampoline = mappings::get().fast_fwd[index];
         if (trampoline) {
            result = trampoline(host, args, memory);
            return true;
         }
         return false;
      }
   };
} // namespace psizam
