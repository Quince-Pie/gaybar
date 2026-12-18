(module
  (memory 1)
  (func $start (loop $spin br $spin))
  (start $start)
  (func (export "bar_abi_version") (result i32) i32.const 15)
  (func (export "bar_reserve") (param i32) (result i32) i32.const 16)
  (func (export "bar_handle") (param i32 i32) (result i32) i32.const 0))
