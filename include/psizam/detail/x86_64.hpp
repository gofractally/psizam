#pragma once

#include <psizam/allocator.hpp>
#include <psizam/config.hpp>
#include <psizam/detail/pzam_compile_result.hpp>
#include <unordered_map>
#include <psizam/exceptions.hpp>
#include <psizam/options.hpp>
#include <psizam/detail/execution_context.hpp>
#include <psizam/detail/llvm_runtime_helpers.hpp>
#include <psizam/detail/jit_runtime_helpers.hpp>
#include <psizam/detail/signals.hpp>
#include <psizam/detail/softfloat.hpp>
#include <psizam/types.hpp>
#include <psizam/utils.hpp>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <variant>
#include <vector>
#ifdef __x86_64__
#include <cpuid.h>
#endif


namespace psizam::detail {

   struct instruction_counter {
      template<int line>
      static std::uint64_t* ptr() {
         static std::uint64_t value = 0;
         static auto register_ = data().insert({line, &value});
         return &value;
      }
      static std::map<int, std::uint64_t*>& data() {
         static std::map<int, std::uint64_t*> result;
         return result;
      }
      static void print() {
         std::uint64_t total = 0;
         for(auto [line, count] : data()) {
            if(*count != 0) {
               printf("%d %lu\n", line, *count);
            }
            total += *count;
         }
         printf("total: %lu\n", total);
      }
   };

#if 0
#define COUNT_INSTR() do { emit_mov(instruction_counter::ptr<__LINE__>(), rax); emit(INC, *qword_ptr(rax)); } while(0)
#define COUNT_INSTR_NO_FLAGS() do { emit_mov(instruction_counter::ptr<__LINE__>(), rax); emit_mov(*rax, rcx); emit(LEA, *(rcx + 1), rcx); emit_mov(rcx, *rax); } while(0)
#else
#define COUNT_INSTR() ((void)0)
#define COUNT_INSTR_NO_FLAGS() ((void)0)
#endif

   // Random notes:
   // - branch instructions return the address that will need to be updated
   // - label instructions return the address of the target
   // - fix_branch will be called when the branch target is resolved
   // - parameters and locals are accessed relative to rbp. stack items
   //   are pushed and popped.
   // - Some sequences of instructions can be folded. Up to two previous
   //   instructions are tracked.
   //
   // - The base of memory is stored in rsi
   // - rdi hold the execution context
   // - rbx holds the remaining stack frames
   //
   // Template to ensure constexpr factory functions (IA32, IA32_WX, etc.) are
   // considered "defined" at static constexpr member initialization time.
   // Non-template classes defer inline member function definitions until after
   // the closing brace, which Clang rejects for constexpr use.
   template<int = 0>
   class machine_code_writer_t {
    public:
      machine_code_writer_t(growable_allocator& alloc, std::size_t source_bytes, module& mod,
                          bool enable_backtrace, bool stack_limit_is_bytes,
                          uint32_t /*compile_threads*/ = 0, pzam_compile_result* result = nullptr) :
         _mod(mod), _allocator(alloc), _code_segment_base(_allocator.start_code()),
         _enable_backtrace(enable_backtrace), _stack_limit_is_bytes(stack_limit_is_bytes),
         _compile_result(result) {
         _code_start = _allocator.alloc<unsigned char>(128);
         _code_end = _code_start + 128;
         code = _code_start;
         emit_sysv_abi_interface();
         assert(code <= _code_end);
         _allocator.reclaim(code, _code_end - code);

         const std::size_t code_size = 5 * 16; // 5 error handlers, each is 16 bytes.
         _code_start = _allocator.alloc<unsigned char>(code_size);
         _code_end = _code_start + code_size;
         code = _code_start;

         // always emit these functions
         fpe_handler = emit_error_handler(&on_fp_error);
         call_indirect_handler = emit_error_handler(&on_call_indirect_error);
         type_error_handler = emit_error_handler(&on_type_error);
         stack_overflow_handler = emit_error_handler(&on_stack_overflow);
         memory_handler = emit_error_handler(&on_memory_error);

         assert(code == _code_end); // verify that the manual instruction count is correct

         // emit host functions
         // Fast-path stubs vary in size with number of params. Use 384 for safety.
         const uint32_t num_imported = mod.get_imported_functions_size();
         const std::size_t host_functions_size = 384 * num_imported;
         _code_start = _allocator.alloc<unsigned char>(host_functions_size);
         _code_end = _code_start + host_functions_size;
         // code already set
         for(uint32_t i = 0; i < num_imported; ++i) {
            start_function(code, i);
            emit_host_call(i);
         }
         assert(code <= _code_end);
         _allocator.reclaim(code, _code_end - code);
      }
      // Per-instance FP mode. MUST be called before emission begins (i.e.
      // before emit_prologue / parse_function_body code). After machine code
      // has been emitted, changing the mode has no effect on baked code.
      void set_fp_mode(fp_mode m) { _fp = m; }
      fp_mode get_fp_mode() const { return _fp; }

      void set_mem_mode(mem_safety m) noexcept { _mem_mode = m; }
      void set_checked_kind(checked_mode k) noexcept { _checked_kind = k; }

      // Parser hook: called before emit_br/br_if/br_table/return with the
      // actual WASM result types of the branch target. Single-result branches
      // don't call it — the gap is already correct from depth_change alone.
      void set_pending_result_types(const uint8_t* types, uint32_t count) {
         _pending_result_types       = types;
         _pending_result_types_count = count;
      }
      bool is_checked() const noexcept { return _mem_mode == mem_safety::checked; }
      bool is_checked_strict() const noexcept { return _checked_kind == checked_mode::strict; }
      bool is_checked_immediate() const noexcept { return _checked_kind == checked_mode::immediate; }
      bool is_memory16() const noexcept { return _mem_mode == mem_safety::memory16; }

      ~machine_code_writer_t() {
         _allocator.end_code<true>(_code_segment_base);
         auto num_functions = _mod.get_functions_total();
         _mod.native_function_ptrs.assign(num_functions, nullptr);
         for (uint32_t index = 0; index < num_functions && index < _function_relocations.size(); ++index) {
            if (auto* target = std::get_if<void*>(&_function_relocations[index])) {
               auto offset = static_cast<char*>(*target) - static_cast<char*>(_code_segment_base);
               _mod.native_function_ptrs[index] = _mod.allocator._code_base + offset;
            }
         }
         if (num_functions <= _function_relocations.size()) {
            for (auto& elem : _mod.elements) {
               for (auto& entry : elem.elems) {
                  void* addr = call_indirect_handler;
                  if (entry.index < num_functions) {
                     assert(entry.index < _function_relocations.size());
                     if (auto reloc = std::get_if<void*>(&_function_relocations[entry.index])) {
                        addr = *reloc;
                     }
                  }
                  std::size_t offset = static_cast<char*>(addr) - static_cast<char*>(_code_segment_base);
                  entry.code_ptr = _mod.allocator._code_base + offset;
               }
            }
         }
      }

      void emit_sysv_abi_interface() {
         // jit_execution_context* context -> RDI
         // void* linear_memory -> RSI
         // native_value* data, -> RDX
         // native_value (*fun)(void*, void*) -> RCX
         // void* stack -> R8
         // uint64_t count -> R9
         // uint32_t vector_result -> (RBP + 16)
         emit_push(rbp);
         emit_mov(rsp, rbp);
         emit_sub(32, rsp);

         // switch stack
         emit(TEST, r8, r8);
         // cmovnz
         emit(IA32_REX_W(0x0f, 0x45), r8, rsp);

         // save and set mxcsr
         emit(STMXCSR, *(rbp - 4));
         emit_movd(0x1f80, *(rbp - 8));
         emit(LDMXCSR, *(rbp - 8));

         // copy args
         emit(TEST, r9, r9);
         void* loop_end = emit_branch8(JZ);
         void* loop = code;
         emit_mov(*rdx, rax);
         emit_add(8, rdx);
         emit_push(rax);
         emit(DEC, r9);
         fix_branch8(emit_branch8(JNZ), loop);
         fix_branch8(loop_end, code);

         // load call depth counter
         // _remaining_call_depth is always at offset 16 in unified frame_info_holder
         emit_mov(rbx, *(rbp - 16));
         emit_mov(*(rdi + 16), ebx);

         // Save R12 and set R12 = context (callee-saved, preserved by longjmp).
         // R12 = context is needed for WASM exception handling: after longjmp,
         // RDI (caller-saved) is lost, but R12 (callee-saved) survives.
         emit_mov(r12, *(rbp - 24));
         emit_mov(rdi, r12);

         // Save R15 (callee-saved). R15 is used as read watermark in checked mode.
         emit_mov(r15, *(rbp - 32));

         if (_enable_backtrace) {
            emit_mov(rbp, *(rdi + 8));
         }
         emit_call(rcx);
         if (_enable_backtrace) {
            emit_xor(edx, edx);
            emit_mov(rdx, *(rdi + 8));
         }

         emit_mov(*(rbp - 32), r15);
         emit_mov(*(rbp - 24), r12);
         emit_mov(*(rbp - 16), rbx);

         emit(LDMXCSR, *(rbp - 4));

         emit_mov(*(rbp + 16), edx);
         emit(TEST, edx, edx);
         void* is_vector = emit_branch8(JZ);
         emit_vpextrq(0, xmm0, rax);
         emit_vpextrq(1, xmm0, rdx);
         fix_branch8(is_vector, code);

         emit_mov(rbp, rsp);
         emit_pop(rbp);
         emit(RET);
      }

      // Prologue max includes the gas_charge universal-memory-deadline
      // sequence (~40 bytes).
      static constexpr std::size_t max_prologue_size = 128;
      static constexpr std::size_t max_epilogue_size = 16; // single-value epilogue

      // gas_state redesign — universal memory-deadline shape:
      //
      //   movq  consumed_off(%rdi), %rax     ; load consumed (plain u64)
      //   addq  $cost, %rax                  ; imm32 (always) so it can be patched
      //   movq  %rax, consumed_off(%rdi)     ; store back
      //   cmpq  deadline_off(%rdi), %rax     ; relaxed atomic load + cmp
      //   jb    done                         ; consumed < deadline → skip
      //   pushq %rdi / %rsi                  ; preserve caller-saved
      //   movabsq $&__psizam_gas_exhausted_check, %rax
      //   call   *%rax
      //   popq  %rsi / %rdi
      //   done:
      //
      // Single memory-form add (`addq imm32, m64`) would fuse the load
      // and the store but then we couldn't read the post-store value
      // into a register for the compare. Explicit load/add/store keeps
      // the post-value live in %rax for the subsequent compare.
      //
      // Returns a pointer to the addq immediate (imm32, 4 bytes) so the
      // parser can patch the cost once the surrounding scope (function
      // body or loop body) has finished accumulating heavy-opcode extras.
      void* emit_gas_charge(int64_t cost) {
         emit_validate_watermark();
         if (!_mod.gas_metering) return nullptr;
         using ctx_t = jit_execution_context<false>;
         const uint32_t consumed_off = static_cast<uint32_t>(ctx_t::gas_consumed_offset());
         const uint32_t deadline_off = static_cast<uint32_t>(ctx_t::gas_deadline_offset());

         // movq consumed_off(%rdi), %rax   REX.W 0x8B /r (disp32)
         emit_bytes(0x48, 0x8B, 0x87);
         emit_operand32(consumed_off);
         // addq $imm32, %rax              REX.W 0x81 /0 (imm32, always)
         emit_bytes(0x48, 0x05);
         uint8_t* gas_imm_ptr = reinterpret_cast<uint8_t*>(code);
         emit_operand32(static_cast<uint32_t>(cost));
         // movq %rax, consumed_off(%rdi)  REX.W 0x89 /r (disp32)
         emit_bytes(0x48, 0x89, 0x87);
         emit_operand32(consumed_off);
         // cmpq deadline_off(%rdi), %rax  REX.W 0x3B /r (disp32) — cmp rax, [rdi+off]
         // (this computes rax - [deadline]; sets CF if rax < [deadline] unsigned)
         emit_bytes(0x48, 0x3B, 0x87);
         emit_operand32(deadline_off);
         // jb done_rel8 — consumed < deadline → skip
         auto* jb_done_imm = reinterpret_cast<uint8_t*>(code) + 1;
         emit_bytes(0x72, 0x00);
         // Slow path: call __psizam_gas_exhausted_check(ctx)
         emit_bytes(0x57);                                 // pushq %rdi
         emit_bytes(0x56);                                 // pushq %rsi
         // Operand-stack depth may leave RSP eight bytes off SysV alignment.
         // The exception handler must enter C++ with an aligned call frame.
         emit_align_stack(rax);
         emit_mov(&__psizam_gas_exhausted_check, rax);
         emit(CALL, rax);
         emit_restore_stack();
         emit_bytes(0x5e);                                 // popq %rsi
         emit_bytes(0x5f);                                 // popq %rdi

         // done:
         auto* done_target = reinterpret_cast<uint8_t*>(code);
         *jb_done_imm = static_cast<uint8_t>(done_target - (jb_done_imm + 1));
         return gas_imm_ptr;
      }

      // Add heavy-opcode extras onto a previously-emitted gas-charge
      // imm32. Additive so the parser only needs to know the sum of
      // extras it accumulated for this scope — the base cost (body
      // bytes for the prologue, 1 for a loop) is already in the imm.
      void patch_gas_imm_add_extra(void* imm_ptr, int64_t extra) {
         if (!imm_ptr || extra == 0) return;
         uint8_t* p = reinterpret_cast<uint8_t*>(imm_ptr);
         uint32_t cur = static_cast<uint32_t>(p[0])
                      | (static_cast<uint32_t>(p[1]) << 8)
                      | (static_cast<uint32_t>(p[2]) << 16)
                      | (static_cast<uint32_t>(p[3]) << 24);
         uint32_t v = cur + static_cast<uint32_t>(extra);
         p[0] = static_cast<uint8_t>(v       & 0xFF);
         p[1] = static_cast<uint8_t>((v>>8)  & 0xFF);
         p[2] = static_cast<uint8_t>((v>>16) & 0xFF);
         p[3] = static_cast<uint8_t>((v>>24) & 0xFF);
      }

      // Parse-time handle accessors. Each call to emit_gas_charge
      // overwrites _last_gas_imm_ptr; callers retrieve it immediately
      // (after emit_prologue for the function prepay, after emit_loop
      // for the per-iteration charge).
      void* prologue_gas_handle() const  { return _prologue_gas_imm_ptr; }
      void* last_loop_gas_handle() const { return _last_loop_gas_imm_ptr; }

      void emit_prologue(const func_type& /*ft*/, const std::vector<local_entry>& locals, uint32_t funcnum) {
         _tail_stack_immediates.clear();
         _ft = &_mod.types[_mod.functions[funcnum]];
         _params = function_parameters{_ft};
         _locals = function_locals{locals};
         // FIXME: This is not a tight upper bound
         const std::size_t instruction_size_ratio_upper_bound = (_fp != fp_mode::fast) ? (_enable_backtrace?63:49) : 79;
         // Multi-value epilogue needs ~16 bytes per return value for the mov pairs
         std::size_t epilogue_size = (_ft->return_types.size() > 1)
            ? _ft->return_types.size() * 16 + 16
            : max_epilogue_size;
         std::size_t code_size = max_prologue_size + _mod.code[funcnum].size * instruction_size_ratio_upper_bound + epilogue_size;
         _code_start = _allocator.alloc<unsigned char>(code_size);
         _code_end = _code_start + code_size;
         code = _code_start;
         start_function(code, funcnum + _mod.get_imported_functions_size());
         // pushq RBP
         emit_bytes(0x55);
         // movq RSP, RBP
         emit_bytes(0x48, 0x89, 0xe5);
         emit_check_stack_limit();
         // Initialize R15 = 0 (read watermark for checked mode; harmless in guarded)
         emit_xor(r15d, r15d);
         // Gas metering (Phase 4): per-function cost = body size in
         // bytes + prepay_extra (heavy-op weights for opcodes outside
         // any loop, accumulated by the parser and patched in at
         // end-of-function). Loops still charge 1-per-iteration plus
         // their own heavy-op extras, patched at end-of-loop.
         _prologue_gas_imm_ptr =
            emit_gas_charge(static_cast<int64_t>(_mod.code[funcnum].wasm_body_bytes));
         uint64_t count = 0;
         for(uint32_t i = 0; i < locals.size(); ++i) {
            count += locals[i].count;
            if(locals[i].type == types::v128) {
               count += locals[i].count;
            }
         }
         _local_count = count;
         if (_local_count > 0) {
            // xor %rax, %rax
            emit_bytes(0x48, 0x31, 0xc0);
            if (_local_count > 14) { // only use a loop if it would save space
               if(count > 0xFFFFFFFFu) {
                  // movabsq $count, %rcx
                  emit_bytes(0x48, 0xb9);
                  emit_operand64(_local_count);
               } else {
                  // mov $count, %ecx
                  emit_bytes(0xb9);
                  emit_operand32(static_cast<uint32_t>(_local_count));
               }
               // loop:
               void* loop = code;
               // pushq %rax
               emit_bytes(0x50);
               // dec %ecx
               if(_local_count > 0xFFFFFFFFu) {
                  emit_bytes(0x48);
               }
               emit_bytes(0xff, 0xc9);
               // jnz loop
               emit_bytes(0x0f, 0x85);
               fix_branch(emit_branch_target32(), loop);
            } else {
               for (uint32_t i = 0; i < _local_count; ++i) {
                  // pushq %rax
                  emit_bytes(0x50);
               }
            }
         }
         // Ref-typed locals default to null (UINT32_MAX sentinel), not zero
         {
            uint32_t slot = 0;
            for (uint32_t i = 0; i < locals.size(); ++i) {
               bool is_ref = (locals[i].type == types::funcref ||
                              locals[i].type == types::externref ||
                              locals[i].type == types::exnref);
               for (uint32_t j = 0; j < locals[i].count; ++j) {
                  if (is_ref)
                     emit_movd(UINT32_MAX, *(rbp - static_cast<int32_t>((slot + 1) * 8)));
                  slot += (locals[i].type == types::v128) ? 2 : 1;
               }
            }
         }
      }
      // Offset of _multi_return buffer in frame_info_holder (accessed via RDI)
      static constexpr int32_t multi_return_offset = 24;

      void emit_epilogue(const func_type& ft, const std::vector<local_entry>& locals, uint32_t /*funcnum*/) {
         emit_check_stack_limit_end();
         if (ft.return_types.size() > 1) {
            // Multi-value return: copy N return values from the operand stack
            // to ctx->_multi_return[]. Slot sizes differ: scalar = 1 slot (8B),
            // v128 = 2 slots (16B). The old one-slot-per-result loop read v128
            // high lane bytes as scalar results (observed as old-jit returning
            // a v128 lane's bit pattern for an i32 multi-return slot), so
            // iterate from rsp (which holds result[N-1]) upward, honoring
            // per-type size in both the stack and _multi_return buffers.
            uint32_t stack_offs = 0;   // byte offset from rsp
            uint32_t mr_idx     = 0;   // _multi_return slot index (64-bit slots)
            // First compute the total slot count so we can translate from
            // "last-first" stack layout to per-result addressing.
            uint32_t total_slots = 0;
            for (uint8_t rt : ft.return_types)
               total_slots += (rt == types::v128) ? 2 : 1;
            // Walk results from result[0] (deepest on stack / highest address)
            // down to result[N-1] (top / rsp + 0).
            uint32_t slots_above = 0;
            for (uint32_t i = 0; i < ft.return_types.size(); i++) {
               uint8_t rt = ft.return_types[i];
               uint32_t slot_count = (rt == types::v128) ? 2 : 1;
               uint32_t base_slot  = total_slots - slots_above - slot_count;
               stack_offs = base_slot * 8;
               for (uint32_t s = 0; s < slot_count; s++) {
                  emit_mov(*(rsp + static_cast<int32_t>(stack_offs + s * 8)), rax);
                  emit_mov(rax, *(rdi + multi_return_offset + static_cast<int32_t>((mr_idx + s) * 8)));
               }
               mr_idx      += slot_count;
               slots_above += slot_count;
            }
            // Restore frame
            emit_mov(rbp, rsp);
            emit_pop(rbp);
            emit(RET);
         } else {
            if(ft.return_count != 0) {
               if(ft.return_type == types::v128) {
                  emit_vmovups(*rsp, xmm0);
               } else {
                  // pop RAX
                  emit_pop(rax);
               }
            }
            if (_local_count > 0 || (ft.return_count != 0 && ft.return_type == types::v128)) {
               emit_mov(rbp, rsp);
            }
            emit_pop(rbp);
            emit(RET);
         }
      }
      static constexpr uint32_t get_depth_for_type(uint8_t type) {
         if(type == types::v128) {
            return 2;
         } else {
            return 1;
         }
      }

      void emit_unreachable() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(_enable_backtrace ? 25 : 16);
         // Publish a generated frame before diagnostics walk the trap stack.
         // This path never returns; the protected entry clears the frame state.
         emit_setup_backtrace();
         emit_error_handler(&on_unreachable);
      }
      void emit_nop() {}
      void* emit_end() { set_branch_target(); return code; }
      void* emit_return(uint32_t depth_change, uint8_t rt, uint32_t result_count = 0) {
         // Return is defined as equivalent to branching to the outermost label
         return emit_br(depth_change, rt, UINT32_MAX, result_count);
      }
      void emit_block(uint8_t = 0x40, uint32_t = 0, uint32_t = 0) {}
      void* emit_loop(uint8_t = 0x40, uint32_t = 0, uint32_t = 0) {
         set_branch_target();
         void* label = code;
         // Loop-header gas metering: every iteration (including the first)
         // passes through the loop label before executing the body, so
         // emitting gas_charge here correctly accounts for iteration count.
         // Placeholder cost of 1; parser patches via patch_gas_imm to
         // 1 + sum(heavy_op_extras inside this loop) when END is reached.
         _last_loop_gas_imm_ptr = emit_gas_charge(1);
         return label;
      }
      void* emit_if(uint8_t = 0x40, uint32_t = 0, uint32_t = 0) {
         if (auto cond = try_pop_recent_op<condition_op>()) {
            COUNT_INSTR_NO_FLAGS();
            return emit_branchcc32(reverse_condition(cond->branchop));
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(9);
         emit_pop(rax);
         emit(TEST, eax, eax);
         return emit_branchcc32(JZ);
      }
      void* emit_else(void* if_loc) {
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         // We never need to adjust the stack, even if there is a return type
         void* result = emit_br(0, types::pseudo);
         fix_branch(if_loc, code);
         set_branch_target();
         return result;
      }
      void* emit_br(uint32_t depth_change, uint8_t rt, uint32_t = UINT32_MAX, uint32_t result_count = 0) {
         COUNT_INSTR();
         if (result_count > 1) {
            auto icount = variable_size_instr(5, 5 + result_count * 16 + 12);
            emit_multipop_multivalue(depth_change, result_count);
         } else {
            auto icount = variable_size_instr(5, 22);
            emit_multipop(depth_change, rt);
         }
         // jmp DEST
         emit_bytes(0xe9);
         return emit_branch_target32();
      }
      void* emit_br_if(uint32_t depth_change, uint8_t rt, uint32_t = UINT32_MAX, uint32_t result_count = 0, uint32_t eh_leave_count = 0) {
         if (auto cond = try_pop_recent_op<condition_op>()) {
            COUNT_INSTR_NO_FLAGS(); // The previous flags are use be the conditional branch
            if (eh_leave_count == 0 && is_simple_multipop(depth_change, rt, result_count)) {
               return emit_branchcc32(cond->branchop);
            } else {
               // Skip jump must be 32-bit: eh_leave calls and multi-value
               // multipop can exceed the 127-byte 8-bit branch range.
               void* skip = emit_branchcc32(reverse_condition(cond->branchop));
               for (uint32_t i = 0; i < eh_leave_count; ++i)
                  emit_eh_leave();
               if (result_count > 1)
                  emit_multipop_multivalue(depth_change, result_count);
               else
                  emit_multipop(depth_change, rt);
               emit(JMP_32);
               void* result = emit_branch_target32();
               fix_branch(skip, code);
               return result;
            }
         }
         COUNT_INSTR();
         auto icount = variable_size_instr(13, result_count > 1 ? 13 + result_count * 16 + 17 : 31);
         emit_pop(rax);
         emit(TEST, eax, eax);

         if(eh_leave_count == 0 && is_simple_multipop(depth_change, rt, result_count)) {
            return emit_branchcc32(JNZ);
         } else {
            // 32-bit skip: see comment above.
            void* skip = emit_branchcc32(JZ);
            for (uint32_t i = 0; i < eh_leave_count; ++i)
               emit_eh_leave();
            // add depth_change*8, %rsp
            if (result_count > 1)
               emit_multipop_multivalue(depth_change, result_count);
            else
               emit_multipop(depth_change, rt);
            emit(JMP_32);
            void* result = emit_branch_target32();
            // SKIP:
            fix_branch(skip, code);
            return result;
         }
      }

      // Generate a binary search.
      struct br_table_generator {
         void* emit_case(uint32_t depth_change, uint8_t rt, uint32_t = UINT32_MAX, uint32_t result_count = 0, uint32_t eh_leave_count = 0) {
            while(true) {
               assert(!stack.empty() && "The parser is supposed to handle the number of elements in br_table.");
               auto [min, max, label] = stack.back();
               stack.pop_back();
               if (label) {
                  fix_branch(label, _this->code);
               }
               if (max - min > 1) {
                  // Note: the total number of times this block is executed
                  // is bounded by the number of cases.
                  auto icount = _this->fixed_size_instr(11);
                  // Emit a comparison to the midpoint of the current range
                  uint32_t mid = min + (max - min)/2;
                  // cmp i, %mid
                  _this->emit_bytes(0x3d);
                  _this->emit_operand32(mid);
                  // jae MID
                  _this->emit_bytes(0x0f, 0x83);
                  void* mid_label = _this->emit_branch_target32();
                  stack.push_back({mid,max,mid_label});
                  stack.push_back({min,mid,nullptr});
               } else {
                  auto icount = _this->variable_size_instr(0, result_count > 1 ? result_count * 16 + 17 : 22);
                  assert(min == static_cast<uint32_t>(_i));
                  _i++;
                  for (uint32_t i = 0; i < eh_leave_count; ++i)
                     _this->emit_eh_leave();
                  if (eh_leave_count == 0 && is_simple_multipop(depth_change, rt, result_count)) {
                     if(label) {
                        return label;
                     } else {
                        // jmp TARGET
                        _this->emit_bytes(0xe9);
                        return _this->emit_branch_target32();
                     }
                  } else {
                     if (result_count > 1)
                        _this->emit_multipop_multivalue(depth_change, result_count);
                     else
                        _this->emit_multipop(depth_change, rt);
                     // jmp TARGET
                     _this->emit_bytes(0xe9);
                     return _this->emit_branch_target32();
                  }
               }
            }

         }
         void* emit_default(uint32_t depth_change, uint8_t rt, uint32_t = UINT32_MAX, uint32_t result_count = 0, uint32_t eh_leave_count = 0) {
            void* result = emit_case(depth_change, rt, UINT32_MAX, result_count, eh_leave_count);
            assert(stack.empty() && "unexpected default.");
            return result;
         }
         machine_code_writer_t * _this;
         int _i = 0;
         struct stack_item {
            uint32_t min;
            uint32_t max;
            void* branch_target = nullptr;
         };
         // stores a stack of ranges to be handled.
         // the ranges are strictly contiguous and non-ovelapping, with
         // the lower values at the back.
         std::vector<stack_item> stack;
      };
      br_table_generator emit_br_table(uint32_t table_size) {
         COUNT_INSTR();
         emit_pop(rax);
         // Increase the size by one to account for the default.
         // The current algorithm handles this correctly, without
         // any special cases.
         return { this, 0, { {0, table_size+1, nullptr} } };
      }

      void register_call(void* ptr, uint32_t funcnum) {
         auto& vec = _function_relocations;
         if(funcnum >= vec.size()) vec.resize(funcnum + 1);
         if(void** addr = std::get_if<void*>(&vec[funcnum])) {
            fix_branch(ptr, *addr);
         } else {
            std::get<std::vector<void*>>(vec[funcnum]).push_back(ptr);
         }
      }
      void start_function(void* func_start, uint32_t funcnum) {
         auto& vec = _function_relocations;
         if(funcnum >= vec.size()) vec.resize(funcnum + 1);
         for(void* branch : std::get<std::vector<void*>>(vec[funcnum])) {
            fix_branch(branch, func_start);
         }
         vec[funcnum] = func_start;
      }

      void emit_call(const func_type& ft, uint32_t funcnum) {
         COUNT_INSTR();
         auto icount = variable_size_instr(15, 31);
         // Depth dec/inc around ALL calls (host + WASM).
         // Host calls: call_host_function saves/restores depth for recursive host→WASM.
         emit_check_call_depth();
         // callq TARGET
         emit_bytes(0xe8);
         void * branch = emit_branch_target32();
         emit_multipop(ft);
         register_call(branch, funcnum);
         emit_check_call_depth_end();
      }

      void emit_call_indirect(const func_type& ft, uint32_t functypeidx, uint32_t table_idx = 0)
      {
         COUNT_INSTR();
         auto icount = variable_size_instr(37, 64);
         emit_check_call_depth();
         emit_pop(rax);

         if (table_idx != 0) {
            // Non-zero table: use runtime helper for bounds/type/null check
            // __psizam_resolve_indirect(ctx, type_idx, table_idx, elem_idx)
            emit_push(rdi);
            emit_push(rsi);
            emit_mov(eax, ecx);  // elem_idx → arg4
            emit_mov(table_idx, edx); // table_idx → arg3
            emit_mov(functypeidx, esi); // type_idx → arg2
            emit_mov(&__psizam_resolve_indirect, rax);
            emit(CALL, rax);
            // rax = code_ptr (null on error)
            emit_pop(rsi);
            emit_pop(rdi);
            emit(TEST, rax, rax);
            fix_branch(emit_branchcc32(JE), call_indirect_handler);
            emit(CALL, rax);
         } else {
            if (_mod.indirect_table(0)) {
               // Growable or large table: load runtime size from stored offset
               emit_mov(*(rsi + wasm_allocator::table0_size_offset()), ecx);
               emit_cmp(ecx, eax);
            } else {
               std::uint32_t table_size = _mod.tables[0].limits.initial;
               emit_cmp(table_size, eax);
            }
            fix_branch(emit_branchcc32(JAE), call_indirect_handler);
            emit(SHL_imm8, imm8{4}, rax);
            if (_mod.indirect_table(0))
            {
               emit_mov(*(rsi + wasm_allocator::table_offset()), rcx);
               emit_add(rcx, rax);
            }
            else
            {
               emit(LEA, *(rax + rsi + wasm_allocator::table_offset()), rax);
            }
            emit_cmp(functypeidx, *dword_ptr(rax));
            fix_branch(emit_branchcc32(JNE), type_error_handler);
            emit(CALL, *(rax + 8));
         }
         emit_multipop(ft);
         emit_check_call_depth_end();
      }

      // Tail calls: narrow TCO when callee is an internal function with a
      // signature identical to the current function's and no params. Falls back
      // to call+return for all other cases (imports, mismatched sigs, any
      // params, stack-bytes-limit mode). Frame-reuse for the narrow case means
      // deep return_call chains no longer blow the native stack.
      void emit_tail_call(const func_type& ft, uint32_t funcnum) {
         uint32_t imported_count = _mod.get_imported_functions_size();
         bool is_import = funcnum < imported_count;
         bool same_sig = _ft
             && ft.param_types == _ft->param_types
             && ft.return_types == _ft->return_types;
         bool tco_ok = !is_import
             && same_sig
             && ft.param_types.empty()
             && !_stack_limit_is_bytes;
         if (!tco_ok) {
            emit_tail_byte_adjust(false);
            emit_call(ft, funcnum);
            emit_tail_byte_adjust(true);
            return;
         }
         // Restore caller's frame — matches emit_epilogue's teardown.
         emit_mov(rbp, rsp);
         emit_pop(rbp);
         // jmp callee (patched via register_call). Callee runs its own
         // prologue on the restored stack so deep chains don't grow the
         // native stack.
         emit_bytes(0xe9);
         void* branch = emit_branch_target32();
         register_call(branch, funcnum);
      }
      void emit_tail_call_indirect(const func_type& ft, uint32_t functypeidx, uint32_t table_idx = 0) {
         bool same_sig = _ft
             && ft.param_types == _ft->param_types
             && ft.return_types == _ft->return_types;
         bool tco_ok = same_sig
             && ft.param_types.empty()
             && !_stack_limit_is_bytes
             && table_idx == 0;
         if (!tco_ok) {
            emit_tail_byte_adjust(false);
            emit_call_indirect(ft, functypeidx, table_idx);
            emit_tail_byte_adjust(true);
            return;
         }
         COUNT_INSTR();
         auto icount = variable_size_instr(30, 60);
         // Pop index into rax.
         emit_pop(rax);
         // Bounds check.
         if (_mod.indirect_table(0)) {
            emit_mov(*(rsi + wasm_allocator::table0_size_offset()), ecx);
            emit_cmp(ecx, eax);
         } else {
            std::uint32_t table_size = _mod.tables[0].limits.initial;
            emit_cmp(table_size, eax);
         }
         fix_branch(emit_branchcc32(JAE), call_indirect_handler);
         emit(SHL_imm8, imm8{4}, rax);
         if (_mod.indirect_table(0)) {
            emit_mov(*(rsi + wasm_allocator::table_offset()), rcx);
            emit_add(rcx, rax);
         } else {
            emit(LEA, *(rax + rsi + wasm_allocator::table_offset()), rax);
         }
         // Type check against functypeidx.
         emit_cmp(functypeidx, *dword_ptr(rax));
         fix_branch(emit_branchcc32(JNE), type_error_handler);
         // Load function pointer into rax.
         emit_mov(*(rax + 8), rax);
         // Restore caller's frame, then JMP to rax (no-link branch).
         emit_mov(rbp, rsp);
         emit_pop(rbp);
         // jmp rax  →  FF /4  with ModR/M = 0xE0
         emit_bytes(0xFF, 0xE0);
      }

      void emit_drop(uint8_t type) {
         COUNT_INSTR();
         auto icount = variable_size_instr(1, 4);
         if(type == types::v128) {
            emit_add(16, rsp);
         } else {
            emit_pop(rax);
         }
      }

      void emit_select(uint8_t type) {
         COUNT_INSTR();
         auto icount = variable_size_instr(9, 20);
         if(type == types::v128) {
            emit_pop(rax);
            emit(TEST, eax, eax);
            auto cond = emit_branch8(JNZ);
            emit_vmovups(*rsp, xmm0);
            emit_vmovups(xmm0, *(rsp + 16));
            fix_branch8(cond, code);
            emit_add(16, rsp);
         } else {
            emit_pop(rax);
            emit_pop(rcx);
            emit_pop(rdx);
            emit(TEST, eax, eax);
            if (type == types::i32 || type == types::f32) {
               emit(CMOVZ, ecx, edx);
            } else {
               emit(CMOVZ, rcx, rdx);
            }
            emit_push(rdx);
         }
      }

      void emit_get_local(uint32_t local_idx, uint8_t type) {
         auto start = code;
         COUNT_INSTR();
         auto icount = variable_size_instr(5, 17);
         // stack layout:
         //   param0    <----- %rbp + 8*(nparams + 1)
         //   param1
         //   param2
         //   ...
         //   paramN
         //   return address
         //   old %rbp    <------ %rbp
         //   local0    <------ %rbp - 8
         //   local1
         //   ...
         //   localN
         // v128 occupies two slots
         auto addr = *(rbp + get_frame_offset(local_idx));
         if (type != types::v128) {
            emit_mov(addr, rax);
            emit_push(rax);
            push_recent_op(start, get_local_op{addr});
         } else {
            emit_vmovups(addr, xmm0);
            emit_sub(16, rsp);
            emit_vmovups(xmm0, *rsp);
         }
      }

      void emit_set_local(uint32_t local_idx, uint8_t type) {
         COUNT_INSTR();
         auto icount = variable_size_instr(5, 17);
         auto addr = *(rbp + get_frame_offset(local_idx));
         if (type != types::v128) {
            emit_pop(rax);
            emit_mov(rax, addr);
         } else {
            emit_vmovups(*rsp, xmm0);
            emit_add(16, rsp);
            emit_vmovups(xmm0, addr);
         }
      }

      void emit_tee_local(uint32_t local_idx, uint8_t type) {
         COUNT_INSTR();
         auto icount = variable_size_instr(5, 13);
         auto addr = *(rbp + get_frame_offset(local_idx));
         if (type != types::v128) {
            emit_pop(rax);
            if (type == i32 || type == f32) {
               emit_mov(eax, addr);
            } else {
               emit_mov(rax, addr);
            }
            emit_push(rax);
         } else {
            emit_vmovups(*rsp, xmm0);
            emit_vmovups(xmm0, addr);
         }
      }

      auto emit_global_loc(uint32_t globalidx)
      {
         auto& gl = _mod.globals[globalidx];

         auto offset = _mod.get_global_offset(globalidx);
         emit_mov(*(rsi + (wasm_allocator::globals_end() - 8)), rcx);
         if (offset > 0x7fffffff) {
            // This isn't quite optimal, but realistically, no one should
            // ever have this many globals
            emit_mov(static_cast<std::uint64_t>(offset), rdx);
            emit_add(rdx, rcx);
            offset = 0;
         }
         return *(rcx + static_cast<std::int32_t>(offset));
      }

      void emit_get_global(uint32_t globalidx) {
         COUNT_INSTR();
         auto icount = variable_size_instr(11, 36);

         auto& gl = _mod.globals[globalidx];
         auto loc = emit_global_loc(globalidx);
         switch(gl.type.content_type) {
            case types::i32:
               emit_mov(loc, eax); // min = op + modr/m + disp8 = 3
               emit_push(rax);
               break;
            case types::i64:
            case types::funcref:
            case types::externref:
               emit_mov(loc, rax);
               emit_push(rax);
               break;
            case types::f32:
               emit_mov(loc, eax);
               emit_push(rax);
               break;
            case types::f64:
               emit_mov(loc, rax);
               emit_push(rax);
               break;
            case types::v128:
               emit_vmovdqu(loc, xmm0); // 3 + disp32 = 7
               emit_push_v128(xmm0); // 4 + 5 = 9
               break;
            default: assert(!"Unknown global type");
         }
      }

      void emit_set_global(uint32_t globalidx) {
         COUNT_INSTR();
         auto icount = variable_size_instr(11, 36);

         auto& gl = _mod.globals[globalidx];
         if (gl.type.content_type == types::v128) {
            emit_pop_v128(xmm0);
         } else {
            emit_pop(rax);
         }
         auto loc = emit_global_loc(globalidx);
         switch(gl.type.content_type) {
            case types::i32: emit_mov(eax, loc); break;
            case types::i64: emit_mov(rax, loc); break;
            case types::funcref: emit_mov(rax, loc); break;
            case types::externref: emit_mov(rax, loc); break;
            case types::f32: emit_mov(eax, loc); break;
            case types::f64: emit_mov(rax, loc); break;
            case types::v128: emit_vmovdqu(xmm0, loc); break;
            default: assert(!"Unknown global type");
         }
      }

      void emit_i32_load(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(5, 13);
         emit_load_impl2(offset, MOV_A, eax, 4);
      }

      void emit_i64_load(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_load_impl2(offset, MOV_A, rax, 8);
      }

      void emit_f32_load(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(5, 13);
         emit_load_impl2(offset, MOV_A, eax, 4);
      }

      void emit_f64_load(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_load_impl2(offset, MOV_A, rax, 8);
      }

      void emit_i32_load8_s(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_load_impl2(offset, MOVSXB, eax, 1);
      }

      void emit_i32_load16_s(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_load_impl2(offset, MOVSXW, eax, 2);
      }

      void emit_i32_load8_u(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_load_impl2(offset, MOVZXB, eax, 1);
      }

      void emit_i32_load16_u(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_load_impl2(offset, MOVZXW, eax, 2);
      }

      void emit_i64_load8_s(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(7, 15);
         emit_load_impl2(offset, MOVSXB, rax, 1);
      }

      void emit_i64_load16_s(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(7, 15);
         emit_load_impl2(offset, MOVSXW, rax, 2);
      }

      void emit_i64_load32_s(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_load_impl2(offset, MOVSXD, rax, 4);
      }

      void emit_i64_load8_u(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_load_impl2(offset, MOVZXB, eax, 1);
      }

      void emit_i64_load16_u(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_load_impl2(offset, MOVZXW, eax, 2);
      }

     void emit_i64_load32_u(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(5, 13);
         emit_load_impl2(offset, MOV_A, eax, 4);
      }

      void emit_i32_store(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(5, 13);
         emit_store_impl2(offset, MOV_B, eax, 4);
      }

      void emit_i64_store(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_store_impl2(offset, MOV_B, rax, 8);
      }

      void emit_f32_store(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(5, 13);
         emit_store_impl2(offset, MOV_B, eax, 4);
      }

      void emit_f64_store(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_store_impl2(offset, MOV_B, rax, 8);
      }

      void emit_i32_store8(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(5, 13);
         emit_store_impl2(offset, MOVB_B, al, 1);
      }

      void emit_i32_store16(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_store_impl2(offset, MOVW_B, ax, 2);
      }

      void emit_i64_store8(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(5, 13);
         emit_store_impl2(offset, MOVB_B, al, 1);
      }

      void emit_i64_store16(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(6, 14);
         emit_store_impl2(offset, MOVW_B, ax, 2);
      }

      void emit_i64_store32(uint32_t /*alignment*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = variable_size_instr(5, 13);
         emit_store_impl2(offset, MOV_B, eax, 4);
      }

      void emit_current_memory() {
         COUNT_INSTR();
         auto icount = variable_size_instr(17, 35);
         emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         if (is_memory64())
            emit_mov(&current_memory64, rax);
         else
            emit_mov(&current_memory, rax);
         emit(CALL, rax);
         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace();
         emit_push(rax);
      }
      void emit_grow_memory() {
         COUNT_INSTR();
         auto icount = variable_size_instr(20, 39);
         emit_pop(rax);
         emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         if (is_memory64()) {
            emit_mov(rax, rsi);  // 64-bit arg
            emit_mov(&grow_memory64, rax);
         } else {
            emit_mov(eax, esi);  // 32-bit arg
            emit_mov(&grow_memory, rax);
         }
         emit(CALL, rax);
         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace();
         emit_push(rax);
      }
      void emit_memory_init(std::uint32_t x) {
         COUNT_INSTR();
         auto icount = variable_size_instr(25, 43);
         emit_pop(r8);
         emit_pop(rcx);
         emit_pop(rdx);
         emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(x, esi);

         emit_mov(&init_memory, rax);
         emit(CALL, rax);

         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace();
      }
      void emit_data_drop(std::uint32_t x) {
         COUNT_INSTR();
         auto icount = variable_size_instr(21, 39);
         emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(x, esi);

         emit_mov(&drop_data, rax);
         emit(CALL, rax);

         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace();
      }
      void emit_table_get(uint32_t table_idx) {
         COUNT_INSTR();
         auto icount = variable_size_instr(25, 43);
         // Stack: [elem_idx]; table_get_helper(ctx, table_idx, elem_idx) -> result
         emit_pop(rdx);  // elem_idx → arg3
         emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(table_idx, esi); // table_idx → arg2
         emit_mov(&table_get_helper, rax);
         emit(CALL, rax);
         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace();
         emit_push(rax); // push result
      }
      void emit_table_set(uint32_t table_idx) {
         COUNT_INSTR();
         auto icount = variable_size_instr(25, 43);
         // Stack: [elem_idx, val]; table_set_helper(ctx, table_idx, elem_idx, val)
         emit_pop(rcx);  // val → arg4
         emit_pop(rdx);  // elem_idx → arg3
         emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(table_idx, esi); // table_idx → arg2
         emit_mov(&table_set_helper, rax);
         emit(CALL, rax);
         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace();
      }
      void emit_ref_null(uint8_t /*type*/) {
         // ref.null pushes the null sentinel (UINT32_MAX)
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_mov(static_cast<uint32_t>(UINT32_MAX), eax);
         emit_push(rax);
      }
      void emit_ref_is_null() {
         // ref.is_null: pop ref, push 1 if == UINT32_MAX, else 0
         COUNT_INSTR();
         auto icount = fixed_size_instr(12);
         emit_pop(rax);
         emit_cmp(-1, eax);
         emit(XOR_A, ecx, ecx);
         emit(SETZ, cl);
         emit_push(rcx);
      }
      void emit_ref_func(uint32_t idx) {
         // ref.func pushes the function index
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_mov(idx, eax);
         emit_push(rax);
      }
      void emit_table_grow(uint32_t table_idx) {
         COUNT_INSTR();
         auto icount = variable_size_instr(25, 43);
         // Stack: [init_val, delta]; table_grow_helper(ctx, table_idx, delta, init_val)
         emit_pop(rcx);  // delta
         emit_pop(rax);  // init_val → stash
         emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(table_idx, esi); // table_idx → arg2
         emit_mov(eax, r8d);       // init_val → arg5... wait, SysV arg order:
         // rdi=ctx, rsi=table_idx, rdx=delta, rcx=init_val
         // delta was in rcx, init_val in rax
         // Need: rdx=delta(was rcx), rcx=init_val(was rax)
         emit_mov(ecx, edx);  // delta → arg3
         emit_mov(eax, ecx);  // init_val → arg4
         emit_mov(&table_grow_helper, rax);
         emit(CALL, rax);
         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace();
         emit_push(rax); // push result
      }
      void emit_table_size(uint32_t table_idx) {
         COUNT_INSTR();
         auto icount = variable_size_instr(21, 39);
         emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(table_idx, esi); // table_idx → arg2
         emit_mov(&table_size_helper, rax);
         emit(CALL, rax);
         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace();
         emit_push(rax); // push result
      }
      void emit_table_fill(uint32_t table_idx) {
         COUNT_INSTR();
         auto icount = variable_size_instr(25, 43);
         // Stack: [i, val, n]; table_fill_helper(ctx, table_idx, i, val, n)
         emit_pop(r8);   // n → arg5
         emit_pop(rcx);  // val → arg4
         emit_pop(rdx);  // i → arg3
         emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(table_idx, esi); // table_idx → arg2
         emit_mov(&table_fill_helper, rax);
         emit(CALL, rax);
         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace();
      }

      // ──── Atomic operations ────
      void emit_atomic_op(atomic_sub sub, uint32_t align, uint32_t offset) {
         uint8_t asub = static_cast<uint8_t>(sub);
         // Fence: no-op in single-threaded
         if (sub == atomic_sub::atomic_fence) return;
         // Notify: pop 2, push 0
         if (sub == atomic_sub::memory_atomic_notify) {
            COUNT_INSTR();
            auto icount = fixed_size_instr(8);
            emit_pop(rax); // count (discard)
            emit_pop(rax); // addr (discard)
            emit_mov(uint32_t(0), eax);
            emit_push(rax);
            return;
         }
         // Wait: pop 3, push 1 (return "not equal" = 1)
         if (sub == atomic_sub::memory_atomic_wait32 || sub == atomic_sub::memory_atomic_wait64) {
            COUNT_INSTR();
            auto icount = fixed_size_instr(12);
            emit_pop(rax); // timeout
            emit_pop(rax); // expected
            emit_pop(rax); // addr
            emit_mov(uint32_t(1), eax);
            emit_push(rax);
            return;
         }
         // Atomic loads — delegate to regular loads
         if (asub >= 0x10 && asub <= 0x16) {
            switch(sub) {
            case atomic_sub::i32_atomic_load:    emit_i32_load(align, offset); return;
            case atomic_sub::i64_atomic_load:    emit_i64_load(align, offset); return;
            case atomic_sub::i32_atomic_load8_u: emit_i32_load8_u(align, offset); return;
            case atomic_sub::i32_atomic_load16_u:emit_i32_load16_u(align, offset); return;
            case atomic_sub::i64_atomic_load8_u: emit_i64_load8_u(align, offset); return;
            case atomic_sub::i64_atomic_load16_u:emit_i64_load16_u(align, offset); return;
            case atomic_sub::i64_atomic_load32_u:emit_i64_load32_u(align, offset); return;
            default: return;
            }
         }
         // Atomic stores — delegate to regular stores
         if (asub >= 0x17 && asub <= 0x1D) {
            switch(sub) {
            case atomic_sub::i32_atomic_store:   emit_i32_store(align, offset); return;
            case atomic_sub::i64_atomic_store:   emit_i64_store(align, offset); return;
            case atomic_sub::i32_atomic_store8:  emit_i32_store8(align, offset); return;
            case atomic_sub::i32_atomic_store16: emit_i32_store16(align, offset); return;
            case atomic_sub::i64_atomic_store8:  emit_i64_store8(align, offset); return;
            case atomic_sub::i64_atomic_store16: emit_i64_store16(align, offset); return;
            case atomic_sub::i64_atomic_store32: emit_i64_store32(align, offset); return;
            default: return;
            }
         }
         // Atomic RMW + cmpxchg — call runtime helper
         // Helper signature: atomic_rmw_helper(ctx, sub, addr, offset, val1, val2)
         // SysV: rdi=ctx, esi=sub, edx=addr, ecx=offset, r8=val1, r9=val2
         {
            COUNT_INSTR();
            auto icount = variable_size_instr(40, 58);
            bool is_cmpxchg = (asub >= 0x48);
            if (is_cmpxchg) {
               emit_pop(r9);  // replacement -> val2
               emit_pop(r8);  // expected -> val1
            } else {
               emit_pop(r8);  // value -> val1
               emit_mov(uint64_t(0), r9); // val2 unused
            }
            emit_pop(rdx); // addr
            emit_setup_backtrace();
            emit_push(rdi);
            emit_push(rsi);
            emit_mov(offset, ecx); // offset
            emit_mov(asub, esi);   // sub-opcode
            // rdi already has ctx
            emit_mov(&atomic_rmw_helper, rax);
            emit(CALL, rax);
            emit_pop(rsi);
            emit_pop(rdi);
            emit_restore_backtrace();
            emit_push(rax); // push result (old value)
         }
      }

      // ──── Exception handling ────
      void emit_try(uint8_t = 0x40, uint32_t = 0) {} // structural, like block
      void* emit_catch(uint32_t /*tag_index*/) {
         // During normal flow, catch acts like else — jump to end
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         void* result = emit_br(0, types::pseudo);
         set_branch_target();
         return result;
      }
      void* emit_catch_all() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         void* result = emit_br(0, types::pseudo);
         set_branch_target();
         return result;
      }
      void emit_throw(uint32_t tag_index) {
         // Get tag's payload count
         uint32_t type_idx = _mod.tags[tag_index].type_index;
         uint32_t payload_count = static_cast<uint32_t>(_mod.types[type_idx].param_types.size());

         // Allocate payload buffer on stack (aligned to 16)
         uint32_t buf_size = payload_count * 8;
         uint32_t buf_aligned = (buf_size + 15) & ~15u;
         if (buf_aligned < 16) buf_aligned = 16;

         emit_sub(buf_aligned, rsp);

         // Copy payload values from operand stack into buffer.
         // Operand stack: param[0] deepest, param[N-1] on top (above buffer).
         for (uint32_t i = 0; i < payload_count; ++i) {
            uint32_t src_offset = buf_aligned + (payload_count - 1 - i) * 8;
            emit_mov(*(rsp + static_cast<int32_t>(src_offset)), rax);
            emit_mov(rax, *(rsp + static_cast<int32_t>(i * 8)));
         }

         // __psizam_eh_throw(ctx, tag_index, payload_ptr, payload_count)
         // rdi=ctx, esi=tag_index, rdx=payload_ptr, ecx=payload_count
         emit_mov(r12, rdi);
         emit_mov(tag_index, esi);
         emit_mov(rsp, rdx);
         emit_mov(payload_count, ecx);
         emit_mov(&__psizam_eh_throw, rax);
         emit(CALL, rax);
         // does not return
      }
      void emit_rethrow(uint32_t, uint8_t, uint32_t, uint32_t = UINT32_MAX) {
         emit_error_handler(&on_unreachable);
      }
      void emit_delegate(uint32_t, uint8_t, uint32_t, uint32_t = UINT32_MAX) {
         // delegate acts as end of try — structural no-op in JIT
      }
      std::vector<void*> emit_try_table(uint8_t /*result_type*/, uint32_t /*result_count*/,
                                        const std::vector<catch_clause>& clauses, uint32_t /*param_count*/ = 0) {
         uint32_t catch_count = static_cast<uint32_t>(clauses.size());
         if (catch_count == 0) return {};

         // ── 1. Pack catch_data array on stack ──
         uint32_t data_size = catch_count * 8;
         uint32_t data_aligned = (data_size + 15) & ~15u;
         emit_sub(data_aligned, rsp);
         for (uint32_t i = 0; i < catch_count; ++i) {
            uint64_t packed = (static_cast<uint64_t>(clauses[i].kind) << 32) | clauses[i].tag_index;
            emit_mov(packed, rax);
            emit_mov(rax, *(rsp + static_cast<int32_t>(i * 8)));
         }

         // ── 2. Call __psizam_eh_enter(ctx, catch_count, catch_data) ──
         // Save catch_data ptr before pushing ctx/mem
         emit_mov(rsp, rdx);           // rdx = catch_data (arg3)
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(catch_count, esi);   // esi = catch_count (arg2)
         // rdi = ctx (arg1, already set)
         emit_mov(&__psizam_eh_enter, rax);
         emit(CALL, rax);
         emit_pop(rsi);
         emit_pop(rdi);
         // rax = jmpbuf pointer
         emit_mov(rax, rcx);           // stash jmpbuf in rcx

         // Free catch_data
         emit_add(data_aligned, rsp);

         // ── 3. Call __psizam_setjmp(jmpbuf) ──
         // IMPORTANT: Call directly without push/pop wrapper. The naked tail-jump
         // __psizam_setjmp means no wrapper stack frame exists to corrupt.
         // After longjmp, R12 = context (callee-saved), RDI/RSI are lost.
         emit_mov(rcx, rdi);           // rdi = jmpbuf (arg1)
         emit_mov(&__psizam_setjmp, rax);
         emit(CALL, rax);
         // eax = 0 (normal) or non-zero (longjmp)

         // ── 3b. Restore RDI/RSI on BOTH paths ──
         // setjmp is caller-saved for RDI/RSI — it used RDI as the jmpbuf arg and
         // doesn't preserve RSI. Reload them before either branch, so the try
         // body (normal path) and the dispatch code (longjmp path) both see a
         // valid context pointer and memory base.
         //
         // setjmp returns in EAX; save it across __psizam_get_memory which clobbers RAX.
         emit_push(rax);                // save setjmp return value
         emit_mov(r12, rdi);            // rdi = ctx (from callee-saved r12)
         emit_push(rdi);                // re-align stack for SysV call
         emit_mov(&__psizam_get_memory, rax);
         emit(CALL, rax);
         emit_pop(rdi);
         emit_mov(rax, rsi);            // rsi = memory base
         emit_pop(rax);                 // restore setjmp return value

         // ── 4. Branch: normal vs dispatch ──
         emit(TEST, eax, eax);
         void* jz_to_body = emit_branchcc32(JZ);

         // ══════════════════════════════════════════════
         // DISPATCH PATH (reached after longjmp)
         // ══════════════════════════════════════════════
         // RDI, RSI already reloaded above.

         // Get matched catch clause index: __psizam_eh_get_match(ctx)
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(&__psizam_eh_get_match, rax);
         emit(CALL, rax);
         emit_pop(rsi);
         emit_pop(rdi);
         // eax = matched catch index

         // Switch on catch index — compare for each non-last clause,
         // then JMP to last handler (default). JE targets are patched below.
         std::vector<void*> catch_labels(catch_count, nullptr);
         for (uint32_t i = 0; i < catch_count - 1; ++i) {
            emit_cmp(static_cast<int32_t>(i), eax);
            catch_labels[i] = emit_branchcc32(JE);
         }
         void* jmp_default = nullptr;
         if (catch_count > 1) {
            emit_bytes(0xe9);
            jmp_default = emit_branch_target32();
         }

         // Emit each catch handler's dispatch code
         std::vector<void*> clause_branches(catch_count);
         for (uint32_t i = 0; i < catch_count; ++i) {
            if (catch_labels[i]) {
               fix_branch(catch_labels[i], code);
            }
            if (i == catch_count - 1 && jmp_default) {
               fix_branch(jmp_default, code);
            }

            // Pop intervening try_table EH frames between this catch handler
            // and the branch target. try_match_exception already popped the
            // matching try_table's frame; these are OUTER try_tables crossed
            // by the catch clause's branch.
            for (uint32_t li = 0; li < clauses[i].eh_leave_count; ++li) {
               emit_eh_leave();
            }

            // Adjust stack to target operand depth (8 bytes per operand on x86_64)
            if (clauses[i].depth_change > 0) {
               emit_add(clauses[i].depth_change * 8, rsp);
            }

            // Push payload values
            uint32_t tag_payload = 0;
            if (clauses[i].kind == catch_kind::catch_tag || clauses[i].kind == catch_kind::catch_tag_ref) {
               uint32_t tidx = _mod.tags[clauses[i].tag_index].type_index;
               tag_payload = static_cast<uint32_t>(_mod.types[tidx].param_types.size());
            }

            for (uint32_t j = 0; j < tag_payload; ++j) {
               // __psizam_eh_get_payload(ctx, j)
               emit_push(rdi);
               emit_push(rsi);
               emit_mov(j, esi);
               emit_mov(&__psizam_eh_get_payload, rax);
               emit(CALL, rax);
               emit_pop(rsi);
               emit_pop(rdi);
               emit_push(rax);  // push payload onto operand stack
            }

            // For _ref kinds: push exnref
            if (clauses[i].kind == catch_kind::catch_tag_ref || clauses[i].kind == catch_kind::catch_all_ref) {
               emit_push(rdi);
               emit_push(rsi);
               emit_mov(&__psizam_eh_get_exnref, rax);
               emit(CALL, rax);
               emit_pop(rsi);
               emit_pop(rdi);
               emit_push(rax);  // push exnref onto operand stack
            }

            // Forward JMP to catch target (patched by parser via handle_branch_target)
            emit_bytes(0xe9);
            clause_branches[i] = emit_branch_target32();
         }

         // ══════════════════════════════════════════════
         // NORMAL PATH (setjmp returned 0)
         // ══════════════════════════════════════════════
         fix_branch(jz_to_body, code);

         return clause_branches;
      }

      void emit_eh_leave() {
         // __psizam_eh_leave(ctx)
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(&__psizam_eh_leave, rax);
         emit(CALL, rax);
         emit_pop(rsi);
         emit_pop(rdi);
      }

      void emit_throw_ref() {
         // Pop exnref from operand stack
         emit_pop(rax);
         // Null check: exnref == UINT32_MAX means null
         emit_cmp(static_cast<int32_t>(UINT32_MAX), eax);
         void* not_null = emit_branchcc32(JNE);
         // Null exnref → trap
         emit_error_handler(&on_unreachable);
         fix_branch(not_null, code);
         // __psizam_eh_throw_ref(ctx, exnref_idx)
         emit_mov(eax, esi);         // esi = exnref index (arg2)
         emit_mov(r12, rdi);         // rdi = context (arg1, from R12)
         emit_mov(&__psizam_eh_throw_ref, rax);
         emit(CALL, rax);
         // does not return
      }

      void emit_table_init(std::uint32_t x, std::uint32_t table_idx = 0) {
         COUNT_INSTR();
         auto icount = variable_size_instr(25, 43);
         emit_pop(r8);   // n
         emit_pop(rcx);  // src
         emit_pop(rdx);  // dest
         emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         // Pack elem_idx | (table_idx << 16) into esi for init_table
         emit_mov(x | (table_idx << 16), esi);

         emit_mov(&init_table, rax);
         emit(CALL, rax);

         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace();
      }
      void emit_elem_drop(std::uint32_t x) {
         COUNT_INSTR();
         auto icount = variable_size_instr(21, 39);
         emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(x, esi);

         emit_mov(&drop_elem, rax);
         emit(CALL, rax);

         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace();
      }

      void emit_i32_const(uint32_t value) {
         auto start = code;
         if (value == 0) {
            COUNT_INSTR();
            auto icount = fixed_size_instr(3);
            emit_xor(eax, eax);
            emit_push(rax);
         } else {
            COUNT_INSTR();
            auto icount = fixed_size_instr(6);
            emit_mov(value, eax);
            emit_push(rax);
         }
         push_recent_op(start, i32_const_op{value});
      }

      void emit_i64_const(uint64_t value) {
         auto start = code;
         COUNT_INSTR();
         auto icount = fixed_size_instr(11);
         emit_mov(value, rax);
         emit_push(rax);
         push_recent_op(start, i64_const_op{value});
      }

      void emit_f32_const(float value) {
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_mov(std::bit_cast<std::uint32_t>(value), eax);
         emit_push(rax);
      }
      void emit_f64_const(double value) {
         COUNT_INSTR();
         auto icount = fixed_size_instr(11);
         emit_mov(std::bit_cast<std::uint64_t>(value), rax);
         emit_push(rax);
      }

      void emit_i32_eqz() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(9);
         emit_pop(rax);
         emit(XOR_A, ecx, ecx);
         emit(TEST, eax, eax);
         auto start = code;
         emit(SETZ, cl);
         emit_push(rcx);
         push_recent_op(start, condition_op{JZ});
      }

      // i32 relops
      void emit_i32_eq() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(10);
         emit_i32_relop(JE);
      }

      void emit_i32_ne() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(10);
         emit_i32_relop(JNE);
      }

      void emit_i32_lt_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(10);
         emit_i32_relop(JL);
      }

      void emit_i32_lt_u() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(10);
         emit_i32_relop(JB);
      }

      void emit_i32_gt_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(10);
         emit_i32_relop(JG);
      }

      void emit_i32_gt_u() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(10);
         emit_i32_relop(JA);
      }

      void emit_i32_le_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(10);
         emit_i32_relop(JLE);
      }

      void emit_i32_le_u() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(10);
         emit_i32_relop(JBE);
      }

      void emit_i32_ge_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(10);
         emit_i32_relop(JGE);
      }

      void emit_i32_ge_u() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(10);
         emit_i32_relop(JAE);
      }

      void emit_i64_eqz() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(11);
         emit_pop(rax);
         emit(XOR_A, rcx, rcx);
         emit(TEST, rax, rax);
         auto start = code;
         emit_bytes(0x0f, 0x94, 0xc1); // setz %cl
         emit_push(rcx);
         push_recent_op(start, condition_op{JZ});
      }
      // i64 relops
      void emit_i64_eq() {
         COUNT_INSTR();
         emit_i64_relop(JE);
      }

      void emit_i64_ne() {
         COUNT_INSTR();
         emit_i64_relop(JNE);
      }

      void emit_i64_lt_s() {
         COUNT_INSTR();
         emit_i64_relop(JL);
      }

      void emit_i64_lt_u() {
         COUNT_INSTR();
         emit_i64_relop(JB);
      }

      void emit_i64_gt_s() {
         COUNT_INSTR();
         emit_i64_relop(JG);
      }

      void emit_i64_gt_u() {
         COUNT_INSTR();
         emit_i64_relop(JA);
      }

      void emit_i64_le_s() {
         COUNT_INSTR();
         emit_i64_relop(JLE);
      }

      void emit_i64_le_u() {
         COUNT_INSTR();
         emit_i64_relop(JBE);
      }

      void emit_i64_ge_s() {
         COUNT_INSTR();
         emit_i64_relop(JGE);
      }

      void emit_i64_ge_u() {
         COUNT_INSTR();
         emit_i64_relop(JAE);
      }

#ifdef PSIZAM_SOFTFLOAT
      // Make sure that the result doesn't contain any garbage bits in rax
      static uint64_t adapt_result(bool val) {
         return val?1:0;
      }
      static uint64_t adapt_result(float32_t val) {
         uint64_t result = 0;
         std::memcpy(&result, &val, sizeof(float32_t));
         return result;
      }
      static float64_t adapt_result(float64_t val) {
         return val;
      }

      template<auto F>
      static auto adapt_f32_unop(float32_t arg) {
        return ::to_softfloat32(static_cast<decltype(F)>(F)(::from_softfloat32(arg)));
      }
      template<auto F>
      static auto adapt_f32_binop(float32_t lhs, float32_t rhs) {
         return ::to_softfloat32(static_cast<decltype(F)>(F)(::from_softfloat32(lhs), ::from_softfloat32(rhs)));
      }
      template<auto F>
      static auto adapt_f32_cmp(float32_t lhs, float32_t rhs) {
         return adapt_result(static_cast<decltype(F)>(F)(::from_softfloat32(lhs), ::from_softfloat32(rhs)));
      }

      template<auto F>
      static auto adapt_f64_unop(float64_t arg) {
         return ::to_softfloat64(static_cast<decltype(F)>(F)(::from_softfloat64(arg)));
      }
      template<auto F>
      static auto adapt_f64_binop(float64_t lhs, float64_t rhs) {
         return ::to_softfloat64(static_cast<decltype(F)>(F)(::from_softfloat64(lhs), ::from_softfloat64(rhs)));
      }
      template<auto F>
      static auto adapt_f64_cmp(float64_t lhs, float64_t rhs) {
         return adapt_result(static_cast<decltype(F)>(F)(::from_softfloat64(lhs), ::from_softfloat64(rhs)));
      }

      static float32_t to_softfloat(float arg) { return ::to_softfloat32(arg); }
      static float64_t to_softfloat(double arg) { return ::to_softfloat64(arg); }
      template<typename T>
      static T to_softfloat(T arg) { return arg; }
      static float from_softfloat(float32_t arg) { return ::from_softfloat32(arg); }
      static double from_softfloat(float64_t arg) { return ::from_softfloat64(arg); }
      template<typename T>
      static T from_softfloat(T arg) { return arg; }

      template<typename T>
      using softfloat_arg_t = decltype(to_softfloat(T{}));

      template<auto F, typename T>
      static auto adapt_float_convert(softfloat_arg_t<T> arg) {
         auto result = to_softfloat(F(from_softfloat(arg)));
         if constexpr (sizeof(result) == 4 && sizeof(T) == 8) {
            uint64_t buffer = 0;
            std::memcpy(&buffer, &result, sizeof(result));
            return buffer;
         } else {
            return result;
         }
      }

      template<auto F, typename R, typename T>
      static constexpr auto choose_unop(R(*)(T)) {
         if constexpr(sizeof(R) == 4 && sizeof(T) == 8) {
            return static_cast<uint64_t(*)(softfloat_arg_t<T>)>(&adapt_float_convert<F, T>);
         } else {
            return static_cast<softfloat_arg_t<R>(*)(softfloat_arg_t<T>)>(&adapt_float_convert<F, T>);
         }
      }

      // HACK: avoid linking to softfloat if we aren't using it
      // and also avoid passing arguments in floating point registers,
      // since softfloat uses integer registers.
      // NOTE: `choose_fn` is a compile-time type-dispatch factory. It returns
      // different function-pointer types (softfloat adaptor) vs `nullptr`
      // based on PSIZAM_SOFTFLOAT — this MUST remain `if constexpr` because
      // the branches produce incompatible return types. Runtime mode
      // selection happens at the call sites, not here: at runtime we pick
      // whether to *emit* a softfloat call (which consumes this pointer)
      // or emit native FP instructions (which ignore this pointer).
      template<auto F>
      static constexpr auto choose_fn() {
         if constexpr (use_softfloat) {
            if constexpr (std::is_same_v<decltype(F), float(*)(float)>) {
               return &adapt_f32_unop<F>;
            } else if constexpr(std::is_same_v<decltype(F), float(*)(float,float)>) {
               return &adapt_f32_binop<F>;
            } else if constexpr(std::is_same_v<decltype(F), bool(*)(float,float)>) {
               return &adapt_f32_cmp<F>;
            } else if constexpr (std::is_same_v<decltype(F), double(*)(double)>) {
               return &adapt_f64_unop<F>;
            } else if constexpr(std::is_same_v<decltype(F), double(*)(double,double)>) {
               return &adapt_f64_binop<F>;
            } else if constexpr(std::is_same_v<decltype(F), bool(*)(double,double)>) {
               return &adapt_f64_cmp<F>;
            } else {
               return choose_unop<F>(F);
            }
         } else {
            return nullptr;
         }
      }

      template<auto F, typename R, typename... A>
      static R softfloat_trap_fn(A... a) {
         R result;
         longjmp_on_exception([&]() {
            result = F(a...);
         });
         return result;
      }

      template<auto F, typename R, typename... A>
      static constexpr auto make_softfloat_trap_fn(R(*)(A...)) -> R(*)(A...) {
         return softfloat_trap_fn<F, R, A...>;
      }

      template<auto F>
      static constexpr decltype(auto) softfloat_trap() {
         return *make_softfloat_trap_fn<F>(F);
      }

   #define CHOOSE_FN(name) choose_fn<&name>()
#else
      using float32_t = float;
      using float64_t = double;
   #define CHOOSE_FN(name) nullptr
#endif

      // --------------- f32 relops ----------------------
      void emit_f32_eq() {
         auto icount = softfloat_instr(25,45,59);
         emit_f32_relop(0x00, CHOOSE_FN(_psizam_f32_eq), false, false);
      }

      void emit_f32_ne() {
         auto icount = softfloat_instr(24,47,61);
         emit_f32_relop(0x00, CHOOSE_FN(_psizam_f32_eq), false, true);
      }

      void emit_f32_lt() {
         auto icount = softfloat_instr(25,45,59);
         emit_f32_relop(0x01, CHOOSE_FN(_psizam_f32_lt), false, false);
      }

      void emit_f32_gt() {
         auto icount = softfloat_instr(25,45,59);
         emit_f32_relop(0x01, CHOOSE_FN(_psizam_f32_lt), true, false);
      }

      void emit_f32_le() {
         auto icount = softfloat_instr(25,45,59);
         emit_f32_relop(0x02, CHOOSE_FN(_psizam_f32_le), false, false);
      }

      void emit_f32_ge() {
         auto icount = softfloat_instr(25,45,59);
         emit_f32_relop(0x02, CHOOSE_FN(_psizam_f32_le), true, false);
      }

      // --------------- f64 relops ----------------------
      void emit_f64_eq() {
         auto icount = softfloat_instr(25,47,61);
         emit_f64_relop(0x00, CHOOSE_FN(_psizam_f64_eq), false, false);
      }

      void emit_f64_ne() {
         auto icount = softfloat_instr(24,49,63);
         emit_f64_relop(0x00, CHOOSE_FN(_psizam_f64_eq), false, true);
      }

      void emit_f64_lt() {
         auto icount = softfloat_instr(25,47,61);
         emit_f64_relop(0x01, CHOOSE_FN(_psizam_f64_lt), false, false);
      }

      void emit_f64_gt() {
         auto icount = softfloat_instr(25,47,61);
         emit_f64_relop(0x01, CHOOSE_FN(_psizam_f64_lt), true, false);
      }

      void emit_f64_le() {
         auto icount = softfloat_instr(25,47,61);
         emit_f64_relop(0x02, CHOOSE_FN(_psizam_f64_le), false, false);
      }

      void emit_f64_ge() {
         auto icount = softfloat_instr(25,47,61);
         emit_f64_relop(0x02, CHOOSE_FN(_psizam_f64_le), true, false);
      }

      // --------------- i32 unops ----------------------

      bool has_tzcnt_impl() {
#ifdef __x86_64__
         unsigned a, b, c, d;
         return __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & bit_BMI) &&
                __get_cpuid(0x80000001, &a, &b, &c, &d) && (c & bit_LZCNT);
#else
         return false; // conservative fallback: use BSF/BSR path
#endif
      }

      bool has_tzcnt() {
         static bool result = has_tzcnt_impl();
         return result;
      }

      void emit_i32_clz() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(has_tzcnt()?6:18);
         if(!has_tzcnt()) {
            emit_pop(rax);
            emit_mov(-1, ecx);
            emit(BSR, eax, eax);
            emit(CMOVZ, ecx, eax);
            emit_sub(31, eax);
            emit(NEG, eax);
            emit_push(rax);
         } else {
            emit_pop(rax);
            emit(LZCNT, eax, eax);
            emit_push(rax);
         }
      }

      void emit_i32_ctz() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(has_tzcnt()?6:13);
         if(!has_tzcnt()) {
            emit_pop(rax);
            emit_mov(32, ecx);
            emit(BSF, eax, eax);
            emit(CMOVZ, ecx, eax);
            emit_push(rax);
         } else {
            emit_pop(rax);
            emit(TZCNT, eax, eax);
            emit_push(rax);
         }
      }

      void emit_i32_popcnt() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_pop(rax);
         emit(POPCNT, eax);
         emit_push(rax);
      }

      // --------------- i32 binops ----------------------

      void emit_i32_add() {
         if (auto local = try_pop_recent_op<get_local_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(ADD_A, local->expr, eax);
            emit_push(rax);
            return;
         }
         if (auto constant = try_pop_recent_op<i32_const_op>()) {
            auto value = constant->value;
            COUNT_INSTR();
            emit_pop(rax);
            emit_add(value, eax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         emit_pop(rax);
         emit_pop(rcx);
         emit_add(ecx, eax);
         emit_push(rax);
      }
      void emit_i32_sub() {
         if (auto c = try_pop_recent_op<i32_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit_sub(c->value, eax);
            emit_push(rax);
            return;
         }
         if (auto local = try_pop_recent_op<get_local_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(SUB_A, local->expr, eax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         emit_pop(rcx);
         emit_pop(rax);
         emit_sub(ecx, eax);
         emit_push(rax);
      }
      void emit_i32_mul() {
         if (auto local = try_pop_recent_op<get_local_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(IMUL, local->expr, eax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_pop(rax);
         emit_pop(rcx);
         emit(IMUL, ecx, eax);
         emit_push(rax);
      }
      void emit_i32_div_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_pop(rcx);
         emit_pop(rax);
         emit(CDQ);
         emit(IDIV, ecx);
         emit_push(rax);
      }
      void emit_i32_div_u() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(7);
         emit_pop(rcx);
         emit_pop(rax);
         emit_xor(edx, edx);
         emit(DIV, ecx);
         emit_push(rax);
      }
      void emit_i32_rem_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(15);
         emit_pop(rcx);
         emit_pop(rax);
         emit_cmp(-1, ecx);
         void* minus1 = emit_branch8(JE);
         emit(CDQ);
         emit(IDIV, ecx);
         void* end = emit_branch8(JMP_8);
         fix_branch8(minus1, code);
         emit_xor(edx, edx);
         fix_branch8(end, code);
         emit_push(rdx);
      }
      void emit_i32_rem_u() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(7);
         emit_pop(rcx);
         emit_pop(rax);
         emit_xor(edx, edx);
         emit(DIV, ecx);
         emit_push(rdx);
      }
      void emit_i32_and() {
         if (auto local = try_pop_recent_op<get_local_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(AND_A, local->expr, eax);
            emit_push(rax);
            return;
         }
         if (auto c = try_pop_recent_op<i32_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit_and(c->value, eax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         emit_pop(rax);
         emit_pop(rcx);
         emit(AND_A, ecx, eax);
         emit_push(rax);
      }
      void emit_i32_or() {
         if (auto local = try_pop_recent_op<get_local_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(OR_A, local->expr, eax);
            emit_push(rax);
            return;
         }
         if (auto c = try_pop_recent_op<i32_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit_or(c->value, eax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         emit_pop(rax);
         emit_pop(rcx);
         emit(OR_A, ecx, eax);
         emit_push(rax);
      }
      void emit_i32_xor() {
         if (auto c = try_pop_recent_op<get_local_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(XOR_A, c->expr, eax);
            emit_push(rax);
            return;
         }
         if (auto c = try_pop_recent_op<i32_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            if (c->value == 0xffffffffu) {
               emit(NOT, eax);
            } else {
               emit_xor(c->value, eax);
            }
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         emit_pop(rax);
         emit_pop(rcx);
         emit(XOR_A, ecx, eax);
         emit_push(rax);
      }
      void emit_i32_shl() {
         if (auto c = try_pop_recent_op<i32_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(SHL_imm8, static_cast<imm8>(c->value & 0x1f), eax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         emit_pop(rcx);
         emit_pop(rax);
         emit(SHL_cl, eax);
         emit_push(rax);
      }
      void emit_i32_shr_s() {
         if (auto c = try_pop_recent_op<i32_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(SAR_imm8, static_cast<imm8>(c->value & 0x1f), eax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         emit_pop(rcx);
         emit_pop(rax);
         emit(SAR_cl, eax);
         emit_push(rax);
      }
      void emit_i32_shr_u() {
         if (auto c = try_pop_recent_op<i32_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(SHR_imm8, static_cast<imm8>(c->value & 0x1f), eax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         emit_pop(rcx);
         emit_pop(rax);
         emit(SHR_cl, eax);
         emit_push(rax);
      }
      void emit_i32_rotl() {
         if (auto c = try_pop_recent_op<i32_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(ROL_imm8, static_cast<imm8>(c->value & 0x1f), eax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         emit_pop(rcx);
         emit_pop(rax);
         emit(ROL_cl, eax);
         emit_push(rax);
      }
      void emit_i32_rotr() {
         if (auto c = try_pop_recent_op<i32_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(ROR_imm8, static_cast<imm8>(c->value & 0x1f), eax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(5);
         emit_pop(rcx);
         emit_pop(rax);
         emit(ROR_cl, eax);
         emit_push(rax);
      }

      // --------------- i64 unops ----------------------

      void emit_i64_clz() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(has_tzcnt()?7:24);
         if(!has_tzcnt()) {
            // pop %rax
            emit_bytes(0x58);
            // mov $-1, %ecx
            emit_bytes(0x48, 0xc7, 0xc1, 0xff, 0xff, 0xff, 0xff);
            // bsr %eax, %eax
            emit_bytes(0x48, 0x0f, 0xbd, 0xc0);
            // cmovz %ecx, %eax
            emit_bytes(0x48, 0x0f, 0x44, 0xc1);
            // sub $63, %eax
            emit_bytes(0x48, 0x83, 0xe8, 0x3f);
            // neg %eax
            emit_bytes(0x48, 0xf7, 0xd8);
            // push %rax
            emit_bytes(0x50);
         } else {
            // popq %rax
            emit_bytes(0x58);
            // lzcntq %eax, %eax
            emit_bytes(0xf3, 0x48, 0x0f, 0xbd, 0xc0);
            // pushq %rax
            emit_bytes(0x50);
         }
      }

      void emit_i64_ctz() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(has_tzcnt()?7:17);
         if(!has_tzcnt()) {
            // pop %rax
            emit_bytes(0x58);
            // mov $64, %ecx
            emit_bytes(0x48, 0xc7, 0xc1, 0x40, 0x00, 0x00, 0x00);
            // bsf %eax, %eax
            emit_bytes(0x48, 0x0f, 0xbc, 0xc0);
            // cmovz %ecx, %eax
            emit_bytes(0x48, 0x0f, 0x44, 0xc1);
            // push %rax
            emit_bytes(0x50);
         } else {
            // popq %rax
            emit_bytes(0x58);
            // tzcntq %eax, %eax
            emit_bytes(0xf3, 0x48, 0x0f, 0xbc, 0xc0);
            // pushq %rax
            emit_bytes(0x50);
         }
      }

      void emit_i64_popcnt() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(7);
         // popq %rax
         emit_bytes(0x58);
         // popcntq %rax, %rax
         emit_bytes(0xf3, 0x48, 0x0f, 0xb8, 0xc0);
         // pushq %rax
         emit_bytes(0x50);
      }

      // --------------- i64 binops ----------------------

      void emit_i64_add() {
         if (auto local = try_pop_recent_op<get_local_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(ADD_A, local->expr, rax);
            emit_push(rax);
            return;
         }
         if (auto c = try_pop_recent_op<i64_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            int64_t sv = static_cast<int64_t>(c->value);
            if (sv >= INT32_MIN && sv <= INT32_MAX) {
               emit_add(static_cast<int32_t>(sv), rax);
            } else {
               emit_mov(c->value, rcx);
               emit_add(rcx, rax);
            }
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_pop(rax);
         emit_pop(rcx);
         emit_add(rcx, rax);
         emit_push(rax);
      }
      void emit_i64_sub() {
         if (auto c = try_pop_recent_op<i64_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            int64_t sv = static_cast<int64_t>(c->value);
            if (sv >= INT32_MIN && sv <= INT32_MAX) {
               emit_sub(static_cast<int32_t>(sv), rax);
            } else {
               emit_mov(c->value, rcx);
               emit_sub(rcx, rax);
            }
            emit_push(rax);
            return;
         }
         if (auto local = try_pop_recent_op<get_local_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(SUB_A, local->expr, rax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_i64_binop(0x48, 0x29, 0xc8, 0x50);
      }
      void emit_i64_mul() {
         if (auto local = try_pop_recent_op<get_local_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(IMUL, local->expr, rax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(7);
         emit_pop(rax);
         emit_pop(rcx);
         emit(IMUL, rcx, rax);
         emit_push(rax);
      }
      // cdq; idiv %rcx; pushq %rax
      void emit_i64_div_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(8);
         emit_i64_binop(0x48, 0x99, 0x48, 0xf7, 0xf9, 0x50);
      }
      void emit_i64_div_u() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(9);
         emit_i64_binop(0x48, 0x31, 0xd2, 0x48, 0xf7, 0xf1, 0x50);
      }
      void emit_i64_rem_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(25);
         // pop %rcx
         emit_bytes(0x59);
         // pop %rax
         emit_bytes(0x58);
         // cmp $-1, %rcx
         emit_bytes(0x48, 0x83, 0xf9, 0xff);
         // je MINUS1
         emit_bytes(0x0f, 0x84);
         void* minus1 = emit_branch_target32();
         // cqo
         emit_bytes(0x48, 0x99);
         // idiv %rcx
         emit_bytes(0x48, 0xf7, 0xf9);
         // jmp END
         emit_bytes(0xe9);
         void* end = emit_branch_target32();
         // MINUS1:
         fix_branch(minus1, code);
         // xor %edx, %edx
         emit_bytes(0x31, 0xd2);
         // END:
         fix_branch(end, code);
         // push %rdx
         emit_bytes(0x52);
      }
      void emit_i64_rem_u() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(9);
         emit_i64_binop(0x48, 0x31, 0xd2, 0x48, 0xf7, 0xf1, 0x52);
      }
      void emit_i64_and() {
         if (auto local = try_pop_recent_op<get_local_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(AND_A, local->expr, rax);
            emit_push(rax);
            return;
         }
         if (auto c = try_pop_recent_op<i64_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            int64_t sv = static_cast<int64_t>(c->value);
            if (sv >= INT32_MIN && sv <= INT32_MAX) {
               emit_and(static_cast<int32_t>(sv), rax);
            } else {
               emit_mov(c->value, rcx);
               emit(AND_A, rcx, rax);
            }
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_i64_binop(0x48, 0x21, 0xc8, 0x50);
      }
      void emit_i64_or() {
         if (auto local = try_pop_recent_op<get_local_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(OR_A, local->expr, rax);
            emit_push(rax);
            return;
         }
         if (auto c = try_pop_recent_op<i64_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            int64_t sv = static_cast<int64_t>(c->value);
            if (sv >= INT32_MIN && sv <= INT32_MAX) {
               emit_or(static_cast<int32_t>(sv), rax);
            } else {
               emit_mov(c->value, rcx);
               emit(OR_A, rcx, rax);
            }
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_i64_binop(0x48, 0x09, 0xc8, 0x50);
      }
      void emit_i64_xor() {
         if (auto local = try_pop_recent_op<get_local_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(XOR_A, local->expr, rax);
            emit_push(rax);
            return;
         }
         if (auto c = try_pop_recent_op<i64_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            int64_t sv = static_cast<int64_t>(c->value);
            if (sv >= INT32_MIN && sv <= INT32_MAX) {
               emit_xor(static_cast<int32_t>(sv), rax);
            } else {
               emit_mov(c->value, rcx);
               emit(XOR_A, rcx, rax);
            }
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_i64_binop(0x48, 0x31, 0xc8, 0x50);
      }
      void emit_i64_shl() {
         if (auto c = try_pop_recent_op<i64_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(SHL_imm8, static_cast<imm8>(c->value & 0x3f), rax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_pop(rcx);
         emit_pop(rax);
         emit(SHL_cl, rax);
         emit_push(rax);
      }
      void emit_i64_shr_s() {
         if (auto c = try_pop_recent_op<i64_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(SAR_imm8, static_cast<imm8>(c->value & 0x3f), rax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_pop(rcx);
         emit_pop(rax);
         emit(SAR_cl, rax);
         emit_push(rax);
      }
      void emit_i64_shr_u() {
         if (auto c = try_pop_recent_op<i64_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(SHR_imm8, static_cast<imm8>(c->value & 0x3f), rax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_pop(rcx);
         emit_pop(rax);
         emit(SHR_cl, rax);
         emit_push(rax);
      }
      void emit_i64_rotl() {
         if (auto c = try_pop_recent_op<i64_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(ROL_imm8, static_cast<imm8>(c->value & 0x3f), rax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_i64_binop(0x48, 0xd3, 0xc0, 0x50);
      }
      void emit_i64_rotr() {
         if (auto c = try_pop_recent_op<i64_const_op>()) {
            COUNT_INSTR();
            emit_pop(rax);
            emit(ROR_imm8, static_cast<imm8>(c->value & 0x3f), rax);
            emit_push(rax);
            return;
         }
         COUNT_INSTR();
         auto icount = fixed_size_instr(6);
         emit_i64_binop(0x48, 0xd3, 0xc8, 0x50);
      }

      // --------------- f32 unops ----------------------

      void emit_f32_abs() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(7);
         // popq %rax; 
         emit_bytes(0x58);
         // andl 0x7fffffff, %eax
         emit_bytes(0x25);
         emit_operand32(0x7fffffff);
         // pushq %rax
         emit_bytes(0x50);
      }

      void emit_f32_neg() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(7);
         // popq %rax
         emit_bytes(0x58);
         // xorl 0x80000000, %eax
         emit_bytes(0x35);
         emit_operand32(0x80000000);
         // pushq %rax
         emit_bytes(0x50);
      }

      void emit_f32_ceil() {
         COUNT_INSTR();
         auto icount = softfloat_instr(12, 36, 54);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_f32_ceil<true>));
         }
         // roundss 0b1010, (%rsp), %xmm0
         emit_bytes(0x66, 0x0f, 0x3a, 0x0a, 0x04, 0x24, 0x0a);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
      }

      void emit_f32_floor() {
         COUNT_INSTR();
         auto icount = softfloat_instr(12, 36, 54);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_f32_floor<true>));
         }
         // roundss 0b1001, (%rsp), %xmm0
         emit_bytes(0x66, 0x0f, 0x3a, 0x0a, 0x04, 0x24, 0x09);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
      }

      void emit_f32_trunc() {
         COUNT_INSTR();
         auto icount = softfloat_instr(12, 36, 54);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_f32_trunc<true>));
         }
         // roundss 0b1011, (%rsp), %xmm0
         emit_bytes(0x66, 0x0f, 0x3a, 0x0a, 0x04, 0x24, 0x0b);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
      }

      void emit_f32_nearest() {
         COUNT_INSTR();
         auto icount = softfloat_instr(12, 36, 54);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_f32_nearest<true>));
         }
         // roundss 0b1000, (%rsp), %xmm0
         emit_bytes(0x66, 0x0f, 0x3a, 0x0a, 0x04, 0x24, 0x08);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
      }

      void emit_f32_sqrt() {
         COUNT_INSTR();
         auto icount = softfloat_instr(10, 36, 54);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_f32_sqrt));
         }
         // sqrtss (%rsp), %xmm0
         emit_bytes(0xf3, 0x0f, 0x51, 0x04, 0x24);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
      }

      // --------------- f32 binops ----------------------

      void emit_f32_add() {
         auto icount = softfloat_instr(21, 44, 58);
         emit_f32_binop(0x58, CHOOSE_FN(_psizam_f32_add));
      }
      void emit_f32_sub() {
         auto icount = softfloat_instr(21, 44, 58);
         emit_f32_binop(0x5c, CHOOSE_FN(_psizam_f32_sub));
      }
      void emit_f32_mul() {
         auto icount = softfloat_instr(21, 44, 58);
         emit_f32_binop(0x59, CHOOSE_FN(_psizam_f32_mul));
      }
      void emit_f32_div() {
         auto icount = softfloat_instr(21, 44, 58);
         emit_f32_binop(0x5e, CHOOSE_FN(_psizam_f32_div));
      }
      void emit_f32_min() {
         COUNT_INSTR();
         auto icount = softfloat_instr(47, 44, 58);
        if (_fp != fp_mode::fast) {
           emit_f32_binop_softfloat(CHOOSE_FN(_psizam_f32_min<true>));
           return;
        }
        // mov (%rsp), %eax
        emit_bytes(0x8b, 0x04, 0x24);
        // test %eax, %eax
        emit_bytes(0x85, 0xc0);
        // je ZERO
        emit_bytes(0x0f, 0x84);
        void* zero = emit_branch_target32();
        // movss 8(%rsp), %xmm0
        emit_bytes(0xf3, 0x0f, 0x10, 0x44, 0x24, 0x08);
        // minss (%rsp), %xmm0
        emit_bytes(0xf3, 0x0f, 0x5d, 0x04, 0x24);
        // jmp DONE
        emit_bytes(0xe9);
        void* done = emit_branch_target32();
        // ZERO:
        fix_branch(zero, code);
        // movss (%rsp), %xmm0
        emit_bytes(0xf3, 0x0f, 0x10, 0x04, 0x24);
        // minss 8(%rsp), %xmm0
        emit_bytes(0xf3, 0x0f, 0x5d, 0x44, 0x24, 0x08);
        // DONE:
        fix_branch(done, code);
        // add $8, %rsp
        emit_bytes(0x48, 0x83, 0xc4, 0x08);
        // movss %xmm0, (%rsp)
        emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
      }
      void emit_f32_max() {
         COUNT_INSTR();
         auto icount = softfloat_instr(47, 44, 58);
        if (_fp != fp_mode::fast) {
           emit_f32_binop_softfloat(CHOOSE_FN(_psizam_f32_max<true>));
           return;
        }
        // mov (%rsp), %eax
        emit_bytes(0x8b, 0x04, 0x24);
        // test %eax, %eax
        emit_bytes(0x85, 0xc0);
        // je ZERO
        emit_bytes(0x0f, 0x84);
        void* zero = emit_branch_target32();
        // movss (%rsp), %xmm0
        emit_bytes(0xf3, 0x0f, 0x10, 0x04, 0x24);
        // maxss 8(%rsp), %xmm0
        emit_bytes(0xf3, 0x0f, 0x5f, 0x44, 0x24, 0x08);
        // jmp DONE
        emit_bytes(0xe9);
        void* done = emit_branch_target32();
        // ZERO:
        fix_branch(zero, code);
        // movss 8(%rsp), %xmm0
        emit_bytes(0xf3, 0x0f, 0x10, 0x44, 0x24, 0x08);
        // maxss (%rsp), %xmm0
        emit_bytes(0xf3, 0x0f, 0x5f, 0x04, 0x24);
        // DONE:
        fix_branch(done, code);
        // add $8, %rsp
        emit_bytes(0x48, 0x83, 0xc4, 0x08);
        // movss %xmm0, (%rsp)
        emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
      }

      void emit_f32_copysign() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(16);
         // popq %rax; 
         emit_bytes(0x58);
         // andl 0x80000000, %eax
         emit_bytes(0x25);
         emit_operand32(0x80000000);
         // popq %rcx
         emit_bytes(0x59);
         // andl 0x7fffffff, %ecx
         emit_bytes(0x81, 0xe1);
         emit_operand32(0x7fffffff);
         // orl %ecx, %eax
         emit_bytes(0x09, 0xc8);
         // pushq %rax
         emit_bytes(0x50);
      }
      
      // --------------- f64 unops ----------------------

      void emit_f64_abs() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(15);
         // popq %rcx; 
         emit_bytes(0x59);
         // movabsq $0x7fffffffffffffff, %rax
         emit_bytes(0x48, 0xb8);
         emit_operand64(0x7fffffffffffffffull);
         // andq %rcx, %rax
         emit_bytes(0x48, 0x21, 0xc8);
         // pushq %rax
         emit_bytes(0x50);
      }

      void emit_f64_neg() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(15);
         // popq %rcx; 
         emit_bytes(0x59);
         // movabsq $0x8000000000000000, %rax
         emit_bytes(0x48, 0xb8);
         emit_operand64(0x8000000000000000ull);
         // xorq %rcx, %rax
         emit_bytes(0x48, 0x31, 0xc8);
         // pushq %rax
         emit_bytes(0x50);
      }

      void emit_f64_ceil() {
         COUNT_INSTR();
         auto icount = softfloat_instr(12, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_f64_ceil<true>));
         }
         // roundsd 0b1010, (%rsp), %xmm0
         emit_bytes(0x66, 0x0f, 0x3a, 0x0b, 0x04, 0x24, 0x0a);
         // movsd %xmm0, (%rsp)
         emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }

      void emit_f64_floor() {
         COUNT_INSTR();
         auto icount = softfloat_instr(12, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_f64_floor<true>));
         }
         // roundsd 0b1001, (%rsp), %xmm0
         emit_bytes(0x66, 0x0f, 0x3a, 0x0b, 0x04, 0x24, 0x09);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }

      void emit_f64_trunc() {
         COUNT_INSTR();
         auto icount = softfloat_instr(12, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_f64_trunc<true>));
         }
         // roundsd 0b1011, (%rsp), %xmm0
         emit_bytes(0x66, 0x0f, 0x3a, 0x0b, 0x04, 0x24, 0x0b);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }

      void emit_f64_nearest() {
         COUNT_INSTR();
         auto icount = softfloat_instr(12, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_f64_nearest<true>));
         }
         // roundsd 0b1000, (%rsp), %xmm0
         emit_bytes(0x66, 0x0f, 0x3a, 0x0b, 0x04, 0x24, 0x08);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }

      void emit_f64_sqrt() {
         COUNT_INSTR();
         auto icount = softfloat_instr(10, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_f64_sqrt));
         }
         // sqrtss (%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x51, 0x04, 0x24);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }

      // --------------- f64 binops ----------------------

      void emit_f64_add() {
         COUNT_INSTR();
         auto icount = softfloat_instr(21, 47, 61);
         emit_f64_binop(0x58, CHOOSE_FN(_psizam_f64_add));
      }
      void emit_f64_sub() {
         COUNT_INSTR();
         auto icount = softfloat_instr(21, 47, 61);
         emit_f64_binop(0x5c, CHOOSE_FN(_psizam_f64_sub));
      }
      void emit_f64_mul() {
         COUNT_INSTR();
         auto icount = softfloat_instr(21, 47, 61);
         emit_f64_binop(0x59, CHOOSE_FN(_psizam_f64_mul));
      }
      void emit_f64_div() {
         COUNT_INSTR();
         auto icount = softfloat_instr(21, 47, 61);
         emit_f64_binop(0x5e, CHOOSE_FN(_psizam_f64_div));
      }
      void emit_f64_min() {
         COUNT_INSTR();
         auto icount = softfloat_instr(49, 47, 61);
         if (_fp != fp_mode::fast) {
            emit_f64_binop_softfloat(CHOOSE_FN(_psizam_f64_min<true>));
            return;
         }
         // mov (%rsp), %rax
         emit_bytes(0x48, 0x8b, 0x04, 0x24);
         // test %rax, %rax
         emit_bytes(0x48, 0x85, 0xc0);
         // je ZERO
         emit_bytes(0x0f, 0x84);
         void* zero = emit_branch_target32();
         // movsd 8(%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x10, 0x44, 0x24, 0x08);
         // minsd (%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x5d, 0x04, 0x24);
         // jmp DONE
         emit_bytes(0xe9);
         void* done = emit_branch_target32();
         // ZERO:
         fix_branch(zero, code);
         // movsd (%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x10, 0x04, 0x24);
         // minsd 8(%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x5d, 0x44, 0x24, 0x08);
         // DONE:
         fix_branch(done, code);
         // add $8, %rsp
         emit_bytes(0x48, 0x83, 0xc4, 0x08);
         // movsd %xmm0, (%rsp)
         emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }
      void emit_f64_max() {
         COUNT_INSTR();
         auto icount = softfloat_instr(49, 47, 61);
         if (_fp != fp_mode::fast) {
            emit_f64_binop_softfloat(CHOOSE_FN(_psizam_f64_max<true>));
            return;
         }
         // mov (%rsp), %rax
         emit_bytes(0x48, 0x8b, 0x04, 0x24);
         // test %rax, %rax
         emit_bytes(0x48, 0x85, 0xc0);
         // je ZERO
         emit_bytes(0x0f, 0x84);
         void* zero = emit_branch_target32();
         // maxsd (%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x10, 0x04, 0x24);
         // maxsd 8(%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x5f, 0x44, 0x24, 0x08);
         // jmp DONE
         emit_bytes(0xe9);
         void* done = emit_branch_target32();
         // ZERO:
         fix_branch(zero, code);
         // movsd 8(%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x10, 0x44, 0x24, 0x08);
         // maxsd (%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x5f, 0x04, 0x24);
         // DONE:
         fix_branch(done, code);
         // add $8, %rsp
         emit_bytes(0x48, 0x83, 0xc4, 0x08);
         // movsd %xmm0, (%rsp)
         emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }

      void emit_f64_copysign() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(25);
         // popq %rcx; 
         emit_bytes(0x59);
         // movabsq 0x8000000000000000, %rax
         emit_bytes(0x48, 0xb8);
         emit_operand64(0x8000000000000000ull);
         // andq %rax, %rcx
         emit_bytes(0x48, 0x21, 0xc1);
         // popq %rdx
         emit_bytes(0x5a);
         // notq %rax
         emit_bytes(0x48, 0xf7, 0xd0);
         // andq %rdx, %rax
         emit_bytes(0x48, 0x21, 0xd0);
         // orq %rcx, %rax
         emit_bytes(0x48, 0x09, 0xc8);
         // pushq %rax
         emit_bytes(0x50);
      }

      // --------------- conversions --------------------


      void emit_i32_wrap_i64() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(4);
         emit_pop(rax);
         emit_mov(eax, eax);
         emit_push(rax);
      }

      void emit_i32_trunc_s_f32() {
         COUNT_INSTR();
         auto icount = softfloat_instr(33, 36, 54);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(softfloat_trap<&_psizam_f32_trunc_i32s>()));
         }
         // cvttss2si 8(%rsp), %eax
         emit_f2i(0xf3, 0x0f, 0x2c, 0x44, 0x24, 0x08);
         // mov %eax, (%rsp)
         emit_bytes(0x89, 0x04 ,0x24);
      }

      void emit_i32_trunc_u_f32() {
         COUNT_INSTR();
         auto icount = softfloat_instr(46, 36, 54);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(softfloat_trap<&_psizam_f32_trunc_i32u>()));
         }
         // cvttss2si 8(%rsp), %rax
         emit_f2i(0xf3, 0x48, 0x0f, 0x2c, 0x44, 0x24, 0x08);
         // mov %eax, (%rsp)
         emit_bytes(0x89, 0x04 ,0x24);
         // shr $32, %rax
         emit_bytes(0x48, 0xc1, 0xe8, 0x20);
         // test %eax, %eax
         emit_bytes(0x85, 0xc0);
         // jnz FP_ERROR_HANDLER
         emit_bytes(0x0f, 0x85);
         fix_branch(emit_branch_target32(), fpe_handler);
      }
      void emit_i32_trunc_s_f64() {
         COUNT_INSTR();
         auto icount = softfloat_instr(34, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(softfloat_trap<&_psizam_f64_trunc_i32s<true>>()));
         }
         // cvttsd2si 8(%rsp), %eax
         emit_f2i(0xf2, 0x0f, 0x2c, 0x44, 0x24, 0x08);
         // movq %rax, (%rsp)
         emit_bytes(0x48, 0x89, 0x04 ,0x24);
      }

      void emit_i32_trunc_u_f64() {
         COUNT_INSTR();
         auto icount = softfloat_instr(47, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(softfloat_trap<&_psizam_f64_trunc_i32u>()));
         }
         // cvttsd2si 8(%rsp), %rax
         emit_f2i(0xf2, 0x48, 0x0f, 0x2c, 0x44, 0x24, 0x08);
         // movq %rax, (%rsp)
         emit_bytes(0x48, 0x89, 0x04 ,0x24);
         // shr $32, %rax
         emit_bytes(0x48, 0xc1, 0xe8, 0x20);
         // test %eax, %eax
         emit_bytes(0x85, 0xc0);
         // jnz FP_ERROR_HANDLER
         emit_bytes(0x0f, 0x85);
         fix_branch(emit_branch_target32(), fpe_handler);
      }

      void emit_i32_trunc_sat_f32_s() {
         COUNT_INSTR();
         emit_softfloat_unop(CHOOSE_FN(_psizam_i32_trunc_sat_f32_s));
      }

      void emit_i32_trunc_sat_f32_u() {
         COUNT_INSTR();
         emit_softfloat_unop(CHOOSE_FN(_psizam_i32_trunc_sat_f32_u));
      }

      void emit_i32_trunc_sat_f64_s() {
         COUNT_INSTR();
         emit_softfloat_unop(CHOOSE_FN(_psizam_i32_trunc_sat_f64_s));
      }

      void emit_i32_trunc_sat_f64_u() {
         COUNT_INSTR();
         emit_softfloat_unop(CHOOSE_FN(_psizam_i32_trunc_sat_f64_u));
      }

      void emit_i32_extend8_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(7);
         emit(MOVSXB, *rsp, eax);
         emit_mov(eax, *rsp);
      }

      void emit_i32_extend16_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(7);
         emit(MOVSXW, *rsp, eax);
         emit_mov(eax, *rsp);
      }

      void emit_i64_extend_s_i32() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(8);
         // movslq (%rsp), %rax
         emit_bytes(0x48, 0x63, 0x04, 0x24);
         // mov %rax, (%rsp)
         emit_bytes(0x48, 0x89, 0x04, 0x24);
      }

      void emit_i64_extend_u_i32() { /* Nothing to do */ }

      void emit_i64_extend8_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(9);
         emit(MOVSXB, *rsp, rax);
         emit_mov(rax, *rsp);
      }

      void emit_i64_extend16_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(9);
         emit(MOVSXW, *rsp, rax);
         emit_mov(rax, *rsp);
      }

      void emit_i64_extend32_s() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(8);
         emit(MOVSXD, *rsp, rax);
         emit_mov(rax, *rsp);
      }

      void emit_i64_trunc_s_f32() {
         COUNT_INSTR();
         auto icount = softfloat_instr(35, 37, 55);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(softfloat_trap<&_psizam_f32_trunc_i64s>()));
         }
         // cvttss2si (%rsp), %rax
         emit_f2i(0xf3, 0x48, 0x0f, 0x2c, 0x44, 0x24, 0x08);
         // mov %rax, (%rsp)
         emit_bytes(0x48, 0x89, 0x04 ,0x24);
      }
      void emit_i64_trunc_u_f32() {
         COUNT_INSTR();
         auto icount = softfloat_instr(101, 37, 55);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(softfloat_trap<&_psizam_f32_trunc_i64u>()));
         }
         // mov $0x5f000000, %eax
         emit_bytes(0xb8);
         emit_operand32(0x5f000000);
         // movss (%rsp), %xmm0
         emit_bytes(0xf3, 0x0f, 0x10, 0x04, 0x24);
         // mov %eax, (%rsp)
         emit_bytes(0x89, 0x04, 0x24);
         // movss (%rsp), %xmm1
         emit_bytes(0xf3, 0x0f, 0x10, 0x0c, 0x24);
         // movaps %xmm0, %xmm2
         emit_bytes(0x0f, 0x28, 0xd0);
         // subss %xmm1, %xmm2
         emit_bytes(0xf3, 0x0f, 0x5c, 0xd1);
         // cvttss2siq %xmm2, %rax
         emit_f2i(0xf3, 0x48, 0x0f, 0x2c, 0xc2);
         // movabsq $0x8000000000000000, %rcx
         emit_bytes(0x48, 0xb9);
         emit_operand64(0x8000000000000000);
         // xorq %rax, %rcx
         emit_bytes(0x48, 0x31, 0xc1);
         // cvttss2siq %xmm0, %rax
         emit_bytes(0xf3, 0x48, 0x0f, 0x2c, 0xc0);
         // xor %rdx, %rdx
         emit_bytes(0x48, 0x31, 0xd2);
         // ucomiss %xmm0, %xmm1
         emit_bytes(0x0f, 0x2e, 0xc8);
         // cmovaq %rax, %rdx
         emit_bytes(0x48, 0x0f, 0x47, 0xd0);
         // cmovbeq %rcx, %rax
         emit_bytes(0x48, 0x0f, 0x46, 0xc1);
         // mov %rax, (%rsp)
         emit_bytes(0x48, 0x89, 0x04, 0x24);
         // bt $63, %rdx
         emit_bytes(0x48, 0x0f, 0xba, 0xe2, 0x3f);
         // jc FP_ERROR_HANDLER
         emit_bytes(0x0f, 0x82);
         fix_branch(emit_branch_target32(), fpe_handler);
      }
      void emit_i64_trunc_s_f64() {
         COUNT_INSTR();
         auto icount = softfloat_instr(35, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(softfloat_trap<&_psizam_f64_trunc_i64s>()));
         }
         // cvttsd2si (%rsp), %rax
         emit_f2i(0xf2, 0x48, 0x0f, 0x2c, 0x44, 0x24, 0x08);
         // mov %rax, (%rsp)
         emit_bytes(0x48, 0x89, 0x04 ,0x24);
      }
      void emit_i64_trunc_u_f64() {
         COUNT_INSTR();
         auto icount = softfloat_instr(109, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(softfloat_trap<&_psizam_f64_trunc_i64u>()));
         }
         // movabsq $0x43e0000000000000, %rax
         emit_bytes(0x48, 0xb8);
         emit_operand64(0x43e0000000000000);
         // movsd (%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x10, 0x04, 0x24);
         // movq %rax, (%rsp)
         emit_bytes(0x48, 0x89, 0x04, 0x24);
         // movsd (%rsp), %xmm1
         emit_bytes(0xf2, 0x0f, 0x10, 0x0c, 0x24);
         // movapd %xmm0, %xmm2
         emit_bytes(0x66, 0x0f, 0x28, 0xd0);
         // subsd %xmm1, %xmm2
         emit_bytes(0xf2, 0x0f, 0x5c, 0xd1);
         // cvttsd2siq %xmm2, %rax
         emit_f2i(0xf2, 0x48, 0x0f, 0x2c, 0xc2);
         // movabsq $0x8000000000000000, %rcx
         emit_bytes(0x48, 0xb9);
         emit_operand64(0x8000000000000000);
         // xorq %rax, %rcx
         emit_bytes(0x48, 0x31, 0xc1);
         // cvttsd2siq %xmm0, %rax
         emit_bytes(0xf2, 0x48, 0x0f, 0x2c, 0xc0);
         // xor %rdx, %rdx
         emit_bytes(0x48, 0x31, 0xd2);
         // ucomisd %xmm0, %xmm1
         emit_bytes(0x66, 0x0f, 0x2e, 0xc8);
         // cmovaq %rax, %rdx
         emit_bytes(0x48, 0x0f, 0x47, 0xd0);
         // cmovbeq %rcx, %rax
         emit_bytes(0x48, 0x0f, 0x46, 0xc1);
         // mov %rax, (%rsp)
         emit_bytes(0x48, 0x89, 0x04, 0x24);
         // bt $63, %rdx
         emit_bytes(0x48, 0x0f, 0xba, 0xe2, 0x3f);
         // jc FP_ERROR_HANDLER
         emit_bytes(0x0f, 0x82);
         fix_branch(emit_branch_target32(), fpe_handler);
      }

      void emit_i64_trunc_sat_f32_s() {
         COUNT_INSTR();
         emit_softfloat_unop(CHOOSE_FN(_psizam_i64_trunc_sat_f32_s));
      }

      void emit_i64_trunc_sat_f32_u() {
         COUNT_INSTR();
         emit_softfloat_unop(CHOOSE_FN(_psizam_i64_trunc_sat_f32_u));
      }

      void emit_i64_trunc_sat_f64_s() {
         COUNT_INSTR();
         emit_softfloat_unop(CHOOSE_FN(_psizam_i64_trunc_sat_f64_s));
      }

      void emit_i64_trunc_sat_f64_u() {
         COUNT_INSTR();
         emit_softfloat_unop(CHOOSE_FN(_psizam_i64_trunc_sat_f64_u));
      }

      void emit_f32_convert_s_i32() {
         COUNT_INSTR();
         auto icount = softfloat_instr(10, 36, 54);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_i32_to_f32));
         }
         // cvtsi2ssl (%rsp), %xmm0
         emit_bytes(0xf3, 0x0f, 0x2a, 0x04, 0x24);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
      }
      void emit_f32_convert_u_i32() {
         COUNT_INSTR();
         auto icount = softfloat_instr(11, 36, 54);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_ui32_to_f32));
         }
         // zero-extend to 64-bits
         // cvtsi2sslq (%rsp), %xmm0
         emit_bytes(0xf3, 0x48, 0x0f, 0x2a, 0x04, 0x24);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
      }
      void emit_f32_convert_s_i64() {
         COUNT_INSTR();
         auto icount = softfloat_instr(11, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_i64_to_f32));
         }
         // cvtsi2sslq (%rsp), %xmm0
         emit_bytes(0xf3, 0x48, 0x0f, 0x2a, 0x04, 0x24);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
      }
      void emit_f32_convert_u_i64() {
         COUNT_INSTR();
         auto icount = softfloat_instr(55, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_ui64_to_f32));
         }
        // movq (%rsp), %rax
        emit_bytes(0x48, 0x8b, 0x04, 0x24);
        // testq %rax, %rax
        emit_bytes(0x48, 0x85, 0xc0);
        // js LARGE
        emit_bytes(0x0f, 0x88);
        void * large = emit_branch_target32();
        // cvtsi2ssq %rax, %xmm0
        emit_bytes(0xf3, 0x48, 0x0f, 0x2a, 0xc0);
        // jmp done
        emit_bytes(0xe9);
        void* done = emit_branch_target32();
        // LARGE:
        fix_branch(large, code);
        // movq %rax, %rcx
        emit_bytes(0x48, 0x89, 0xc1);
        // shrq %rax
        emit_bytes(0x48, 0xd1, 0xe8);
        // andl $1, %ecx
        emit_bytes(0x83, 0xe1, 0x01);
        // orq %rcx, %rax
        emit_bytes(0x48, 0x09, 0xc8);
        // cvtsi2ssq %rax, %xmm0
        emit_bytes(0xf3, 0x48, 0x0f, 0x2a, 0xc0);
        // addss %xmm0, %xmm0
        emit_bytes(0xf3, 0x0f, 0x58, 0xc0);
        // DONE:
        fix_branch(done, code);
        // xorl %eax, %eax
        emit_bytes(0x31, 0xc0);
        // movl %eax, 4(%rsp)
        emit_bytes(0x89, 0x44, 0x24, 0x04);
        // movss %xmm0, (%rsp)
        emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
      }
      void emit_f32_demote_f64() {
         COUNT_INSTR();
         auto icount = softfloat_instr(16, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_f64_demote));
         }
         // cvtsd2ss (%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x5a, 0x04, 0x24);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
         // Zero out the high 4 bytes
         // xor %eax, %eax
         emit_bytes(0x31, 0xc0);
         // mov %eax, 4(%rsp)
         emit_bytes(0x89, 0x44, 0x24, 0x04);
      }
      void emit_f64_convert_s_i32() {
         COUNT_INSTR();
         auto icount = softfloat_instr(10, 37, 55);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_i32_to_f64));
         }
         // cvtsi2sdl (%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x2a, 0x04, 0x24);
         // movsd %xmm0, (%rsp)
         emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }
      void emit_f64_convert_u_i32() {
         COUNT_INSTR();
         auto icount = softfloat_instr(11, 37, 55);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_ui32_to_f64));
         }
         //  cvtsi2sdq (%rsp), %xmm0
         emit_bytes(0xf2, 0x48, 0x0f, 0x2a, 0x04, 0x24);
         // movsd %xmm0, (%rsp)
         emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }
      void emit_f64_convert_s_i64() {
         COUNT_INSTR();
         auto icount = softfloat_instr(11, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_i64_to_f64));
         }
         //  cvtsi2sdq (%rsp), %xmm0
         emit_bytes(0xf2, 0x48, 0x0f, 0x2a, 0x04, 0x24);
         // movsd %xmm0, (%rsp)
         emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }
      void emit_f64_convert_u_i64() {
         COUNT_INSTR();
         auto icount = softfloat_instr(49, 38, 56);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_ui64_to_f64));
         }
        // movq (%rsp), %rax
        emit_bytes(0x48, 0x8b, 0x04, 0x24);
        // testq %rax, %rax
        emit_bytes(0x48, 0x85, 0xc0);
        // js LARGE
        emit_bytes(0x0f, 0x88);
        void * large = emit_branch_target32();
        // cvtsi2sdq %rax, %xmm0
        emit_bytes(0xf2, 0x48, 0x0f, 0x2a, 0xc0);
        // jmp done
        emit_bytes(0xe9);
        void* done = emit_branch_target32();
        // LARGE:
        fix_branch(large, code);
        // movq %rax, %rcx
        emit_bytes(0x48, 0x89, 0xc1);
        // shrq %rax
        emit_bytes(0x48, 0xd1, 0xe8);
        // andl $1, %ecx
        emit_bytes(0x83, 0xe1, 0x01);
        // orq %rcx, %rax
        emit_bytes(0x48, 0x09, 0xc8);
        // cvtsi2sdq %rax, %xmm0
        emit_bytes(0xf2, 0x48, 0x0f, 0x2a, 0xc0);
        // addsd %xmm0, %xmm0
        emit_bytes(0xf2, 0x0f, 0x58, 0xc0);
        // DONE:
        fix_branch(done, code);
        // movsd %xmm0, (%rsp)
        emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }
      void emit_f64_promote_f32() {
         COUNT_INSTR();
         auto icount = softfloat_instr(10, 37, 55);
         if (_fp != fp_mode::fast) {
            return emit_softfloat_unop(CHOOSE_FN(_psizam_f32_promote));
         }
         // cvtss2sd (%rsp), %xmm0
         emit_bytes(0xf3, 0x0f, 0x5a, 0x04, 0x24);
         // movsd %xmm0, (%rsp)
         emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }
      
      void emit_i32_reinterpret_f32() { /* Nothing to do */ }
      void emit_i64_reinterpret_f64() { /* Nothing to do */ }
      void emit_f32_reinterpret_i32() { /* Nothing to do */ }
      void emit_f64_reinterpret_i64() { /* Nothing to do */ }

#undef CHOOSE_FN

      void emit_v128_load(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VMOVDQU_A, align, offset, 16);
      }

      void emit_v128_load8x8_s(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VPMOVSXBW, align, offset, 8);
      }

      void emit_v128_load8x8_u(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VPMOVZXBW, align, offset, 8);
      }

      void emit_v128_load16x4_s(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VPMOVSXWD, align, offset, 8);
      }

      void emit_v128_load16x4_u(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VPMOVZXWD, align, offset, 8);
      }

      void emit_v128_load32x2_s(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VPMOVSXDQ, align, offset, 8);
      }

      void emit_v128_load32x2_u(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VPMOVZXDQ, align, offset, 8);
      }

      void emit_v128_load8_splat(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VPBROADCASTB, align, offset, 1);
      }

      void emit_v128_load16_splat(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VPBROADCASTW, align, offset, 2);
      }

      void emit_v128_load32_splat(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VPBROADCASTD, align, offset, 4);
      }

      void emit_v128_load64_splat(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VPBROADCASTQ, align, offset, 8);
      }

      void emit_v128_load32_zero(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VMOVD_A, align, offset, 4);
      }

      void emit_v128_load64_zero(uint32_t align, uint32_t offset) {
         COUNT_INSTR();
         emit_v128_loadop(VMOVQ_A, align, offset, 8);
      }

      void emit_v128_store(uint32_t /*align*/, uint32_t offset) {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovups(*rsp, xmm0);
         emit_add(16, rsp);
         emit_pop_address(offset);
         emit_write_bounds_check_native(rax, 16, rcx);
         emit_vmovups(xmm0, *rax);
      }

      void emit_v128_load8_lane(uint32_t align, uint32_t offset, uint8_t lane) {
         COUNT_INSTR();
         emit_v128_load_laneop(VPINSRB, align, offset, lane, 1);
      }

      void emit_v128_load16_lane(uint32_t align, uint32_t offset, uint8_t lane) {
         COUNT_INSTR();
         emit_v128_load_laneop(VPINSRW, align, offset, lane, 2);
      }

      void emit_v128_load32_lane(uint32_t align, uint32_t offset, uint8_t lane) {
         COUNT_INSTR();
         emit_v128_load_laneop(VPINSRD, align, offset, lane, 4);
      }

      void emit_v128_load64_lane(uint32_t align, uint32_t offset, uint8_t lane) {
         COUNT_INSTR();
         emit_v128_load_laneop(VPINSRQ, align, offset, lane, 8);
      }

      void emit_v128_store8_lane(uint32_t align, uint32_t offset, uint8_t lane) {
         COUNT_INSTR();
         emit_v128_store_laneop(VPEXTRB, align, offset, lane, 1);
      }

      void emit_v128_store16_lane(uint32_t align, uint32_t offset, uint8_t lane) {
         COUNT_INSTR();
         emit_v128_store_laneop(VPEXTRW, align, offset, lane, 2);
      }

      void emit_v128_store32_lane(uint32_t align, uint32_t offset, uint8_t lane) {
         COUNT_INSTR();
         emit_v128_store_laneop(VPEXTRD, align, offset, lane, 4);
      }

      void emit_v128_store64_lane(uint32_t align, uint32_t offset, uint8_t lane) {
         COUNT_INSTR();
         emit_v128_store_laneop(VPEXTRQ, align, offset, lane, 8);
      }

      void emit_v128_const(v128_t value) {
         COUNT_INSTR();
         auto icount = simd_instr();
         uint64_t low,high;
         memcpy(&high, reinterpret_cast<const char*>(&value) + 8, 8);
         memcpy(&low, &value, 8);
         emit_i64_const(high);
         emit_i64_const(low);
      }

      void emit_i8x16_shuffle(const uint8_t lanes[16])
      {
         COUNT_INSTR();
         auto icount = fixed_size_instr(72);
         auto emit_shuffle_operand = [this](const uint8_t lanes[8]) {
            for(int i = 0; i < 8; ++i)
            {
               if(lanes[i] < 16)
               {
                  emit_byte(~lanes[i]);
               }
               else
               {
                  emit_byte(lanes[i]);
               }
            }
         };
         // general case:
         // movabsq $lanes[0-7], %rax
         emit_bytes(0x48, 0xb8);
         emit_shuffle_operand(lanes);
         emit_vmovq(rax, xmm2);
         // movabsq $lanes[8-15], %rax
         emit_bytes(0x48, 0xb8);
         emit_shuffle_operand(lanes + 8);
         emit(VPINSRQ, imm8{1}, rax, xmm2, xmm2);

         emit_vmovdqu(*rsp, xmm0);
         emit(VPSHUFB, xmm2, xmm0, xmm1);
         emit_const_ones(xmm0);
         emit(VPXOR, xmm0, xmm2, xmm2);
         emit_add(16, rsp);
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSHUFB, xmm2, xmm0, xmm0);
         emit(VPOR, xmm1, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i8x16_extract_lane_s(uint8_t l) {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit_vpextrb(l, xmm0, rax);
         emit(MOVSXB, al, eax);
         emit_push(rax);
      }

      void emit_i8x16_extract_lane_u(uint8_t l) {
         COUNT_INSTR();
         emit_v128_extract_laneop(VPEXTRB, l);
      }

      void emit_i8x16_replace_lane(uint8_t l) {
         COUNT_INSTR();
         emit_v128_replace_laneop(VPINSRB, l);
      }

      void emit_i16x8_extract_lane_s(uint8_t l) {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit_vpextrw(l, xmm0, rax);
         emit(MOVSXW, ax, eax);
         emit_push(rax);
      }

      void emit_i16x8_extract_lane_u(uint8_t l) {
         COUNT_INSTR();
         emit_v128_extract_laneop(VPEXTRW, l);
      }

      void emit_i16x8_replace_lane(uint8_t l) {
         COUNT_INSTR();
         emit_v128_replace_laneop(VPINSRW, l);
      }

      void emit_i32x4_extract_lane(uint8_t l) {
         COUNT_INSTR();
         emit_v128_extract_laneop(VPEXTRD, l);
      }

      void emit_i32x4_replace_lane(uint8_t l) {
         COUNT_INSTR();
         emit_v128_replace_laneop(VPINSRD, l);
      }

      void emit_i64x2_extract_lane(uint8_t l) {
         COUNT_INSTR();
         emit_v128_extract_laneop(VPEXTRQ, l);
      }

      void emit_i64x2_replace_lane(uint8_t l) {
         COUNT_INSTR();
         emit_v128_replace_laneop(VPINSRQ, l);
      }

      void emit_f32x4_extract_lane(uint8_t l) {
         COUNT_INSTR();
         emit_v128_extract_laneop(VPEXTRD, l);
      }

      void emit_f32x4_replace_lane(uint8_t l) {
         COUNT_INSTR();
         emit_v128_replace_laneop(VPINSRD, l);
      }

      void emit_f64x2_extract_lane(uint8_t l) {
         COUNT_INSTR();
         emit_v128_extract_laneop(VPEXTRQ, l);
      }

      void emit_f64x2_replace_lane(uint8_t l) {
         COUNT_INSTR();
         emit_v128_replace_laneop(VPINSRQ, l);
      }

      void emit_i8x16_swizzle() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit_mov(0x70707070, eax);
         emit_vmovd(eax, xmm1);
         emit(VPSHUFD, imm8{0}, xmm1, xmm1);
         emit(VPADDUSB, xmm1, xmm0, xmm1);
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSHUFB, xmm1, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i8x16_splat() {
         COUNT_INSTR();
         emit_v128_splatop(VPBROADCASTB);
      }

      void emit_i16x8_splat() {
         COUNT_INSTR();
         emit_v128_splatop(VPBROADCASTW);
      }

      void emit_i32x4_splat() {
         COUNT_INSTR();
         emit_v128_splatop(VPBROADCASTD);
      }

      void emit_i64x2_splat() {
         COUNT_INSTR();
         emit_v128_splatop(VPBROADCASTQ);
      }

      void emit_f32x4_splat() {
         COUNT_INSTR();
         emit_v128_splatop(VPBROADCASTD);
      }

      void emit_f64x2_splat() {
         COUNT_INSTR();
         emit_v128_splatop(VPBROADCASTQ);
      }

      // ---------------- i8x16 compare ---------------------

      void emit_i8x16_eq() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPEQB, true, false);
      }

      void emit_i8x16_ne() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPEQB, true, true);
      }

      void emit_i8x16_lt_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTB, true, false);
      }

      void emit_i8x16_lt_u() {
         COUNT_INSTR();
         emit_v128_irelop_minmax(VPMINUB, VPCMPEQB, false);
      }

      void emit_i8x16_gt_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTB, false, false);
      }

      void emit_i8x16_gt_u() {
         COUNT_INSTR();
         emit_v128_irelop_minmax(VPMAXUB, VPCMPEQB, false);
      }

      void emit_i8x16_le_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTB, false, true);
      }

      void emit_i8x16_le_u() {
         COUNT_INSTR();
         emit_v128_irelop_minmax(VPMAXUB, VPCMPEQB, true);
      }

      void emit_i8x16_ge_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTB, true, true);
      }

      void emit_i8x16_ge_u() {
         COUNT_INSTR();
         emit_v128_irelop_minmax(VPMINUB, VPCMPEQB, true);
      }

      // ---------------- i16x8 compare --------------------

      void emit_i16x8_eq() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPEQW, true, false);
      }

      void emit_i16x8_ne() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPEQW, true, true);
      }

      void emit_i16x8_lt_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTW, true, false);
      }

      void emit_i16x8_lt_u() {
         COUNT_INSTR();
         emit_v128_irelop_minmax(VPMINUW, VPCMPEQW, false);
      }

      void emit_i16x8_gt_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTW, false, false);
      }

      void emit_i16x8_gt_u() {
         COUNT_INSTR();
         emit_v128_irelop_minmax(VPMAXUW, VPCMPEQW, false);
      }

      void emit_i16x8_le_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTW, false, true);
      }

      void emit_i16x8_le_u() {
         COUNT_INSTR();
         emit_v128_irelop_minmax(VPMAXUW, VPCMPEQW, true);
      }

      void emit_i16x8_ge_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTW, true, true);
      }

      void emit_i16x8_ge_u() {
         COUNT_INSTR();
         emit_v128_irelop_minmax(VPMINUW, VPCMPEQW, true);
      }

      // i32x4 compare

      void emit_i32x4_eq() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPEQD, true, false);
      }

      void emit_i32x4_ne() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPEQD, true, true);
      }

      void emit_i32x4_lt_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTD, true, false);
      }

      void emit_i32x4_lt_u() {
         COUNT_INSTR();
         emit_v128_irelop_minmax(VPMINUD, VPCMPEQD, false);
      }

      void emit_i32x4_gt_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTD, false, false);
      }

      void emit_i32x4_gt_u() {
         COUNT_INSTR();
         emit_v128_irelop_minmax(VPMAXUD, VPCMPEQD, false);
      }

      void emit_i32x4_le_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTD, false, true);
      }

      void emit_i32x4_le_u() {
         COUNT_INSTR();
         emit_v128_irelop_minmax(VPMAXUD, VPCMPEQD, true);
      }

      void emit_i32x4_ge_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTD, true, true);
      }

      void emit_i32x4_ge_u() {
         COUNT_INSTR();
         emit_v128_irelop_minmax(VPMINUD, VPCMPEQD, true);
      }

      // --------------- i64x2 compare ---------------------

      void emit_i64x2_eq() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPEQQ, true, false);
      }

      void emit_i64x2_ne() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPEQQ, true, true);
      }

      void emit_i64x2_lt_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTQ, true, false);
      }

      void emit_i64x2_gt_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTQ, false, false);
      }

      void emit_i64x2_le_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTQ, false, true);
      }

      void emit_i64x2_ge_s() {
         COUNT_INSTR();
         emit_v128_irelop_cmp(VPCMPGTQ, true, true);
      }

      // --------------------- f32x4 compare ------------------------

      void emit_f32x4_eq() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_eq);
      }

      void emit_f32x4_ne() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_ne);
      }

      void emit_f32x4_lt() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_lt);
      }

      void emit_f32x4_gt() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_gt);
      }

      void emit_f32x4_le() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_le);
      }

      void emit_f32x4_ge() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_ge);
      }

      // ------------------- f64x2 compare -------------------

      void emit_f64x2_eq() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_eq);
      }

      void emit_f64x2_ne() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_ne);
      }

      void emit_f64x2_lt() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_lt);
      }

      void emit_f64x2_gt() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_gt);
      }

      void emit_f64x2_le() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_le);
      }

      void emit_f64x2_ge() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_ge);
      }

      // --------------- v128 logical ops ----------------

      void emit_v128_not() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_const_ones(xmm1);
         emit(VPXOR, xmm1, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_v128_and() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPAND);
      }

      void emit_v128_andnot() {
         COUNT_INSTR();
         emit_v128_binop_r(VPANDN);
      }

      void emit_v128_or() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPOR);
      }

      void emit_v128_xor() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPXOR);
      }

      void emit_v128_bitselect() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm2);
         emit_vmovdqu(*(rsp + 16), xmm1);
         emit_add(32, rsp);
         emit_vmovdqu(*rsp, xmm0);
         // With AVX512: VPTERNLOGD 0xAC
         emit(VPAND, xmm0, xmm2, xmm0);
         emit(VPANDN, xmm1, xmm2, xmm1);
         emit(VPOR, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_v128_any_true() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit_xor(eax, eax);
         emit(VPTEST, xmm0, xmm0);
         emit(SETNZ, al);
         emit_push(rax);
      }

      void emit_i8x16_abs() {
         COUNT_INSTR();
         emit_v128_unop(VPABSB);
      }

      void emit_i8x16_neg() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_const_zero(xmm0);
         emit(VPSUBB, *rsp, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i8x16_popcnt() {
         COUNT_INSTR();
         auto icount = simd_instr();
         static const uint8_t popcnt4[] = {0,1,1,2,1,2,2,3,1,2,2,3,2,3,3,4};

         // movabsq $popcnt4, %rax
         emit_bytes(0x48, 0xb8);
         emit_operand_ptr(&popcnt4, reloc_symbol::simd_popcnt4_table);
         emit_vmovdqu(*rsp, xmm0);
         emit_vmovdqu(*rax, xmm3);
         emit_mov(0x0f, al);
         emit_vmovd(eax, xmm2);
         emit(VPBROADCASTB, xmm2, xmm2);
         emit(VPSRLQ_c, imm8{4}, xmm0, xmm1);
         emit(VPAND, xmm2, xmm0, xmm0);
         emit(VPAND, xmm2, xmm1, xmm1);
         emit(VPSHUFB, xmm0, xmm3, xmm0);
         emit(VPSHUFB, xmm1, xmm3, xmm1);
         emit(VPADDB, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i8x16_all_true() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_const_zero(xmm0);
         emit(VPCMPEQB, *rsp, xmm0, xmm0);
         emit_add(16, rsp);
         emit_xor(eax, eax);
         emit(VPTEST, xmm0, xmm0);
         emit(SETZ, al);
         emit_push(rax);
      }

      void emit_i8x16_bitmask() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit(VPMOVMSKB, xmm0, rax);
         emit_push(rax);
      }

      void emit_i8x16_narrow_i16x8_s() {
         COUNT_INSTR();
         emit_v128_binop(VPACKSSWB);
      }

      void emit_i8x16_narrow_i16x8_u() {
         COUNT_INSTR();
         emit_v128_binop(VPACKUSWB);
      }

      void emit_i8x16_shl() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_pop(rax);
         emit_vmovdqu(*rsp, xmm0);
         emit_and(7, eax);
         emit_vmovd(eax, xmm2);
         emit_const_ones(xmm1);
         emit(VPSLLD, xmm2, xmm1, xmm1);
         emit(VPBROADCASTB, xmm1, xmm1);
         emit(VPSLLW, xmm2, xmm0, xmm0);
         emit(VPAND, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i8x16_shr_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_pop(rax);
         emit_vmovdqu(*rsp, xmm0);
         emit_and(7, eax);
         emit_vmovd(eax, xmm2);
         emit_const_ones(xmm3);
         emit(VPSLLW_c, imm8{8}, xmm3, xmm3);
         emit(VPSLLW_c, imm8{8}, xmm0, xmm1);
         emit(VPSRAW_c, imm8{8}, xmm1, xmm1);
         emit(VPSLLW, xmm2, xmm3, xmm3);
         emit(VPANDN, xmm1, xmm3, xmm1);
         emit(VPAND, xmm3, xmm0, xmm0);
         emit(VPOR, xmm1, xmm0, xmm0);
         emit(VPSRAW, xmm2, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i8x16_shr_u() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_pop(rax);
         emit_vmovdqu(*rsp, xmm0);
         emit_and(7, eax);
         emit_vmovd(eax, xmm2);
         emit_const_ones(xmm1);
         emit(VPSLLW_c, imm8{8}, xmm1, xmm1);
         emit(VPSRLW, xmm2, xmm1, xmm1);
         emit(VPBROADCASTB, xmm1, xmm1);
         emit(VPSRLW, xmm2, xmm0, xmm0);
         emit(VPANDN, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i8x16_add() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPADDB);
      }

      void emit_i8x16_add_sat_s() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPADDSB);
      }

      void emit_i8x16_add_sat_u() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPADDUSB);
      }

      void emit_i8x16_sub() {
         COUNT_INSTR();
         emit_v128_binop(VPSUBB);
      }

      void emit_i8x16_sub_sat_s() {
         COUNT_INSTR();
         emit_v128_binop(VPSUBSB);
      }

      void emit_i8x16_sub_sat_u() {
         COUNT_INSTR();
         emit_v128_binop(VPSUBUSB);
      }

      void emit_i8x16_min_s() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMINSB);
      }

      void emit_i8x16_min_u() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMINUB);
      }

      void emit_i8x16_max_s() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMAXSB);
      }

      void emit_i8x16_max_u() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMAXUB);
      }

      void emit_i8x16_avgr_u() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPAVGB);
      }

      // i16x8 ops

      void emit_i16x8_extadd_pairwise_i8x16_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSRLDQ_c, imm8{8}, xmm0, xmm1);
         emit(VPMOVSXBW, xmm0, xmm0);
         emit(VPMOVSXBW, xmm1, xmm1);
         emit(VPHADDW, xmm1, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i16x8_extadd_pairwise_i8x16_u() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSRLDQ_c, imm8{8}, xmm0, xmm1);
         emit(VPMOVZXBW, xmm0, xmm0);
         emit(VPMOVZXBW, xmm1, xmm1);
         emit(VPHADDW, xmm1, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i16x8_abs() {
         COUNT_INSTR();
         emit_v128_unop(VPABSW);
      }

      void emit_i16x8_neg() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_const_zero(xmm0);
         emit(VPSUBW, *rsp, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i16x8_q15mulr_sat_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit(VPMULHRSW, *rsp, xmm0, xmm0);
         emit_const_ones(xmm1);
         emit(VPSLLW_c, imm8{15}, xmm1, xmm1);
         emit(VPCMPEQW, xmm1, xmm0, xmm1);
         emit(VPXOR, xmm1, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i16x8_all_true() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_const_zero(xmm0);
         emit(VPCMPEQW, *rsp, xmm0, xmm0);
         emit_add(16, rsp);
         emit_xor(eax, eax);
         emit(VPTEST, xmm0, xmm0);
         emit(SETZ, al);
         emit_push(rax);
      }

      void emit_i16x8_bitmask() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_const_zero(xmm0);
         emit(VPCMPGTW, *rsp, xmm0, xmm1);
         emit(VPACKSSWB, xmm0, xmm1, xmm0);
         emit_add(16, rsp);
         emit(VPMOVMSKB, xmm0, rax);
         emit_push(rax);
      }

      void emit_i16x8_narrow_i32x4_s() {
         COUNT_INSTR();
         emit_v128_binop(VPACKSSDW);
      }

      void emit_i16x8_narrow_i32x4_u() {
         COUNT_INSTR();
         emit_v128_binop(VPACKUSDW);
      }

      void emit_i16x8_extend_low_i8x16_s() {
         COUNT_INSTR();
         emit_v128_unop(VPMOVSXBW);
      }

      void emit_i16x8_extend_high_i8x16_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSRLDQ_c, imm8{8}, xmm0, xmm0);
         emit(VPMOVSXBW, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i16x8_extend_low_i8x16_u() {
         COUNT_INSTR();
         emit_v128_unop(VPMOVZXBW);
      }

      void emit_i16x8_extend_high_i8x16_u() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSRLDQ_c, imm8{8}, xmm0, xmm0);
         emit(VPMOVZXBW, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i16x8_shl() {
         COUNT_INSTR();
         emit_v128_shiftop(VPSLLW, 0x0f);
      }

      void emit_i16x8_shr_s() {
         COUNT_INSTR();
         emit_v128_shiftop(VPSRAW, 0x0f);
      }

      void emit_i16x8_shr_u() {
         COUNT_INSTR();
         emit_v128_shiftop(VPSRLW, 0x0f);
      }

      void emit_i16x8_add() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPADDW);
      }

      void emit_i16x8_add_sat_s() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPADDSW);
      }

      void emit_i16x8_add_sat_u() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPADDUSW);
      }

      void emit_i16x8_sub() {
         COUNT_INSTR();
         emit_v128_binop(VPSUBW);
      }

      void emit_i16x8_sub_sat_s() {
         COUNT_INSTR();
         emit_v128_binop(VPSUBSW);
      }

      void emit_i16x8_sub_sat_u() {
         COUNT_INSTR();
         emit_v128_binop(VPSUBUSW);
      }

      void emit_i16x8_mul() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMULLW);
      }

      void emit_i16x8_min_s() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMINSW);
      }

      void emit_i16x8_min_u() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMINUW);
      }

      void emit_i16x8_max_s() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMAXSW);
      }

      void emit_i16x8_max_u() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMAXUW);
      }

      void emit_i16x8_avgr_u() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPAVGW);
      }

      void emit_i16x8_extmul_low_i8x16_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit(VPMOVSXBW, *rsp, xmm1);
         emit_add(16, rsp);
         emit(VPMOVSXBW, *rsp, xmm0);
         emit(VPMULLW, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i16x8_extmul_high_i8x16_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm1);
         emit(VPSRLDQ_c, imm8{8}, xmm1, xmm1);
         emit(VPMOVSXBW, xmm1, xmm1);
         emit_add(16, rsp);
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSRLDQ_c, imm8{8}, xmm0, xmm0);
         emit(VPMOVSXBW, xmm0, xmm0);
         emit(VPMULLW, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i16x8_extmul_low_i8x16_u() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit(VPMOVZXBW, *rsp, xmm1);
         emit_add(16, rsp);
         emit(VPMOVZXBW, *rsp, xmm0);
         emit(VPMULLW, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i16x8_extmul_high_i8x16_u() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm1);
         emit(VPSRLDQ_c, imm8{8}, xmm1, xmm1);
         emit(VPMOVZXBW, xmm1, xmm1);
         emit_add(16, rsp);
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSRLDQ_c, imm8{8}, xmm0, xmm0);
         emit(VPMOVZXBW, xmm0, xmm0);
         emit(VPMULLW, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      // i32x4 ops

      void emit_i32x4_extadd_pairwise_i16x8_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSRLDQ_c, imm8{8}, xmm0, xmm1);
         emit(VPMOVSXWD, xmm0, xmm0);
         emit(VPMOVSXWD, xmm1, xmm1);
         emit(VPHADDD, xmm1, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i32x4_extadd_pairwise_i16x8_u() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSRLDQ_c, imm8{8}, xmm0, xmm1);
         emit(VPMOVZXWD, xmm0, xmm0);
         emit(VPMOVZXWD, xmm1, xmm1);
         emit(VPHADDD, xmm1, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i32x4_abs() {
         COUNT_INSTR();
         emit_v128_unop(VPABSD);
      }

      void emit_i32x4_neg() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_const_zero(xmm0);
         emit(VPSUBD, *rsp, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i32x4_all_true() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_const_zero(xmm0);
         emit(VPCMPEQD, *rsp, xmm0, xmm0);
         emit_add(16, rsp);
         emit_xor(eax, eax);
         emit(VPTEST, xmm0, xmm0);
         emit(SETZ, al);
         emit_push(rax);
      }

      void emit_i32x4_bitmask() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit(VMOVMSKPS, xmm0, rax);
         emit_push(rax);
      }

      void emit_i32x4_extend_low_i16x8_s() {
         COUNT_INSTR();
         emit_v128_unop(VPMOVSXWD);
      }

      void emit_i32x4_extend_high_i16x8_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSRLDQ_c, imm8{8}, xmm0, xmm0);
         emit(VPMOVSXWD, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i32x4_extend_low_i16x8_u() {
         COUNT_INSTR();
         emit_v128_unop(VPMOVZXWD);
      }

      void emit_i32x4_extend_high_i16x8_u() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSRLDQ_c, imm8{8}, xmm0, xmm0);
         emit(VPMOVZXWD, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i32x4_shl() {
         COUNT_INSTR();
         emit_v128_shiftop(VPSLLD, 0x1f);
      }

      void emit_i32x4_shr_s() {
         COUNT_INSTR();
         emit_v128_shiftop(VPSRAD, 0x1f);
      }

      void emit_i32x4_shr_u() {
         COUNT_INSTR();
         emit_v128_shiftop(VPSRLD, 0x1f);
      }

      void emit_i32x4_add() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPADDD);
      }

      void emit_i32x4_sub() {
         COUNT_INSTR();
         emit_v128_binop(VPSUBD);
      }

      void emit_i32x4_mul() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMULLD);
      }

      void emit_i32x4_min_s() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMINSD);
      }

      void emit_i32x4_min_u() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMINUD);
      }

      void emit_i32x4_max_s() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMAXSD);
      }

      void emit_i32x4_max_u() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMAXUD);
      }

      void emit_i32x4_dot_i16x8_s() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPMADDWD);
      }

      void emit_i32x4_extmul_low_i16x8_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit_vmovdqu(*rsp, xmm1);
         emit(VPMOVSXWD, xmm0, xmm0);
         emit(VPMOVSXWD, xmm1, xmm1);
         emit(VPMULLD, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i32x4_extmul_high_i16x8_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit_vmovdqu(*rsp, xmm1);
         emit(VPMULLW, xmm0, xmm1, xmm2);
         emit(VPMULHW, xmm0, xmm1, xmm0);
         emit(VPUNPCKHWD, xmm0, xmm2, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i32x4_extmul_low_i16x8_u() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit_vmovdqu(*rsp, xmm1);
         emit(VPMOVZXWD, xmm0, xmm0);
         emit(VPMOVZXWD, xmm1, xmm1);
         emit(VPMULLD, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i32x4_extmul_high_i16x8_u() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit_vmovdqu(*rsp, xmm1);
         emit(VPMULLW, xmm0, xmm1, xmm2);
         emit(VPMULHUW, xmm0, xmm1, xmm0);
         emit(VPUNPCKHWD, xmm0, xmm2, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      // i64x2 ops

      void emit_i64x2_abs() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_const_zero(xmm1);
         emit(VPCMPGTQ, xmm0, xmm1, xmm1);
         emit(VPXOR, xmm0, xmm1, xmm0);
         emit(VPSUBQ, xmm1, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i64x2_neg() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_const_zero(xmm0);
         emit(VPSUBQ, *rsp, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i64x2_all_true() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_const_zero(xmm0);
         emit(VPCMPEQQ, *rsp, xmm0, xmm0);
         emit_add(16, rsp);
         emit_xor(eax, eax);
         emit(VPTEST, xmm0, xmm0);
         emit(SETZ, al);
         emit_push(rax);
      }

      void emit_i64x2_bitmask() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit(VMOVMSKPD, xmm0, rax);
         emit_push(rax);
      }

      void emit_i64x2_extend_low_i32x4_s() {
         COUNT_INSTR();
         emit_v128_unop(VPMOVSXDQ);
      }

      void emit_i64x2_extend_high_i32x4_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSRLDQ_c, imm8{8}, xmm0, xmm0);
         emit(VPMOVSXDQ, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i64x2_extend_low_i32x4_u() {
         COUNT_INSTR();
         emit_v128_unop(VPMOVZXDQ);
      }

      void emit_i64x2_extend_high_i32x4_u() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit(VPSRLDQ_c, imm8{8}, xmm0, xmm0);
         emit(VPMOVZXDQ, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i64x2_shl() {
         COUNT_INSTR();
         emit_v128_shiftop(VPSLLQ, 0x3f);
      }

      void emit_i64x2_shr_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         // (x >> n) | ((0 > x) << (64 - n))
         emit_pop(rax);
         emit_and(0x3f, eax);
         emit_mov(64, ecx);
         emit_sub(eax, ecx);
         emit_vmovdqu(*rsp, xmm0);
         emit_vmovd(eax, xmm1);
         emit_vmovd(ecx, xmm3);
         emit_const_zero(xmm2);
         emit(VPCMPGTQ, xmm0, xmm2, xmm2);
         emit(VPSLLQ, xmm3, xmm2, xmm2);
         emit(VPSRLQ, xmm1, xmm0, xmm0);
         emit(VPOR, xmm0, xmm2, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i64x2_shr_u() {
         COUNT_INSTR();
         emit_v128_shiftop(VPSRLQ, 0x3f);
      }

      void emit_i64x2_add() {
         COUNT_INSTR();
         emit_v128_binop_commutative(VPADDQ);
      }

      void emit_i64x2_sub() {
         COUNT_INSTR();
         emit_v128_binop(VPSUBQ);
      }

      void emit_i64x2_mul() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit_vmovdqu(*rsp, xmm1);
         emit(VPMULUDQ, xmm0, xmm1, xmm2);
         emit(VPSHUFD, imm8{0xb1}, xmm0, xmm0);
         emit(VPMULLD, xmm0, xmm1, xmm0);
         emit(VPHADDD, xmm0, xmm0, xmm0);
         emit_const_zero(xmm1);
         emit(VPUNPCKLDQ, xmm0, xmm1, xmm0);
         emit(VPADDQ, xmm0, xmm2, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i64x2_extmul_low_i32x4_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit(VPSHUFD, imm8{0x10}, *rsp, xmm0);
         emit_add(16, rsp);
         emit(VPSHUFD, imm8{0x10}, *rsp, xmm1);
         emit(VPMULDQ, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i64x2_extmul_high_i32x4_s() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit(VPSHUFD, imm8{0x32}, *rsp, xmm0);
         emit_add(16, rsp);
         emit(VPSHUFD, imm8{0x32}, *rsp, xmm1);
         emit(VPMULDQ, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i64x2_extmul_low_i32x4_u() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit(VPSHUFD, imm8{0x10}, *rsp, xmm0);
         emit_add(16, rsp);
         emit(VPSHUFD, imm8{0x10}, *rsp, xmm1);
         emit(VPMULUDQ, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      void emit_i64x2_extmul_high_i32x4_u() {
         COUNT_INSTR();
         auto icount = simd_instr();
         emit(VPSHUFD, imm8{0x32}, *rsp, xmm0);
         emit_add(16, rsp);
         emit(VPSHUFD, imm8{0x32}, *rsp, xmm1);
         emit(VPMULUDQ, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      // ------------- f32x4 arithmetic -------------------

      void emit_f32x4_ceil() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f32x4_ceil);
      }

      void emit_f32x4_floor() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f32x4_floor);
      }

      void emit_f32x4_trunc() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f32x4_trunc);
      }

      void emit_f32x4_nearest() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f32x4_nearest);
      }

      void emit_f32x4_abs() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f32x4_abs);
      }

      void emit_f32x4_neg() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f32x4_neg);
      }

      void emit_f32x4_sqrt() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f32x4_sqrt);
      }

      void emit_f32x4_add() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_add);
      }

      void emit_f32x4_sub() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_sub);
      }

      void emit_f32x4_mul() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_mul);
      }

      void emit_f32x4_div() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_div);
      }

      void emit_f32x4_min() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_min);
      }

      void emit_f32x4_max() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_max);
      }

      void emit_f32x4_pmin() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_pmin);
      }

      void emit_f32x4_pmax() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f32x4_pmax);
      }

      // ------------- f64x2 arithmetic -------------------

      void emit_f64x2_ceil() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f64x2_ceil);
      }

      void emit_f64x2_floor() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f64x2_floor);
      }

      void emit_f64x2_trunc() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f64x2_trunc);
      }

      void emit_f64x2_nearest() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f64x2_nearest);
      }

      void emit_f64x2_abs() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f64x2_abs);
      }

      void emit_f64x2_neg() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f64x2_neg);
      }

      void emit_f64x2_sqrt() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f64x2_sqrt);
      }

      void emit_f64x2_add() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_add);
      }

      void emit_f64x2_sub() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_sub);
      }

      void emit_f64x2_mul() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_mul);
      }

      void emit_f64x2_div() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_div);
      }

      void emit_f64x2_min() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_min);
      }

      void emit_f64x2_max() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_max);
      }

      void emit_f64x2_pmin() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_pmin);
      }

      void emit_f64x2_pmax() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_f64x2_pmax);
      }

      // --------------- SIMD conversions ----------------

      void emit_i32x4_trunc_sat_f32x4_s() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_i32x4_trunc_sat_f32x4_s);
      }

      void emit_i32x4_trunc_sat_f32x4_u() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_i32x4_trunc_sat_f32x4_u);
      }

      void emit_f32x4_convert_i32x4_s() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f32x4_convert_i32x4_s);
      }

      void emit_f32x4_convert_i32x4_u() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f32x4_convert_i32x4_u);
      }

      void emit_i32x4_trunc_sat_f64x2_s_zero() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_i32x4_trunc_sat_f64x2_s_zero);
      }

      void emit_i32x4_trunc_sat_f64x2_u_zero() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_i32x4_trunc_sat_f64x2_u_zero);
      }

      void emit_f64x2_convert_low_i32x4_s() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f64x2_convert_low_i32x4_s);
      }

      void emit_f64x2_convert_low_i32x4_u() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f64x2_convert_low_i32x4_u);
      }

      void emit_f32x4_demote_f64x2_zero() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f32x4_demote_f64x2_zero);
      }

      void emit_f64x2_promote_low_f32x4() {
         COUNT_INSTR();
         emit_v128_unop_softfloat(&_psizam_f64x2_promote_low_f32x4);
      }

      // Relaxed SIMD
      void emit_f32x4_relaxed_madd() {
         COUNT_INSTR();
         emit_v128_ternop_softfloat(&_psizam_f32x4_relaxed_madd);
      }
      void emit_f32x4_relaxed_nmadd() {
         COUNT_INSTR();
         emit_v128_ternop_softfloat(&_psizam_f32x4_relaxed_nmadd);
      }
      void emit_f64x2_relaxed_madd() {
         COUNT_INSTR();
         emit_v128_ternop_softfloat(&_psizam_f64x2_relaxed_madd);
      }
      void emit_f64x2_relaxed_nmadd() {
         COUNT_INSTR();
         emit_v128_ternop_softfloat(&_psizam_f64x2_relaxed_nmadd);
      }
      void emit_i16x8_relaxed_dot_i8x16_i7x16_s() {
         COUNT_INSTR();
         emit_v128_binop_softfloat(&_psizam_i16x8_relaxed_dot_i8x16_i7x16_s);
      }
      void emit_i32x4_relaxed_dot_i8x16_i7x16_add_s() {
         COUNT_INSTR();
         emit_v128_ternop_softfloat(&_psizam_i32x4_relaxed_dot_i8x16_i7x16_add_s);
      }

      void emit_error() { unimplemented(); }

      // bulk memory

      void emit_memory_fill() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(18);
         emit_pop(rcx);
         emit_mov(rdi, r8);
         emit_pop(rax);
         emit_pop(rdi);
         emit_add(rsi, rdi);

         // validate memory
         emit_mov(*(rcx + rdi - 1), dl);

         // rep stosb
         emit_bytes(0xf3);
         emit(IA32(0xaa));

         emit_mov(r8, rdi);
      }
      void emit_memory_copy() {
         COUNT_INSTR();
         auto icount = fixed_size_instr(60);
         emit_pop(rcx);
         emit_mov(rsi, r8);
         emit_mov(rdi, r9);
         emit_pop(rsi);
         emit_pop(rdi);
         emit_add(r8, rsi);
         emit_add(r8, rdi);

         // TODO: reorder branches to help branch prediction

         // %rax = dest - src
         emit_mov(rdi, rax);
         emit_sub(rsi, rax);
         auto cmp1 = emit_branch8(JBE);

         // Validate dest
         emit_mov(*(rcx + rdi - 1), dl);

         emit(CMP, rcx, rax);
         auto cmp2 = emit_branch8(JAE);

         emit(LEA, *(rcx + rsi - 1), rsi);
         emit(LEA, *(rcx + rdi - 1), rdi);
         emit(STD);
         emit_bytes(0xf3);
         emit(IA32(0xa4));
         emit(CLD);

         emit(JMP_8);
         auto end = emit_branch_target8();
         fix_branch8(cmp1, code);
         // Validate src
         emit_mov(*(rcx + rsi - 1), dl);
         fix_branch8(cmp2, code);

         // rep movsb
         emit_bytes(0xf3);
         emit(IA32(0xa4));

         fix_branch8(end, code);

         emit_mov(r8, rsi);
         emit_mov(r9, rdi);
      }

      void emit_table_copy(std::uint32_t dst_table = 0, std::uint32_t src_table = 0) {
         COUNT_INSTR();
         if (dst_table != 0 || src_table != 0) {
            // Non-zero tables: use runtime helper
            auto icount = variable_size_instr(25, 43);
            emit_pop(r8);   // n
            emit_pop(rcx);  // src
            emit_pop(rdx);  // dest
            emit_setup_backtrace();
            emit_push(rdi);
            emit_push(rsi);
            // __psizam_table_copy(ctx, dest, src, n, dst_table, src_table)
            // SysV: rdi=ctx, rsi=dest, rdx=src, rcx=n, r8=dst_table, r9=src_table
            // We have: rdx=dest, rcx=src, r8=n
            // Need to shuffle: rsi=dest(rdx), rdx=src(rcx), rcx=n(r8), r8=dst_table, r9=src_table
            emit_mov(edx, esi);  // dest → arg2
            // src is in ecx, n is in r8d
            // edx = src(ecx), ecx = n(r8d), r8d = dst_table, r9d = src_table
            emit_mov(ecx, edx);  // src → arg3
            emit_mov(r8d, ecx);  // n → arg4
            emit_mov(dst_table, r8d); // dst_table → arg5
            emit_mov(src_table, r9d); // src_table → arg6
            emit_mov(&__psizam_table_copy, rax);
            emit(CALL, rax);
            emit_pop(rsi);
            emit_pop(rdi);
            emit_restore_backtrace();
            return;
         }

         auto icount = fixed_size_instr(97);
         emit_pop(rcx);
         emit_mov(rsi, r8);
         emit_mov(rdi, r9);
         emit_pop(rsi);
         emit_pop(rdi);

         // Check bounds
         if (_mod.indirect_table(0)) {
            // Load runtime table 0 size (growable or large)
            emit_mov(*(r8 + wasm_allocator::table0_size_offset()), eax);
         } else {
            emit_mov(_mod.tables[0].limits.initial, eax);
         }
         emit_sub(rcx, rax);
         emit_cmp(rax, rsi);
         fix_branch(emit_branchcc32(JG), memory_handler);
         emit_cmp(rax, rdi);
         fix_branch(emit_branchcc32(JG), memory_handler);

         // convert indices to pointers and size to bytes
         static_assert(sizeof(table_entry) == 16);
         if (_mod.indirect_table(0)) {
            emit_mov(*(r8 + wasm_allocator::table_offset()), rax);
         } else {
            emit(LEA, *(r8 + wasm_allocator::table_offset()), rax);
         }
         emit(SHL_imm8, imm8{4}, rsi);
         emit(SHL_imm8, imm8{4}, rdi);
         emit(SHL_imm8, imm8{4}, rcx);
         emit_add(rax, rsi);
         emit_add(rax, rdi);

         // check for overlap
         emit_mov(rdi, rax);
         emit_sub(rsi, rax);
         auto cmp1 = emit_branch8(JBE);
         emit(CMP, rcx, rax);
         auto cmp2 = emit_branch8(JAE);

         // reverse copy
         emit(LEA, *(rcx + rsi - 1), rsi);
         emit(LEA, *(rcx + rdi - 1), rdi);
         emit(STD);
         emit_bytes(0xf3);
         emit(IA32(0xa4));
         emit(CLD);

         emit(JMP_8);
         auto end = emit_branch_target8();
         fix_branch8(cmp1, code);
         fix_branch8(cmp2, code);

         // forward copy
         // rep movsb
         emit_bytes(0xf3);
         emit(IA32(0xa4));

         fix_branch8(end, code);

         emit_mov(r8, rsi);
         emit_mov(r9, rdi);
      }

      // --------------- random  ------------------------
      static void fix_branch(void* branch, void* target) {
         auto branch_ = static_cast<uint8_t*>(branch);
         auto target_ = static_cast<uint8_t*>(target);
         auto relative = static_cast<uint32_t>(target_ - (branch_ + 4));
         if((target_ - (branch_ + 4)) > 0x7FFFFFFFll ||
            (target_ - (branch_ + 4)) < -0x80000000ll) unimplemented();
         memcpy(branch, &relative, 4);
      }

      static void fix_branch8(void* branch, void* target) {
         auto branch_ = static_cast<uint8_t*>(branch);
         auto target_ = static_cast<uint8_t*>(target);
         auto relative = static_cast<uint8_t>(target_ - (branch_ + 1));
         if((target_ - (branch_ + 1)) > 0x7Fll ||
            (target_ - (branch_ + 1)) < -0x80ll) unimplemented();
         memcpy(branch, &relative, 1);
      }

      // A 64-bit absolute address is used for function calls whose
      // address is too far away for a 32-bit relative call.
      static void fix_branch64(void* branch, void* target) {
         memcpy(branch, &target, 8);
      }

      using fn_type = native_value(*)(void* context, void* memory);
      void finalize(function_body& body) {
         body.jit_code_size = static_cast<uint32_t>(code - _code_start);
         _allocator.reclaim(code, _code_end - code);
         body.jit_code_offset = _code_start - (unsigned char*)_code_segment_base;
      }

      // returns the current write address
      const void* get_addr() const {
         if (recent_ops[1].end == code) {
            if (recent_ops[0].end == recent_ops[1].start) {
               return recent_ops[0].start;
            } else {
               return recent_ops[1].start;
            }
         }
         return code;
      }

      const void* get_base_addr() const { return _code_segment_base; }
      const void* get_code_start() const { return _code_start; }

      void set_stack_usage(std::uint64_t usage)
      {
         if (_stack_limit_is_bytes)
         {
            // Add the base frame overhead
            usage += 16;
            if (usage >= 0x7fffffff)
            {
               unimplemented();
            }
            // overwrite prologue
            stack_usage = usage;
            static_assert(sizeof(stack_usage) == 4);
            std::memcpy(stack_limit_entry, &stack_usage, 4);
            for (auto* immediate : _tail_stack_immediates)
               std::memcpy(immediate, &stack_usage, 4);
         }
      }

    private:
      void emit_tail_byte_adjust(bool subtract) {
         if (!_stack_limit_is_bytes) return;
         // The function charge is known only after parsing its entire body.
         emit_bytes(0x81, subtract ? 0xeb : 0xc3); // SUB/ADD EBX, imm32
         _tail_stack_immediates.push_back(code);
         emit_bytes(0, 0, 0, 0);
      }

      enum class imm8 : uint8_t {};
      enum class imm32 : uint32_t {};
      enum general_register64 {
          rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi,
          r8, r9, r10, r11, r12, r13, r14, r15
      };
      enum general_register32 {
          eax, ecx, edx, ebx, esp, ebp, esi, edi,
          r8d, r9d, r10d, r11d, r12d, r13d, r14d, r15d
      };
      enum general_register16 {
          ax, cx, dx, bx, sp, bp, si, di,
          r8w, r9w, r10w, r11w, r12w, r13w, r14w, r15w
      };
      enum general_register8 {
          al, cl, dl, bl, /*ah, ch, dh, bh,*//*spl, bpl, sil, dil*/
          r8b = 8, r9b, r10b, r11b, r12b, r13b, r14b, r15b
          // ah, ch, dh, and bh cannot be encoded with a REX prefix
          // spl, bpl, sil, and dil require a REX prefix.
          // We're not using any of these registers so disable access
          // movzx %ah, %r8d ;; Not encodable
      };
      struct general_register {
         constexpr general_register(general_register32 reg) : reg(reg) {}
         constexpr general_register(general_register64 reg) : reg(reg) {}
         constexpr general_register(general_register16 reg) : reg(reg) {}
         constexpr general_register(general_register8 reg) : reg(reg) {}
         int reg;
      };
      struct simple_memory_ref { general_register64 reg; };
      inline friend simple_memory_ref operator*(general_register64 reg) { return { reg }; }
      struct register_add_expr { general_register64 reg; int32_t offset; };
      inline friend register_add_expr operator+(general_register64 reg, int32_t offset) { return { reg, offset }; }
      inline friend register_add_expr operator+(int32_t offset, general_register64 reg) { return { reg, offset }; }
      inline friend register_add_expr operator-(general_register64 reg, int32_t offset) { return { reg, -offset }; }
      inline friend register_add_expr operator+(register_add_expr expr, int32_t offset) { return { expr.reg, expr.offset + offset }; }
      inline friend register_add_expr operator-(register_add_expr expr, int32_t offset) { return { expr.reg, expr.offset - offset }; }
      struct disp_memory_ref {
         constexpr disp_memory_ref(general_register64 reg, int32_t offset) : reg(reg), offset(offset) {}
         constexpr disp_memory_ref(simple_memory_ref other) : reg(other.reg), offset(0) {}
         general_register64 reg;
         int32_t offset;
      };
      inline friend disp_memory_ref operator*(register_add_expr expr) { return { expr.reg, expr.offset }; }
      struct double_register_expr { general_register64 reg1; general_register64 reg2; int32_t offset; };
      friend double_register_expr operator+(general_register64 reg1, general_register64 reg2) { return { reg1, reg2, 0 }; }
      friend double_register_expr operator+(double_register_expr expr, int32_t offset) { return {expr.reg1, expr.reg2, expr.offset + offset}; }
      friend double_register_expr operator-(double_register_expr expr, int32_t offset) { return {expr.reg1, expr.reg2, expr.offset - offset}; }
      struct sib_memory_ref
      {
         general_register64 reg1;
         general_register64 reg2;
         int32_t offset;
      };
      friend sib_memory_ref operator*(double_register_expr expr) { return { expr.reg1, expr.reg2, expr.offset }; }
      template <typename T, int Sz>
      struct sized_memory_ref {
         T value;
      };
      template <typename T>
      static sized_memory_ref<T, 4> dword_ptr(const T& expr)
      {
         return { expr };
      }
      template <typename T>
      static sized_memory_ref<T, 8> qword_ptr(const T& expr)
      {
         return { expr };
      }
      template <typename T, int Sz>
      friend auto operator*(const sized_memory_ref<T, Sz>& expr)
      {
         return sized_memory_ref<decltype(*expr.value), Sz>{*expr.value};
      }
      enum xmm_register {
          xmm0, xmm1, xmm2, xmm3, xmm4, xmm5, xmm6, xmm7,
          xmm8, xmm9, xmm10, xmm11, xmm12, xmm13, xmm14, xmm15
      };
      struct any_register {
         constexpr any_register(general_register32 reg) : reg(reg) {}
         constexpr any_register(general_register64 reg) : reg(reg) {}
         constexpr any_register(general_register16 reg) : reg(reg) {}
         constexpr any_register(general_register8 reg) : reg(reg) {}
         constexpr any_register(general_register reg) : reg(reg.reg) {}
         constexpr any_register(xmm_register reg) : reg(reg) {}
         int reg;
      };

      void emit_add(int32_t immediate, general_register64 dest) {
         if(immediate <= 0x7F && immediate >= -0x80) {
            emit(ADD_imm8, static_cast<imm8>(immediate), dest);
         } else {
            emit(ADD_imm32, static_cast<imm32>(immediate), dest);
         }
      }

      void emit_add(int32_t immediate, general_register32 dest) {
         if(immediate <= 0x7F && immediate >= -0x80) {
            emit(ADD_imm8, static_cast<imm8>(immediate), dest);
         } else {
            emit(ADD_imm32, static_cast<imm32>(immediate), dest);
         }
      }

      void emit_add(general_register32 src, general_register32 dest) {
         emit(ADD_A, src, dest);
      }

      void emit_add(general_register64 src, general_register64 dest) {
         emit(ADD_A, src, dest);
      }

      template<typename RM>
      void emit_sub(int32_t immediate, RM dest) {
         if(immediate <= 0x7F && immediate >= -0x80) {
            emit(SUB_imm8, static_cast<imm8>(immediate), dest);
         } else {
            emit(SUB_imm32, static_cast<imm32>(immediate), dest);
         }
      }

      void emit_sub(general_register32 src, general_register32 dest) {
         emit(SUB_A, src, dest);
      }

      void emit_sub(general_register64 src, general_register64 dest) {
         emit(SUB_A, src, dest);
      }

      void emit_cmp(general_register32 src, general_register32 dest) {
         emit(CMP, src, dest);
      }

      void emit_cmp(general_register64 src, general_register64 dest) {
         emit(CMP, src, dest);
      }

      template<typename RM>
      void emit_cmp(int32_t immediate, RM dest) {
         if(immediate <= 0x7F && immediate >= -0x80) {
            emit(CMP_imm8, static_cast<imm8>(immediate), dest);
         } else {
            emit(CMP_imm32, static_cast<imm32>(immediate), dest);
         }
      }

      template<typename RM>
      void emit_and(int32_t immediate, RM dest) {
         if(immediate <= 0x7F && immediate >= -0x80) {
            emit(IA32_WX(0x83)/4, static_cast<imm8>(immediate), dest);
         } else {
            emit(AND_imm32, static_cast<imm32>(immediate), dest);
         }
      }

      template<typename RM>
      void emit_or(int32_t immediate, RM dest) {
         if(immediate <= 0x7F && immediate >= -0x80) {
            emit(OR_imm8, static_cast<imm8>(immediate), dest);
         } else {
            emit(OR_imm32, static_cast<imm32>(immediate), dest);
         }
      }

      void emit_call(general_register64 reg) {
         emit(IA32(0xff)/2, reg);
      }

      void emit_enter(uint16_t offset) {
         emit_bytes(0xc8);
         emit_operand16(offset);
         emit_bytes(0x00);
      }

      void emit_ldmxcsr(disp_memory_ref mem) {
         emit_REX_prefix(false, mem, 0);
         emit_bytes(0x0f, 0xae);
         emit_modrm_sib_disp(mem, 2);
      }

      void emit_stmxcsr(disp_memory_ref mem) {
         emit_REX_prefix(false, mem, 0);
         emit_bytes(0x0f, 0xae);
         emit_modrm_sib_disp(mem, 3);
      }

      void emit_mov(uint8_t src, general_register8 dest) {
         emit_REX_prefix(false, false, false, dest & 7);
         emit_bytes(0xb0 | (dest & 7), src);
      }

      void emit_movd(uint32_t src, disp_memory_ref dest) {
         emit(IA32(0xc7)/0, dest);
         emit_operand32(src);
      }

      void emit_mov(uint32_t src, general_register32 dest) {
         emit_REX_prefix(false, false, false, dest & 8);
         emit_bytes(0xb8 | (dest & 7));
         emit_operand32(src);
      }

      void emit_mov(uint64_t src, general_register64 dest) {
         emit_REX_prefix(true, false, false, dest & 8);
         emit_bytes(0xb8 | (dest & 7));
         emit_operand64(src);
      }

      template<typename T>
      void emit_mov(T* src, general_register64 dest) {
         emit_REX_prefix(true, false, false, dest & 8);
         emit_bytes(0xb8 | (dest & 7));
         emit_operand_ptr(src);
      }

      void emit_mov(general_register32 src, disp_memory_ref dest)
      {
         emit(IA32(0x89), dest, src);
      }

      void emit_mov(general_register32 src, general_register32 dest) {
         emit(MOV_A, src, dest);
      }

      void emit_mov(disp_memory_ref mem, general_register32 reg) {
         emit(MOV_A, mem, reg);
      }

      void emit_mov(general_register64 src, general_register64 dest) {
         emit(MOV_A, src, dest);
      }

      void emit_mov(disp_memory_ref mem, general_register64 reg) {
         emit(MOV_A, mem, reg);
      }

      void emit_mov(general_register64 reg, disp_memory_ref mem) {
         emit(MOV_B, mem, reg);
      }

      void emit_mov(sib_memory_ref mem, general_register8 reg) {
         emit(MOVB_A, mem, reg);
      }

      void emit_pop(general_register64 reg) {
#ifndef PSIZAM_VALIDATE_JIT_SIZE
         if (auto c = try_pop_recent_op<i32_const_op>()) {
            emit_mov(c->value, static_cast<general_register32>(reg));
            return;
         }
         if (auto c = try_pop_recent_op<i64_const_op>()) {
            emit_mov(c->value, reg);
            return;
         }
         if (auto push = try_undo_push()) {
            if (push->reg != reg) {
               emit_mov(push->reg, reg);
            }
            return;
         }
#endif
         emit_REX_prefix(false, false, false, reg & 8);
         emit_bytes(0x58 | (reg & 7));
      }

      void emit_push(general_register64 reg) {
         auto start = code;
         emit_REX_prefix(false, false, false, reg & 8);
         emit_bytes(0x50 | (reg & 7));
         push_recent_op(start, generic_register_push_op{reg});
      }

      void emit_push_v128(xmm_register reg) {
         auto start = code;
         emit_sub(16, rsp);
         emit_vmovdqu(reg, *rsp);
         push_recent_op(start, xmm_register_push_op{reg});
      }

      void emit_pop_v128(xmm_register reg) {
         if (auto push = try_pop_recent_op<xmm_register_push_op>()) {
            if (push->reg != reg) {
               emit(VMOVDQU_A, push->reg, reg);
            }
            return;
         }
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
      }

      void set_branch_target() {
         recent_ops[0] = {};
         recent_ops[1] = {};
      }

      void emit_xor(general_register32 src, general_register32 dest) {
         emit(XOR_A, src, dest);
      }

      template<typename RM>
      void emit_xor(int32_t immediate, RM dest) {
         if(immediate <= 0x7F && immediate >= -0x80) {
            emit(XOR_imm8, static_cast<imm8>(immediate), dest);
         } else {
            emit(XOR_imm32, static_cast<imm32>(immediate), dest);
         }
      }

      void emit_vmovdqu(disp_memory_ref mem, xmm_register reg) {
         emit(VMOVDQU_A, mem, reg);
      }

      void emit_vmovdqu(xmm_register reg, disp_memory_ref mem) {
         emit(VMOVDQU_B, mem, reg);
      }

      void emit_vmovups(disp_memory_ref mem, xmm_register reg) {
         emit(VMOVUPS_A, mem, reg);
      }
      
      void emit_vmovups(simple_memory_ref mem, xmm_register reg) {
         emit(VMOVUPS_A, mem, reg);
      }

      void emit_vmovups(xmm_register reg, disp_memory_ref mem) {
         emit(VMOVUPS_B, mem, reg);
      }

      void emit_vmovups(xmm_register reg, simple_memory_ref mem) {
         emit(VMOVUPS_B, mem, reg);
      }

      void emit_vmovd(general_register32 src, xmm_register dest) {
         emit(VMOVD_A, src, dest);
      }

      void emit_vmovq(general_register64 src, xmm_register dest) {
         emit(VMOVQ_A, src, dest);
      }

      template<typename T>
      void emit_vpextrb(uint8_t offset, xmm_register src, T dest) {
         emit(VPEXTRB, imm8{offset}, dest, src);
      }

      template<typename T>
      void emit_vpextrw(uint8_t offset, xmm_register src, T dest) {
         emit(VPEXTRW, imm8{offset}, dest, src);
      }

      template<typename T>
      void emit_vpextrd(uint8_t offset, xmm_register src, T dest) {
         emit(VPEXTRD, imm8{offset}, dest, src);
      }

      template<typename T>
      void emit_vpextrq(uint8_t offset, xmm_register src, T dest) {
         emit(VPEXTRQ, imm8{offset}, dest, src);
      }

      void emit_const_zero(xmm_register reg) {
         emit(VPXOR, reg, reg, reg);
      }

      void emit_const_ones(xmm_register reg) {
         emit(VPCMPEQB, reg, reg, reg);
      }

      template<int W, int N>
      struct IA32_t { uint8_t opcode[N]; };
      template<typename Base>
      struct IA32_opext { Base base; int opext; };
      template<int W, int N>
      inline constexpr friend IA32_opext<IA32_t<W, N>> operator/(IA32_t<W, N> base, int opext) {
         return {base, opext};
      }

      template<typename Base, typename T>
      struct IA32_imm { Base base; };
      template<typename T, typename B>
      static constexpr IA32_imm<B, T> add_immediate(B b) { return {b}; }

      template<typename Base, typename T>
      inline constexpr friend auto operator/(IA32_imm<Base, T> base, int opext) {
         return add_immediate<T>(base.base/opext);
      }

      template<typename... Op>
      static constexpr auto IA32(Op... op) {
         return IA32_t<0, sizeof...(Op)>{{ static_cast<uint8_t>(op)... }};
      }
      template<typename... Op>
      static constexpr auto IA32_REX_W(Op... op) {
         return IA32_t<1, sizeof...(Op)>{{ static_cast<uint8_t>(op)... }};
      }
      template<typename... Op>
      static constexpr auto IA32_WX(Op... op) {
         return IA32_t<-1, sizeof...(Op)>{{ static_cast<uint8_t>(op)... }};
      }
      template<typename... Op>
      static constexpr auto IA32_WX_imm8(Op... op) {
         return IA32_imm<IA32_t<-1, sizeof...(Op)>, imm8>{{{ static_cast<uint8_t>(op)... }}};
      }
      template<typename... Op>
      static constexpr auto IA32_WX_imm32(Op... op) {
         return IA32_imm<IA32_t<-1, sizeof...(Op)>, imm32>{{{ static_cast<uint8_t>(op)... }}};
      }

      struct Jcc { uint8_t opcode; };

      static constexpr auto ADD_A = IA32_WX(0x03);
      static constexpr auto ADD_B = IA32_WX(0x01);
      static constexpr auto ADD_imm8 = IA32_WX_imm8(0x83)/0;
      static constexpr auto ADD_imm32 = IA32_WX_imm32(0x81)/0;
      static constexpr auto AND_A = IA32_WX(0x23);
      static constexpr auto AND_imm8 = IA32_WX_imm8(0x83)/4;
      static constexpr auto AND_imm32 = IA32_WX_imm32(0x81)/4;
      static constexpr auto BSF = IA32_WX(0x0f, 0xbc);
      static constexpr auto BSR = IA32_WX(0x0f, 0xbd);
      static constexpr auto CALL = IA32(0xff)/2;
      static constexpr auto CDQ = IA32(0x99);
      static constexpr auto CQO = IA32_REX_W(0x99);
      static constexpr auto CLD = IA32(0xFC);
      static constexpr auto CMOVA  = IA32_WX(0x0f, 0x47);
      static constexpr auto CMOVNZ = IA32_WX(0x0f, 0x45);
      static constexpr auto CMOVZ = IA32_WX(0x0f, 0x44);
      static constexpr auto CMP = IA32_WX(0x3b);
      static constexpr auto CMP_imm8 = IA32_WX_imm8(0x83)/7;
      static constexpr auto CMP_imm32 = IA32_WX_imm32(0x81)/7;
      static constexpr auto DEC = IA32_WX(0xFF)/1;
      static constexpr auto DECD = IA32(0xFF)/1;
      static constexpr auto DECQ = IA32_REX_W(0xFF)/1;
      static constexpr auto DIV = IA32_WX(0xf7)/6;
      static constexpr auto IDIV = IA32_WX(0xf7)/7;
      static constexpr auto IMUL = IA32_WX(0x0f, 0xaf);
      static constexpr auto INC = IA32_WX(0xFF)/0;
      static constexpr auto INCD = IA32(0xFF)/0;
      // When adding jcc codes, verify that the rel8/rel32 versions are 7x and 0F 8x
      static constexpr auto JB = Jcc{0x72};
      static constexpr auto JAE = Jcc{0x73};
      static constexpr auto JE = Jcc{0x74};
      static constexpr auto JZ = Jcc{0x74};
      static constexpr auto JNE = Jcc{0x75};
      static constexpr auto JNZ = Jcc{0x75};
      static constexpr auto JBE = Jcc{0x76};
      static constexpr auto JA = Jcc{0x77};
      static constexpr auto JL = Jcc{0x7c};
      static constexpr auto JGE = Jcc{0x7d};
      static constexpr auto JLE = Jcc{0x7e};
      static constexpr auto JG = Jcc{0x7f};
      static constexpr auto JMP_8 = IA32(0xeb);
      static constexpr auto JMP_32 = IA32(0xe9);
      static constexpr auto LDMXCSR = IA32(0x0f, 0xae)/2;
      static constexpr auto LEA = IA32_WX(0x8d);
      static constexpr auto LEAVE = IA32(0xc9);
      static constexpr auto MOVB_A = IA32(0x8a);
      static constexpr auto MOVB_B = IA32(0x88);
      static constexpr auto MOVW_B = IA32(0x66, 0x89);
      static constexpr auto MOV_A = IA32_WX(0x8b);
      static constexpr auto MOV_B = IA32_WX(0x89);
      static constexpr auto MOVZXB = IA32(0x0f, 0xb6);
      static constexpr auto MOVZXW = IA32_WX(0x0f, 0xb7);
      static constexpr auto MOVSXB = IA32_WX(0x0f, 0xbe);
      static constexpr auto MOVSXW = IA32_WX(0x0f, 0xbf);
      static constexpr auto MOVSXD = IA32_WX(0x63);
      static constexpr auto NEG = IA32_WX(0xf7)/3;
      static constexpr auto NOT = IA32_WX(0xf7)/2;
      static constexpr auto LZCNT = IA32_WX(0xf3, 0x0f, 0xbd);
      static constexpr auto OR_A = IA32_WX(0x0B);
      static constexpr auto OR_imm8 = IA32_WX_imm8(0x83)/1;
      static constexpr auto OR_imm32 = IA32_WX_imm32(0x81)/1;
      static constexpr auto POPCNT = IA32_WX(0xf3, 0x0f, 0xb8);
      static constexpr auto ROL_cl = IA32_WX(0xd3)/0;
      static constexpr auto ROL_imm8 = IA32_WX(0xc1)/0;
      static constexpr auto ROR_cl = IA32_WX(0xd3)/1;
      static constexpr auto ROR_imm8 = IA32_WX(0xc1)/1;
      static constexpr auto SETZ = IA32(0x0f, 0x94);
      static constexpr auto SETNZ = IA32(0x0f, 0x95);
      static constexpr auto SAR_cl = IA32_WX(0xd3)/7;
      static constexpr auto SAR_imm8 = IA32_WX(0xc1)/7;
      static constexpr auto SHL_cl = IA32_WX(0xd3)/4;
      static constexpr auto SHL_imm8 = IA32_WX(0xc1)/4;
      static constexpr auto SHR_cl = IA32_WX(0xd3)/5;
      static constexpr auto SHR_imm8 = IA32_WX_imm8(0xc1)/5;
      static constexpr auto STD = IA32(0xFD);
      static constexpr auto STMXCSR = IA32(0x0f, 0xae)/3;
      static constexpr auto SUB_A = IA32_WX(0x2b);
      static constexpr auto SUB_imm8 = IA32_WX_imm8(0x83)/5;
      static constexpr auto SUB_imm32 = IA32_WX_imm32(0x81)/5;
      static constexpr auto TZCNT = IA32_WX(0xf3, 0x0f, 0xbc);
      static constexpr auto RET = IA32(0xc3);
      static constexpr auto TEST = IA32_WX(0x85);
      static constexpr auto XOR_A = IA32_WX(0x33);
      //static constexpr auto XOR_B = IA32_WX_STORE(0x31);
      static constexpr auto XOR_imm8 = IA32_WX_imm8(0x83)/6;
      static constexpr auto XOR_imm32 = IA32_WX_imm32(0x81)/6;

      static constexpr auto reverse_condition(Jcc opcode) {
         switch(opcode.opcode) {
         case JA.opcode: return JBE;
         case JBE.opcode: return JA;
         case JB.opcode: return JAE;
         case JAE.opcode: return JB;
         case JE.opcode: return JNE;
         case JNE.opcode: return JE;
         case JL.opcode: return JGE;
         case JGE.opcode: return JL;
         case JG.opcode: return JLE;
         case JLE.opcode: return JG;
         default: unimplemented();
         }
         __builtin_unreachable();
      }

      enum VEX_mmmm { mmmm_none, mmmm_0F, mmmm_0F38, mmmm_0F3A };
      enum VEX_pp { pp_none, pp_66, pp_F3, pp_F2 };

      template<int SZ, VEX_pp PP, VEX_mmmm MMMM, int W, int OpExt = -1>
      struct VEX { uint8_t opcode; };
      using VEX_128_66_0F_W0 = VEX<128, pp_66, mmmm_0F, 0>;
      using VEX_128_66_0F = VEX_128_66_0F_W0;
      using VEX_128_66_0F_WIG = VEX_128_66_0F_W0;
      using VEX_128_66_0F_W1 = VEX<128, pp_66, mmmm_0F, 1>;
      using VEX_128_66_0F38_W0 = VEX<128, pp_66, mmmm_0F38, 0>;
      using VEX_128_66_0F38_WIG = VEX_128_66_0F38_W0;
      using VEX_128_66_0F38 = VEX_128_66_0F38_W0;
      using VEX_128_0F_W0 = VEX<128, pp_none, mmmm_0F, 0>;
      using VEX_128_0F_WIG = VEX_128_0F_W0;
      using VEX_128_66_0F3A_W0 = VEX<128, pp_66, mmmm_0F3A, 0>;
      using VEX_128_66_0F3A_W1 = VEX<128, pp_66, mmmm_0F3A, 1>;
      using VEX_128_F3_0F_W0 = VEX<128, pp_F3, mmmm_0F, 0>;
      using VEX_128_F3_0F_WIG = VEX_128_F3_0F_W0;

      static constexpr auto VMOVD_A = VEX_128_66_0F_W0{0x6e};
      static constexpr auto VMOVD_B = VEX_128_66_0F_W0{0x7e};
      static constexpr auto VMOVQ_A = VEX_128_66_0F_W1{0x6e};
      static constexpr auto VMOVQ_B = VEX_128_66_0F_W1{0x7e};
      static constexpr auto VMOVDQU_A = VEX_128_F3_0F_WIG{0x6f};
      static constexpr auto VMOVDQU_B = VEX_128_F3_0F_WIG{0x7f};
      static constexpr auto VMOVUPS_A = VEX_128_66_0F_WIG{0x10};
      static constexpr auto VMOVUPS_B = VEX_128_66_0F_WIG{0x11};
      static constexpr auto VMOVMSKPS = VEX_128_0F_WIG{0x50};
      static constexpr auto VMOVMSKPD = VEX_128_66_0F_WIG{0x50};
      static constexpr auto VPABSB = VEX_128_66_0F38_WIG{0x1c};
      static constexpr auto VPABSW = VEX_128_66_0F38_WIG{0x1d};
      static constexpr auto VPABSD = VEX_128_66_0F38_WIG{0x1e};
      static constexpr auto VPACKSSWB = VEX_128_66_0F_WIG{0x63};
      static constexpr auto VPACKSSDW = VEX_128_66_0F_WIG{0x6b};
      static constexpr auto VPACKUSWB = VEX_128_66_0F_WIG{0x67};
      static constexpr auto VPACKUSDW = VEX_128_66_0F38{0x2B};
      static constexpr auto VPADDB = VEX_128_66_0F_WIG{0xfc};
      static constexpr auto VPADDW = VEX_128_66_0F_WIG{0xfd};
      static constexpr auto VPADDD = VEX_128_66_0F_WIG{0xfe};
      static constexpr auto VPADDQ = VEX_128_66_0F_WIG{0xd4};
      static constexpr auto VPADDSB = VEX_128_66_0F_WIG{0xec};
      static constexpr auto VPADDSW = VEX_128_66_0F_WIG{0xed};
      static constexpr auto VPADDUSB = VEX_128_66_0F_WIG{0xdc};
      static constexpr auto VPADDUSW = VEX_128_66_0F_WIG{0xdd};
      static constexpr auto VPAND = VEX_128_66_0F_WIG{0xdb};
      static constexpr auto VPANDN = VEX_128_66_0F_WIG{0xdf};
      static constexpr auto VPAVGB = VEX_128_66_0F_WIG{0xe0};
      static constexpr auto VPAVGW = VEX_128_66_0F_WIG{0xe3};
      static constexpr auto VPBROADCASTB = VEX_128_66_0F38_W0{0x78};
      static constexpr auto VPBROADCASTW = VEX_128_66_0F38_W0{0x79};
      static constexpr auto VPBROADCASTD = VEX_128_66_0F38_W0{0x58};
      static constexpr auto VPBROADCASTQ = VEX_128_66_0F38_W0{0x59};
      static constexpr auto VPCMPEQB = VEX_128_66_0F_WIG{0x74};
      static constexpr auto VPCMPEQW = VEX_128_66_0F_WIG{0x75};
      static constexpr auto VPCMPEQD = VEX_128_66_0F_WIG{0x76};
      static constexpr auto VPCMPEQQ = VEX_128_66_0F38_WIG{0x29};
      static constexpr auto VPCMPGTB = VEX_128_66_0F_WIG{0x64};
      static constexpr auto VPCMPGTW = VEX_128_66_0F_WIG{0x65};
      static constexpr auto VPCMPGTD = VEX_128_66_0F_WIG{0x66};
      static constexpr auto VPCMPGTQ = VEX_128_66_0F38_WIG{0x37};
      static constexpr auto VPEXTRB = VEX_128_66_0F3A_W0{0x14};
      static constexpr auto VPEXTRW = VEX_128_66_0F3A_W0{0x15};
      static constexpr auto VPEXTRD = VEX_128_66_0F3A_W0{0x16};
      static constexpr auto VPEXTRQ = VEX_128_66_0F3A_W1{0x16};
      static constexpr auto VPINSRB = VEX_128_66_0F3A_W0{0x20};
      static constexpr auto VPINSRW = VEX_128_66_0F_W0{0xc4};
      static constexpr auto VPINSRD = VEX_128_66_0F3A_W0{0x22};
      static constexpr auto VPINSRQ = VEX_128_66_0F3A_W1{0x22};
      static constexpr auto VPHADDW = VEX_128_66_0F38_WIG{0x01};
      static constexpr auto VPHADDD = VEX_128_66_0F38_WIG{0x02};
      static constexpr auto VPMADDWD = VEX_128_66_0F_WIG{0xf5};
      static constexpr auto VPMAXSB = VEX_128_66_0F38_WIG{0x3c};
      static constexpr auto VPMAXSW = VEX_128_66_0F_WIG{0xee};
      static constexpr auto VPMAXSD = VEX_128_66_0F38_WIG{0x3d};
      static constexpr auto VPMAXUB = VEX_128_66_0F{0xde};
      static constexpr auto VPMAXUW = VEX_128_66_0F38{0x3e};
      static constexpr auto VPMAXUD = VEX_128_66_0F38_WIG{0x3f};
      static constexpr auto VPMINSB = VEX_128_66_0F38{0x38};
      static constexpr auto VPMINSW = VEX_128_66_0F{0xea};
      static constexpr auto VPMINSD = VEX_128_66_0F38_WIG{0x39};
      static constexpr auto VPMINUB = VEX_128_66_0F{0xda};
      static constexpr auto VPMINUW = VEX_128_66_0F38{0x3a};
      static constexpr auto VPMINUD = VEX_128_66_0F38_WIG{0x3b};
      static constexpr auto VPMOVMSKB = VEX_128_66_0F_WIG{0xD7};
      static constexpr auto VPMOVSXBW = VEX_128_66_0F38_WIG{0x20};
      static constexpr auto VPMOVSXWD = VEX_128_66_0F38_WIG{0x23};
      static constexpr auto VPMOVSXDQ = VEX_128_66_0F38_WIG{0x25};
      static constexpr auto VPMOVZXBW = VEX_128_66_0F38_WIG{0x30};
      static constexpr auto VPMOVZXWD = VEX_128_66_0F38_WIG{0x33};
      static constexpr auto VPMOVZXDQ = VEX_128_66_0F38_WIG{0x35};
      static constexpr auto VPMULHW = VEX_128_66_0F_WIG{0xe5};
      static constexpr auto VPMULHUW = VEX_128_66_0F_WIG{0xe4};
      static constexpr auto VPMULHRSW = VEX_128_66_0F38_WIG{0x0b};
      static constexpr auto VPMULLW = VEX_128_66_0F_WIG{0xd5};
      static constexpr auto VPMULLD = VEX_128_66_0F38_WIG{0x40};
      static constexpr auto VPMULDQ = VEX_128_66_0F38_WIG{0x28};
      static constexpr auto VPMULUDQ = VEX_128_66_0F_WIG{0xf4};
      static constexpr auto VPOR = VEX_128_66_0F_WIG{0xeb};
      static constexpr auto VPSHUFB = VEX_128_66_0F38_WIG{0x00};
      static constexpr auto VPSHUFD = VEX_128_66_0F_WIG{0x70};
      static constexpr auto VPSLLW = VEX_128_66_0F_WIG{0xf1};
      static constexpr auto VPSLLW_c = VEX<128, pp_66, mmmm_0F, 0, 6>{0x71};
      static constexpr auto VPSLLD = VEX_128_66_0F_WIG{0xf2};
      static constexpr auto VPSLLQ = VEX_128_66_0F_WIG{0xf3};
      static constexpr auto VPSRAW = VEX_128_66_0F_WIG{0xe1};
      static constexpr auto VPSRAW_c = VEX<128, pp_66, mmmm_0F, 0, 4>{0x71};
      static constexpr auto VPSRAD = VEX_128_66_0F_WIG{0xe2};
      static constexpr auto VPSRLDQ_c = VEX<128, pp_66, mmmm_0F, 0, 3>{0x73};
      static constexpr auto VPSRLW = VEX_128_66_0F_WIG{0xd1};
      static constexpr auto VPSRLD = VEX_128_66_0F_WIG{0xd2};
      static constexpr auto VPSRLQ = VEX_128_66_0F_WIG{0xd3};
      static constexpr auto VPSRLQ_c = VEX<128, pp_66, mmmm_0F, 0, 2>{0x73};
      static constexpr auto VPSUBB = VEX_128_66_0F_WIG{0xf8};
      static constexpr auto VPSUBW = VEX_128_66_0F_WIG{0xf9};
      static constexpr auto VPSUBD = VEX_128_66_0F_WIG{0xfa};
      static constexpr auto VPSUBQ = VEX_128_66_0F_WIG{0xfb};
      static constexpr auto VPSUBSB = VEX_128_66_0F_WIG{0xe8};
      static constexpr auto VPSUBSW = VEX_128_66_0F_WIG{0xe9};
      static constexpr auto VPSUBUSB = VEX_128_66_0F_WIG{0xd8};
      static constexpr auto VPSUBUSW = VEX_128_66_0F_WIG{0xd9};
      static constexpr auto VPTEST = VEX_128_66_0F38_WIG{0x17};
      static constexpr auto VPUNPCKHBW = VEX_128_66_0F_WIG{0x68};
      static constexpr auto VPUNPCKHWD = VEX_128_66_0F_WIG{0x69};
      static constexpr auto VPUNPCKHDQ = VEX_128_66_0F_WIG{0x6a};
      static constexpr auto VPUNPCKLBW = VEX_128_66_0F_WIG{0x60};
      static constexpr auto VPUNPCKLWD = VEX_128_66_0F_WIG{0x61};
      static constexpr auto VPUNPCKLDQ = VEX_128_66_0F_WIG{0x62};
      static constexpr auto VPXOR = VEX_128_66_0F_WIG{0xef};

      void emit_REX_prefix(bool W, bool R, bool X, bool B) {
         if(W || R || X || B) {
            emit_bytes(0x40 | (W << 3) | (R << 2) | (X << 1) | (B << 0));
         }
      }

      void emit_REX_prefix(bool W, general_register r_m, int reg) {
         emit_REX_prefix(W, reg & 8, false, r_m.reg & 8);
      }

      void emit_REX_prefix(bool W, disp_memory_ref mem, int reg) {
         emit_REX_prefix(W, reg & 8, false, mem.reg & 8);
      }

      void emit_REX_prefix(bool W, sib_memory_ref mem, int reg)
      {
         emit_REX_prefix(W, reg & 8, mem.reg1 & 8, mem.reg2 & 8);
      }

      template <typename T, int Sz>
      void emit_REX_prefix(bool W, sized_memory_ref<T, Sz> mem, int reg)
      {
         emit_REX_prefix(W, mem.value, reg);
      }

      void emit_VEX_prefix(bool R, bool X, bool B, VEX_mmmm mmmm, bool W, int vvvv, bool L, VEX_pp pp) {
         if(X || B || (mmmm != mmmm_0F) || W) {
            emit_bytes(0xc4, (!R << 7) | (!X << 6) | (!B << 5) | mmmm, (W << 7) | ((vvvv ^ 0xF) << 3) | (L << 2) | pp);
         } else {
            emit_bytes(0xc5, (!R << 7) | ((vvvv ^ 0xF) << 3) | (L << 2) | pp);
         }
      }

      void emit_modrm_sib_disp(sib_memory_ref mem, int reg) {
         if (mem.reg1 == rsp || mem.reg2 == rbp) unimplemented();
         auto sib = ((mem.reg1 & 7) << 3) | (mem.reg2 & 7);
         if(mem.offset == 0) {
            emit_bytes(0x00 | ((reg & 7) << 3) | 0x4, sib);
         } else if(mem.offset >= -0x80 && mem.offset <= 0x7f) {
            emit_bytes(0x40 | ((reg & 7) << 3) | 0x4, sib, mem.offset);
         } else {
            emit_bytes(0x80 | ((reg & 7) << 3) | 0x4, sib);
            emit_operand32(mem.offset);
         }
      }

      void emit_modrm_sib_disp(disp_memory_ref mem, int reg) {
         if(mem.offset == 0) {
            return emit_modrm_sib_disp(simple_memory_ref{mem.reg}, reg);
         } else if(mem.offset >= -0x80 && mem.offset <= 0x7f) {
            if(mem.reg == rsp) {
               emit_bytes(0x40 | ((reg & 7) << 3) | 0x04, 0x24, mem.offset);
            } else {
               emit_bytes(0x40 | ((reg & 7) << 3) | (mem.reg & 7), mem.offset);
            }
         } else {
            if(mem.reg == rsp) {
               emit_bytes(0x80 | ((reg & 7) << 3) | 0x04, 0x24);
            } else {
               emit_bytes(0x80 | ((reg & 7) << 3) | (mem.reg & 7));
            }
            emit_operand32(mem.offset);
         }
      }

      void emit_modrm_sib_disp(simple_memory_ref mem, int reg) {
         if(mem.reg == rsp) {
            emit_bytes(((reg & 7) << 3) | 0x04, 0x24);
         } else if(mem.reg == rbp) {
            emit_bytes(0x45 | ((reg & 7) << 3), 0x00);
         } else {
            emit_bytes(((reg & 7) << 3) | (mem.reg & 7));
         }
      }

      void emit_modrm_sib_disp(any_register r_m, int reg) {
         emit_bytes(0xc0 | ((reg & 7) << 3) | (r_m.reg & 7));
      }

      template<typename T, int Sz>
      void emit_modrm_sib_disp(sized_memory_ref<T, Sz> mem, int reg) {
         emit_modrm_sib_disp(mem.value, reg);
      }

      template<int W>
      static constexpr bool get_operand_size(general_register32) { return W == 1; }
      template<int W>
      static constexpr bool get_operand_size(general_register64) { return W != 0; }
      template<int W, typename T>
      static constexpr bool get_operand_size(sized_memory_ref<T, 4>) { return W == 1; }
      template<int W, typename T>
      static constexpr bool get_operand_size(sized_memory_ref<T, 8>) { return W != 0; }
      template<int W, typename RM>
      static constexpr bool get_operand_size(RM) {
         static_assert(W != -1);
         return W != 0;
      }

      template<int W, typename RM>
      static constexpr bool get_operand_size(RM, general_register32) { return W == 1; }
      template<int W, typename RM>
      static constexpr bool get_operand_size(RM, general_register64) { return W != 0; }
      template<int W, typename RM>
      static constexpr bool get_operand_size(RM r_m, int) {
         return get_operand_size<W>(r_m);
      }

      template<int W, int N>
      void emit(IA32_t<W, N> opcode) {
         static_assert(W == 0 || W == 1);
         emit_REX_prefix(W, false, false, false);
         for(int i = 0; i < N; ++i) {
            emit_bytes(opcode.opcode[i]);
         }
      }
      template<int W, int N, typename RM>
      void emit(IA32_t<W, N> opcode, RM r_m) {
         emit(opcode, r_m, 0);
      }
      template<int W, int N, typename RM, typename Reg>
      void emit(IA32_t<W, N> opcode, RM r_m, Reg reg) {
         emit_REX_prefix(get_operand_size<W>(r_m, reg), r_m, reg);
         for(int i = 0; i < N; ++i) {
            emit_bytes(opcode.opcode[i]);
         }
         emit_modrm_sib_disp(r_m, reg);
      }
      template<int W, int N, typename RM, typename Reg>
      void emit(IA32_t<W, N> opcode, imm8 imm, RM r_m, Reg reg) {
         emit(opcode, r_m, reg);
         emit_bytes(static_cast<uint8_t>(imm));
      }
      template<typename T, typename RM>
      void emit(IA32_opext<T> opcode, RM r_m) {
         emit(opcode.base, r_m, opcode.opext);
      }
      template<typename T, typename RM>
      void emit(IA32_opext<T> opcode, imm8 imm, RM r_m) {
         emit(opcode.base, imm, r_m, opcode.opext);
      }
      template<typename T, typename I, typename... U>
      void emit(IA32_imm<T, I> opcode, I imm, U... u) {
         emit(opcode.base, u...);
         emit_operand(imm);
      }

      void emit_setcc(Jcc opcode, general_register8 reg) {
         emit(IA32(0x0f, 0x20 + opcode.opcode), reg);
      }

      template<int W, int N>
      void* emit_branch8(IA32_t<W, N> opcode) {
         emit(opcode);
         return emit_branch_target8();
      }

      void* emit_branch8(Jcc opcode) {
         emit_bytes(opcode.opcode);
         return emit_branch_target8();
      }

      void* emit_branchcc32(Jcc opcode) {
         emit_bytes(0x0f, 0x10 + opcode.opcode);
         return emit_branch_target32();
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W>
      void emit(VEX<Sz, pp, mmmm, W> opcode, sib_memory_ref src1, xmm_register src2) {
         emit_VEX_prefix(src2 & 8, src1.reg1 & 8, src1.reg2 & 8, mmmm, W, 0, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src1, src2);
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W>
      void emit(VEX<Sz, pp, mmmm, W> opcode, disp_memory_ref src1, xmm_register src2) {
         emit_VEX_prefix(src2 & 8, false, src1.reg & 8, mmmm, W, 0, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src1, src2);
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W>
      void emit(VEX<Sz, pp, mmmm, W> opcode, simple_memory_ref src1, xmm_register src2) {
         emit_VEX_prefix(src2 & 8, false, src1.reg & 8, mmmm, W, 0, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src1, src2);
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W>
      void emit(VEX<Sz, pp, mmmm, W> opcode, general_register src1, xmm_register src2) {
         emit_VEX_prefix(src2 & 8, false, src1.reg & 8, mmmm, W, 0, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src1, src2);
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W>
      void emit(VEX<Sz, pp, mmmm, W> opcode, xmm_register src1, xmm_register src2) {
         emit_VEX_prefix(src2 & 8, false, src1 & 8, mmmm, W, 0, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src1, src2);
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W>
      void emit(VEX<Sz, pp, mmmm, W> opcode, xmm_register src1, general_register src2) {
         emit_VEX_prefix(src2.reg & 8, false, src1 & 8, mmmm, W, 0, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src1, src2.reg);
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W>
      void emit(VEX<Sz, pp, mmmm, W> opcode, imm8 src1, simple_memory_ref src2, xmm_register dest) {
         emit_VEX_prefix(dest & 8, false, src2.reg & 8, mmmm, W, 0, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src2, dest);
         emit_byte(static_cast<uint8_t>(src1));
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W>
      void emit(VEX<Sz, pp, mmmm, W> opcode, imm8 src1, xmm_register src2, xmm_register dest) {
         emit_VEX_prefix(dest & 8, false, src2 & 8, mmmm, W, 0, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src2, dest);
         emit_byte(static_cast<uint8_t>(src1));
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W>
      void emit(VEX<Sz, pp, mmmm, W> opcode, imm8 src1, general_register src2, xmm_register dest) {
         emit_VEX_prefix(dest & 8, false, src2.reg & 8, mmmm, W, 0, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src2, dest);
         emit_byte(static_cast<uint8_t>(src1));
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W>
      void emit(VEX<Sz, pp, mmmm, W> opcode, imm8 src1, xmm_register src2, general_register dest) {
         emit_VEX_prefix(dest.reg & 8, false, src2 & 8, mmmm, W, 0, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src2, dest.reg);
         emit_byte(static_cast<uint8_t>(src1));
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W, int OpExt>
      void emit(VEX<Sz, pp, mmmm, W, OpExt> opcode, imm8 src1, xmm_register src2, xmm_register dest) {
         emit_VEX_prefix(false, false, src2 & 8, mmmm, W, dest, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src2, OpExt);
         emit_byte(static_cast<uint8_t>(src1));
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W>
      void emit(VEX<Sz, pp, mmmm, W> opcode, simple_memory_ref src1, xmm_register src2, xmm_register dest) {
         emit_VEX_prefix(dest & 8, false, src1.reg & 8, mmmm, W, src2, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src1, dest);
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W>
      void emit(VEX<Sz, pp, mmmm, W> opcode, any_register src1, xmm_register src2, xmm_register dest) {
         emit_VEX_prefix(dest & 8, false, src1.reg & 8, mmmm, W, src2, Sz == 256, pp);
         emit_bytes(opcode.opcode);
         emit_modrm_sib_disp(src1, dest);
      }

      template<int Sz, VEX_pp pp, VEX_mmmm mmmm, int W, typename R_M>
      void emit(VEX<Sz, pp, mmmm, W> opcode, imm8 imm, R_M src1, xmm_register src2, xmm_register dest) {
         emit(opcode, src1, src2, dest);
         emit_byte(static_cast<uint8_t>(imm));
      }

      auto fixed_size_instr(std::size_t expected_bytes) {
         return scope_guard{[this, expected_code=code+expected_bytes](){
#ifdef PSIZAM_VALIDATE_JIT_SIZE
            assert(code == expected_code);
#endif
            ignore_unused_variable_warning(code, expected_code);
         }};
      }
      auto variable_size_instr(std::size_t min, std::size_t max) {
         return scope_guard{[this, min_code=code+min,max_code=code+max](){
#ifdef PSIZAM_VALIDATE_JIT_SIZE
            assert(min_code <= code && code <= max_code);
#endif
            ignore_unused_variable_warning(code, min_code, max_code);
         }};
      }
      auto softfloat_instr(std::size_t hard_expected, std::size_t soft_expected, std::size_t softbt_expected) {
         return fixed_size_instr((_fp != fp_mode::fast) ? (_enable_backtrace?softbt_expected:soft_expected) : hard_expected);
      }
      auto simd_instr() {
         // SIMD instructions use at least 2-bytes, so 64 gives an
         // amplification factor of 32, which is safely below other limits.
         return variable_size_instr(0, 64);
      }

      struct function_parameters {
         function_parameters() = default;
         function_parameters(const func_type* ft) {
            uint32_t current_offset = 16;
            offsets.resize(ft->param_types.size());
            for(uint32_t i = 0; i < ft->param_types.size(); ++i) {
               if(current_offset > 0x7fffffffu) {
                  unimplemented(); // cannot represent the offset as a 32-bit immediate
               }
               offsets[offsets.size() - i - 1] = current_offset;
               if(ft->param_types[ft->param_types.size() - i - 1] == types::v128) {
                  current_offset += 16;
               } else {
                  current_offset += 8;
               }
            }
         }
         int32_t get_frame_offset(uint32_t localidx) const {
            return offsets[localidx];
         }
         std::vector<uint32_t> offsets;
      };

      struct function_locals {
         function_locals() = default;
         function_locals(const std::vector<local_entry>& params) {
            uint32_t offset = 0;
            int32_t frame_offset = 0;
            for(uint32_t i = 0; i < params.size(); ++i) {
               uint8_t size = params[i].type == types::v128? 16 : 8;
               offset += params[i].count;
               if(-0x80000000ll + static_cast<int64_t>(size) * static_cast<int64_t>(params[i].count) > frame_offset) {
                  unimplemented();
               }
               frame_offset -= size * params[i].count;
               groups.push_back({offset, frame_offset, size});
            }
         }
         struct entry {
            uint32_t end;
            int32_t end_offset;
            uint8_t elem_size;
         };
         int32_t get_frame_offset(uint32_t paramidx) const {
            auto pos = std::partition_point(groups.begin(), groups.end(), [=](const auto& e){
               return paramidx >= e.end;
            });
            assert(pos != groups.end());
            return (pos->end_offset + (pos->end - paramidx - 1) * pos->elem_size);
         }
         std::vector<entry> groups;
      };

      int32_t get_frame_offset(uint32_t local_idx) const {
         if (local_idx < _ft->param_types.size()) {
            return _params.get_frame_offset(local_idx);
         } else {
            return _locals.get_frame_offset(local_idx - _ft->param_types.size());
         }
      }

      bool is_memory64() const { return !_mod.memories.empty() && _mod.memories[0].is_memory64; }

      pzam_compile_result* _compile_result = nullptr;
      module& _mod;
      growable_allocator& _allocator;
      void * _code_segment_base;
      bool _enable_backtrace;
      bool _stack_limit_is_bytes;
      // Floating-point mode selected per-instance at JIT-compile time.
      // Default preserves the pre-existing compile-time behavior. Once the
      // module is JIT-compiled, the emitted code is baked — changing _fp
      // afterward has no effect on already-emitted machine code.
      fp_mode _fp = use_softfloat ? fp_mode::softfloat : fp_mode::fast;
      mem_safety    _mem_mode     = mem_safety::guarded;
      checked_mode  _checked_kind = checked_mode::strict;
      const func_type* _ft;
      function_parameters _params;
      function_locals _locals;
      unsigned char * _code_start;
      unsigned char * _code_end;
      unsigned char * code;
      std::vector<std::variant<std::vector<void*>, void*>> _function_relocations;
      void* fpe_handler;
      void* call_indirect_handler;
      void* type_error_handler;
      void* stack_overflow_handler;
      void* memory_handler;
      uint64_t _local_count;
      uint32_t _table_element_size;

      // Parser hook: set before emit_br/br_if/br_table/return for multi-value
      // branches so the branch's gap-collapse logic can honor v128 = 2 slots
      // when sizing per-result slot counts. Null when the pending branch has
      // <= 1 result value (gap computation works by slot count alone).
      const uint8_t* _pending_result_types       = nullptr;
      uint32_t       _pending_result_types_count = 0;

      // Gas-metering patch handles (Phase 4 heavy-op accumulator).
      // Point at the imm32 bytes of the relevant emit_gas_charge
      // sequence. Parser patches through patch_gas_imm once per-scope
      // heavy-op extras are known.
      void* _prologue_gas_imm_ptr  = nullptr;
      void* _last_loop_gas_imm_ptr = nullptr;

      std::uint32_t stack_usage;
      std::vector<void*> _tail_stack_immediates;
      void* stack_limit_entry = nullptr;

      struct get_local_op {
         disp_memory_ref expr;
      };

      struct i32_const_op {
         uint32_t value;
      };

      struct i64_const_op {
         uint64_t value;
      };

      struct generic_register_push_op {
         general_register64 reg;
      };

      struct xmm_register_push_op {
         xmm_register reg;
      };

      struct condition_op {
         Jcc branchop;
      };

      struct recent_op_t {
         unsigned char* start;
         unsigned char* end;
         std::variant<std::monostate, generic_register_push_op, get_local_op, i32_const_op, i64_const_op, condition_op, xmm_register_push_op> data;
      };

      // This is used to fold common instruction sequences
      recent_op_t recent_ops[2];

      void push_recent_op(unsigned char* start, auto op) {
         // If we're not changing end, it means we're overwriting the last instruction
         // (replacing a push with a more specific op).
         if (recent_ops[1].end != code) {
            recent_ops[0] = recent_ops[1];
         }
         recent_ops[1] = {start, code, op};
      }

      template<typename T>
      std::optional<T> try_pop_recent_op() {
         if (recent_ops[1].end == code) {
            if (auto p = std::get_if<T>(&recent_ops[1].data)) {
               std::optional<T> result = *p;
               code = recent_ops[1].start;
               recent_ops[1] = recent_ops[0];
               recent_ops[0] = {};
               return result;
            }
         }
         return {};
      }

      std::optional<generic_register_push_op> try_undo_push() {
         if (recent_ops[1].end == code) {
            if (auto res = try_pop_recent_op<generic_register_push_op>()) {
               return res;
            }
            if (std::holds_alternative<get_local_op>(recent_ops[1].data) ||
                std::holds_alternative<i32_const_op>(recent_ops[1].data) ||
                std::holds_alternative<i64_const_op>(recent_ops[1].data)) {
               --code;
               recent_ops[1] = {};
               recent_ops[0] = {};
               return generic_register_push_op{rax};
            }
         }
         return {};
      }

      template<typename T, typename U>
      std::optional<std::pair<T, U>> try_pop_recent_op() {
         if (recent_ops[1].end == code && recent_ops[0].end == recent_ops[1].start) {
            if (auto p1 = std::get_if<T>(&recent_ops[0].data)) {
               if (auto p2 = std::get_if<U>(&recent_ops[1].data)) {
                  std::optional<std::pair<T, U>> result(*p1, *p2);
                  code = recent_ops[0].start;
                  recent_ops[0] = {};
                  recent_ops[1] = {};
                  return result;
               }
            }
         }
      }

      void grow_code_buffer(size_t needed = 0) {
         size_t current_size = _code_end - _code_start;
         size_t extra = std::max({needed, current_size, size_t(4096)});
         auto* new_space = _allocator.alloc<unsigned char>(extra);
         PSIZAM_ASSERT(new_space == _code_end, wasm_parse_exception,
            "JIT code buffer grow: non-contiguous allocation");
         _code_end += extra;
      }

      void emit_byte(uint8_t val) {
         if (code >= _code_end) grow_code_buffer();
         *code++ = val;
      }
      void emit_bytes() {}
      template<class... T>
      void emit_bytes(uint8_t val0, T... vals) {
         emit_byte(val0);
         emit_bytes(vals...);
      }
      void emit_operand(imm8 val) { emit_byte(static_cast<uint8_t>(val)); }
      void emit_operand(imm32 val) { emit_operand32(static_cast<uint32_t>(val)); }
      void emit_operand16(uint16_t val) {
         if (code + 2 > _code_end) grow_code_buffer();
         memcpy(code, &val, sizeof(val)); code += sizeof(val);
      }
      void emit_operand32(uint32_t val) {
         if (code + 4 > _code_end) grow_code_buffer();
         memcpy(code, &val, sizeof(val)); code += sizeof(val);
      }
      void emit_operand64(uint64_t val) {
         if (code + 8 > _code_end) grow_code_buffer();
         memcpy(code, &val, sizeof(val)); code += sizeof(val);
      }
      void emit_operandf32(float val) {
         if (code + 4 > _code_end) grow_code_buffer();
         memcpy(code, &val, sizeof(val)); code += sizeof(val);
      }
      void emit_operandf64(double val) {
         if (code + 8 > _code_end) grow_code_buffer();
         memcpy(code, &val, sizeof(val)); code += sizeof(val);
      }
      template<class T>
      void emit_operand_ptr(T* val, reloc_symbol symbol = reloc_symbol::unknown) {
         // Always emit 8 bytes — target is x86_64 regardless of host pointer size
         if (code + 8 > _code_end) grow_code_buffer();
         uint64_t ptr = reinterpret_cast<uintptr_t>(val);
         if (_compile_result) {
            if (symbol == reloc_symbol::unknown) symbol = pzam_symbol(ptr);
            _compile_result->relocs.push_back({static_cast<uint32_t>(code - static_cast<unsigned char*>(_code_segment_base)), symbol});
         }
         memcpy(code, &ptr, 8);
         code += 8;
      }

     void* emit_branch_target32() {
        void * result = code;
        emit_operand32(3735928555u - static_cast<uint32_t>(reinterpret_cast<uintptr_t>(code)));
        return result;
     }

      void* emit_branch_target8() {
         void* result = code;
         emit_bytes(0xcc);
         return result;
      }

      // check_call_depth and check_stack_limit are incompatible
      void emit_check_call_depth() {
         if (!_stack_limit_is_bytes)
         {
            auto icount = fixed_size_instr(8);
            emit(DECD, ebx);
            fix_branch(emit_branchcc32(JZ), stack_overflow_handler);
         }
      }
      void emit_check_call_depth_end() {
         if (!_stack_limit_is_bytes)
         {
            auto icount = fixed_size_instr(2);
            emit(INCD, ebx);
         }
      }

      void emit_check_stack_limit()
      {
         if (_stack_limit_is_bytes)
         {
            // TODO: compress this based on max_func_local_bytes
            emit(IA32(0x81)/5, ebx);
            stack_limit_entry = code;
            emit_bytes(0, 0, 0, 0);
            // save location
            fix_branch(emit_branchcc32(JB), stack_overflow_handler);
         }
      }

      void emit_check_stack_limit_end()
      {
         if (_stack_limit_is_bytes)
         {
            emit_add(static_cast<std::uint32_t>(stack_usage), ebx);
         }
      }

      static void unimplemented() { PSIZAM_ASSERT(false, wasm_parse_exception, "Sorry, not implemented."); }

      static constexpr bool is_simple_multipop(uint32_t count, uint8_t rt, uint32_t result_count = 0) {
         if (result_count > 1) return count == result_count;
         switch(rt) {
         case types::pseudo:
            return count == 0;
         case types::i32: case types::i64: case types::f32: case types::f64:
            return count == 1;
         case types::v128:
            return count == 2;
         default:
            return false;
         }
      }

      // Multi-value multipop: preserve the result_count values at the top of
      // the operand stack, then collapse any gap slots between them and the
      // branch target's depth. depth_change is in 8-byte slots (v128 = 2 slots);
      // result_count is in type entries. When _pending_result_types is set
      // (any multi-value branch that might contain v128), use it to compute
      // per-result slot counts; otherwise assume scalars.
      void emit_multipop_multivalue(uint32_t depth_change, uint32_t result_count) {
         // Compute total result slots honoring v128 = 2 slots.
         uint32_t result_slots = 0;
         if (_pending_result_types && _pending_result_types_count == result_count) {
            for (uint32_t i = 0; i < result_count; ++i)
               result_slots += (_pending_result_types[i] == types::v128) ? 2 : 1;
         } else {
            result_slots = result_count;
         }
         _pending_result_types       = nullptr;
         _pending_result_types_count = 0;
         if (depth_change < result_slots) return; // defensive
         uint32_t gap = depth_change - result_slots;
         if (gap == 0) return;
         // Copy in reverse order (deepest result first) to avoid overwriting
         // source slots that haven't been read yet. Walk slot-by-slot rather
         // than result-by-result; this is correct for mixed types since every
         // result occupies a whole number of 8-byte slots on the native stack.
         for (uint32_t i = result_slots; i > 0; i--) {
            int32_t src_offset = static_cast<int32_t>(i - 1) * 8;
            int32_t dst_offset = static_cast<int32_t>(i - 1 + gap) * 8;
            emit_mov(*(rsp + src_offset), rax);
            emit_mov(rax, *(rsp + dst_offset));
         }
         emit_add(gap * 8, rsp);
      }

      // clobbers %rax or %xmm0 if rt is not void
      // count includes the return value
      void emit_multipop(uint32_t count, uint8_t rt) {
         auto icount = variable_size_instr(0, 17);
         if(!is_simple_multipop(count, rt)) {
            if (rt == types::v128) {
               emit_vmovups(*rsp, xmm0);
               // Leave room to write the result at the bottom of the stack
               count -= 2;
            } else if (rt != types::pseudo) {
               emit_mov(*rsp, rax);
            }
            if(count & 0x70000000) {
               // This code is probably unreachable.
               // int3
               emit_bytes(0xCC);
               return;
            }
            emit_add(count * 8, rsp);
            if (rt == types::v128) {
               emit_vmovups(xmm0, *rsp);
            } else if (rt != types::pseudo) {
               emit_push(rax);
            }
         }
      }

      // \pre the result (if any) is in %rax or %xmm0
      // \post the result (if any) is at the top of the stack
      void emit_multipop(const func_type& ft) {
         if (ft.return_types.size() > 1) {
            // Multi-value return: pop params, then push N results from ctx->_multi_return.
            // Each v128 occupies 2 slots (16B) both in _multi_return and on the
            // operand stack; scalars occupy 1 slot (8B). Pushing every result
            // as a single qword corrupted the stack for any mixed-type multi-
            // return that included v128 (observed as SIGBUS crashing the
            // subsequent op in fuzz regression mismatch_940_seed711811333).
            auto icount = variable_size_instr(0, 7 + ft.return_types.size() * 18);
            uint32_t total_size = 0;
            for(uint32_t i = 0; i < ft.param_types.size(); ++i) {
               total_size += (ft.param_types[i] == v128) ? 16 : 8;
            }
            if(total_size != 0) {
               emit_add(total_size, rsp);
            }
            // Push return values from ctx->_multi_return (result[0] first = deepest).
            // mr_idx tracks the 8B slot within _multi_return for the current result.
            uint32_t mr_idx = 0;
            for (uint32_t i = 0; i < ft.return_types.size(); i++) {
               if (ft.return_types[i] == types::v128) {
                  emit_vmovdqu(*(rdi + multi_return_offset + static_cast<int32_t>(mr_idx * 8)), xmm0);
                  emit_push_v128(xmm0);
                  mr_idx += 2;
               } else {
                  emit_mov(*(rdi + multi_return_offset + static_cast<int32_t>(mr_idx * 8)), rax);
                  emit_push(rax);
                  mr_idx += 1;
               }
            }
            return;
         }
         auto icount = variable_size_instr(0, 12);
         uint32_t total_size = 0;
         for(uint32_t i = 0; i < ft.param_types.size(); ++i) {
            if(ft.param_types[i] == v128) {
               total_size += 16;
            } else {
               total_size += 8;
            }
            if(total_size > 0x7fffffffu) {
               unimplemented();
            }
         }
         if (ft.return_count && ft.return_type == types::v128) {
            if (total_size != 16)
            {
               emit_add(total_size - 16, rsp);
            }
            emit_vmovups(xmm0, *rsp);
         } else {
            if(total_size != 0) {
               emit_add(total_size, rsp);
            }
            if (ft.return_count != 0) {
               emit_push(rax);
            }
         }
      }

      sib_memory_ref emit_pop_address(uint32_t offset, general_register64 out, general_register32 tmpreg) {
         emit_pop(out);
         if (is_memory64()) {
            // Memory64 bounds check: verify address fits in 32 bits.
            // Copy addr, shift right 32, if non-zero → trap (address > 4GB)
            auto tmp64 = static_cast<general_register64>(tmpreg);
            emit(MOV_A, out, tmp64);
            emit(SHR_imm8, static_cast<imm8>(32), tmp64);
            emit(TEST, tmpreg, tmpreg);
            fix_branch(emit_branchcc32(JNZ), memory_handler);
         }
         if (is_memory16()) {
            // Memory16: zero-extend 16-bit address. movzwl %<out16>, %<out32>
            auto out32 = static_cast<general_register32>(out);
            emit(MOVZXW, out32, out32);
         }
         if (offset & 0x80000000u) {
            emit_mov(offset, tmpreg);
            emit_add(static_cast<general_register64>(tmpreg), out);
            return *(out + rsi + 0);
         } else {
            return *(out + rsi + offset);
         }
      }

      // ─── Checked-mode memory instrumentation helpers ───────────────
      //
      // Deferred read watermark: track max WASM-relative end address in R15.
      // addr_reg = register holding the WASM address (after emit_pop_address
      // overload 1 — offset may already be folded in).
      // sib_disp = the displacement baked into the sib_memory_ref.
      // access_size = bytes being accessed.
      // scratch = a 64-bit register safe to clobber (must not be addr_reg or r15).
      void emit_read_watermark(general_register64 addr_reg, int32_t sib_disp,
                               uint32_t access_size, general_register64 scratch) {
         if (!is_checked()) return;
         // WASM-relative end = addr_reg + sib_disp + access_size
         uint64_t total = static_cast<uint64_t>(static_cast<uint32_t>(sib_disp)) + access_size;
         if (total == 0) {
            // scratch = addr_reg
            emit_mov(addr_reg, scratch);
         } else if (total <= 0x7FFFFFFF) {
            // lea scratch, [addr_reg + total]
            emit(LEA, *(addr_reg + static_cast<int32_t>(total)), scratch);
         } else {
            // total > 0x7FFFFFFF: use mov + add to avoid int32 overflow
            emit_mov(static_cast<uint32_t>(total), static_cast<general_register32>(scratch));
            emit_add(addr_reg, scratch);
         }
         if (is_checked_strict()) {
            // cmp scratch, r15 — sets flags for unsigned comparison
            emit(CMP, r15, scratch);
            // cmova r15, scratch — r15 = max(r15, scratch) (update if scratch > r15)
            emit(CMOVA, scratch, r15);
         } else {
            // or r15, scratch — relaxed: power-of-2 page approximation
            emit(OR_A, scratch, r15);
         }
      }

      // Read watermark for native-address path (emit_pop_address overload 2).
      // After overload 2, RAX = native address = wasm_addr + offset + rsi.
      // We track WASM-relative, so subtract RSI first.
      void emit_read_watermark_native(uint32_t access_size, general_register64 scratch) {
         if (!is_checked()) return;
         // scratch = rax - rsi + access_size = wasm_addr + offset + access_size
         // But subtracting RSI is messy. Instead, compute native end = rax + access_size
         // and compare at validation against rsi + mem_size (also native).
         // To stay WASM-relative: lea scratch, [rax - rsi + access_size] doesn't work
         // easily. Let's compute: mov rax, scratch; sub rsi, scratch; add access_size, scratch.
         // That's 3 instructions. Simpler: switch to native-pointer tracking for this path.
         //
         // Actually, let's just track WASM-relative uniformly:
         // scratch = rax - rsi
         emit_mov(rax, scratch);
         emit_sub(rsi, scratch);
         if (access_size != 0) {
            emit_add(static_cast<int32_t>(access_size), scratch);
         }
         if (is_checked_strict()) {
            emit(CMP, r15, scratch);
            emit(CMOVA, scratch, r15);
         } else {
            emit(OR_A, scratch, r15);
         }
      }

      // Immediate write bounds check (WASM-relative).
      // addr_reg = register with WASM address, sib_disp = displacement from SIB,
      // access_size = bytes, scratch = clobberable register.
      void emit_write_bounds_check(general_register64 addr_reg, int32_t sib_disp,
                                   uint32_t access_size, general_register64 scratch) {
         if (!is_checked()) return;
         // Compute WASM-relative end in scratch
         uint64_t total = static_cast<uint64_t>(static_cast<uint32_t>(sib_disp)) + access_size;
         if (total == 0) {
            emit_mov(addr_reg, scratch);
         } else if (total <= 0x7FFFFFFF) {
            emit(LEA, *(addr_reg + static_cast<int32_t>(total)), scratch);
         } else {
            emit_mov(static_cast<uint32_t>(total), static_cast<general_register32>(scratch));
            emit_add(addr_reg, scratch);
         }
         // cmp *(rsi + mem_size_offset()), scratch
         // This computes scratch - mem_size and sets flags.
         // JA: jump if scratch > mem_size (unsigned above)
         emit(CMP, *(rsi + wasm_allocator::mem_size_offset()), scratch);
         fix_branch(emit_branchcc32(JA), memory_handler);
      }

      // Write bounds check for native-address path (emit_pop_address overload 2).
      // native_addr_reg = register holding native address (rax after overload 2).
      void emit_write_bounds_check_native(general_register64 native_addr_reg,
                                          uint32_t access_size,
                                          general_register64 scratch) {
         if (!is_checked()) return;
         // Convert to WASM-relative: scratch = native_addr - rsi + access_size
         emit_mov(native_addr_reg, scratch);
         emit_sub(rsi, scratch);
         if (access_size != 0) {
            emit_add(static_cast<int32_t>(access_size), scratch);
         }
         emit(CMP, *(rsi + wasm_allocator::mem_size_offset()), scratch);
         fix_branch(emit_branchcc32(JA), memory_handler);
      }

      // Validate read watermark at check points (gas charge, host call).
      // Compares R15 (max WASM-relative end) against mem_size, traps if OOB,
      // resets R15 to zero.
      void emit_validate_watermark() {
         if (!is_checked()) return;
         // test r15, r15 ; jz skip (no reads tracked)
         emit(TEST, r15, r15);
         void* skip = emit_branchcc32(JZ);
         // cmp *(rsi + mem_size_offset()), r15
         emit(CMP, *(rsi + wasm_allocator::mem_size_offset()), r15);
         fix_branch(emit_branchcc32(JA), memory_handler);
         // xor r15d, r15d (reset watermark — 32-bit xor zero-extends to 64)
         emit_xor(r15d, r15d);
         // skip:
         fix_branch(skip, code);
      }
      // ─── End checked-mode helpers ──────────────────────────────────

      // reg should be rax, eax, ax, or al
      template<class I, class R>
      void emit_load_impl2(uint32_t offset, I instr, R reg, uint32_t access_size) {
         auto addr = emit_pop_address(offset, rax, ecx);
         if (is_checked_immediate())
            emit_write_bounds_check(rax, addr.offset, access_size, rcx);
         else
            emit_read_watermark(rax, addr.offset, access_size, rcx);
         emit(instr, addr, reg);
         emit_push(rax);
      }

      // rax holds the value to be stored
      template<class I, class R>
      void emit_store_impl2(uint32_t offset, I instr, R reg, uint32_t access_size) {
         emit_pop(rax);
         auto addr = emit_pop_address(offset, rcx, edx);
         emit_write_bounds_check(rcx, addr.offset, access_size, rdx);
         emit(instr, addr, reg);
      }

      // pops a wasm address off the stack (i32 or i64 for memory64)
      // adds offset and converts the result to
      // a native address.  The result is in %rax.
      void emit_pop_address(uint32_t offset) {
         // pop %rax
         emit_bytes(0x58);
         if (is_memory64()) {
            // Memory64 bounds check: shr rax copy by 32, trap if nonzero
            emit(MOV_A, rax, rcx);
            emit(SHR_imm8, static_cast<imm8>(32), rcx);
            emit(TEST, ecx, ecx);
            fix_branch(emit_branchcc32(JNZ), memory_handler);
         }
         if (is_memory16()) {
            // Memory16: zero-extend 16-bit address. movzwl %ax, %eax
            emit(MOVZXW, eax, eax);
         }
         if (offset & 0x80000000) {
            // mov $offset, %ecx
            emit_bytes(0xb9);
            emit_operand32(offset);
            // add %rcx, %rax
            emit_bytes(0x48, 0x01, 0xc8);
         } else if (offset != 0) {
            // add offset, %rax
            emit_bytes(0x48, 0x05);
            emit_operand32(offset);
         }
         // add %rsi, %rax
         emit_bytes(0x48, 0x01, 0xf0);
      }

      void emit_i32_relop(Jcc opcode) {
         if (auto c = try_pop_recent_op<i32_const_op>()) {
            emit_pop(rax);
            emit(XOR_A, edx, edx);
            emit_cmp(static_cast<int32_t>(c->value), eax);
            auto start = code;
            emit_setcc(opcode, dl);
            emit_push(rdx);
            push_recent_op(start, condition_op{opcode});
            return;
         }
         if (auto local = try_pop_recent_op<get_local_op>()) {
            emit_pop(rax);
            emit(XOR_A, edx, edx);
            emit(CMP, local->expr, eax);
            auto start = code;
            emit_setcc(opcode, dl);
            emit_push(rdx);
            push_recent_op(start, condition_op{opcode});
            return;
         }
         emit_pop(rax);
         emit_pop(rcx);
         emit(XOR_A, edx, edx);
         emit(CMP, eax, ecx);
         auto start = code;
         emit_setcc(opcode, dl);
         emit_push(rdx);
         push_recent_op(start, condition_op{opcode});
      }

      void emit_i64_relop(Jcc opcode) {
         if (auto c = try_pop_recent_op<i64_const_op>()) {
            int64_t sv = static_cast<int64_t>(c->value);
            if (sv >= INT32_MIN && sv <= INT32_MAX) {
               emit_pop(rax);
               emit(XOR_A, rdx, rdx);
               emit_cmp(static_cast<int32_t>(sv), rax);
               auto start = code;
               emit_setcc(opcode, dl);
               emit_push(rdx);
               push_recent_op(start, condition_op{opcode});
               return;
            }
            // Value didn't fit in imm32 — re-emit the constant and fall through
            emit_i64_const(c->value);
         }
         if (auto local = try_pop_recent_op<get_local_op>()) {
            emit_pop(rax);
            emit(XOR_A, rdx, rdx);
            emit(CMP, local->expr, rax);
            auto start = code;
            emit_setcc(opcode, dl);
            emit_push(rdx);
            push_recent_op(start, condition_op{opcode});
            return;
         }
         emit_pop(rax);
         emit_pop(rcx);
         emit(XOR_A, rdx, rdx);
         emit(CMP, rax, rcx);
         auto start = code;
         emit_setcc(opcode, dl);
         emit_push(rdx);
         push_recent_op(start, condition_op{opcode});
      }

      template<typename Op>
      void emit_v128_loadop(Op op, uint32_t /*align*/, uint32_t offset, uint32_t access_size) {
         auto icount = simd_instr();
         auto expr = emit_pop_address(offset, rax, ecx);
         if (is_checked_immediate())
            emit_write_bounds_check(rax, expr.offset, access_size, rcx);
         else
            emit_read_watermark(rax, expr.offset, access_size, rcx);
         emit(op, expr, xmm0);
         emit_push_v128(xmm0);
      }

      template<typename Op>
      void emit_v128_load_laneop(Op op, uint32_t /*align*/, uint32_t offset, uint8_t lane,
                                 uint32_t access_size) {
         auto icount = simd_instr();
         emit_pop_v128(xmm0);
         emit_pop_address(offset);
         if (is_checked_immediate())
            emit_write_bounds_check_native(rax, access_size, rcx);
         else
            emit_read_watermark_native(access_size, rcx);
         emit(op, imm8{lane}, *rax, xmm0, xmm0);
         emit_sub(16, rsp);
         emit_vmovdqu(xmm0, *rsp);
      }

      template<typename Op>
      void emit_v128_store_laneop(Op op, uint32_t /*align*/, uint32_t offset, uint8_t lane,
                                  uint32_t access_size) {
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit_pop_address(offset);
         emit_write_bounds_check_native(rax, access_size, rcx);
         emit(op, imm8{lane}, *rax, xmm0);
      }

      template<typename Op>
      void emit_v128_extract_laneop(Op op, uint8_t l) {
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit(op, imm8{l}, rax, xmm0);
         emit_push(rax);
      }

      template<typename Op>
      void emit_v128_replace_laneop(Op op, uint8_t l) {
         auto icount = simd_instr();
         emit_pop(rax);
         emit_vmovdqu(*rsp, xmm0);
         emit(op, imm8{l}, rax, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      template<typename Op>
      void emit_v128_splatop(Op op) {
         emit(op, *rsp, xmm0);
         emit_sub(8, rsp);
         emit_vmovdqu(xmm0, *rsp);
      }

      template<typename Op>
      void emit_v128_irelop_subsat(Op opcode, bool switch_params, bool flip_result) {
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         if(switch_params) {
            emit_vmovdqu(*rsp, xmm1);
            // vpsubusb %xmm0, %xmm1, %xmm0
            emit(opcode, xmm0, xmm1, xmm0);
         } else {
            // vpsubusb (%rsp), %xmm0, %xmm0
            emit(opcode, *rsp, xmm0, xmm0);
         }
         emit_const_zero(xmm1);
         // vpcmpeqb %xmm1, %xmm0, %xmm0
         emit(VPCMPEQB, xmm1, xmm0, xmm0);
         if(!flip_result) {
            // vpcmpeqb %xmm1, %xmm0, %xmm0
            emit(VPCMPEQB, xmm1, xmm0, xmm0);
         }
         emit_vmovdqu(xmm0, *rsp);
      }

      // !(op(a,b) == b)
      // max -> gt
      // min -> lt
      template<typename Op, typename Eq>
      void emit_v128_irelop_minmax(Op opcode, Eq eq, bool flip_result) {
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         // vp[min/max]us[b/w/d/q] (%rsp), xmm0, xmm1
         emit(opcode, *rsp, xmm0, xmm1);
         emit(eq, xmm0, xmm1, xmm0);
         if(!flip_result) {
            emit_const_zero(xmm1);
            emit(VPCMPEQB, xmm1, xmm0, xmm0);
         }
         emit_vmovdqu(xmm0, *rsp);
      }

      // Note: for commutative functions switch_params=true is more efficient
      template<typename Op>
      void emit_v128_irelop_cmp(Op opcode, bool switch_params, bool flip_result) {
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         if(!switch_params) {
            emit_vmovdqu(*rsp, xmm1);
            // OP %xmm0, %xmm1, %xmm0
            emit(opcode, xmm0, xmm1, xmm0);
         } else {
            // OP *rsp, %xmm0, %xmm0
            emit(opcode, *rsp, xmm0, xmm0);
         }
         if(flip_result) {
            emit_const_ones(xmm1);
            emit(VPXOR, xmm1, xmm0, xmm0);
         }
         emit_vmovdqu(xmm0, *rsp);
      }

      template<typename Op>
      void emit_v128_shiftop(Op opcode, uint8_t mask) {
         auto icount = simd_instr();
         emit_pop(rax);
         // and $mask, %eax
         emit_bytes(0x83, 0xe0, mask);
         emit_vmovdqu(*rsp, xmm0);
         emit_vmovd(eax, xmm1);
         emit(opcode, xmm1, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      template<typename Op>
      void emit_v128_unop(Op opcode) {
         auto icount = simd_instr();
         emit(opcode, *rsp, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      template<typename Op>
      void emit_v128_binop(Op opcode) {
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit_vmovdqu(*rsp, xmm1);
         emit(opcode, xmm0, xmm1, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      template<typename Op>
      void emit_v128_binop_r(Op opcode) {
         auto icount = simd_instr();
         emit_vmovdqu(*rsp, xmm0);
         emit_add(16, rsp);
         emit(opcode, *rsp, xmm0, xmm0);
         emit_vmovdqu(xmm0, *rsp);
      }

      template<typename Op>
      void emit_v128_binop_commutative(Op opcode) {
         emit_v128_binop_r(opcode);
      }

      template<typename T, typename U>
      void emit_softfloat_unop(T(*softfloatfun)(U)) {
         auto extra = emit_setup_backtrace();
         // pushq %rdi
         emit_bytes(0x57);
         // pushq %rsi
         emit_bytes(0x56);
         if constexpr(sizeof(U) == 4) {
            // movq 16(%rsp), %edi
            emit_bytes(0x8b, 0x7c, 0x24, 0x10 + extra);
         } else {
            // movq 16(%rsp), %rdi
            emit_bytes(0x48, 0x8b, 0x7c, 0x24, 0x10 + extra);
         }
         emit_align_stack();
         // movabsq $softfloatfun, %rax
         emit_bytes(0x48, 0xb8);
         emit_operand_ptr(softfloatfun);
         // callq *%rax
         emit_bytes(0xff, 0xd0);
         emit_restore_stack();
         // popq %rsi
         emit_bytes(0x5e);
         // popq %rdi
         emit_bytes(0x5f);
         emit_restore_backtrace();
         if constexpr(sizeof(T) == 4) {
            static_assert(sizeof(U) == 4, "Can only push 4-byte item if the upper 4 bytes are already 0");
            // movq %eax, (%rsp)
            emit_bytes(0x89, 0x04, 0x24);
         } else {
            // movq %rax, (%rsp)
            emit_bytes(0x48, 0x89, 0x04, 0x24);
         }
      }

      void emit_f32_binop_softfloat(float32_t (*softfloatfun)(float32_t, float32_t)) {
         auto extra = emit_setup_backtrace();
         // pushq %rdi
         emit_bytes(0x57);
         // pushq %rsi
         emit_bytes(0x56);
         // movq 16(%rsp), %esi
         emit_bytes(0x8b, 0x74, 0x24, 0x10 + extra);
         // movq 24(%rsp), %edi
         emit_bytes(0x8b, 0x7c, 0x24, 0x18 + extra);
         emit_align_stack();
         // movabsq $softfloatfun, %rax
         emit_bytes(0x48, 0xb8);
         emit_operand_ptr(softfloatfun);
         // callq *%rax
         emit_bytes(0xff, 0xd0);
         emit_restore_stack();
         // popq %rsi
         emit_bytes(0x5e);
         // popq %rdi
         emit_bytes(0x5f);
         emit_restore_backtrace_basic();
         // addq $8, %rsp
         emit_bytes(0x48, 0x83, 0xc4, 0x08 + extra);
         // movq %eax, (%rsp)
         emit_bytes(0x89, 0x04, 0x24);
      }

      void emit_f64_binop_softfloat(float64_t (*softfloatfun)(float64_t, float64_t)) {
         auto extra = emit_setup_backtrace();
         // pushq %rdi
         emit_bytes(0x57);
         // pushq %rsi
         emit_bytes(0x56);
         // movq 16(%rsp), %rsi
         emit_bytes(0x48, 0x8b, 0x74, 0x24, 0x10 + extra);
         // movq 24(%rsp), %rdi
         emit_bytes(0x48, 0x8b, 0x7c, 0x24, 0x18 + extra);
         emit_align_stack();
         // movabsq $softfloatfun, %rax
         emit_bytes(0x48, 0xb8);
         emit_operand_ptr(softfloatfun);
         // callq *%rax
         emit_bytes(0xff, 0xd0);
         emit_restore_stack();
         // popq %rsi
         emit_bytes(0x5e);
         // popq %rdi
         emit_bytes(0x5f);
         emit_restore_backtrace_basic();
         // addq $8, %rsp
         emit_bytes(0x48, 0x83, 0xc4, 0x08 + extra);
         // movq %rax, (%rsp)
         emit_bytes(0x48, 0x89, 0x04, 0x24);
      }

      void emit_f32_relop(uint8_t opcode, uint64_t (*softfloatfun)(float32_t, float32_t), bool switch_params, bool flip_result) {
         COUNT_INSTR();
         if (_fp != fp_mode::fast) {
            auto extra = emit_setup_backtrace();
            // pushq %rdi
            emit_bytes(0x57);
            // pushq %rsi
            emit_bytes(0x56);
            if(switch_params) {
               // movq 24(%rsp), %esi
               emit_bytes(0x8b, 0x74, 0x24, 0x18 + extra);
               // movq 16(%rsp), %edi
               emit_bytes(0x8b, 0x7c, 0x24, 0x10 + extra);
            } else {
               // movq 16(%rsp), %esi
               emit_bytes(0x8b, 0x74, 0x24, 0x10 + extra);
               // movq 24(%rsp), %edi
               emit_bytes(0x8b, 0x7c, 0x24, 0x18 + extra);
            }
            emit_align_stack();
            // movabsq $softfloatfun, %rax
            emit_bytes(0x48, 0xb8);
            emit_operand_ptr(softfloatfun);
            // callq *%rax
            emit_bytes(0xff, 0xd0);
            emit_restore_stack();
            // popq %rsi
            emit_bytes(0x5e);
            // popq %rdi
            emit_bytes(0x5f);
            emit_restore_backtrace_basic();
            if (flip_result) {
               // xor $0x1, %al
               emit_bytes(0x34, 0x01);
            }
            // addq $8, %rsp
            emit_bytes(0x48, 0x83, 0xc4, 0x08 + extra);
            // movq %rax, (%rsp)
            emit_bytes(0x48, 0x89, 0x04, 0x24);
         } else {
            // ucomiss+seta/setae is shorter but can't handle eq/ne
            if(switch_params) {
               // movss (%rsp), %xmm0
               emit_bytes(0xf3, 0x0f, 0x10, 0x04, 0x24);
               // cmpCCss 8(%rsp), %xmm0
               emit_bytes(0xf3, 0x0f, 0xc2, 0x44, 0x24, 0x08, opcode);
            } else {
               // movss 8(%rsp), %xmm0
               emit_bytes(0xf3, 0x0f, 0x10, 0x44, 0x24, 0x08);
               // cmpCCss (%rsp), %xmm0
               emit_bytes(0xf3, 0x0f, 0xc2, 0x04, 0x24, opcode);
            }               
            // movd %xmm0, %eax
            emit_bytes(0x66, 0x0f, 0x7e, 0xc0);
            if (!flip_result) {
               // andl $1, %eax
               emit_bytes(0x83, 0xe0, 0x01);
            } else {
               // incl %eax {0xffffffff, 0} -> {0, 1}
               emit_bytes(0xff, 0xc0);
            }
            // leaq 16(%rsp), %rsp
            emit_bytes(0x48, 0x8d, 0x64, 0x24, 0x10);
            // pushq %rax
            emit_bytes(0x50);
         }
      }

      void emit_f64_relop(uint8_t opcode, uint64_t (*softfloatfun)(float64_t, float64_t), bool switch_params, bool flip_result) {
         COUNT_INSTR();
         if (_fp != fp_mode::fast) {
            auto extra = emit_setup_backtrace();
            // pushq %rdi
            emit_bytes(0x57);
            // pushq %rsi
            emit_bytes(0x56);
            if(switch_params) {
               // movq 24(%rsp), %rsi
               emit_bytes(0x48, 0x8b, 0x74, 0x24, 0x18 + extra);
               // movq 16(%rsp), %rdi
               emit_bytes(0x48, 0x8b, 0x7c, 0x24, 0x10 + extra);
            } else {
               // movq 16(%rsp), %rsi
               emit_bytes(0x48, 0x8b, 0x74, 0x24, 0x10 + extra);
               // movq 24(%rsp), %rdi
               emit_bytes(0x48, 0x8b, 0x7c, 0x24, 0x18 + extra);
            }
            emit_align_stack();
            // movabsq $softfloatfun, %rax
            emit_bytes(0x48, 0xb8);
            emit_operand_ptr(softfloatfun);
            // callq *%rax
            emit_bytes(0xff, 0xd0);
            emit_restore_stack();
            // popq %rsi
            emit_bytes(0x5e);
            // popq %rdi
            emit_bytes(0x5f);
            emit_restore_backtrace_basic();
            if (flip_result) {
               // xor $0x1, %al
               emit_bytes(0x34, 0x01);
            }
            // addq $8, %rsp
            emit_bytes(0x48, 0x83, 0xc4, 0x08 + extra);
            // movq %rax, (%rsp)
            emit_bytes(0x48, 0x89, 0x04, 0x24);
         } else {
            // ucomisd+seta/setae is shorter but can't handle eq/ne
            if(switch_params) {
               // movsd (%rsp), %xmm0
               emit_bytes(0xf2, 0x0f, 0x10, 0x04, 0x24);
               // cmpCCsd 8(%rsp), %xmm0
               emit_bytes(0xf2, 0x0f, 0xc2, 0x44, 0x24, 0x08, opcode);
            } else {
               // movsd 8(%rsp), %xmm0
               emit_bytes(0xf2, 0x0f, 0x10, 0x44, 0x24, 0x08);
               // cmpCCsd (%rsp), %xmm0
               emit_bytes(0xf2, 0x0f, 0xc2, 0x04, 0x24, opcode);
            }               
            // movd %xmm0, %eax
            emit_bytes(0x66, 0x0f, 0x7e, 0xc0);
            if (!flip_result) {
               // andl $1, eax
               emit_bytes(0x83, 0xe0, 0x01);
            } else {
               // incl %eax {0xffffffff, 0} -> {0, 1}
               emit_bytes(0xff, 0xc0);
            }
            // leaq 16(%rsp), %rsp
            emit_bytes(0x48, 0x8d, 0x64, 0x24, 0x10);
            // pushq %rax
            emit_bytes(0x50);
         }
      }

      template<class... T>
      void emit_i32_binop(T... op) {
         // popq %rcx
         emit_bytes(0x59);
         // popq %rax
         emit_bytes(0x58);
         // OP %eax, %ecx
         emit_bytes(static_cast<uint8_t>(op)...);
         // pushq %rax
         // emit_bytes(0x50);
      }

      template<class... T>
      void emit_i64_binop(T... op) {
         // popq %rcx
         emit_bytes(0x59);
         // popq %rax
         emit_bytes(0x58);
         // OP %eax, %ecx
         emit_bytes(static_cast<uint8_t>(op)...);
      }

      void emit_f32_binop(uint8_t op, float32_t (*softfloatfun)(float32_t, float32_t)) {
         COUNT_INSTR();
         if (_fp != fp_mode::fast) {
            return emit_f32_binop_softfloat(softfloatfun);
         }
         // movss 8(%rsp), %xmm0
         emit_bytes(0xf3, 0x0f, 0x10, 0x44, 0x24, 0x08);
         // OPss (%rsp), %xmm0
         emit_bytes(0xf3, 0x0f, op, 0x04, 0x24);
         // leaq 8(%rsp), %rsp
         emit_bytes(0x48, 0x8d, 0x64, 0x24, 0x08);
         // movss %xmm0, (%rsp)
         emit_bytes(0xf3, 0x0f, 0x11, 0x04, 0x24);
      }

      void emit_f64_binop(uint8_t op, float64_t (*softfloatfun)(float64_t, float64_t)) {
         COUNT_INSTR();
         if (_fp != fp_mode::fast) {
            return emit_f64_binop_softfloat(softfloatfun);
         }
         // movsd 8(%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, 0x10, 0x44, 0x24, 0x08);
         // OPsd (%rsp), %xmm0
         emit_bytes(0xf2, 0x0f, op, 0x04, 0x24);
         // leaq 8(%rsp), %rsp
         emit_bytes(0x48, 0x8d, 0x64, 0x24, 0x08);
         // movsd %xmm0, (%rsp)
         emit_bytes(0xf2, 0x0f, 0x11, 0x04, 0x24);
      }

      // Beware: This pushes and pops mxcsr around the user op.  Remember to adjust access to %rsp in the caller.
      // Note uses %rcx after the user instruction
      template<class... T>
      void emit_f2i(T... op) {
         // mov 0x0x1f80, %eax // round-to-even/all exceptions masked/no exceptions set
         emit_bytes(0xb8, 0x80, 0x1f, 0x00, 0x00);
         // push %rax
         emit_bytes(0x50);
         // ldmxcsr (%rsp)
         emit_bytes(0x0f, 0xae, 0x14, 0x24);
         // user op
         emit_bytes(op...);
         // stmxcsr (%rsp)
         emit_bytes(0x0f, 0xae, 0x1c, 0x24);
         // pop %rcx
         emit_bytes(0x59);
         // test %cl, 0x1 // invalid
         emit_bytes(0xf6, 0xc1, 0x01);
         // jnz FP_ERROR_HANDLER
         emit_bytes(0x0f, 0x85);
         fix_branch(emit_branch_target32(), fpe_handler);
      }

      void emit_v128_unop_softfloat(v128_t (*softfloatfun)(v128_t)) {
         int32_t extra = emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(*(rsp + (16 + extra)), rdi);
         emit_mov(*(rsp + (24 + extra)), rsi);
         emit_align_stack(rax);
         // movabsq $softfloatfun, %rax
         emit_bytes(0x48, 0xb8);
         emit_operand_ptr(softfloatfun);
         // callq *%rax
         emit_bytes(0xff, 0xd0);
         emit_restore_stack();
         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace();
         emit_mov(rax, *rsp);
         emit_mov(rdx, *(rsp + 8));
      }

      void emit_v128_ternop_softfloat(v128_t (*softfloatfun)(v128_t, v128_t, v128_t)) {
         int32_t extra = emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         // Stack: [rsi][rdi] + extra + [c.lo][c.hi][b.lo][b.hi][a.lo][a.hi]
         // SysV ABI: arg1=RDI:RSI, arg2=RDX:RCX, arg3=R8:R9
         emit_mov(*(rsp + (16 + extra)), r8);      // c.lo -> r8
         emit_mov(*(rsp + (24 + extra)), r9);      // c.hi -> r9
         emit_mov(*(rsp + (32 + extra)), rdx);     // b.lo -> rdx
         emit_mov(*(rsp + (40 + extra)), rcx);     // b.hi -> rcx
         emit_mov(*(rsp + (48 + extra)), rdi);     // a.lo -> rdi
         emit_mov(*(rsp + (56 + extra)), rsi);     // a.hi -> rsi
         emit_align_stack(rax);
         emit_bytes(0x48, 0xb8);
         emit_operand_ptr(softfloatfun);
         emit_bytes(0xff, 0xd0);
         emit_restore_stack();
         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace_basic();
         // Free 2 extra v128 slots (consumed 3, keep 1 for result)
         emit_add(32 + extra, rsp);
         emit_mov(rax, *rsp);
         emit_mov(rdx, *(rsp + 8));
      }

      void emit_v128_binop_softfloat(v128_t (*softfloatfun)(v128_t, v128_t)) {
         int32_t extra = emit_setup_backtrace();
         emit_push(rdi);
         emit_push(rsi);
         emit_mov(*(rsp + (16 + extra)), rdx);
         emit_mov(*(rsp + (24 + extra)), rcx);
         emit_mov(*(rsp + (32 + extra)), rdi);
         emit_mov(*(rsp + (40 + extra)), rsi);
         emit_align_stack(rax);
         // movabsq $softfloatfun, %rax
         emit_bytes(0x48, 0xb8);
         emit_operand_ptr(softfloatfun);
         // callq *%rax
         emit_bytes(0xff, 0xd0);
         emit_restore_stack();
         emit_pop(rsi);
         emit_pop(rdi);
         emit_restore_backtrace_basic();
         emit_add(16 + extra, rsp);
         emit_mov(rax, *rsp);
         emit_mov(rdx, *(rsp + 8));
      }

      void* emit_error_handler(void (*handler)()) {
         void* result = code;
         // andq $-16, %rsp;
         emit_bytes(0x48, 0x83, 0xe4, 0xf0);
         // movabsq &on_unreachable, %rax
         emit_bytes(0x48, 0xb8);
         emit_operand_ptr(handler);
         // callq *%rax
         emit_bytes(0xff, 0xd0);
         return result;
      }

      void emit_align_stack() {
         // mov %rsp, %rcx; andq $-16, %rsp; push rcx; push %rcx
         emit_bytes(0x48, 0x89, 0xe1);
         emit_bytes(0x48, 0x83, 0xe4, 0xf0);
         emit_bytes(0x51);
         emit_bytes(0x51);
      }
      void emit_align_stack(general_register64 temp) {
         // mov %rsp, %temp; andq $-16, %rsp; push temp; push %temp
         if(temp & 8) unimplemented();
         emit_bytes(0x48, 0x89, 0xe0 | temp);
         emit_bytes(0x48, 0x83, 0xe4, 0xf0);
         emit_bytes(0x50 | temp);
         emit_bytes(0x50 | temp);
      }

      void emit_restore_stack() {
         // mov (%rsp), %rsp
         emit_bytes(0x48, 0x8b, 0x24, 0x24);
      }

      void emit_host_call(uint32_t funcnum) {
         emit_validate_watermark();
         uint32_t extra = 0;
         if (_enable_backtrace) {
            emit_bytes(0x55);             // pushq %rbp
            emit_bytes(0x48, 0x89, 0x27); // movq %rsp, (%rdi)
            extra = 8;
         }
         emit_inline_host_call(funcnum, extra);
      }

      // Direct trampoline dispatch with a canonical table fallback.
      // Trampoline signature: native_value(*)(void* host, native_value* args, char* memory)
      // SysV ABI: rdi=host_ptr, rsi=args_buf, rdx=linear_memory
      static constexpr int32_t trampoline_ptrs_offset() { return 160; }
      static constexpr int32_t host_ptr_offset() { return 168; }

      void emit_inline_host_call(uint32_t funcnum, uint32_t extra) {
         // Keep the existing reverse-order argument buffer for direct bindings.
         // Canonical bindings have no direct trampoline and need table dispatch.
         emit_bytes(0x57, 0x56); // save context and linear memory
         emit_mov(ebx, *(rdi + 16)); // synchronize recursive-call depth
         emit_mov(rsi, rdx); // direct-call memory argument
         emit_bytes(0x48, 0x8d, 0x74, 0x24, static_cast<uint8_t>(24 + extra));
         // RSI now points at the last Wasm argument, before stack alignment.
         emit_bytes(0x48, 0x89, 0xe0);
         emit_bytes(0x48, 0x83, 0xe4, 0xf0);
         emit_bytes(0x50, 0x50);

         emit_mov(*(rdi + trampoline_ptrs_offset()), rax);
         emit_bytes(0x48, 0x85, 0xc0); // test %rax, %rax
         auto* no_table = emit_branchcc32(JZ);
         emit_mov(*(rax + static_cast<int32_t>(funcnum * 8)), rcx);
         emit_bytes(0x48, 0x85, 0xc9); // test %rcx, %rcx
         auto* no_trampoline = emit_branchcc32(JZ);
         emit_mov(*(rdi + host_ptr_offset()), rdi);
         emit_bytes(0x48, 0xb8);
         emit_operand_ptr(&invoke_host_trampoline);
         emit_bytes(0xff, 0xd0);
         emit_bytes(0xe9);
         auto* done = emit_branch_target32();

         fix_branch(no_table, code);
         fix_branch(no_trampoline, code);
         // RDI is still the context; the fallback reverses scalar slots on
         // the native stack and retains the C++ exception escape boundary.
         emit_mov(funcnum, edx);
         emit_mov(*(rdi + 16), ecx);
         emit_bytes(0x48, 0xb8);
         emit_operand_ptr(&call_host_function);
         emit_bytes(0xff, 0xd0);
         fix_branch(done, code);

         emit_bytes(0x48, 0x8b, 0x24, 0x24); // restore native stack
         emit_bytes(0x5e, 0x5f);
         if (_enable_backtrace) {
            emit_bytes(0x31, 0xc9); // preserve RAX:RDX return values
            emit_bytes(0x48, 0x89, 0x0f);
            emit_bytes(0x5d);
         }
         emit_bytes(0xc3);
      }

      // Needs to run before saving %rdi.  Returns the number of bytes pushed onto the stack.
      uint32_t emit_setup_backtrace() {
         if (_enable_backtrace) {
            // callq next
            emit_bytes(0xe8);
            emit_operand32(0);
            // next:
            // pushq %rbp
            emit_bytes(0x55);
            // movq %rsp, (%rdi)
            emit_bytes(0x48, 0x89, 0x27);
            return 16;
         } else {
            return 0;
         }
      }
      // Does not adjust the stack pointer.  Use this if the
      // stack pointer adjustment is combined with another instruction.
      void emit_restore_backtrace_basic() {
         if (_enable_backtrace) {
            // Preserve RAX:RDX, the SysV return registers for v128 helpers.
            // RCX is caller-saved and dead after the helper returns.
            // xorl %ecx, %ecx; movq %rcx, (%rdi)
            emit_bytes(0x31, 0xc9);
            emit_bytes(0x48, 0x89, 0x0f);
         }
      }
      void emit_restore_backtrace() {
         if (_enable_backtrace) {
            emit_restore_backtrace_basic();
            // addq $16, %rsp
            emit_bytes(0x48, 0x83, 0xc4, 0x10);
         }
      }

      bool is_host_function(uint32_t funcnum) { return funcnum < _mod.get_imported_functions_size(); }

      // Catch host exceptions before they cross generated frames: their unwind
      // descriptions do not preserve every callee-saved register.
      // Args retain reverse Wasm stack order; the table path converts them.
      // remaining_stack is synced to context for recursive host→WASM calls.
      static native_value call_host_function(void* ctx, native_value* args, uint32_t idx, uint32_t remaining_stack) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         auto saved = context->_remaining_call_depth;
         context->_remaining_call_depth = remaining_stack;

         native_value result;
         longjmp_on_exception([&]() {
            if (context->_host_trampoline_ptrs) {
               auto trampoline = context->_host_trampoline_ptrs[idx];
               if (trampoline) {
                  result = trampoline(context->get_host_ptr(), args, context->linear_memory());
                  return;
               }
            }
            result = context->call_host_function(args, idx);
         });
         context->_remaining_call_depth = saved;
         return result;
      }

      static int32_t current_memory(void* ctx /*rdi*/) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         return context->current_linear_memory();
      }

      static int64_t current_memory64(void* ctx /*rdi*/) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         return static_cast<int64_t>(context->current_linear_memory());
      }

      static int32_t grow_memory(void* ctx /*rdi*/, int32_t pages) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         return context->grow_linear_memory(pages);
      }

      static int64_t grow_memory64(void* ctx /*rdi*/, int64_t pages) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         int32_t result = context->grow_linear_memory(static_cast<int32_t>(pages));
         return (result == -1) ? int64_t(-1) : static_cast<int64_t>(result);
      }

      static void init_memory(void* ctx /*rdi*/, uint32_t x /*esi*/, uint32_t d /*edx*/, uint32_t s /*ecx*/, uint32_t n /*r8d*/) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         context->init_linear_memory(x, d, s, n);
      }

      static void drop_data(void* ctx /*rdi*/, uint32_t x /*esi*/) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         context->drop_data(x);
      }

      static void init_table(void* ctx /*rdi*/, uint32_t packed /*esi*/, uint32_t d /*edx*/, uint32_t s /*ecx*/, uint32_t n /*r8d*/) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         uint32_t elem_idx = packed & 0xFFFF;
         uint32_t table_idx = packed >> 16;
         context->init_table(elem_idx, d, s, n, table_idx);
      }

      static void drop_elem(void* ctx /*rdi*/, uint32_t x /*esi*/) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         context->drop_elem(x);
      }

      static uint32_t table_get_helper(void* ctx, uint32_t table_idx, uint32_t elem_idx) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         if (elem_idx >= context->get_table_size(table_idx))
            signal_throw<wasm_interpreter_exception>("table index out of range");
         return context->get_table_base(table_idx)[elem_idx].index;
      }

      static void table_set_helper(void* ctx, uint32_t table_idx, uint32_t elem_idx, uint32_t val) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         if (elem_idx >= context->get_table_size(table_idx))
            signal_throw<wasm_interpreter_exception>("table index out of range");
         context->get_table_base(table_idx)[elem_idx] = context->make_table_entry(table_idx, val);
      }

      static uint32_t table_grow_helper(void* ctx, uint32_t table_idx, uint32_t delta, uint32_t init_val) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         auto te = context->make_table_entry(table_idx, init_val);
         return context->table_grow(table_idx, delta, te);
      }

      static uint32_t table_size_helper(void* ctx, uint32_t table_idx) {
         return static_cast<jit_execution_context<false>*>(ctx)->get_table_size(table_idx);
      }

      static void table_fill_helper(void* ctx, uint32_t table_idx, uint32_t i, uint32_t val, uint32_t n) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         auto te = context->make_table_entry(table_idx, val);
         context->table_fill(table_idx, i, te, n);
      }

      // Runtime helper for atomic RMW operations in single-threaded mode.
      // Returns the old value. For cmpxchg, expected is in args[0] and replacement in args[1].
      static uint64_t atomic_rmw_helper(void* ctx, uint8_t sub, uint32_t addr, uint32_t offset, uint64_t val1, uint64_t val2) {
         auto* context = static_cast<jit_execution_context<false>*>(ctx);
         char* mem = context->linear_memory();
         char* ptr = mem + addr + offset;
         auto asub = static_cast<atomic_sub>(sub);
         // Lambda helpers for RMW
         auto rmw32 = [&](auto op) -> uint64_t {
            uint32_t old; std::memcpy(&old, ptr, 4);
            uint32_t nv = op(old, static_cast<uint32_t>(val1)); std::memcpy(ptr, &nv, 4);
            return old;
         };
         auto rmw64 = [&](auto op) -> uint64_t {
            uint64_t old; std::memcpy(&old, ptr, 8);
            uint64_t nv = op(old, val1); std::memcpy(ptr, &nv, 8);
            return old;
         };
         auto rmw8 = [&](auto op) -> uint64_t {
            uint8_t old; std::memcpy(&old, ptr, 1);
            uint8_t nv = op(old, static_cast<uint8_t>(val1)); std::memcpy(ptr, &nv, 1);
            return old;
         };
         auto rmw16 = [&](auto op) -> uint64_t {
            uint16_t old; std::memcpy(&old, ptr, 2);
            uint16_t nv = op(old, static_cast<uint16_t>(val1)); std::memcpy(ptr, &nv, 2);
            return old;
         };
         auto rmw32u = [&](auto op) -> uint64_t {
            uint32_t old; std::memcpy(&old, ptr, 4);
            uint32_t nv = op(old, static_cast<uint32_t>(val1)); std::memcpy(ptr, &nv, 4);
            return old;
         };

         switch(asub) {
#define RMW_CASES(OP, op_fn) \
         case atomic_sub::i32_atomic_rmw_##OP:     return rmw32(op_fn); \
         case atomic_sub::i64_atomic_rmw_##OP:     return rmw64(op_fn); \
         case atomic_sub::i32_atomic_rmw8_##OP##_u:  return rmw8(op_fn); \
         case atomic_sub::i32_atomic_rmw16_##OP##_u: return rmw16(op_fn); \
         case atomic_sub::i64_atomic_rmw8_##OP##_u:  return rmw8(op_fn); \
         case atomic_sub::i64_atomic_rmw16_##OP##_u: return rmw16(op_fn); \
         case atomic_sub::i64_atomic_rmw32_##OP##_u: return rmw32u(op_fn);

         RMW_CASES(add, [](auto a, auto b) { return a + b; })
         RMW_CASES(sub, [](auto a, auto b) { return a - b; })
         RMW_CASES(and, [](auto a, auto b) { return a & b; })
         RMW_CASES(or,  [](auto a, auto b) { return a | b; })
         RMW_CASES(xor, [](auto a, auto b) { return a ^ b; })
#undef RMW_CASES
         // xchg
         case atomic_sub::i32_atomic_rmw_xchg:     return rmw32([](auto, auto b) { return b; });
         case atomic_sub::i64_atomic_rmw_xchg:     return rmw64([](auto, auto b) { return b; });
         case atomic_sub::i32_atomic_rmw8_xchg_u:  return rmw8([](auto, auto b) { return b; });
         case atomic_sub::i32_atomic_rmw16_xchg_u: return rmw16([](auto, auto b) { return b; });
         case atomic_sub::i64_atomic_rmw8_xchg_u:  return rmw8([](auto, auto b) { return b; });
         case atomic_sub::i64_atomic_rmw16_xchg_u: return rmw16([](auto, auto b) { return b; });
         case atomic_sub::i64_atomic_rmw32_xchg_u: return rmw32u([](auto, auto b) { return b; });
         // cmpxchg: val1=expected, val2=replacement
         case atomic_sub::i32_atomic_rmw_cmpxchg: {
            uint32_t old; std::memcpy(&old, ptr, 4);
            if (old == static_cast<uint32_t>(val1)) { uint32_t r = static_cast<uint32_t>(val2); std::memcpy(ptr, &r, 4); }
            return old;
         }
         case atomic_sub::i64_atomic_rmw_cmpxchg: {
            uint64_t old; std::memcpy(&old, ptr, 8);
            if (old == val1) std::memcpy(ptr, &val2, 8);
            return old;
         }
         case atomic_sub::i32_atomic_rmw8_cmpxchg_u: {
            uint8_t old; std::memcpy(&old, ptr, 1);
            if (old == static_cast<uint8_t>(val1)) { uint8_t r = static_cast<uint8_t>(val2); std::memcpy(ptr, &r, 1); }
            return old;
         }
         case atomic_sub::i32_atomic_rmw16_cmpxchg_u: {
            uint16_t old; std::memcpy(&old, ptr, 2);
            if (old == static_cast<uint16_t>(val1)) { uint16_t r = static_cast<uint16_t>(val2); std::memcpy(ptr, &r, 2); }
            return old;
         }
         case atomic_sub::i64_atomic_rmw8_cmpxchg_u: {
            uint8_t old; std::memcpy(&old, ptr, 1);
            if (old == static_cast<uint8_t>(val1)) { uint8_t r = static_cast<uint8_t>(val2); std::memcpy(ptr, &r, 1); }
            return old;
         }
         case atomic_sub::i64_atomic_rmw16_cmpxchg_u: {
            uint16_t old; std::memcpy(&old, ptr, 2);
            if (old == static_cast<uint16_t>(val1)) { uint16_t r = static_cast<uint16_t>(val2); std::memcpy(ptr, &r, 2); }
            return old;
         }
         case atomic_sub::i64_atomic_rmw32_cmpxchg_u: {
            uint32_t old; std::memcpy(&old, ptr, 4);
            if (old == static_cast<uint32_t>(val1)) { uint32_t r = static_cast<uint32_t>(val2); std::memcpy(ptr, &r, 4); }
            return old;
         }
         default: return 0;
         }
      }

      static void on_memory_error() { signal_throw<wasm_memory_exception>("wasm memory out-of-bounds"); }

      static void on_unreachable() { signal_throw<wasm_interpreter_exception>( "unreachable" ); }
      static void on_fp_error() { signal_throw<wasm_interpreter_exception>( "floating point error" ); }
      static void on_call_indirect_error() { signal_throw<wasm_interpreter_exception>( "call_indirect out of range" ); }
      static void on_type_error() { signal_throw<wasm_interpreter_exception>( "call_indirect incorrect function type" ); }
      static void on_stack_overflow() { signal_throw<wasm_interpreter_exception>( "stack overflow" ); }
    public:
      template<class T> static void* pzam_address(T pointer) {
         if constexpr (std::is_null_pointer_v<T>) return nullptr;
         else return reinterpret_cast<void*>(pointer);
      }

      // Also used by the PZAM loader. JIT1 helper ABIs have their own symbols.
      static void populate_pzam_symbols(void** table) {
         #define PSIZAM_JIT1_COMMON(symbol, address) \
            table[static_cast<uint32_t>(reloc_symbol::symbol)] = pzam_address(address);
         #define PSIZAM_JIT1_X64(symbol, address) PSIZAM_JIT1_COMMON(symbol, address)
         #define PSIZAM_JIT1_A64(symbol, address)
#ifdef PSIZAM_SOFTFLOAT
         #define PSIZAM_JIT1_SOFTFLOAT(symbol, address) PSIZAM_JIT1_COMMON(symbol, address)
#else
         #define PSIZAM_JIT1_SOFTFLOAT(symbol, address)
#endif
         #include <psizam/detail/jit1_symbols.def>
         #undef PSIZAM_JIT1_COMMON
         #undef PSIZAM_JIT1_X64
         #undef PSIZAM_JIT1_A64
         #undef PSIZAM_JIT1_SOFTFLOAT
         #define PSIZAM_JIT_HELPER(symbol, function) \
            table[static_cast<uint32_t>(reloc_symbol::symbol)] = reinterpret_cast<void*>(&function);
         #include <psizam/detail/jit_helper_symbols.def>
         #undef PSIZAM_JIT_HELPER
         static const uint8_t popcnt4[] = {0,1,1,2,1,2,2,3,1,2,2,3,2,3,3,4};
         table[static_cast<uint32_t>(reloc_symbol::simd_popcnt4_table)] = const_cast<uint8_t*>(popcnt4);
      }

      static reloc_symbol pzam_symbol(uintptr_t address) {
         static const auto symbols = [] {
            void* table[static_cast<size_t>(reloc_symbol::NUM_SYMBOLS)]{};
            populate_pzam_symbols(table);
            std::unordered_map<uintptr_t, reloc_symbol> result;
            for (size_t i = 0; i < std::size(table); ++i)
               if (table[i]) result.emplace(reinterpret_cast<uintptr_t>(table[i]), static_cast<reloc_symbol>(i));
            return result;
         }();
         auto it = symbols.find(address);
         PSIZAM_ASSERT(it != symbols.end(), wasm_parse_exception, "Unregistered JIT1 PZAM helper");
         return it->second;
      }

   };
   using machine_code_writer_x64 = machine_code_writer_t<>;
#ifdef __x86_64__
   using machine_code_writer = machine_code_writer_x64;
#endif

}
