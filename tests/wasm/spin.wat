(module
  (memory 1)
  (func (export "bar_abi_version") (result i32) i32.const 15)
  (func (export "bar_reserve") (param i32) (result i32) i32.const 16)
  (func (export "bar_handle") (param i32 i32) (result i32)
    (loop $spin br $spin) i32.const 0))
