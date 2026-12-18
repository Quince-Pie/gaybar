(module
  (import "bar" "emit" (func $emit (param i32 i32) (result i32)))
  (memory 1 4)
  (global $counter (mut i32) (i32.const 0))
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
    (local $command i32)
    local.get $length
    if local.get $input i32.load8_u local.set $command end
    local.get $command i32.const 1 i32.eq
    if i32.const -1 i32.const 2 call $emit drop i32.const 0 return end
    local.get $command i32.const 2 i32.eq
    if i32.const 0 i32.const -1 call $emit drop i32.const 0 return end
    local.get $command i32.const 3 i32.eq
    if local.get $input local.get $length call $emit drop unreachable end
    local.get $command i32.const 4 i32.eq
    if local.get $input local.get $length call $emit drop i32.const 42 return end
    local.get $command i32.const 5 i32.eq
    if
      i32.const 8 i32.const 4 memory.grow i32.store
      i32.const 8 i32.const 4 call $emit drop i32.const 0 return
    end
    local.get $command i32.const 6 i32.eq
    if
      global.get $counter i32.const 1 i32.add global.set $counter
      i32.const 8 global.get $counter i32.store
      i32.const 8 i32.const 4 call $emit drop i32.const 0 return
    end
    local.get $input local.get $length call $emit drop
    local.get $command i32.const 7 i32.eq
    if i32.const 0 i32.const 0 call $emit drop end
    i32.const 0))
