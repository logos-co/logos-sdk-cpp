#!/usr/bin/env python3
"""tests/windows/module_check_faults.py: `logos-module-check` refuses a module's DLL with each fault planted in it.

usage: module_check_faults.py LOGOS-MODULE-CHECK GOOD.dll EXPORTS SHARED-RUNTIME.dll

Each fault is written into a copy of a good DLL, and the check has to refuse it for that reason and no other. The
last DLL is a real one that was linked against the compiler's shared libraries.
"""

from __future__ import annotations

import struct
import subprocess
import sys
import tempfile
from pathlib import Path

check, good, exports, shared = sys.argv[1], Path(sys.argv[2]), sys.argv[3], Path(sys.argv[4])
data = good.read_bytes()
pe = struct.unpack_from("<I", data, 0x3C)[0]
opt = pe + 24
section_table = opt + struct.unpack_from("<H", data, pe + 20)[0]
sections = [
    (section_table + 40 * i, *struct.unpack_from("<IIII", data, section_table + 40 * i + 8))
    for i in range(struct.unpack_from("<H", data, pe + 6)[0])
]


def offset(rva: int) -> int:
    for _, _, va, size, raw in sections:
        if va <= rva < va + size:
            return raw + rva - va
    raise SystemExit(f"address {rva:#x} is in no section")


def patched(at: int, fmt: str, change) -> bytes:
    out = bytearray(data)
    struct.pack_into(fmt, out, at, change(struct.unpack_from(fmt, data, at)[0]))
    return bytes(out)


def renamed(old: bytes, new: bytes) -> bytes:
    """`old`, the whole of a name in the file, replaced by a name that is not longer."""
    assert data.count(old + b"\0") >= 1 and len(new) <= len(old), old
    return data.replace(old + b"\0", new.ljust(len(old) + 1, b"\0"))


def with_delayed_import() -> bytes:
    """One entry in the table of delayed imports, in the unused end of a section. Its library is an existing text."""
    out = bytearray(data)
    for _, _, va, size, raw in sections:
        at = data.find(bytes(72), raw, raw + size)
        if at < 0:
            continue
        at = (at + 7) & ~7
        struct.pack_into("<II", out, at, 1, name_rva)
        struct.pack_into("<II", out, opt + 112 + 8 * 13, va + at - raw, 64)
        return bytes(out)
    raise SystemExit("no room for an entry in any section")


def exported() -> int:
    return offset(struct.unpack_from("<I", data, opt + 112)[0])


def first_export_name() -> bytes:
    at = offset(struct.unpack_from("<I", data, offset(struct.unpack_from("<I", data, exported() + 32)[0]))[0])
    return data[at : data.index(b"\0", at)]


flags_at, characteristics_at = opt + 70, pe + 22
first_name = first_export_name()
name_rva = struct.unpack_from("<I", data, offset(struct.unpack_from("<I", data, exported() + 32)[0]))[0]
code_section = sections[0][0]
export_rva = struct.unpack_from("<I", data, opt + 112)[0]
first_function = offset(struct.unpack_from("<I", data, exported() + 28)[0])

faults = [
    ("machine is ARM64", patched(pe + 4, "<H", lambda _: 0xAA64), "wrong machine: 0xaa64"),
    ("a program, not a DLL", patched(characteristics_at, "<H", lambda v: v & ~0x2000), "not a DLL"),
    ("no ASLR", patched(flags_at, "<H", lambda v: v & ~0x40), "cannot be moved in memory"),
    ("ASLR without relocations", patched(opt + 112 + 8 * 5 + 4, "<I", lambda _: 0), "cannot be moved in memory"),
    ("relocations stripped", patched(characteristics_at, "<H", lambda v: v | 0x1), "cannot be moved in memory"),
    ("ASLR in the low addresses only", patched(flags_at, "<H", lambda v: v & ~0x20), "HIGH_ENTROPY_VA"),
    ("a base in the low addresses", patched(opt + 24, "<Q", lambda _: 0x10000000), "is below 4 GB"),
    ("no DEP", patched(flags_at, "<H", lambda v: v & ~0x100), "NX_COMPAT"),
    ("code that can be written", patched(code_section + 36, "<I", lambda v: v | 0x80000000), "both writable and executable"),
    ("the old C runtime", renamed(b"KERNEL32.dll", b"msvcrt.dll"), "imports msvcrt.dll"),
    ("a library of Qt", renamed(b"KERNEL32.dll", b"Qt6Core.dll"), "imports Qt6Core.dll"),
    ("a library that Windows has, but not on the list", renamed(b"KERNEL32.dll", b"winhttp.dll"), "imports winhttp.dll"),
    ("a name that only looks like the C runtime's", renamed(b"api-ms-win-crt-heap-l1-1-0.dll", b"api-ms-win-crt-help-l1-1-0.dll"), "imports api-ms-win-crt-help-l1-1-0.dll"),
    ("a delayed import", with_delayed_import(), f"imports {first_name.decode()}"),
    ("an export without a name", patched(exported() + 24, "<I", lambda v: v - 1), "export without a name"),
    ("a 32-bit image", patched(opt, "<H", lambda _: 0x10B), "not a 64-bit image"),
    ("an export under another name", renamed(first_name, first_name[:-1] + b"_"), "missing expected exported symbols"),
    ("an export passed on", patched(first_function, "<I", lambda _: export_rva + 40), "passed on to another library"),
    ("cut short", data[: len(data) // 8], "not a library that Windows can load"),
    ("a header and nothing else", b"MZ", "not a library that Windows can load"),
    ("the compiler's shared libraries", shared.read_bytes(), "is not one of Windows' own libraries"),
]


def run(path: Path, *more: str) -> tuple[int, str]:
    p = subprocess.run([check, str(path), "--exports", exports, *more], capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr


failed = 0
with tempfile.TemporaryDirectory() as tmp:
    code, said = run(good)
    if code != 0:
        failed += 1
        print(f"FAIL the good library is refused: {said}")
    else:
        print(f"ok   the good library passes: {said.strip()}")
    for name, content, reason in faults:
        path = Path(tmp) / "liblib.dll"
        path.write_bytes(content)
        code, said = run(path)
        lines = [x for x in said.splitlines() if x.startswith("FAIL ")]
        if code != 1 or not any(reason in x for x in lines):
            failed += 1
            print(f"FAIL {name}: exit {code}: {said.strip()}")
        elif len(lines) != 1 and content is not faults[-1][1] and "export" not in name:
            failed += 1
            print(f"FAIL {name}: refused for more than the fault: {said.strip()}")
        else:
            print(f"ok   {name}: refused")
    code, said = run(good, "--shared-runtime", "--placement", "process")
    if code != 1 or "--shared-runtime is not for Windows" not in said:
        failed += 1
        print(f"FAIL --shared-runtime is taken for a DLL: exit {code}: {said.strip()}")
    else:
        print("ok   --shared-runtime: refused")
print("FAILED" if failed else "PASSED", f"module check faults: {len(faults) + 2} cases, {failed} failed")
raise SystemExit(1 if failed else 0)
