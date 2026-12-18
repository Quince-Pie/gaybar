(module
  (import "bar" "emit" (func $emit (param i32 i32) (result i32)))
  (memory 1)
  (data (i32.const 0) "startup")
  (func $start i32.const 0 i32.const 7 call $emit drop)
  (start $start)
  (func (export "bar_abi_version") (result i32) i32.const 15)
  (func (export "bar_reserve") (param i32) (result i32) i32.const 16)
  (func (export "bar_handle") (param i32 i32) (result i32) i32.const 0))
