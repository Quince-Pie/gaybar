(module
  (import "bar" "emit" (func $emit (param i32 i32) (result i32)))
  (memory 1)
  (func (export "bar_abi_version") (result i32) i32.const 15)
  (func (export "bar_reserve") (param i32) (result i32) i32.const 16)
  (func (export "bar_handle") (param $input i32) (param i32) (result i32)
    (local $count i32) (local $state i32)
    local.get $input i32.load local.set $count
    local.get $input i32.load offset=4 local.set $state
    (block $end (loop $again
      local.get $count i32.eqz br_if $end
      local.get $state local.get $state i32.const 13 i32.shr_u i32.xor
      i32.const 1664525 i32.mul i32.const 1013904223 i32.add local.set $state
      local.get $count i32.const 1 i32.sub local.set $count
      br $again))
    i32.const 8 local.get $state i32.store
    i32.const 8 i32.const 4 call $emit drop
    i32.const 0))
