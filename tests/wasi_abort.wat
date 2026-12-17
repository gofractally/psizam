;; A WASI command with one import beside WASI's: psibase.abortMessage.
;; Run with no argument it writes "before\n" and aborts with a message;
;; with one argument it writes "fine\n" and returns without calling it;
;; with two it aborts with a message that lies outside its memory.
(module
  (import "psibase" "abortMessage" (func $abort (param i32 i32)))
  (import "wasi_snapshot_preview1" "args_sizes_get" (func $args_sizes_get (param i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "fd_write" (func $fd_write (param i32 i32 i32 i32) (result i32)))
  (memory (export "memory") 1)
  (data (i32.const 32) "before\n")
  (data (i32.const 48) "fine\n")
  (data (i32.const 64) "the service said no")
  (data (i32.const 96) "after\n")
  ;; 0: argc  4: size of the arguments  8: iovec  16: bytes written
  (func $write (param $ptr i32) (param $len i32)
    (i32.store (i32.const 8) (local.get $ptr))
    (i32.store (i32.const 12) (local.get $len))
    (drop (call $fd_write (i32.const 1) (i32.const 8) (i32.const 1) (i32.const 16))))
  (func (export "_start")
    (drop (call $args_sizes_get (i32.const 0) (i32.const 4)))
    (if (i32.eq (i32.load (i32.const 0)) (i32.const 2))
      (then (call $write (i32.const 48) (i32.const 5)) (return)))
    (call $write (i32.const 32) (i32.const 7))
    (if (i32.eq (i32.load (i32.const 0)) (i32.const 3))
      (then (call $abort (i32.const 0xfffffff0) (i32.const 0x100000))))
    (call $abort (i32.const 64) (i32.const 19))
    (call $write (i32.const 96) (i32.const 6))))
