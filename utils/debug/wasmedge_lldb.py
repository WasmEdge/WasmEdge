# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors
"""lldb helpers for WasmEdge native debug info.

Load with: command script import utils/debug/wasmedge_lldb.py
"""
import lldb

_MODULE = __name__


def _frame_memory(frame):
    v = frame.FindVariable("__wasm_memory")
    if v.IsValid() and v.GetError().Success():
        return v.GetValueAsUnsigned()
    return None


def _memory_base(frame):
    thread = frame.GetThread()
    index = frame.GetFrameID()
    while frame.IsValid():
        memory = _frame_memory(frame)
        if memory is not None:
            return memory
        if not frame.IsInlined():
            break
        index += 1
        frame = thread.GetFrameAtIndex(index)
    return None


def _debug_membase(target, module):
    name = "__wasmedge_debug_membase"
    error = lldb.SBError()
    addr = lldb.LLDB_INVALID_ADDRESS
    for ctx in module.FindSymbols(name):
        sym = ctx.GetSymbol()
        if sym.IsValid():
            addr = sym.GetStartAddress().GetLoadAddress(target)
            break
    if addr == lldb.LLDB_INVALID_ADDRESS:
        var = module.FindFirstGlobalVariable(target, name)
        if var.IsValid():
            addr = var.GetLoadAddress()
    if addr == lldb.LLDB_INVALID_ADDRESS:
        return None
    value = target.GetProcess().ReadPointerFromMemory(addr, error)
    return value if error.Success() else None


def _with_membase(target, module, var):
    """A constant needs no memory base."""
    if var.GetLoadAddress() == lldb.LLDB_INVALID_ADDRESS:
        return (var, None) if var.GetValue() is not None else (None, None)
    membase = _debug_membase(target, module)
    return (var, membase) if membase is not None else (None, None)


def _module_global(target, module, name):
    found = module.FindGlobalVariables(target, name, 2)
    if found.GetSize() > 1:
        raise ValueError("more than one compile unit defines %s, select a "
                         "frame in the one to read" % name)
    if found.GetSize() == 0 or not found.GetValueAtIndex(0).IsValid():
        return None, None
    return _with_membase(target, module, found.GetValueAtIndex(0))


def _unit_global(target, frame, name):
    for kind in (lldb.eValueTypeVariableStatic,
                 lldb.eValueTypeVariableGlobal):
        var = frame.FindValue(name, kind)
        if var.IsValid():
            return _with_membase(target, frame.GetModule(), var)
    return None, None


def _module_id(target, module):
    var = module.FindFirstGlobalVariable(target, "__wasmedge_debug_module")
    if not var.IsValid():
        return None
    error = lldb.SBError()
    value = var.GetValueAsUnsigned(error, 0)
    return value if error.Success() else None


def _find_global(target, frame, name):
    var, membase = _unit_global(target, frame, name)
    if var is not None:
        return var, membase
    module = frame.GetModule()
    var, membase = _module_global(target, module, name)
    if var is not None:
        return var, membase
    module_id = _module_id(target, module)
    if module_id is None:
        return None, None
    for other in target.module_iter():
        if other == module or _module_id(target, other) != module_id:
            continue
        var, membase = _module_global(target, other, name)
        if var is not None:
            return var, membase
    return None, None


def _is_wasm_ptr(value):
    return value.GetType().GetCanonicalType().GetName().startswith(
        "__wasm_ptr<")


def _pointee_type(valobj):
    t = valobj.GetType().GetCanonicalType()
    for i in range(t.GetNumberOfFields()):
        f = t.GetFieldAtIndex(i)
        if f.GetName() == "__pointee":
            return f.GetType().GetArrayElementType().GetPointeeType()
    return None


def _inside_pointee(valobj):
    path = lldb.SBStream()
    valobj.GetExpressionPath(path)
    return (path.GetData() or "").startswith("*")


def _wasm_addr(valobj):
    raw = valobj.GetNonSyntheticValue()
    error = lldb.SBError()
    addr = raw.GetChildMemberWithName("__addr").GetValueAsUnsigned(error, 0)
    return addr & 0xFFFFFFFF if error.Success() else None


def _host_value(valobj, frame):
    raw = valobj.GetNonSyntheticValue()
    addr = _wasm_addr(raw)
    base = _memory_base(frame)
    target = _pointee_type(raw)
    if not addr or base is None or target is None or not target.IsValid():
        return None
    return raw.CreateValueFromAddress("*", base + addr, target)


def wasm_ptr_summary(valobj, _dict):
    addr = _wasm_addr(valobj)
    if addr is None:
        return "(wasm) <unavailable>"
    return "(wasm) 0x%x" % addr


class WasmPtrSynthetic:
    def __init__(self, valobj, _dict):
        self.valobj = valobj
        self.target = None

    def update(self):
        self.target = None
        raw = self.valobj.GetNonSyntheticValue()
        frame = self.valobj.GetFrame()
        if not frame.IsValid() or _inside_pointee(raw):
            return False
        self.target = _host_value(raw, frame)
        return False

    def num_children(self):
        return 1 if self.target is not None and self.target.IsValid() else 0

    def get_child_index(self, name):
        return 0 if name == "*" else -1

    def get_child_at_index(self, index):
        return self.target if index == 0 and self.num_children() else None

    def has_children(self):
        return True


def _eval_path(frame, expr):
    parts = expr.replace("->", ".").split(".")
    value = frame.FindVariable(parts[0])
    for part in parts[1:]:
        if not value.IsValid():
            return None
        if _is_wasm_ptr(value):
            value = _host_value(value, frame)
            if value is None or not value.IsValid():
                return None
        value = value.GetChildMemberWithName(part)
    if value.IsValid() and _is_wasm_ptr(value):
        value = _host_value(value, frame)
    return value


def _selected_frame(debugger):
    return debugger.GetSelectedTarget().GetProcess().GetSelectedThread(
    ).GetSelectedFrame()


def _append_value(result, name, value):
    text = value.GetValue() or value.GetSummary()
    error = value.GetError()
    if error.Fail():
        result.SetError("cannot read %s: %s" % (name, error.GetCString()))
        return
    result.AppendMessage("%s = %s" % (name, text or str(value)))
    result.SetStatus(lldb.eReturnStatusSuccessFinishResult)


def wasm_command(debugger, command, result, _dict):
    frame = _selected_frame(debugger)
    expr = command.strip()
    value = _eval_path(frame, expr) if frame.IsValid() else None
    if value is None or not value.IsValid():
        result.SetError("cannot evaluate " + expr)
        return
    _append_value(result, expr, value)


def wasm_global_command(debugger, command, result, _dict):
    target = debugger.GetSelectedTarget()
    frame = _selected_frame(debugger)
    name = command.strip()
    try:
        var, membase = (_find_global(target, frame, name)
                        if frame.IsValid() else (None, None))
    except ValueError as error:
        result.SetError(str(error))
        return
    base = _memory_base(frame) if membase is not None else None
    if var is None or (membase is not None and base is None):
        result.SetError("cannot read " + name)
        return
    if membase is None:
        value = var
    else:
        offset = var.GetLoadAddress() - membase
        value = var.CreateValueFromAddress(name, base + offset, var.GetType())
    _append_value(result, name, value)


# By debugger ID, kept across re-imports.
_OWNED_COMMANDS = globals().get("_OWNED_COMMANDS", {})


def _add_category(debugger, name, add):
    """Keeps the enabled state that the user chose on a re-import."""
    new = not debugger.GetCategory(name).IsValid()
    debugger.HandleCommand(add)
    if new:
        debugger.HandleCommand("type category enable " + name)


def _run(interpreter, command):
    result = lldb.SBCommandReturnObject()
    interpreter.HandleCommand(command, result)
    return result


def _command_exists(interpreter, name):
    if interpreter.CommandExists(name) or interpreter.AliasExists(name):
        return True
    if hasattr(interpreter, "UserCommandExists"):
        return interpreter.UserCommandExists(name)
    matches = lldb.SBStringList()
    interpreter.HandleCompletion(name, len(name), 0, -1, matches)
    return any(matches.GetStringAtIndex(i) == name
               for i in range(1, matches.GetSize()))


def _still_owned(interpreter, owned, name, help_text):
    """Compares only the words of the help, because LLDB wraps it."""
    if name not in owned or interpreter.AliasExists(name):
        return False
    output = _run(interpreter, "help " + name).GetOutput() or ""
    return " ".join(output.split()).startswith(" ".join(help_text.split()))


def _add_command(debugger, name, function, help_text):
    """Adds the command, unless the name is in use."""
    owned = _OWNED_COMMANDS.setdefault(debugger.GetID(), set())
    interpreter = debugger.GetCommandInterpreter()
    if _command_exists(interpreter, name):
        if not _still_owned(interpreter, owned, name, help_text):
            owned.discard(name)
            print("wasmedge: cannot add command %s: the name is in use" % name)
        return
    owned.discard(name)
    added = _run(interpreter, "command script add -h '%s' -f %s.%s %s" %
                 (help_text, _MODULE, function, name))
    if added.Succeeded():
        owned.add(name)
    else:
        print("wasmedge: cannot add command %s: %s" %
              (name, (added.GetError() or "").strip()))


def __lldb_init_module(debugger, _dict):
    _add_category(
        debugger, "wasmedge",
        "type summary add -w wasmedge -e -x '^__wasm_ptr<' "
        "-F %s.wasm_ptr_summary" % _MODULE)
    _add_category(
        debugger, "wasmedge-deref",
        "type synthetic add -w wasmedge-deref -x '^__wasm_ptr<' "
        "-l %s.WasmPtrSynthetic" % _MODULE)
    _add_command(debugger, "wasm", "wasm_command",
                 "Shows the value of a wasm pointer expression.")
    _add_command(debugger, "wasm-global", "wasm_global_command",
                 "Shows a wasm global for the selected frame.")
