#!/usr/bin/env python3
"""Small, dependency-free PE import/export reader used by the trace proxy tools."""

from __future__ import annotations

import dataclasses
import pathlib
import struct
from typing import Iterable


class PeError(ValueError):
    pass


@dataclasses.dataclass(frozen=True)
class Export:
    name: str | None
    ordinal: int
    rva: int
    forwarder: str | None


@dataclasses.dataclass(frozen=True)
class Import:
    dll: str
    name: str | None
    ordinal: int | None
    delayed: bool


class PeImage:
    def __init__(self, path: pathlib.Path | str):
        self.path = pathlib.Path(path)
        self.data = self.path.read_bytes()
        if len(self.data) < 0x40 or self.data[:2] != b"MZ":
            raise PeError(f"{self.path}: not a PE image (missing MZ header)")
        pe_offset = self._u32(0x3C)
        if pe_offset + 24 > len(self.data) or self.data[pe_offset : pe_offset + 4] != b"PE\0\0":
            raise PeError(f"{self.path}: not a PE image (missing PE signature)")

        coff = pe_offset + 4
        self.machine = self._u16(coff)
        section_count = self._u16(coff + 2)
        optional_size = self._u16(coff + 16)
        optional = coff + 20
        magic = self._u16(optional)
        if magic == 0x20B:
            self.is_64_bit = True
            directory_offset = optional + 112
            self.thunk_size = 8
            self.ordinal_mask = 1 << 63
        elif magic == 0x10B:
            self.is_64_bit = False
            directory_offset = optional + 96
            self.thunk_size = 4
            self.ordinal_mask = 1 << 31
        else:
            raise PeError(f"{self.path}: unsupported optional-header magic 0x{magic:04x}")

        optional_end = optional + optional_size
        if optional_end > len(self.data):
            raise PeError(f"{self.path}: truncated optional header")
        self.directories: list[tuple[int, int]] = []
        for index in range(16):
            entry = directory_offset + index * 8
            if entry + 8 <= optional_end:
                self.directories.append((self._u32(entry), self._u32(entry + 4)))
            else:
                self.directories.append((0, 0))

        sections_offset = optional_end
        self.sections: list[tuple[int, int, int, int]] = []
        for index in range(section_count):
            section = sections_offset + index * 40
            if section + 40 > len(self.data):
                raise PeError(f"{self.path}: truncated section table")
            virtual_size = self._u32(section + 8)
            virtual_address = self._u32(section + 12)
            raw_size = self._u32(section + 16)
            raw_offset = self._u32(section + 20)
            self.sections.append((virtual_address, virtual_size, raw_offset, raw_size))

    def _check(self, offset: int, size: int) -> None:
        if offset < 0 or size < 0 or offset + size > len(self.data):
            raise PeError(f"{self.path}: truncated or invalid PE data")

    def _u16(self, offset: int) -> int:
        self._check(offset, 2)
        return struct.unpack_from("<H", self.data, offset)[0]

    def _u32(self, offset: int) -> int:
        self._check(offset, 4)
        return struct.unpack_from("<I", self.data, offset)[0]

    def _word(self, offset: int) -> int:
        size = self.thunk_size
        self._check(offset, size)
        return int.from_bytes(self.data[offset : offset + size], "little")

    def rva_to_offset(self, rva: int) -> int:
        for virtual_address, virtual_size, raw_offset, raw_size in self.sections:
            span = max(virtual_size, raw_size)
            if virtual_address <= rva < virtual_address + span:
                delta = rva - virtual_address
                if delta >= raw_size:
                    raise PeError(f"{self.path}: RVA 0x{rva:x} has no file backing")
                offset = raw_offset + delta
                self._check(offset, 1)
                return offset
        # Header RVAs map directly to file offsets.
        if 0 <= rva < len(self.data):
            return rva
        raise PeError(f"{self.path}: unmapped RVA 0x{rva:x}")

    def c_string(self, rva: int, maximum: int = 4096) -> str:
        offset = self.rva_to_offset(rva)
        end = self.data.find(b"\0", offset, min(len(self.data), offset + maximum))
        if end < 0:
            raise PeError(f"{self.path}: unterminated PE string at RVA 0x{rva:x}")
        return self.data[offset:end].decode("ascii", errors="strict")

    def exports(self) -> list[Export]:
        export_rva, export_size = self.directories[0]
        if not export_rva or not export_size:
            return []
        directory = self.rva_to_offset(export_rva)
        self._check(directory, 40)
        base = self._u32(directory + 16)
        function_count = self._u32(directory + 20)
        name_count = self._u32(directory + 24)
        functions_rva = self._u32(directory + 28)
        names_rva = self._u32(directory + 32)
        ordinals_rva = self._u32(directory + 36)
        # Multiple export names may legally point at the same function-table
        # index, so NumberOfNames can exceed NumberOfFunctions.
        if function_count > 100_000 or name_count > 100_000:
            raise PeError(f"{self.path}: unreasonable export table")

        functions = self.rva_to_offset(functions_rva) if function_count else 0
        names = self.rva_to_offset(names_rva) if name_count else 0
        ordinals = self.rva_to_offset(ordinals_rva) if name_count else 0
        by_index: dict[int, list[str]] = {}
        for index in range(name_count):
            name_rva = self._u32(names + index * 4)
            function_index = self._u16(ordinals + index * 2)
            if function_index >= function_count:
                raise PeError(f"{self.path}: invalid export ordinal index")
            by_index.setdefault(function_index, []).append(self.c_string(name_rva))

        result: list[Export] = []
        for index in range(function_count):
            rva = self._u32(functions + index * 4)
            if not rva:
                continue
            forwarder = self.c_string(rva) if export_rva <= rva < export_rva + export_size else None
            names_for_function = by_index.get(index)
            if names_for_function:
                for name in names_for_function:
                    result.append(Export(name, base + index, rva, forwarder))
            else:
                result.append(Export(None, base + index, rva, forwarder))
        return result

    def _imports_from_table(self, table_rva: int, delayed: bool) -> Iterable[Import]:
        if not table_rva:
            return
        descriptor = self.rva_to_offset(table_rva)
        descriptor_size = 32 if delayed else 20
        for descriptor_index in range(4096):
            current = descriptor + descriptor_index * descriptor_size
            self._check(current, descriptor_size)
            values = struct.unpack_from("<8I" if delayed else "<5I", self.data, current)
            if not any(values):
                return
            if delayed:
                attributes, name_rva, _module, _iat, lookup_rva, _bound, _unload, _timestamp = values
                if not (attributes & 1):
                    raise PeError(f"{self.path}: VA-based delay imports are unsupported")
            else:
                lookup_rva, _timestamp, _chain, name_rva, first_thunk = values
                if not lookup_rva:
                    lookup_rva = first_thunk
            dll = self.c_string(name_rva)
            lookup = self.rva_to_offset(lookup_rva)
            for thunk_index in range(1_000_000):
                value = self._word(lookup + thunk_index * self.thunk_size)
                if not value:
                    break
                if value & self.ordinal_mask:
                    yield Import(dll, None, value & 0xFFFF, delayed)
                else:
                    hint_name = self.rva_to_offset(value)
                    self._check(hint_name, 3)
                    name_end = self.data.find(b"\0", hint_name + 2, min(len(self.data), hint_name + 4098))
                    if name_end < 0:
                        raise PeError(f"{self.path}: unterminated imported symbol")
                    name = self.data[hint_name + 2 : name_end].decode("ascii", errors="strict")
                    yield Import(dll, name, None, delayed)
            else:
                raise PeError(f"{self.path}: unreasonable import table")
        raise PeError(f"{self.path}: unterminated import descriptors")

    def imports(self) -> list[Import]:
        result = list(self._imports_from_table(self.directories[1][0], delayed=False))
        result.extend(self._imports_from_table(self.directories[13][0], delayed=True))
        return result
