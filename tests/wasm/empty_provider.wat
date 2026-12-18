(module
  (import "bar" "emit" (func $emit (param i32 i32) (result i32)))
  (memory 1 256)
  (func (export "bar_abi_version") (result i32) i32.const 15)
  (func (export "bar_reserve") (param $length i32) (result i32)
    (local $pages i32)
    local.get $length i32.const 65551 i32.add i32.const 16 i32.shr_u
    local.set $pages
    local.get $pages memory.size i32.gt_u
    if
      local.get $pages memory.size i32.sub memory.grow i32.const -1 i32.eq
      if i32.const 0 return end
    end
    i32.const 16)
  (func (export "bar_handle") (param $input i32) (param $length i32) (result i32)
    local.get $length i32.const 32 i32.lt_u
    if i32.const -1 return end
    local.get $input local.get $input i32.load16_u offset=4 i32.const 32768 i32.or
    i32.store16 offset=4
    local.get $input i32.const 32 i32.store offset=8
    local.get $input i32.const 0 i32.store offset=12
    local.get $input i32.const 32 call $emit))
