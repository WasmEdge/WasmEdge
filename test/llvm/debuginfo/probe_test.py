#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors
import unittest

import run_debugger_test as runner

WORKS = None
SKIPS = False
FAILS = True
LLDB_ECHO = "(lldb) script print('@@PYTHON')\n"
GDB_READY = "@@PYTHON\n@@RESOLVED True\n"

# (debugger, exit status, output, expected result)
CASES = [
    ("gdb", 0, GDB_READY + "@@STOPPED main\n", WORKS),
    ("gdb", 1, GDB_READY + "@@STOPPED main\n", FAILS),
    ("gdb", 0, GDB_READY + "@@STOPPED domain\n", SKIPS),
    ("gdb", 1, "Python scripting is not supported in this copy of GDB.\n",
     SKIPS),
    ("gdb", 1, "Error while executing Python code.\n", FAILS),
    ("gdb", 0, "@@PYTHON\n@@RESOLVED False\n", FAILS),
    ("gdb", 0, "@@PYTHON\n@@RESOLVED Truex\n@@STOPPED main\n", FAILS),
    ("gdb", 1, GDB_READY + "warning: ptrace: Operation not permitted\n"
     "The program is not being run.\n", SKIPS),
    ("gdb", 1, GDB_READY + "The program is not being run.\n", FAILS),
    ("lldb", 0, LLDB_ECHO + "@@PYTHON\n@@STOPPED True\n", WORKS),
    ("lldb", 1, "@@PYTHON\n@@STOPPED True\nerror: kill failed\n", FAILS),
    ("lldb", 0, "@@PYTHON\n@@STOPPED TrueUnexpected\n", SKIPS),
    ("lldb", 1, LLDB_ECHO + "error: the script-lang setting is set to none - "
     "scripting not available\n", SKIPS),
    ("lldb", 1, LLDB_ECHO + "error: script command failed\n", FAILS),
    ("lldb", runner.DLL_NOT_FOUND, "", SKIPS),
    ("lldb", -11, "", FAILS),
    ("lldb", 1, "@@PYTHON\nerror: Cannot launch '/bin/true': ptrace failed: "
     "Operation not permitted\n", SKIPS),
    ("lldb", 1, "@@PYTHON\nerror: Cannot launch '/bin/true': personality get "
     "failed: Operation not permitted\n", SKIPS),
    ("lldb", 1, "@@PYTHON\nerror: Cannot launch '/bin/true': execve failed: "
     "Permission denied\n", FAILS),
    ("lldb", 1, "@@PYTHON\nerror: Cannot launch '/bin/true': execve failed: "
     "Exec format error\n", FAILS),
    ("lldb", 1, "@@PYTHON\nerror: process launch failed: invalid "
     "executable\n", FAILS),
    ("lldb", 1, "@@PYTHON\nerror: unknown launch option\n", FAILS),
]

# (debugger, first line of --version, whether it is too old)
VERSIONS = [
    ("gdb", "GNU gdb (Ubuntu 9.2-0ubuntu1~20.04.2) 9.2", True),
    ("gdb", "GNU gdb (GDB) Fedora Linux 16.3-1.fc42", False),
    ("gdb", "", False),
    ("lldb", "lldb-1600.0.36.3", True),
    ("lldb", "lldb-1700.0.9.502", False),
    ("lldb", "lldb version 14.0.0", False),
    ("lldb", "", False),
]


class ProbeTest(unittest.TestCase):
    def test_too_old(self):
        for debugger, line, expected in VERSIONS:
            with self.subTest(debugger=debugger, line=line):
                result = runner.too_old(debugger, line and line + "\n")
                self.assertEqual(result is not None, expected, result)

    def test_classify(self):
        for debugger, status, out, expected in CASES:
            with self.subTest(debugger=debugger, status=status, out=out):
                result = runner.classify(debugger, status, out)
                self.assertEqual(result and result[1], expected, result)


if __name__ == "__main__":
    unittest.main()
