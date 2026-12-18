(module
  ;; Deliberately unexported; policy cannot inspect only exported memories.
  (memory 3)
  (func $start (loop $spin br $spin))
  (start $start))
