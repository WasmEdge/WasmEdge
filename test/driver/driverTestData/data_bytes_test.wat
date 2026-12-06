(module
  (import "env" "g" (global $g i32))
  (memory 1)
  (data (i32.const 16) "Hello, world!\00\01\1f\7f\ff\0a\09")
  (data "\00ok\7f")
  (data (i32.const 8) "")
  (data "")
  (data (global.get $g) "Z")
)
