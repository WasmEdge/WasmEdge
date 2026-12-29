set pagination off
set confirm off
set breakpoint pending on
source @HELPER@
break dwarf_basic.c:@BREAK_SUMLIST@
run
echo @@BT1\n
bt 3
# begin variables
echo @@LOCALS\n
info locals
echo @@HEAD_RAW\n
print -raw-values -- Head
echo @@HEAD\n
print Head
echo @@WASM_VALUE\n
print $wasm(N)->Value
echo @@COUNTER\n
print Counter
echo @@NODE1\n
print Nodes[1].Value
echo @@GLOBAL\n
print $wasm_global("Counter")
# As if another instance published its memory base last.
set variable __wasmedge_debug_membase = __wasmedge_debug_membase + 16
echo @@OTHER_PLAIN\n
print Counter
echo @@OTHER_GLOBAL\n
print $wasm_global("Counter")
set variable __wasmedge_debug_membase = __wasmedge_debug_membase - 16
echo @@RESTORED\n
print Counter
echo @@CONSTANT\n
print $wasm_global("NodeCount")
echo @@NULL\n
print Nodes[2].Next
echo @@NULL_HOST\n
print $wasm(Nodes[2].Next)
echo @@UNREADABLE\n
python print(gdb.default_visualizer(gdb.Value(0).cast(gdb.parse_and_eval("Head").type.pointer()).dereference()).to_string())
# end variables
delete
break dwarf_basic.c:@BREAK_FACT@
continue
echo @@BT2\n
bt 3
# begin variables
echo @@FACT_N\n
print N
# end variables
kill
quit
