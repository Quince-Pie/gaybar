(module
  (import "bar" "calendar" (func $calendar (param i32 i32 i32 i32) (result i64)))
  (memory (export "memory") 1 2)
  (func (export "bar_abi_version") (result i32) i32.const 15)
  (func (export "bar_reserve") (param i32) (result i32) i32.const 1024)
  (func (export "bar_handle") (param i32 i32) (result i32) i32.const 0))
