# psizam wasmtime backend

`shim/` is a Rust static library with a C ABI over the pinned wasmtime fork.
`include/psizam/wasmtime_backend.hpp` is the C++ side, and the only interface
meant for embedders. `tests/` holds the backend's tests. See also
[docs/wasmtime-memory16.md](../docs/wasmtime-memory16.md).

## Abandoning a compilation

Compiling is not bounded by the size of the module: a small adversarial
function can keep the compiler busy for a long time. An embedder that bounds
how long it waits creates a `compile_cancel`, passes it to `compile` or
`compile_metered`, and calls `cancel()` from another thread when it stops
waiting. The compilation then throws `compile_cancelled`:

- no further function is started, and the functions already in the compiler
  give up between its passes or inside register allocation, so the wait after
  `cancel()` is short but not zero;
- nothing is produced or cached, and the runtime is unaffected: the same bytes
  can be compiled again, with a new `compile_cancel` (one that has been set
  stays set);
- `compile_cancelled` says nothing about the module. Do not record the module
  as refused because of it;
- a `compile_cancel` that is never set changes nothing: the artifact is
  byte-identical to one compiled without it.

Not covered: assembling text into a binary, validation, and the three large
sorts inside the register allocator are not interrupted.

## Fuel

With `engine_options::fuel = true` the compiled code counts what it executes
and an instance stops when what it was given is used up.

- **What is counted.** wasmtime's fuel: one for each wasm instruction but
  `nop`, `drop`, `block` and `loop`; a bulk memory instruction also one for
  each byte. The count is of the module's instructions alone: the same on
  every machine and in every build of this engine with the same wasmtime.
  That is the engine's own table of costs; an embedder can give another.
- **The table of costs.** `engine_options::operator_costs` names the entries
  of the engine's table that are to be other than its own, each by the
  engine's name for it. An operator's entry (`I32Load`, `MemoryFill`) is what
  one execution of the operator counts. A cost by size
  (`memory_fill_per_byte`, `memory_grow_per_page`) is what each byte, element
  or page counts besides. An entry is one byte: 0 to 255. One is counted for
  each function entered, whatever the table says. An entry that is not named
  keeps the engine's cost, and with none named the runtime is the one it was
  before there was this option. `runtime::operator_costs()` gives the whole
  table a runtime counts by, every entry the engine has (628 operators and
  16 costs by size in the pinned engine), so an embedder whose table is a
  rule between machines can hold it to its own list entry by entry. Entries
  without `fuel`, a name the engine does not have and a name given twice make
  the runtime's constructor throw. The table is the embedder's: psizam hands
  it to the engine and has none of its own.
- **Giving and reading.** `instance::set_fuel(n)` says what the instance may
  use from here on; `instance::fuel()` is what it has left. An instance begins
  with all there is. Like the stack budget, fuel is the instance's and is not
  reset between calls.
- **Running out.** The call throws `trap` with `trap_kind::out_of_fuel`, the
  instance has none left, and it is usable again once it is given some.
- **Where the engine looks.** At the head of a loop and at the entry of a
  function, not at each instruction. So a call that is given a few less than
  it uses still ends, with none left; given less than that, it stops. The
  tests hold both sides of that edge to the numbers of the Rust node's gas
  vectors (gofractally/psibase, `rust/node/psizam/tests/engine-data/gas-vectors.txt`),
  so the two embedders stop the same calls.
- **Host functions.** A host function is not counted. One that should cost
  something calls `instance::charge_fuel(amount)`, which takes the amount from
  what its caller has left and says whether there was enough. If there was
  not, the instance has none left; a host function that returns anyway goes
  back to wasm that stops only where it next looks, so one that must stop the
  call throws.
- **Artifacts.** The code of a counting engine is other code. A
  `module::serialize` artifact loads only into a runtime with the same `fuel`
  and the same table of costs: make both part of any cache key. A runtime
  given entries of a table and a runtime given none keep their artifacts
  apart, also where each entry was given the cost the engine has for it.
- **Off** (the default) nothing is counted: `fuel()` has no value, `set_fuel`
  does nothing, `charge_fuel` takes nothing and answers true, and the compiled
  code and its artifacts are those of an engine without this option.

## The pages a memory is made with

`module::memory_pages()` is how many 64 KiB pages an instance of the module
has when it is made, before anything of the module runs: the least size its
memory declares, whatever the greatest and whether or not the memory is
exported, and 0 for a module without a memory. It is read from the module, so
it is the same for a module that was compiled and for one that was loaded
from its artifact (`runtime::load`), and an embedder that charges for memory
by the page has it before an instance is made. The tests hold it to what the
instance then has.

## Debugging aids

Three `engine_options` fields help with debugging guest code. All are off by
default, are chosen per runtime (engine), and do not change what a module
computes. An option that cannot be honoured makes the runtime's constructor
throw; nothing is silently adjusted.

### Wasm backtraces: `backtrace`, `backtrace_max_frames`, `backtrace_details`

With `backtrace = true`:

- `instance::backtrace()`, called from a host function, returns the wasm
  frames of that instance now on the stack.
- `instance::failure_backtrace()` returns the frames that were on the stack
  when the most recent call into the instance failed: where it trapped, or
  from where the host function that threw was called. Every call into the
  instance clears it first, so after a successful call it is empty.

The text of a failure (`trap::what()`) never lists frames: it is byte for byte
the same with backtraces on and off, so it is safe to put where nodes with
different settings compare it. The frames are only in `failure_backtrace()`.

Frames come innermost first. Each `frame` has the function's index, its name
from the module's name section exactly as written there (demangle it
yourself), and the offset of its instruction in the module binary that was
compiled. With `backtrace_details = true` as well, a frame also has the source
file, line and column from the module's DWARF.

What they cost, and why they are off by default:

- Off, a failing call walks no stack and both functions return no frames.
- On, every failing call walks the whole wasm stack and looks up the innermost
  `backtrace_max_frames` frames (default 512), whether or not anyone reads the
  result. A guest can make calls fail as often as it likes, and a stack
  overflow is thousands of frames deep, so the limit is what bounds the work.
- `backtrace_details` makes each module keep its DWARF for as long as it is
  loaded, and makes each captured frame a DWARF lookup.

`backtrace_details` without `backtrace`, or `backtrace` with a limit of zero,
is refused.

Only frames of the instance asked are returned: when instances call each other
through host functions, ask each one.

### Native debug information: `debug_info`

With `debug_info = true`, wasmtime translates each module's DWARF into native
debug information and registers the compiled code with the GDB JIT interface
(`__jit_debug_descriptor` and `__jit_debug_register_code`, which the shim
defines). gdb or lldb attached to the process then sees wasm functions and
their source lines: a breakpoint can be set on a wasm function by name, and
stops show the C source position. A module without DWARF is registered with
its function symbols only. The registration lasts as long as the compiled
module.

It costs compile time, and each registered image is a second copy of the
module's compiled code held for the module's lifetime. On macOS lldb must be
told to read the interface, before the process starts:
`settings set plugin.jit-loader.gdb.enable on`. Do not count on reading wasm
locals: in the one case tried (a `-O0` C function under lldb) the parameter
showed as unavailable.

### Limits

- A serialized artifact (`module::serialize`) only loads into a runtime with
  the same `backtrace_details` and `debug_info`. Make both part of any cache
  key. `backtrace` and `backtrace_max_frames` do not affect artifacts.
- Source positions need the module's code to be where its DWARF says it is.
  The engine compiles every module as handed in, under both float profiles
  and with or without stack accounting (`compile_metered` only appends custom
  sections), so a frame's `module_offset` is an offset into the module as
  deployed and its file and line come from that module's own DWARF.
- Running out of native stack and running out of the stack budget are
  reported identically, as a stack overflow with the text `stack overflow`.
- wasmtime's `WASMTIME_BACKTRACE_DETAILS` environment variable has no effect;
  only the options do.
