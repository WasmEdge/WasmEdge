#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors
import argparse
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
import hex_tool  # noqa: E402

SKIP = 77
# Debuggers whose tests must not skip.
REQUIRED = os.environ.get("WASMEDGE_REQUIRE_DEBUGGER", "").split(",")
# gdb runs only on Linux.
ENTRY = "main"
LIB_SUFFIX = {"darwin": ".dylib", "win32": ".dll"}.get(sys.platform, ".so")

FRAME = {"gdb": r"#\d+\s+.*"}


def frame(debugger, function, args=""):
    return FRAME[debugger] + rf"\b{function}\b.*{args}dwarf_basic\.c:\d+"


# (section marker, regex) pairs. Common checks need no variables.
COMMON_CHECKS = {
    debugger: [
        ("BT1", frame(debugger, "sumList")),
        ("BT1", frame(debugger, "run")),
        ("BT2", frame(debugger, "fact")),
    ]
    for debugger in FRAME
}
VARIABLE_CHECKS = {
    "gdb": [
        ("LOCALS", r"^Total = 0$"),
        ("HEAD_RAW", r"__addr = \d+"),
        ("HEAD", r"\(wasm\) 0x[0-9a-f]+ -> \{Value = 1,"),
        ("WASM_VALUE", r"^\$\d+ = 1$"),
        ("COUNTER", r"^\$\d+ = 7$"),
        ("NODE1", r"^\$\d+ = 2$"),
        ("GLOBAL", r"^\$\d+ = 7$"),
        ("OTHER_PLAIN", r"^\$\d+ = 1$"),
        ("OTHER_GLOBAL", r"^\$\d+ = 7$"),
        ("RESTORED", r"^\$\d+ = 7$"),
        ("CONSTANT", r"^\$\d+ = 3$"),
        ("NULL", r"^\$\d+ = \(wasm\) 0x0$"),
        ("NULL_HOST", r"^\$\d+ = \(struct Node \*\) 0x0( <\w+>)?$"),
        ("UNREADABLE", r"^\(wasm\) <unavailable>$"),
        ("BT2", frame("gdb", "fact", r"\bN=1\b.*")),
        ("FACT_N", r"^\$\d+ = 1$"),
    ],
}


# Big-endian targets get only functions and lines.
LINES_ONLY = sys.byteorder == "big"


def lines_only(script):
    out = []
    skip = False
    for line in script.splitlines():
        if line.strip() == "# begin variables":
            skip = True
        elif line.strip() == "# end variables":
            skip = False
        elif not skip:
            out.append(line)
    return "\n".join(out) + "\n"


# At Og, fact has one exit, so BREAK_FACT stops in the outermost frame.
OG_CHECKS = {
    "gdb": {
        "BT2": frame("gdb", "fact", r"\bN=[14]\b.*"),
        "FACT_N": r"^\$\d+ = [14]$",
    },
}

# C++ and Rust types that crashed gdb.
GDB_LANGUAGE_SCRIPT = """set pagination off
set confirm off
set breakpoint pending on
source @HELPER@
file @SCOPES@
echo @@CLASS\\n
ptype Counter
file @ENUM@
set language rust
echo @@ENUM\\n
ptype dwarf_enum::Shape
set language auto
file @WASMEDGE@
break Counter::add
run --run-mode=aot --reactor @SCOPES_ARG@ scopes 3
echo @@METHOD\\n
info args
echo @@MEMBER\\n
python
try:
    gdb.execute("print Value")
except gdb.error as e:
    print(e)
end
kill
break dwarf_enum.rs:@BREAK_SLICE@
run --run-mode=aot --reactor @ENUM_ARG@ pick
echo @@NAME\\n
print name
echo @@XS\\n
print xs
"""
GDB_LANGUAGE_CHECKS = [
    ("CLASS", r"\badd\(struct __wasm_ptr<Counter>, int\);$"),
    ("ENUM", r"^\s+Circle\(u32\),$"),
    ("METHOD", r"^__this = "),
    ("MEMBER", r'^No symbol "Value" in current context\.$'),
    ("NAME", r"__data_ptr: \(wasm\) 0x[0-9a-f]+ -> 104, length: 5\}"),
    ("XS", r"__data_ptr: \(wasm\) 0x[0-9a-f]+ -> 4, length: 3\}"),
]


def gdb_quote(path):
    return '"' + path.replace("\\", "\\\\").replace('"', '\\"') + '"'


def print_partial(e):
    for out in (e.stdout, e.stderr):
        if isinstance(out, bytes):
            out = out.decode(errors="replace")
        if out:
            print(out)


def gdb_version(exe):
    try:
        out = subprocess.run([exe, "--version"], capture_output=True,
                             text=True, timeout=60).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    m = re.search(r"(\d+)\.\d+", out.splitlines()[0] if out else "")
    return int(m.group(1)) if m else None


def probe(debugger, exe, program, env):
    """Return None, or (reason, whether to fail instead of skip)."""
    if debugger == "gdb":
        cmd = [exe, "-nx", "-batch",
               "-ex", "python print('@@PYTHON')",
               "-ex", f"break {ENTRY}",
               "-ex", "python print('@@RESOLVED', "
                      "not gdb.breakpoints()[0].pending)",
               "-ex", "run",
               "-ex", "python print('@@STOPPED', gdb.selected_frame().name())",
               "-ex", "kill",
               "--args", program, "--version"]
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True,
                              timeout=120, env=env)
    except subprocess.TimeoutExpired as e:
        print_partial(e)
        return "the probe did not finish", False
    out = proc.stdout + proc.stderr
    print(out)
    print(f"probe exit status: {proc.returncode}")
    if "@@PYTHON" not in out:
        return "no Python support", False
    if debugger == "gdb":
        if "@@RESOLVED True" not in out:
            return f"the breakpoint on {ENTRY} does not resolve", True
        if not re.search(rf"@@STOPPED \S*{ENTRY}", out):
            return f"cannot stop a process at {ENTRY}", False
    return None


def marker(src, name):
    with open(src, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            if name in line:
                return n
    raise SystemExit(f"marker {name} not found")


def sections(out):
    result = {}
    current = None
    for line in out.splitlines():
        m = re.match(r"@@(\w+)$", line)
        if m:
            current = m.group(1)
            result[current] = []
        elif current:
            result[current].append(line)
    return {k: "\n".join(v) for k, v in result.items()}


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--debugger", choices=["gdb"], required=True)
    p.add_argument("--mode", choices=["aot", "jit", "lazyjit"],
                   required=True)
    p.add_argument("--wasmedge", required=True)
    p.add_argument("--wasmedgec", required=True)
    p.add_argument("--fixtures", required=True)
    p.add_argument("--helpers", required=True)
    p.add_argument("--opt", default="default",
                   help="the --optimize level. default is 0 for aot, and no "
                   "--optimize option for the JIT modes, which then use g")
    p.add_argument("--keep-work", action="store_true",
                   help="keep the work directory and print its path")
    a = p.parse_args()
    if a.opt == "default":
        a.opt = "0" if a.mode == "aot" else "g"
        a.opt_flag = []
    else:
        a.opt_flag = ["--optimize", a.opt]
    required = a.debugger in REQUIRED
    skip, action = (1, "failing") if required else (SKIP, "skipping")

    exe = shutil.which(a.debugger)
    if not exe:
        print(f"{a.debugger} not found, {action}")
        return skip

    if a.debugger == "gdb":
        version = gdb_version(exe)
        if version is not None and version < 10:
            print(f"gdb {version} is older than 10, {action}")
            return skip
    env = dict(os.environ, DEBUGINFOD_URLS="")
    if a.debugger == "gdb":
        env.update(SHELL="/bin/sh", LC_ALL="C")
    result = probe(a.debugger, exe, a.wasmedge, env)
    if result:
        reason, fatal = result
        if fatal:
            print(f"{a.debugger} probe failed: {reason}")
            return 1
        print(f"{a.debugger} cannot run here ({reason}), {action}")
        return skip

    prefix = "wasmedge dbg-" if a.debugger == "gdb" else "wasmedge-dbg-"
    if a.keep_work:
        work = tempfile.mkdtemp(prefix=prefix)
        print(f"work directory kept: {work}")
        return run(a, exe, env, work)
    with tempfile.TemporaryDirectory(prefix=prefix) as work:
        return run(a, exe, env, work)


def check_gdb_languages(a, exe, env, work):
    libs = {}
    for name in ("scopes", "enum"):
        wasm = os.path.join(work, f"dwarf_{name}_O0.wasm")
        hex_tool.from_hex(
            os.path.join(a.fixtures, f"dwarf_{name}_O0.wasm.hex"), wasm)
        libs[name] = os.path.join(work, f"dwarf_{name}" + LIB_SUFFIX)
        try:
            subprocess.run([a.wasmedgec, "--debug-info", "--optimize", "0",
                            wasm, libs[name]], check=True, timeout=300)
        except (subprocess.SubprocessError, OSError) as e:
            return [f"wasmedgec failed on dwarf_{name}: {e}"]
    script_path = os.path.join(work, "languages.gdb")
    with open(script_path, "w", encoding="utf-8") as f:
        f.write(GDB_LANGUAGE_SCRIPT
                .replace("@HELPER@",
                         os.path.join(a.helpers, "wasmedge_gdb.py"))
                .replace("@SCOPES_ARG@", shlex.quote(libs["scopes"]))
                .replace("@ENUM_ARG@", shlex.quote(libs["enum"]))
                .replace("@BREAK_SLICE@", str(marker(
                    os.path.join(a.fixtures, "dwarf_enum.rs"), "BREAK_SLICE")))
                .replace("@SCOPES@", gdb_quote(libs["scopes"]))
                .replace("@ENUM@", gdb_quote(libs["enum"]))
                .replace("@WASMEDGE@", gdb_quote(a.wasmedge)))
    try:
        proc = subprocess.run([exe, "-nx", "-batch", "-x", script_path],
                              capture_output=True, text=True, timeout=300,
                              env=env)
    except subprocess.TimeoutExpired as e:
        print_partial(e)
        return [f"gdb language check did not finish in {e.timeout} seconds"]
    print(proc.stdout + proc.stderr)
    found = sections(proc.stdout)
    failures = [f"missing in @@{name}: {pattern}"
                for name, pattern in GDB_LANGUAGE_CHECKS
                if not re.search(pattern, found.get(name, ""), re.M)]
    if proc.returncode != 0:
        failures.append(f"gdb language check exited with status "
                        f"{proc.returncode}")
    return failures


def run(a, exe, env, work):
    ext = a.debugger
    helper = os.path.join(a.helpers, f"wasmedge_{ext}.py")
    template = os.path.join(a.fixtures, f"basic.{ext}")
    src = os.path.join(a.fixtures, "dwarf_basic.c")
    wasm = os.path.join(work, "dwarf_basic_O0.wasm")
    hex_tool.from_hex(os.path.join(a.fixtures, "dwarf_basic_O0.wasm.hex"),
                      wasm)
    if a.mode == "aot":
        target = os.path.join(work, "dwarf_basic.so")
        subprocess.run([a.wasmedgec, "--debug-info", "--optimize", a.opt,
                        wasm, target], check=True)
        run_args = ["--run-mode=aot", "--reactor", target, "run"]
    else:
        run_args = [f"--run-mode={a.mode}", "--debug-info", *a.opt_flag,
                    "--reactor", wasm, "run"]

    with open(template, encoding="utf-8") as f:
        script = f.read()
    script = (script.replace("@HELPER@", helper)
              .replace("@BREAK_SUMLIST@", str(marker(src, "BREAK_SUMLIST")))
              .replace("@BREAK_FACT@", str(marker(src, "BREAK_FACT"))))
    if LINES_ONLY:
        script = lines_only(script)
    script_path = os.path.join(work, f"basic.{ext}")
    with open(script_path, "w", encoding="utf-8") as f:
        f.write(script)

    if a.debugger == "gdb":
        cmd = [exe, "-nx", "-batch", "-x", script_path, "--args",
               a.wasmedge] + run_args
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True,
                              timeout=300, env=env)
    except subprocess.TimeoutExpired as e:
        print_partial(e)
        print(f"{a.debugger} did not finish in {e.timeout} seconds")
        return 1
    out = proc.stdout
    print(out)
    if proc.stderr:
        print(proc.stderr, file=sys.stderr)

    checks = list(COMMON_CHECKS[a.debugger])
    if not LINES_ONLY:
        variables = VARIABLE_CHECKS[a.debugger]
        if a.opt == "g":
            override = OG_CHECKS.get(a.debugger, {})
            variables = [(name, override.get(name, pattern))
                         for name, pattern in variables]
        checks += variables
    found = sections(out)
    missing = [(name, pattern) for name, pattern in checks
               if not re.search(pattern, found.get(name, ""), re.M)]
    for name, pattern in missing:
        print(f"missing in @@{name}: {pattern}")
    if proc.returncode != 0:
        print(f"{a.debugger} exited with status {proc.returncode}")
    languages = []
    if (a.debugger == "gdb" and a.mode == "aot" and a.opt == "0"
            and not LINES_ONLY):
        languages = check_gdb_languages(a, exe, env, work)
        for failure in languages:
            print(failure)
    return 1 if missing or languages or proc.returncode != 0 else 0


if __name__ == "__main__":
    sys.exit(main())
