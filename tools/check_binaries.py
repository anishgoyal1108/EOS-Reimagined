#!/usr/bin/env python3
"""Check that built programs and libraries are fit to be shipped."""

import argparse
from pathlib import Path
import struct
import sys


# What Ubuntu 22.04 has.
OLDEST_LINUX = {"GLIBC": (2, 35), "GLIBCXX": (3, 4, 30), "CXXABI": (1, 3, 13)}
CXX_RUNTIME = ("libstdc++.so.6", "libgcc_s.so.1")

PT_INTERP = 3
SHT_DYNAMIC = 6
SHT_GNU_VERNEED = 0x6FFFFFFE
DT_NEEDED = 1


def _text(data, offset):
    return data[offset:data.index(b"\0", offset)].decode("ascii")


def pe_section_names(data):
    coff = struct.unpack_from("<I", data, 0x3C)[0] + 4
    _, count, _, symbols, symbol_count, optional_size, _ = struct.unpack_from("<HHIIIHH", data, coff)
    names = []
    for index in range(count):
        raw = struct.unpack_from("<8s", data, coff + 20 + optional_size + index * 40)[0]
        name = raw.rstrip(b"\0").decode("ascii")
        if name.startswith("/"):  # an offset into the string table, for a name over eight characters
            name = _text(data, symbols + symbol_count * 18 + int(name[1:]))
        names.append(name)
    return names


def elf_needs(data):
    """Whether it is a program, the libraries it needs and the symbol versions it needs of them."""
    program_offset, section_offset = struct.unpack_from("<QQ", data, 32)
    program_size, program_count, section_size, section_count = struct.unpack_from("<HHHH", data, 54)
    is_program = any(
        struct.unpack_from("<I", data, program_offset + index * program_size)[0] == PT_INTERP
        for index in range(program_count)
    )
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, section_offset + index * section_size)
                for index in range(section_count)]
    libraries, versions = [], []
    for _, kind, _, _, offset, size, link, info, _, _ in sections:
        if kind == SHT_DYNAMIC:
            for entry in range(offset, offset + size, 16):
                tag, value = struct.unpack_from("<qQ", data, entry)
                if tag == DT_NEEDED:
                    libraries.append(_text(data, sections[link][4] + value))
        elif kind == SHT_GNU_VERNEED:
            for _ in range(info):
                _, count, _, first, following = struct.unpack_from("<HHIII", data, offset)
                version = offset + first
                for _ in range(count):
                    _, _, _, name, step = struct.unpack_from("<IHHII", data, version)
                    versions.append(_text(data, sections[link][4] + name))
                    version += step
                offset += following
    return is_program, libraries, versions


def _too_new(version):
    family, _, number = version.partition("_")
    if family not in OLDEST_LINUX:
        return False
    try:
        return tuple(int(part) for part in number.split(".")) > OLDEST_LINUX[family]
    except ValueError:  # such as GLIBC_ABI_DT_RELR, which came after 2.35
        return True


def problems(data, any_linux=False):
    """Why this file must not be shipped; None for a file that is neither PE nor ELF."""
    try:
        if data.startswith(b"MZ"):
            if any(name.startswith(".debug") for name in pe_section_names(data)):
                return ["carries debug data; build it with CMAKE_BUILD_TYPE=Release"]
            return []
        if data.startswith(b"\x7fELF"):
            is_program, libraries, versions = elf_needs(data)
            found = ["needs %s" % name for name in libraries if is_program and name in CXX_RUNTIME]
            if not any_linux:
                found.extend("needs %s, which Ubuntu 22.04 lacks; build it with "
                             "scripts/build-linux-release.sh" % version
                             for version in sorted(set(versions)) if _too_new(version))
            return found
    except (struct.error, IndexError, ValueError):
        return ["is damaged"]
    return None


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--any-linux", action="store_true",
                        help="accept files that start only on the Linux they were built on")
    parser.add_argument("files", nargs="+", type=Path)
    args = parser.parse_args(argv)
    failed = False
    for path in args.files:
        found = problems(path.read_bytes(), args.any_linux)
        if found is None:
            found = ["is neither a Windows nor a Linux binary"]
        for problem in found:
            print("%s %s" % (path.name, problem), file=sys.stderr)
        failed = failed or bool(found)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
