#!/usr/bin/env python3
"""Logos module binary checker (stepSDK-plan §3.7, §4.4; Fable P2, P4, P5, S11-S14).

Verifies a built module shared library (`.so` on Linux, `.dylib` on macOS, a `.dll` for Windows on any
system) against its canonical export list and declared placement:
  1. Dependencies (NEEDED): no libstdc++.so.6, libc++.so*, or (for C++) libgcc_s.so.1
     unless --shared-runtime is passed with --placement process (Fable P2).
  2. Exports: exact match with the export list (.map / .exp / .exports); zero STB_GNU_UNIQUE.
  3. glibc / runtime version floor (.gnu.version_r): all GLIBC_* <= --glibc-floor.
  4. Undefined dynamic symbols (S12): every UND symbol carries an allowed version family
     or is WEAK and on the fixed unversioned allowlist.
  5. ELF flags (S14 / G419): no STATIC_TLS, no TEXTREL, RUNPATH /nix/store/* only,
     non-executable GNU_STACK.

A `.dll` is read by this program itself, with no other tool:
  1. It is a DLL for x86_64, and its header is whole.
  2. Imports, delayed ones too: only Windows' own libraries, by the one list below. So no C++ runtime, no
     thread library, no msvcrt.dll beside the UCRT, and no other DLL that the package would have to bring: the
     host loads a copy of the library from a private folder, and Windows does not look for its imports there.
  3. Exports: exact match with the export list, each by its name and none passed on to another library.
  4. ASLR with the full address range and DEP are on, and no section is both writable and executable.
"""

from __future__ import annotations

import argparse
import platform
import re
import struct
import subprocess
import sys
from pathlib import Path

BOILERPLATE_EXPORTS = {
    "_init",
    "_fini",
    "__bss_start",
    "_edata",
    "_end",
    "__end__",
    "_bss_end__",
    "__bss_start__",
    "__bss_end__",
    "__gmon_start__",
}

# Unversioned WEAK undefined symbols observed from CRT start files, Rust std/unwind, and static libstdc++/libgcc.
ALLOWED_UNVERSIONED_WEAK_BASE = {
    "__gmon_start__",
    "_ITM_deregisterTMCloneTable",
    "_ITM_registerTMCloneTable",
    "__cxa_finalize",
}

ALLOWED_UNVERSIONED_WEAK_CPP_STATIC = ALLOWED_UNVERSIONED_WEAK_BASE | {
    "__cxa_pure_virtual",
    "__deregister_frame_info",
    "__register_frame_info",
    "_ZGTtnam",
    "_ZGTtdlPv",
    "_ZGTtdlPvm",
    "pthread_cancel",
    "pthread_create",
    "pthread_detach",
    "pthread_equal",
    "pthread_join",
    "pthread_key_create",
    "pthread_key_delete",
    "pthread_mutex_lock",
    "pthread_mutex_trylock",
    "pthread_mutex_unlock",
    "pthread_once",
    "pthread_setspecific",
    "pthread_getspecific",
}

# The libraries of Windows itself that a module may import. This is the one reviewed list: whoever checks a module's
# DLL runs this program. A new name goes in after a look at what the module calls there, and only when every
# supported Windows has the library in its system folder. advapi32, crypt32, user32 and ws2_32 are here for
# https_fetch_module, the first module with OpenSSL in it.
WINDOWS_DLLS = {
    "advapi32.dll",  # access lists, tokens, the registry
    "bcrypt.dll",  # random bytes, hashes
    "crypt32.dll",  # the certificate store
    "kernel32.dll",
    "ntdll.dll",
    "user32.dll",  # a statically linked OpenSSL asks for the window station
    "ws2_32.dll",  # sockets
}
# The UCRT's names, all fifteen. Its other name, ucrtbase.dll, is not for programs to import.
WINDOWS_DLLS |= {
    f"api-ms-win-crt-{part}-l1-1-0.dll"
    for part in (
        "conio", "convert", "environment", "filesystem", "heap", "locale", "math", "multibyte",
        "private", "process", "runtime", "stdio", "string", "time", "utility",
    )
}

ALLOWED_UNVERSIONED_WEAK_RUST = ALLOWED_UNVERSIONED_WEAK_BASE | {
    "__deregister_frame_info",
    "__register_frame_info",
    "_Unwind_Resume",
}


def run(cmd: list[str]) -> str:
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(f"command failed ({proc.returncode}): {' '.join(cmd)}\n{proc.stderr}")
    return proc.stdout


def parse_version_tuple(v: str) -> tuple[int, ...]:
    return tuple(int(x) for x in re.findall(r"\d+", v))


def load_expected_exports(path: Path, async_api_sym: str | None) -> set[str]:
    text = path.read_text(encoding="utf-8")
    syms: set[str] = set()
    if path.suffix == ".map":
        for line in text.splitlines():
            m = re.match(r"^\s+([A-Za-z0-9_]+);\s*$", line)
            if m:
                syms.add(m.group(1))
    else:
        for line in text.splitlines():
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            syms.add(line[1:] if line.startswith("_") else line)
    if async_api_sym:
        syms.add(async_api_sym)
    return syms


def check_linux(args: argparse.Namespace, expected: set[str]) -> list[str]:
    lib = str(args.library)
    errors: list[str] = []

    # 1. Dynamic section: NEEDED, RUNPATH/RPATH, FLAGS, TEXTREL
    dyn = run(["readelf", "-W", "-d", lib])
    needed: list[str] = []
    runpaths: list[str] = []
    for line in dyn.splitlines():
        m = re.search(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]", line)
        if m:
            needed.append(m.group(1))
        m_rp = re.search(r"\((?:RUNPATH|RPATH)\)\s+Library (?:runpath|rpath):\s+\[([^\]]+)\]", line)
        if m_rp:
            runpaths.extend([p for p in m_rp.group(1).split(":") if p])
        if "(TEXTREL)" in line or re.search(r"\(FLAGS\)\s+.*\bTEXTREL\b", line):
            errors.append("ELF flag violation: TEXTREL present")
        if re.search(r"\(FLAGS\)\s+.*\bSTATIC_TLS\b", line):
            errors.append("ELF flag violation: STATIC_TLS present")

    for dep in needed:
        if dep == "libstdc++.so.6" and not args.shared_runtime:
            errors.append("dependency violation: NEEDED lists libstdc++.so.6 without --shared-runtime")
        if dep == "libgcc_s.so.1" and args.lang == "cpp" and not args.shared_runtime:
            errors.append("dependency violation: C++ module NEEDED lists libgcc_s.so.1 without --shared-runtime")
        if dep.startswith("libc++.so") and not args.shared_runtime:
            errors.append(f"dependency violation: NEEDED lists {dep} without --shared-runtime")

    for rp in runpaths:
        if not rp.startswith("/nix/store/"):
            errors.append(f"RUNPATH violation: non-/nix/store path {rp!r}")

    # 5b. Program headers: GNU_STACK must not be executable
    phdrs = run(["readelf", "-W", "-l", lib])
    for line in phdrs.splitlines():
        if "GNU_STACK" in line:
            if re.search(r"\bRWE\b|\bE\b", line.split("GNU_STACK", 1)[1]):
                errors.append(f"GNU_STACK violation: executable stack ({line.strip()})")

    # 2 & 4. Dynamic symbol table
    dynsyms = run(["readelf", "-W", "--dyn-syms", lib])
    exported: set[str] = set()
    allowed_families = {"GLIBC"}
    if args.lang == "rust":
        allowed_families.add("GCC")
    if args.shared_runtime:
        allowed_families.update({"GLIBCXX", "CXXABI", "GCC"})
    allowed_unversioned = (
        ALLOWED_UNVERSIONED_WEAK_RUST
        if args.lang == "rust"
        else ALLOWED_UNVERSIONED_WEAK_CPP_STATIC
    )

    for line in dynsyms.splitlines():
        cols = line.split()
        if len(cols) < 8 or not cols[0].endswith(":"):
            continue
        bind = cols[4]
        ndx = cols[6]
        raw_name = cols[7]
        if ndx == "UND":
            if "@" in raw_name:
                ver_part = raw_name.split("@", 1)[1].lstrip("@")
                fam = ver_part.split("_", 1)[0]
                if fam not in allowed_families:
                    errors.append(
                        f"undefined symbol version violation: {raw_name} (allowed families: {sorted(allowed_families)})"
                    )
            else:
                if bind != "WEAK":
                    errors.append(f"unversioned strong undefined symbol: {raw_name}")
                elif raw_name not in allowed_unversioned and not raw_name.startswith("_ITM_"):
                    errors.append(f"unversioned weak undefined symbol not on allowlist: {raw_name}")
            continue

        if bind == "UNIQUE":
            errors.append(f"exported STB_GNU_UNIQUE symbol: {raw_name}")
            continue
        if bind not in ("GLOBAL", "WEAK"):
            continue
        sym = raw_name.split("@", 1)[0]
        if not sym or sym in BOILERPLATE_EXPORTS:
            continue
        exported.add(sym)

    missing = sorted(expected - exported)
    extra = sorted(exported - expected)
    if missing:
        errors.append(f"missing expected exported symbols: {', '.join(missing)}")
    if extra:
        errors.append(f"unexpected exported symbols: {', '.join(extra)}")

    # 3. Version requirements (.gnu.version_r)
    if args.glibc_floor:
        floor = parse_version_tuple(args.glibc_floor)
        vers = run(["readelf", "-W", "-V", lib])
        for m in re.finditer(r"Name:\s+GLIBC_([0-9]+(?:\.[0-9]+)*)", vers):
            v = parse_version_tuple(m.group(1))
            if v > floor:
                errors.append(
                    f"glibc floor violation: requires GLIBC_{m.group(1)} > floor {args.glibc_floor}"
                )

    return errors


def check_macos(args: argparse.Namespace, expected: set[str]) -> list[str]:
    lib = str(args.library)
    errors: list[str] = []

    nm_out = run(["nm", "-gU", lib])
    exported: set[str] = set()
    for line in nm_out.splitlines():
        cols = line.split()
        if len(cols) < 3:
            continue
        sym = cols[-1]
        if sym.startswith("_"):
            sym = sym[1:]
        if sym in BOILERPLATE_EXPORTS:
            continue
        exported.add(sym)

    missing = sorted(expected - exported)
    extra = sorted(exported - expected)
    if missing:
        errors.append(f"missing expected exported symbols: {', '.join(missing)}")
    if extra:
        errors.append(f"unexpected exported symbols: {', '.join(extra)}")

    otool = run(["otool", "-L", lib])
    for line in otool.splitlines()[1:]:
        dep = line.strip().split(" ", 1)[0]
        if "libc++" in dep and not dep.startswith("/usr/lib/"):
            errors.append(f"macOS C++ runtime violation: non-system libc++ {dep!r}")
        if "libstdc++" in dep and not args.shared_runtime:
            errors.append(f"macOS C++ runtime violation: shared libstdc++ {dep!r}")

    return errors


class PeError(Exception):
    pass


class PeFile:
    """What the checks need of a PE file, read by hand: they run on Linux, macOS and Windows alike.

    This is a check of an honest build, not a gate against a hostile file: a module is code, and what it loads with
    LoadLibrary while it runs is in no table, as with dlopen elsewhere.
    """

    def __init__(self, data: bytes) -> None:
        self.data = data
        pe = self.u32(0x3C)
        if self.at(pe, 4) != b"PE\0\0":
            raise PeError("no PE header")
        self.machine, sections = struct.unpack("<HH", self.at(pe + 4, 4))
        optional_size, self.characteristics = struct.unpack("<HH", self.at(pe + 20, 4))
        opt = pe + 24
        if self.u16(opt) != 0x20B:
            raise PeError("not a 64-bit image (PE32+)")
        self.base = struct.unpack("<Q", self.at(opt + 24, 8))[0]
        self.dll_characteristics = self.u16(opt + 70)
        count = self.u32(opt + 108)
        if optional_size < 112 + 8 * count:
            raise PeError("the header's directories do not fit into it")
        self.directories = [struct.unpack("<II", self.at(opt + 112 + 8 * i, 8)) for i in range(count)]
        self.sections = []
        for i in range(sections):
            raw = self.at(opt + optional_size + 40 * i, 40)
            vsize, va, size, offset = struct.unpack("<IIII", raw[8:24])
            self.sections.append((raw[:8].rstrip(b"\0").decode("latin-1"), va, vsize, offset, size, struct.unpack("<I", raw[36:40])[0]))

    def at(self, offset: int, size: int) -> bytes:
        if offset + size > len(self.data):
            raise PeError("the file ends too early")
        return self.data[offset : offset + size]

    def u16(self, offset: int) -> int:
        return struct.unpack("<H", self.at(offset, 2))[0]

    def u32(self, offset: int) -> int:
        return struct.unpack("<I", self.at(offset, 4))[0]

    def offset(self, rva: int) -> int:
        for _, va, _, offset, size, _ in self.sections:
            if va <= rva < va + size:
                return offset + rva - va
        raise PeError(f"address {rva:#x} is in no section of the file")

    def text(self, rva: int) -> str:
        start = self.offset(rva)
        end = self.data.find(b"\0", start)
        if end < 0:
            raise PeError("a name does not end")
        return self.data[start:end].decode("latin-1")

    def directory(self, index: int) -> tuple[int, int]:
        return self.directories[index] if index < len(self.directories) else (0, 0)

    def imports(self) -> list[str]:
        """The libraries it needs, by name: the import table's (directory 1) and the delayed ones (13)."""
        names = []
        for index, entry_size, name_at in ((1, 20, 12), (13, 32, 4)):
            rva, _ = self.directory(index)
            if rva == 0:
                continue
            entry = self.offset(rva)
            while any(self.at(entry, entry_size)):
                names.append(self.text(self.u32(entry + name_at)))
                entry += entry_size
        return names

    def exports(self) -> tuple[set[str], list[str]]:
        """The exported names, and what is wrong with the table besides them."""
        rva, size = self.directory(0)
        if rva == 0:
            return set(), []
        table = self.offset(rva)
        functions, names, functions_rva, names_rva, ordinals_rva = struct.unpack("<IIIII", self.at(table + 20, 20))
        faults: list[str] = []
        found: set[str] = set()
        named: set[int] = set()
        for i in range(names):
            name = self.text(self.u32(self.offset(names_rva + 4 * i)))
            ordinal = self.u16(self.offset(ordinals_rva + 2 * i))
            found.add(name)
            named.add(ordinal)
            target = self.u32(self.offset(functions_rva + 4 * ordinal))
            if rva <= target < rva + size:
                faults.append(f"export passed on to another library: {name} = {self.text(target)}")
        for i in range(functions):
            if i not in named and self.u32(self.offset(functions_rva + 4 * i)) != 0:
                faults.append(f"export without a name: number {i} of the table")
        return found, faults


def check_windows(args: argparse.Namespace, expected: set[str]) -> list[str]:
    try:
        pe = PeFile(args.library.read_bytes())
        imports = pe.imports()
        exported, errors = pe.exports()
    except PeError as e:
        return [f"not a library that Windows can load: {e}"]

    if pe.machine != 0x8664:
        errors.append(f"wrong machine: {pe.machine:#06x}, not x86_64 (0x8664)")
    if not pe.characteristics & 0x2000:
        errors.append("not a DLL")

    if not imports:
        errors.append("imports nothing, not even the C runtime")
    for dep in imports:
        low = dep.lower()
        if low == "msvcrt.dll":
            errors.append("dependency violation: imports msvcrt.dll, a second C runtime beside the UCRT")
        elif low not in WINDOWS_DLLS:
            errors.append(f"dependency violation: imports {dep}, which is not one of Windows' own libraries on the list")

    missing = sorted(expected - exported)
    extra = sorted(exported - expected)
    if missing:
        errors.append(f"missing expected exported symbols: {', '.join(missing)}")
    if extra:
        errors.append(f"unexpected exported symbols: {', '.join(extra)}")

    # An image without relocations keeps its address, whatever the flag says.
    if not pe.dll_characteristics & 0x40 or pe.characteristics & 0x1 or pe.directory(5)[1] == 0:
        errors.append("ASLR violation: the library cannot be moved in memory (DYNAMIC_BASE and relocations)")
    if not pe.dll_characteristics & 0x20:
        errors.append("ASLR violation: the full address range is not used (HIGH_ENTROPY_VA)")
    elif pe.base < 1 << 32:
        # Windows moves such an image within the low 4 GB, whatever the flag says (measured on Windows 11).
        errors.append(f"ASLR violation: the full address range is not used (the image's base {pe.base:#x} is below 4 GB)")
    if not pe.dll_characteristics & 0x100:
        errors.append("DEP violation: data may be executed (NX_COMPAT is missing)")
    for name, _, _, _, _, flags in pe.sections:
        if flags & 0x20000000 and flags & 0x80000000:
            errors.append(f"section {name} is both writable and executable")
    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description="Logos module binary ABI & packaging checker (§4.4)")
    ap.add_argument("library", type=Path, help="Path to built module .so/.dylib/.dll")
    ap.add_argument("--exports", type=Path, required=True, help="Canonical .map, .exp, or .exports file")
    ap.add_argument("--async-api-symbol", default=None, help="Optional _MODULE_async_api symbol name")
    ap.add_argument("--lang", choices=["cpp", "rust", "nim"], default="cpp")
    ap.add_argument("--placement", choices=["direct", "process"], default="direct")
    ap.add_argument("--shared-runtime", action="store_true")
    ap.add_argument("--glibc-floor", default=None, help="Maximum allowed GLIBC version (e.g. 2.40)")
    args = ap.parse_args()

    if args.shared_runtime and args.placement != "process":
        print(
            "FAIL: --shared-runtime requires --placement process (stepSDK-plan §4.4 P2)",
            file=sys.stderr,
        )
        return 1

    expected = load_expected_exports(args.exports, args.async_api_symbol)
    sys_name = platform.system().lower()
    with args.library.open("rb") as f:
        for_windows = f.read(2) == b"MZ"
    if for_windows:
        if args.shared_runtime:
            errors = ["--shared-runtime is not for Windows: a module's DLL has to hold its C++ runtime"]
        else:
            errors = check_windows(args, expected)
    elif sys_name == "linux":
        errors = check_linux(args, expected)
    elif sys_name == "darwin":
        errors = check_macos(args, expected)
    else:
        errors = [f"unsupported platform: {sys_name}"]

    if errors:
        for e in errors:
            print(f"FAIL {args.library.name}: {e}", file=sys.stderr)
        return 1

    print(
        f"ok   {args.library.name}: {len(expected)} exports, placement={args.placement}, "
        f"lang={args.lang}, all §4.4 checks passed"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
