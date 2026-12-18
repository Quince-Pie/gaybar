(module
  (import "bar" "emit" (func $emit (param i32 i32) (result i32)))
  (import "bar" "monotonic_ns" (func $clock (result i64)))
  (memory 1)
  (func (export "bar_abi_version") (result i32) i32.const 15)
  (func (export "bar_reserve") (param i32) (result i32) i32.const 16)
  (func (export "bar_handle") (param i32 i32) (result i32)
    i32.const 8 call $clock i64.store
    i32.const 8 i32.const 8 call $emit drop i32.const 0))
