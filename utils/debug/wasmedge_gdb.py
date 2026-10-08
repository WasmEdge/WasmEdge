# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors
"""gdb helpers for WasmEdge native debug info.

Load with: source utils/debug/wasmedge_gdb.py
"""
import gdb
import gdb.printing


def _frame_objfile(frame):
    try:
        symtab = frame.find_sal().symtab
    except gdb.error:
        return None
    return symtab.objfile if symtab is not None else None


def _memory_base():
    frame = gdb.selected_frame()
    while frame is not None:
        try:
            return int(frame.read_var("__wasm_memory"))
        except (ValueError, gdb.error):
            if frame.type() != gdb.INLINE_FRAME:
                break
            frame = frame.older()
    raise gdb.GdbError(
        "no __wasm_memory in the selected frame or the function that it is "
        "inlined into")


def _objfile_symbol(objfile, name):
    lookup = getattr(objfile, "lookup_global_symbol", None)
    sym = lookup(name) if lookup is not None else None
    if sym is not None:
        return sym
    statics = getattr(gdb, "lookup_static_symbols", None)
    if statics is not None:
        found = [s for s in statics(name)
                 if s.symtab is not None and s.symtab.objfile == objfile]
        if len(found) > 1:
            raise gdb.GdbError(
                "more than one compile unit defines %s, select a frame in "
                "the one to read" % name)
        return found[0] if found else None
    lookup = getattr(objfile, "lookup_static_symbol", None)
    return lookup(name) if lookup is not None else None


def _unit_symbol(frame, name):
    """Return the file-scope variable name of the compile unit of frame."""
    try:
        block = frame.block()
    except RuntimeError:
        return None
    static = block.static_block if block is not None else None
    if static is None:
        return None
    for sym in static:
        if sym.name == name and (sym.is_variable or sym.is_constant):
            return sym
    return None


def _debug_membase(objfile):
    sym = _objfile_symbol(objfile, "__wasmedge_debug_membase")
    return int(sym.value()) if sym is not None else None


def _module_id(objfile):
    sym = _objfile_symbol(objfile, "__wasmedge_debug_module")
    return int(sym.value()) if sym is not None else None


def _find_global(objfile, name):
    """Return the symbol of a C global and the objfile that holds it."""
    if objfile is None:
        return None, None
    sym = _objfile_symbol(objfile, name)
    if sym is not None:
        return sym, objfile
    module = _module_id(objfile)
    if module is None:
        return None, None
    for other in gdb.objfiles():
        if other != objfile and _module_id(other) == module:
            sym = _objfile_symbol(other, name)
            if sym is not None:
                return sym, other
    return None, None


def _pointee_type(value):
    for field in value.type.strip_typedefs().fields():
        if field.name == "__pointee":
            return field.type.strip_typedefs().target().target()
    raise gdb.GdbError("value is not a __wasm_ptr")


def _host_pointer(value):
    addr = int(value["__addr"]) & 0xFFFFFFFF
    pointee = _pointee_type(value)
    raw = gdb.Value(_memory_base() + addr if addr else 0)
    return raw.cast(pointee.pointer())


class WasmPointer(gdb.Function):
    """$wasm(p): host pointer for the wasm pointer p."""

    def __init__(self):
        super().__init__("wasm")

    def invoke(self, value):
        return _host_pointer(value)


class WasmGlobal(gdb.Function):
    """$wasm_global("name"): value of a C global through the selected frame."""

    def __init__(self):
        super().__init__("wasm_global")

    def invoke(self, name):
        frame = gdb.selected_frame()
        sym = _unit_symbol(frame, name.string())
        if sym is not None:
            owner = sym.symtab.objfile
        else:
            sym, owner = _find_global(_frame_objfile(frame), name.string())
        if sym is None:
            raise gdb.GdbError("no global named " + name.string())
        value = sym.value()
        if value.is_optimized_out:
            raise gdb.GdbError(name.string() + " is not available")
        if value.address is None:
            return value
        membase = _debug_membase(owner)
        if membase is None:
            raise gdb.GdbError(name.string() + " is not available")
        offset = int(value.address) - membase
        return gdb.Value(_memory_base() + offset).cast(
            sym.type.pointer()).dereference()


class WasmDeref(gdb.Parameter):
    """Whether the printer of a wasm pointer also shows its target."""

    set_doc = "Set whether a wasm pointer shows its target."
    show_doc = "Show whether a wasm pointer shows its target."

    def __init__(self, value):
        super().__init__("wasm-deref", gdb.COMMAND_DATA, gdb.PARAM_BOOLEAN)
        self.value = value


def _current_deref():
    try:
        return bool(gdb.parameter("wasm-deref"))
    except RuntimeError:
        return True


_deref = WasmDeref(_current_deref())
_printing_depth = 0


class WasmPointerPrinter:
    def __init__(self, value):
        self.value = value

    def to_string(self):
        global _printing_depth
        try:
            addr = int(self.value["__addr"]) & 0xFFFFFFFF
        except gdb.error:
            return "(wasm) <unavailable>"
        if addr == 0 or _printing_depth > 0 or not _deref.value:
            return "(wasm) 0x%x" % addr
        _printing_depth += 1
        try:
            target = _host_pointer(self.value).dereference()
            return "(wasm) 0x%x -> %s" % (addr, target.format_string())
        except (gdb.error, gdb.GdbError):
            return "(wasm) 0x%x" % addr
        finally:
            _printing_depth -= 1


def _printers():
    printers = gdb.printing.RegexpCollectionPrettyPrinter("wasmedge")
    printers.add_printer("wasm_ptr", "^__wasm_ptr<", WasmPointerPrinter)
    old = None
    for p in gdb.pretty_printers:
        if getattr(p, "name", "") == "wasmedge":
            old = p
    if old is not None:
        printers.enabled = old.enabled
        subs = getattr(old, "subprinters", None) or []
        enabled = {s.name: s.enabled for s in subs}
        for sub in printers.subprinters:
            sub.enabled = enabled.get(sub.name, sub.enabled)
    return printers


WasmPointer()
WasmGlobal()
gdb.printing.register_pretty_printer(None, _printers(), replace=True)
