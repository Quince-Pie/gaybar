(module
  (import "wasi_snapshot_preview1" "proc_exit" (func (param i32)))
  ;; A rejected import must never reach even a module's start function.
  (func $start (loop $spin br $spin))
  (start $start))
