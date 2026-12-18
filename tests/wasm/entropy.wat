(module
  (import "bar" "emit" (func $emit (param i32 i32) (result i32)))
  (import "bar" "entropy" (func $entropy (param i32 i32) (result i32)))
  (memory 1)
  (func (export "bar_abi_version") (result i32) i32.const 15)
  (func (export "bar_reserve") (param i32) (result i32) i32.const 128)
  (func (export "bar_handle") (param i32 i32) (result i32)
    (local $status i32)
    i32.const 512 i32.const 32 call $entropy local.tee $status
    if (result i32)
      local.get $status
    else
      i32.const 512 i32.const 32 call $emit
    end))
