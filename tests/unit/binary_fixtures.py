"""The smallest files that have the tables a release check reads."""

import struct


def pe(section_names):
    strings = b""
    sections = b""
    for name in section_names:
        field = name.encode("ascii")
        if len(field) > 8:
            field, strings = b"/%d" % (4 + len(strings)), strings + field + b"\0"
        sections += struct.pack("<8sIIIIIIHHI", field, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    dos = b"MZ".ljust(0x3C, b"\0") + struct.pack("<I", 0x40)
    coff = struct.pack("<HHIIIHH", 0x8664, len(section_names), 0, 0x58 + len(sections), 0, 0, 0)
    return dos + b"PE\0\0" + coff + sections + struct.pack("<I", 4 + len(strings)) + strings


def elf(libraries, versions, is_program=False):
    strings = b"\0"
    dynamic = b""
    for name in libraries:
        dynamic += struct.pack("<qQ", 1, len(strings))
        strings += name.encode("ascii") + b"\0"
    dynamic += bytes(16)
    needs = struct.pack("<HHIII", 1, len(versions), 0, 16, 0)
    for index, version in enumerate(versions):
        step = 16 if index + 1 < len(versions) else 0
        needs += struct.pack("<IHHII", 0, 0, index + 2, len(strings), step)
        strings += version.encode("ascii") + b"\0"
    program = struct.pack("<IIQQQQQQ", 3 if is_program else 1, 4, 0, 0, 0, 0, 0, 1)
    offset = 64 + len(program)
    headers = bytes(64)
    for kind, link, info, data in ((3, 0, 0, strings), (6, 1, 0, dynamic),
                                   (0x6FFFFFFE, 1, 1, needs)):
        headers += struct.pack("<IIQQQQIIQQ", 0, kind, 0, 0, offset, len(data), link, info, 1, 0)
        offset += len(data)
    header = b"\x7fELF\x02\x01\x01".ljust(16, b"\0") + struct.pack(
        "<HHIQQQIHHHHHH", 3, 62, 1, 0, 64, offset, 0, 64, 56, 1, 64, 4, 0)
    return header + program + strings + dynamic + needs + headers
