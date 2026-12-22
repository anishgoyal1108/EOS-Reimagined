#!/usr/bin/env python3
"""inspect_game -- the EOS import census.

Reads a game's binaries and answers one question: if our library replaced the real EOS SDK, would
the game still load, and what would it be missing? It inspects only; it never stages or writes into
a game directory. The report goes to inspection.json.

The census walks every native module (PE and ELF) and every managed assembly under the target,
recording:
  * static native imports        -- a missing one of these is loader-fatal: the game never starts.
  * delay-loaded native imports  -- a missing one fails at first call, not at load.
  * .NET P/Invoke (ImplMap)      -- Unity/Mono games declare their EOS entry points here.
  * dynamic-resolution candidates -- GetProcAddress/dlsym capability and unlinked EOS_* strings.

Pure stdlib: this ships nothing and depends on nothing, like the rest of the project.
"""

import argparse
import hashlib
import json
import re
import struct
import sys
from datetime import datetime, timezone
from pathlib import Path

# ---------------------------------------------------------------------------------------------
# Small binary readers. Both formats are read straight out of the file image; we never load or
# execute anything we are inspecting.
# ---------------------------------------------------------------------------------------------

PE_MACHINE = {0x8664: "x86-64", 0x014C: "x86", 0xAA64: "arm64"}
ELF_MACHINE = {0x3E: "x86-64", 0x03: "x86", 0xB7: "arm64"}

EOS_SYMBOL = re.compile(rb"\bEOS_[A-Za-z0-9_]{2,96}")
EOS_MODULE = re.compile(rb"[A-Za-z0-9_\-.]*EOSSDK[A-Za-z0-9_\-.]*\.(?:dll|so)", re.IGNORECASE)


class Pe:
    """Just enough PE to read the import, delay-import, export and CLI directories."""

    def __init__(self, data):
        self.data = data
        self.ok = False
        if len(data) < 0x40 or data[:2] != b"MZ":
            return
        e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
        if e_lfanew + 24 > len(data) or data[e_lfanew : e_lfanew + 4] != b"PE\0\0":
            return
        coff = e_lfanew + 4
        machine, nsections, _, _, _, opt_size, _ = struct.unpack_from("<HHIIIHH", data, coff)
        self.arch = PE_MACHINE.get(machine, "0x%04x" % machine)
        opt = coff + 20
        magic = struct.unpack_from("<H", data, opt)[0]
        self.plus = magic == 0x20B  # PE32+ (64-bit)
        self.image_base = struct.unpack_from("<Q" if self.plus else "<I", data,
                                             opt + (24 if self.plus else 28))[0]
        # The data-directory array sits after the optional header's fixed part, which differs
        # between PE32 and PE32+ only in the fields we skip over.
        dd = opt + (112 if self.plus else 96)
        ndirs = struct.unpack_from("<I", data, opt + (108 if self.plus else 92))[0]
        self.dirs = []
        for i in range(min(ndirs, 16)):
            rva, size = struct.unpack_from("<II", data, dd + i * 8)
            self.dirs.append((rva, size))
        self.sections = []
        sec = opt + opt_size
        for i in range(nsections):
            base = sec + i * 40
            if base + 40 > len(data):
                break
            name, vsize, vaddr, rawsize, rawptr = struct.unpack_from("<8sIIII", data, base)
            self.sections.append((vaddr, max(vsize, rawsize), rawptr, rawsize))
        self.ok = True

    def off(self, rva):
        """File offset for a virtual address, or None when it lands outside every section."""
        for vaddr, vsize, rawptr, rawsize in self.sections:
            if vaddr <= rva < vaddr + vsize:
                delta = rva - vaddr
                if delta < rawsize:
                    return rawptr + delta
                return None
        return None

    def cstr(self, off):
        if off is None or off >= len(self.data):
            return ""
        end = self.data.find(b"\0", off)
        return self.data[off : end if end != -1 else len(self.data)].decode("ascii", "replace")

    def _va_to_rva(self, value):
        if value < self.image_base:
            return None
        rva = value - self.image_base
        return rva if rva <= 0xFFFFFFFF else None

    def _thunk_names(self, thunk_rva, values_are_va=False):
        """Walk one import name table, yielding the imported symbol names (ordinals are skipped)."""
        names = []
        width = 8 if self.plus else 4
        ordinal_flag = (1 << 63) if self.plus else (1 << 31)
        off = self.off(thunk_rva)
        if off is None:
            return names
        while True:
            if off + width > len(self.data):
                break
            raw = int.from_bytes(self.data[off : off + width], "little")
            if raw == 0:
                break
            if not (raw & ordinal_flag):
                # A hint/name entry: 2-byte hint, then the ASCII name.
                name_rva = raw & (ordinal_flag - 1)
                if values_are_va:
                    name_rva = self._va_to_rva(name_rva)
                name_off = self.off(name_rva) if name_rva is not None else None
                if name_off is not None:
                    names.append(self.cstr(name_off + 2))
            off += width
        return names

    def imports(self, directory=1):
        """{dll: [symbols]} for the import (1) or delay-import (13) directory."""
        out = {}
        if directory >= len(self.dirs):
            return out
        rva, _ = self.dirs[directory]
        if not rva:
            return out
        base = self.off(rva)
        if base is None:
            return out
        # An import descriptor is 20 bytes; a delay descriptor is 32 and its name/thunk fields sit
        # at different offsets. Both are terminated by an all-zero record.
        stride = 32 if directory == 13 else 20
        i = 0
        while True:
            rec = base + i * stride
            if rec + stride > len(self.data):
                break
            fields = struct.unpack_from("<%dI" % (stride // 4), self.data, rec)
            if not any(fields):
                break
            if directory == 13:
                # IMAGE_DELAYLOAD_DESCRIPTOR: attrs, DLL name, HMODULE, IAT, INT, bound, unload,
                # timestamp. dlattrRva (bit 0) selects RVA fields; old descriptors store VAs.
                attributes = fields[0]
                if attributes & ~1:
                    raise ValueError("unsupported delay-import descriptor attributes")
                values_are_va = not bool(attributes & 1)
                name_rva, thunk_rva = fields[1], fields[4] or fields[3]
                if values_are_va:
                    name_rva = self._va_to_rva(name_rva)
                    thunk_rva = self._va_to_rva(thunk_rva)
            else:
                thunk_rva, name_rva = fields[0] or fields[4], fields[3]  # OFT else FT, Name
                values_are_va = False
            dll = self.cstr(self.off(name_rva))
            if dll:
                out.setdefault(dll, []).extend(self._thunk_names(thunk_rva, values_are_va))
            i += 1
        return out

    def exports(self):
        out = []
        if not self.dirs or not self.dirs[0][0]:
            return out
        base = self.off(self.dirs[0][0])
        if base is None:
            return out
        count, names_rva = struct.unpack_from("<I", self.data, base + 24)[0], struct.unpack_from(
            "<I", self.data, base + 32
        )[0]
        table = self.off(names_rva)
        if table is None:
            return out
        for i in range(min(count, 65536)):
            if table + i * 4 + 4 > len(self.data):
                break
            rva = struct.unpack_from("<I", self.data, table + i * 4)[0]
            name = self.cstr(self.off(rva))
            if name:
                out.append(name)
        return out

    def dotnet(self):
        """The CLI header's metadata blob, or None for a purely native image."""
        if len(self.dirs) < 15 or not self.dirs[14][0]:
            return None
        cli = self.off(self.dirs[14][0])
        if cli is None or cli + 16 > len(self.data):
            return None
        meta_rva, meta_size = struct.unpack_from("<II", self.data, cli + 8)
        off = self.off(meta_rva)
        if off is None:
            return None
        return self.data[off : off + meta_size]


def _metadata_streams(meta):
    """Return validated CLI metadata streams keyed by name."""
    if not meta or len(meta) < 20 or meta[:4] != b"BSJB":
        raise ValueError("not a CLI metadata root")
    version_size = struct.unpack_from("<I", meta, 12)[0]
    stream_header = 16 + version_size
    if stream_header + 4 > len(meta):
        raise ValueError("truncated CLI metadata root")
    stream_count = struct.unpack_from("<H", meta, stream_header + 2)[0]
    cursor = stream_header + 4
    result = {}
    for _ in range(stream_count):
        if cursor + 9 > len(meta):
            raise ValueError("truncated metadata stream header")
        stream_offset, stream_size = struct.unpack_from("<II", meta, cursor)
        name_end = meta.find(b"\0", cursor + 8, min(len(meta), cursor + 40))
        if name_end < 0:
            raise ValueError("unterminated metadata stream name")
        try:
            name = meta[cursor + 8 : name_end].decode("ascii")
        except UnicodeDecodeError:
            raise ValueError("non-ASCII metadata stream name")
        cursor = (name_end + 4) & ~3
        if stream_offset > len(meta) or stream_size > len(meta) - stream_offset:
            raise ValueError("metadata stream outside root")
        if name in result:
            raise ValueError("duplicate metadata stream")
        result[name] = meta[stream_offset : stream_offset + stream_size]
    return result


def _metadata_uint(data, offset, width):
    if width not in (2, 4) or offset < 0 or offset + width > len(data):
        raise ValueError("truncated metadata index")
    return int.from_bytes(data[offset : offset + width], "little")


def _metadata_heap_string(heap, index):
    if index == 0:
        return ""
    if index < 0 or index >= len(heap):
        raise ValueError("invalid #Strings index")
    end = heap.find(b"\0", index)
    if end < 0:
        raise ValueError("unterminated #Strings entry")
    return heap[index:end].decode("utf-8", "replace")


def _metadata_table_index_size(rows, table):
    return 2 if rows[table] < 0x10000 else 4


def _metadata_coded_index_size(rows, tables, tag_bits):
    largest = max((rows[table] for table in tables), default=0)
    return 2 if largest < (1 << (16 - tag_bits)) else 4


def _metadata_table_row_size(table, rows, heap_sizes):
    """ECMA-335 II.22 row width for tables preceding ImplMap (0x1c)."""
    string = 4 if heap_sizes & 0x01 else 2
    guid = 4 if heap_sizes & 0x02 else 2
    blob = 4 if heap_sizes & 0x04 else 2
    table_index = lambda number: _metadata_table_index_size(rows, number)
    coded = lambda tables, bits: _metadata_coded_index_size(rows, tables, bits)

    sizes = {
        0: 2 + string + guid * 3,  # Module
        1: coded((0, 26, 35, 1), 2) + string * 2,  # TypeRef
        2: 4 + string * 2 + coded((2, 1, 27), 2) + table_index(4) + table_index(6),
        3: table_index(4),  # FieldPtr
        4: 2 + string + blob,  # Field
        5: table_index(6),  # MethodPtr
        6: 8 + string + blob + table_index(8),  # MethodDef
        7: table_index(8),  # ParamPtr
        8: 4 + string,  # Param
        9: table_index(2) + coded((2, 1, 27), 2),  # InterfaceImpl
        10: coded((2, 1, 26, 6, 27), 3) + string + blob,  # MemberRef
        11: 2 + coded((4, 8, 23), 2) + blob,  # Constant
        12: coded((6, 4, 1, 2, 8, 9, 10, 0, 14, 23, 20, 17, 26, 27,
                   32, 35, 38, 39, 40, 42, 44, 43), 5) + coded((6, 10), 3) + blob,
        13: coded((4, 8), 1) + blob,  # FieldMarshal
        14: 2 + coded((2, 6, 32), 2) + blob,  # DeclSecurity
        15: 6 + table_index(2),  # ClassLayout
        16: 4 + table_index(4),  # FieldLayout
        17: blob,  # StandAloneSig
        18: table_index(2) + table_index(20),  # EventMap
        19: table_index(20),  # EventPtr
        20: 2 + string + coded((2, 1, 27), 2),  # Event
        21: table_index(2) + table_index(23),  # PropertyMap
        22: table_index(23),  # PropertyPtr
        23: 2 + string + blob,  # Property
        24: 2 + table_index(6) + coded((20, 23), 1),  # MethodSemantics
        25: table_index(2) + coded((6, 10), 1) * 2,  # MethodImpl
        26: string,  # ModuleRef
        27: blob,  # TypeSpec
        28: 2 + coded((4, 6), 1) + string + table_index(26),  # ImplMap
    }
    if table not in sizes:
        raise ValueError("unsupported metadata table before ImplMap")
    return sizes[table]


def dotnet_pinvoke(meta, diagnostic=None):
    """Decode exact P/Invoke declarations from the ECMA-335 ImplMap table.

    Each result preserves the native entry point and scope plus the managed member token/name.
    Merely finding an export-looking value elsewhere in #Strings is intentionally not evidence of
    a P/Invoke declaration. When supplied, ``diagnostic`` distinguishes an exact empty table from
    malformed metadata so a compatibility census cannot silently convert parse failure into safety.
    """
    if diagnostic is not None:
        diagnostic.clear()

    def mark(status, **details):
        if diagnostic is not None:
            diagnostic.update({"status": status, **details})

    try:
        streams = _metadata_streams(meta)
        strings = streams.get("#Strings")
        table_streams = [streams[name] for name in ("#~", "#-") if name in streams]
        if strings is None or len(table_streams) != 1:
            raise ValueError("metadata requires #Strings and exactly one table stream")
        tables = table_streams[0]
        if len(tables) < 24:
            raise ValueError("truncated metadata table header")

        heap_sizes = tables[6]
        valid = struct.unpack_from("<Q", tables, 8)[0]
        rows = [0] * 64
        cursor = 24
        for table in range(64):
            if valid & (1 << table):
                if cursor + 4 > len(tables):
                    raise ValueError("truncated metadata row counts")
                rows[table] = struct.unpack_from("<I", tables, cursor)[0]
                cursor += 4
        if heap_sizes & 0x40:
            if cursor + 4 > len(tables):
                raise ValueError("truncated metadata extra-data header")
            cursor += 4

        offsets = {}
        row_sizes = {}
        for table in range(29):
            if not rows[table]:
                continue
            row_size = _metadata_table_row_size(table, rows, heap_sizes)
            table_size = row_size * rows[table]
            if cursor + table_size > len(tables):
                raise ValueError("truncated metadata table rows")
            offsets[table] = cursor
            row_sizes[table] = row_size
            cursor += table_size
        if rows[28] == 0:
            mark("no_implmap", row_count=0)
            return []

        string_size = 4 if heap_sizes & 0x01 else 2
        member_size = _metadata_coded_index_size(rows, (4, 6), 1)
        module_ref_size = _metadata_table_index_size(rows, 26)

        module_name = ""
        if rows[0]:
            module_row = offsets[0]
            module_name_index = _metadata_uint(tables, module_row + 2, string_size)
            module_name = _metadata_heap_string(strings, module_name_index)

        def module_ref_name(row):
            if row == 0 or row > rows[26]:
                raise ValueError("ImplMap has an invalid ModuleRef")
            row_offset = offsets[26] + (row - 1) * row_sizes[26]
            name = _metadata_heap_string(
                strings, _metadata_uint(tables, row_offset, string_size)
            )
            if not name:
                raise ValueError("ImplMap has an empty ModuleRef name")
            return name

        result = []
        for row in range(1, rows[28] + 1):
            row_offset = offsets[28] + (row - 1) * row_sizes[28]
            mapping_flags = _metadata_uint(tables, row_offset, 2)
            member = _metadata_uint(tables, row_offset + 2, member_size)
            member_table = 6 if member & 1 else 4
            member_row = member >> 1
            if member_table != 6 or member_row == 0 or member_row > rows[6]:
                raise ValueError("ImplMap must reference a valid MethodDef")
            method_offset = offsets[6] + (member_row - 1) * row_sizes[6]
            member_flags = _metadata_uint(tables, method_offset + 6, 2)
            if (member_flags & 0x2010) != 0x2010:  # Static | PinvokeImpl
                raise ValueError("ImplMap MethodDef is not static PinvokeImpl")
            member_name = _metadata_heap_string(
                strings, _metadata_uint(tables, method_offset + 8, string_size)
            )
            if not member_name:
                raise ValueError("ImplMap MethodDef has an empty name")
            import_name_offset = row_offset + 2 + member_size
            import_name_index = _metadata_uint(tables, import_name_offset, string_size)
            import_scope_offset = import_name_offset + string_size
            import_scope_row = _metadata_uint(tables, import_scope_offset, module_ref_size)
            import_name = _metadata_heap_string(strings, import_name_index)
            if not import_name:
                raise ValueError("ImplMap has an empty ImportName")
            result.append({
                "row": row,
                "mapping_flags": mapping_flags,
                "module_name": module_name,
                "import_name": import_name,
                "import_scope": module_ref_name(import_scope_row),
                "member_table": "MethodDef",
                "member_row": member_row,
                "member_token": "0x%08x" % ((6 << 24) | member_row),
                "member_name": member_name,
                "member_flags": member_flags,
            })
        mark("exact", row_count=len(result))
        return result
    except (IndexError, KeyError, OverflowError, struct.error, ValueError) as error:
        mark("malformed", error=str(error))
        return []


class Elf:
    def __init__(self, data):
        self.data = data
        self.ok = False
        self.undefined = []
        self.needed = []
        if len(data) < 64 or data[:4] != b"\x7fELF":
            return
        self.bits = 64 if data[4] == 2 else 32
        self.arch = ELF_MACHINE.get(struct.unpack_from("<H", data, 18)[0], "?")
        if self.bits != 64:
            self.ok = True  # 32-bit ELF: recognized, symbols not walked (no 32-bit EOS SDK exists)
            return
        e_shoff, = struct.unpack_from("<Q", data, 0x28)
        e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x3A)
        sections = []
        for i in range(e_shnum):
            b = e_shoff + i * e_shentsize
            if b + 64 > len(data):
                break
            sh_name, sh_type, _, _, sh_off, sh_size, sh_link, _, _, sh_entsize = struct.unpack_from(
                "<IIQQQQIIQQ", data, b
            )
            sections.append((sh_name, sh_type, sh_off, sh_size, sh_link, sh_entsize))
        for sh_name, sh_type, sh_off, sh_size, sh_link, sh_entsize in sections:
            if sh_type == 11 and sh_entsize:  # SHT_DYNSYM
                strtab = sections[sh_link] if sh_link < len(sections) else None
                if not strtab:
                    continue
                str_off, str_size = strtab[2], strtab[3]
                for k in range(sh_size // sh_entsize):
                    e = sh_off + k * sh_entsize
                    if e + 24 > len(data):
                        break
                    st_name, _, _, st_shndx = struct.unpack_from("<IBBH", data, e)
                    if st_shndx != 0 or not st_name:  # SHN_UNDEF == an import
                        continue
                    p = str_off + st_name
                    end = data.find(b"\0", p)
                    self.undefined.append(data[p:end].decode("ascii", "replace"))
        self.ok = True


# ---------------------------------------------------------------------------------------------
# The census
# ---------------------------------------------------------------------------------------------

NATIVE_SUFFIX = {".exe", ".dll", ".so", ".node"}


def family_of(symbol):
    """EOS_Connect_Login -> Connect. The handle-free helpers land in Common."""
    parts = symbol.split("_")
    if len(parts) < 3:
        return "Common"
    return parts[1]


def looks_like_eos_module(path):
    return "eossdk" in path.name.lower()


def scan_module(path, our_exports):
    data = path.read_bytes()
    rec = {
        "path": str(path),
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
    }
    imported_static, imported_delayed, pinvoke = [], [], []
    pinvoke_entries = []
    dyn_symbols = sorted({m.decode() for m in EOS_SYMBOL.findall(data)})
    dyn_modules = sorted({m.decode() for m in EOS_MODULE.findall(data)})

    if data[:2] == b"MZ":
        pe = Pe(data)
        if not pe.ok:
            raise ValueError("invalid PE image")
        rec["format"] = "pe"
        rec["arch"] = pe.arch
        rec["is_eos_artifact"] = looks_like_eos_module(path)
        exports = pe.exports()
        if rec["is_eos_artifact"]:
            rec["exports_eos"] = sorted(s for s in exports if s.startswith("EOS_"))
        static = pe.imports(1)
        delayed = pe.imports(13)
        rec["imported_modules"] = sorted(set(static) | set(delayed))
        for dll, syms in static.items():
            imported_static += [s for s in syms if s.startswith("EOS_")]
        for dll, syms in delayed.items():
            imported_delayed += [s for s in syms if s.startswith("EOS_")]
        rec["uses_runtime_linking"] = any(
            "GetProcAddress" in s for syms in static.values() for s in syms
        )
        meta = pe.dotnet()
        if meta is not None:
            rec["is_dotnet"] = True
            pinvoke_metadata = {}
            entries = dotnet_pinvoke(meta, pinvoke_metadata)
            rec["pinvoke_metadata"] = pinvoke_metadata
            if pinvoke_metadata.get("status") == "malformed":
                raise ValueError(
                    "malformed CLI metadata: %s" % pinvoke_metadata.get("error", "unknown error")
                )
            pinvoke_entries = [entry for entry in entries
                               if entry["import_name"].startswith("EOS_")]
            pinvoke = sorted({entry["import_name"] for entry in pinvoke_entries})
        else:
            rec["is_dotnet"] = False
    elif data[:4] == b"\x7fELF":
        elf = Elf(data)
        if not elf.ok:
            raise ValueError("invalid ELF image")
        rec["format"] = "elf"
        rec["arch"] = elf.arch
        rec["is_eos_artifact"] = looks_like_eos_module(path)
        rec["is_dotnet"] = False
        imported_static = [s for s in elf.undefined if s.startswith("EOS_")]
        rec["uses_runtime_linking"] = any(s == "dlsym" for s in elf.undefined)
    else:
        raise ValueError("unrecognized module format")

    # A module that *is* an EOS SDK exports the surface; it does not import it.
    if rec.get("is_eos_artifact"):
        imported_static, imported_delayed, pinvoke = [], [], []
        pinvoke_entries = []
        dyn_symbols = []

    rec["imports_eos"] = {
        "static": sorted(set(imported_static)),
        "delayed": sorted(set(imported_delayed)),
        "pinvoke": sorted(set(pinvoke)),
    }
    if pinvoke_entries:
        rec["pinvoke_entries"] = pinvoke_entries
    rec["eos_symbol_strings"] = [] if rec.get("is_eos_artifact") else dyn_symbols
    rec["eos_module_strings"] = dyn_modules
    rec["touches_eos"] = bool(
        imported_static or imported_delayed or pinvoke or dyn_symbols or dyn_modules
    )
    return rec


def load_exports(path):
    """Our exported EOS_* surface, read from the built library itself."""
    data = Path(path).read_bytes()
    if data[:2] == b"MZ":
        pe = Pe(data)
        return sorted(s for s in pe.exports() if s.startswith("EOS_"))
    if data[:4] == b"\x7fELF":
        # Our own .so: the exported (defined) dynamic symbols, not the undefined ones.
        out = set()
        for m in EOS_SYMBOL.findall(data):
            out.add(m.decode())
        return sorted(out)
    return []


def portable_import_census(
    modules, target, candidates, scanned, our_library, our_exports, reference
):
    """Build a checked-in-friendly exact import artifact without machine-local absolute paths."""
    root = target if target.is_dir() else target.parent
    try:
        resolved_root = root.resolve()
    except OSError:
        resolved_root = root

    def relative_path(path):
        candidate = Path(path)
        try:
            return candidate.resolve().relative_to(resolved_root).as_posix()
        except (OSError, ValueError):
            return candidate.name

    source_modules = []
    module_ids = {}
    for module in sorted((m for m in modules if "path" in m), key=lambda m: relative_path(m["path"])):
        module_id = "module-%03d" % (len(source_modules) + 1)
        module_ids[module["path"]] = module_id
        portable_module = {
            "id": module_id,
            "path": relative_path(module["path"]),
            "sha256": module.get("sha256"),
            "size": module.get("size"),
            "format": module.get("format"),
            "arch": module.get("arch"),
            "is_dotnet": module.get("is_dotnet", False),
        }
        if "error" in module:
            portable_module["error"] = module["error"]
        source_modules.append(portable_module)

    ref_symbols = set(reference.get("symbols", []))
    managed = []
    native_static = []
    native_delayed = []
    raw_candidates = []
    for module in modules:
        if module.get("path") not in module_ids:
            continue
        module_id = module_ids[module["path"]]
        for kind, destination in (("static", native_static), ("delayed", native_delayed)):
            for symbol in module.get("imports_eos", {}).get(kind, []):
                destination.append({
                    "module": module_id,
                    "symbol": symbol,
                    "exported_by_emulator": symbol in our_exports,
                    "exported_by_reference_sdk": symbol in ref_symbols if ref_symbols else None,
                })
        for entry in module.get("pinvoke_entries", []):
            symbol = entry["import_name"]
            if not symbol.startswith("EOS_"):
                continue
            exact = {"module": module_id}
            exact.update(entry)
            exact["exported_by_emulator"] = symbol in our_exports
            exact["exported_by_reference_sdk"] = symbol in ref_symbols if ref_symbols else None
            managed.append(exact)
        for symbol in module.get("eos_symbol_strings", []):
            raw_candidates.append({"module": module_id, "symbol": symbol})

    managed.sort(key=lambda entry: (entry["module"], entry["row"]))
    native_static.sort(key=lambda entry: (entry["module"], entry["symbol"]))
    native_delayed.sort(key=lambda entry: (entry["module"], entry["symbol"]))
    raw_candidates.sort(key=lambda entry: (entry["module"], entry["symbol"]))
    unique_managed = {entry["import_name"] for entry in managed}
    unique_raw = {entry["symbol"] for entry in raw_candidates}
    module_error_count = len([module for module in modules if "error" in module])

    our_path = Path(our_library)
    our_bytes = our_path.read_bytes()
    return {
        "schema_version": 1,
        "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "evidence_eligibility": "static_only_ineligible_for_runtime_claims",
        "method": {
            "native": "PE import and delay-import tables",
            "managed": "ECMA-335 ImplMap (0x1c), ModuleRef (0x1a), and #Strings",
            "dynamic": (
                "Raw EOS_* strings are candidates only. No symbol is classified as a dynamic "
                "import without independent resolver-linkage evidence."
            ),
        },
        "summary": {
            "modules_scanned": scanned,
            "module_candidates": candidates,
            "modules_recorded": len(source_modules),
            "module_error_count": module_error_count,
            "complete": module_error_count == 0,
            "native_static_unique": len({entry["symbol"] for entry in native_static}),
            "native_delayed_unique": len({entry["symbol"] for entry in native_delayed}),
            "managed_pinvoke_rows": len(managed),
            "managed_pinvoke_unique": len(unique_managed),
            "dynamic_resolver_linked_unique": 0,
            "raw_eos_string_candidate_unique": len(unique_raw),
            "missing_from_emulator_unique": len({
                entry["import_name"] for entry in managed if not entry["exported_by_emulator"]
            } | {
                entry["symbol"] for entry in native_static + native_delayed
                if not entry["exported_by_emulator"]
            }),
        },
        "emulator": {
            "filename": our_path.name,
            "sha256": hashlib.sha256(our_bytes).hexdigest(),
            "eos_export_count": len(our_exports),
        },
        "reference_sdk": ({
            "filename": Path(reference["path"]).name,
            "sha256": reference["sha256"],
            "eos_export_count": reference["exports"],
        } if reference else None),
        "modules": source_modules,
        "imports": {
            "native_static": native_static,
            "native_delayed": native_delayed,
            "managed_pinvoke": managed,
            "dynamic_resolver_linked": [],
        },
        "raw_eos_string_candidates": raw_candidates,
    }


def main():
    ap = argparse.ArgumentParser(description="EOS import census for a game directory.")
    ap.add_argument("target", help="the game directory (or a single binary) to inspect")
    ap.add_argument("--our-library", required=True, help="our built .dll/.so, for the export surface")
    ap.add_argument("--reference-sdk", help="a real Epic EOSSDK binary, for the full EOS surface")
    ap.add_argument("--out", default="inspection.json")
    ap.add_argument(
        "--portable-census-out",
        help="optional exact import artifact with target-relative paths and no local install path",
    )
    args = ap.parse_args()

    our_exports = set(load_exports(args.our_library))
    reference = {}
    if args.reference_sdk:
        ref_path = Path(args.reference_sdk)
        ref_data = ref_path.read_bytes()
        ref_pe = Pe(ref_data)
        ref_exports = sorted(s for s in ref_pe.exports() if s.startswith("EOS_")) if ref_pe.ok else []
        reference = {
            "path": str(ref_path),
            "sha256": hashlib.sha256(ref_data).hexdigest(),
            "exports": len(ref_exports),
            "symbols": ref_exports,
        }

    target = Path(args.target)
    files = [target] if target.is_file() else [
        p for p in sorted(target.rglob("*")) if p.is_file() and p.suffix.lower() in NATIVE_SUFFIX
    ]

    modules, scanned = [], 0
    for p in files:
        try:
            rec = scan_module(p, our_exports)
        except Exception as exc:  # a truncated or hostile binary must not stop the census
            modules.append({"path": str(p), "error": repr(exc)})
            continue
        scanned += 1
        if rec["touches_eos"] or rec.get("is_eos_artifact"):
            modules.append(rec)

    module_errors = [module for module in modules if "error" in module]

    # Fold every module's findings into one census.
    static, delayed, pinvoke, string_candidates = {}, {}, {}, {}
    for m in modules:
        if m.get("is_eos_artifact") or "imports_eos" not in m:
            continue
        for s in m["imports_eos"]["static"]:
            static.setdefault(s, []).append(m["path"])
        for s in m["imports_eos"]["delayed"]:
            delayed.setdefault(s, []).append(m["path"])
        for s in m["imports_eos"]["pinvoke"]:
            pinvoke.setdefault(s, []).append(m["path"])
        for s in m["eos_symbol_strings"]:
            string_candidates.setdefault(s, []).append(m["path"])

    ref_symbols = set(reference.get("symbols", []))

    # ImplMap rows are exact managed declarations and must remain requirements even when a supplied
    # reference SDK does not export them. Raw image strings are only candidates: without relocation
    # or disassembly evidence tying one to GetProcAddress/dlsym, they are not imports and must never
    # be promoted to loader requirements (or hidden merely because they are not SDK exports).

    def missing(mapping):
        return {s: mods for s, mods in sorted(mapping.items()) if s not in our_exports}

    # This scanner does not perform disassembly, so it has no independently linked dynamic imports.
    # Keep the field for report compatibility, but do not misclassify raw strings as resolver calls.
    dynamic_only = {}

    census = {
        "module_candidates": len(files),
        "modules_scanned": scanned,
        "modules_touching_eos": len([m for m in modules if m.get("touches_eos")]),
        "module_error_count": len(module_errors),
        "complete": not module_errors,
        "imported": {
            "static": sorted(static),
            "delayed": sorted(delayed),
            "pinvoke": sorted(pinvoke),
            "dynamic_only": sorted(dynamic_only),
        },
        "candidates": {
            "eos_symbol_strings": sorted(string_candidates),
        },
        "missing": {
            # A static import we do not export: the loader fails and the game never starts.
            "loader_fatal": missing(static),
            # Resolved at first call. The game runs until it needs this.
            "optional_delayed": missing(delayed),
            # Declared by managed code, resolved on first managed call.
            "pinvoke_required": missing(pinvoke),
            # Named in the image but resolved through GetProcAddress/dlsym; a null is the game's
            # to handle, and most do not.
            "dynamic_required": missing(dynamic_only),
        },
    }

    # Per-family totals, against both our surface and the real SDK's.
    families = {}
    all_imported = set(static) | set(delayed) | set(pinvoke) | set(dynamic_only)
    for s in sorted(all_imported | ref_symbols):
        fam = families.setdefault(
            family_of(s), {"reference": 0, "ours": 0, "imported": 0, "missing": 0}
        )
        if s in ref_symbols:
            fam["reference"] += 1
        if s in our_exports:
            fam["ours"] += 1
        if s in all_imported:
            fam["imported"] += 1
            if s not in our_exports:
                fam["missing"] += 1
    census["families"] = dict(sorted(families.items()))

    report = {
        "schema_version": 1,
        "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "target": str(target),
        "emulator": {"library": args.our_library, "exports": len(our_exports)},
        "reference_sdk": {k: v for k, v in reference.items() if k != "symbols"},
        "census": census,
        "modules": modules,
    }
    Path(args.out).write_text(json.dumps(report, indent=2))
    if args.portable_census_out:
        portable = portable_import_census(
            modules, target, len(files), scanned, args.our_library, our_exports, reference
        )
        Path(args.portable_census_out).write_text(json.dumps(portable, indent=2) + "\n")

    # A short human summary; the JSON is the artifact.
    fatal = census["missing"]["loader_fatal"]
    print("target            : %s" % target)
    print("modules scanned   : %d/%d (%d touch EOS)" % (
        scanned, len(files), census["modules_touching_eos"]))
    if module_errors:
        print("MODULE ERRORS     : %d (census incomplete)" % len(module_errors))
        for module in module_errors[:12]:
            print("    %s: %s" % (module["path"], module["error"]))
    print("our exports       : %d" % len(our_exports))
    if reference:
        print("reference SDK     : %d exports (%s)" % (reference["exports"], reference["path"]))
    print("imported EOS      : static=%d delayed=%d pinvoke=%d dynamic-only=%d" % (
        len(static), len(delayed), len(pinvoke), len(dynamic_only)))
    print("LOADER-FATAL      : %d" % len(fatal))
    for s in sorted(fatal):
        print("    %s   <- %s" % (s, ", ".join(Path(p).name for p in fatal[s])))
    for label in ("pinvoke_required", "optional_delayed", "dynamic_required"):
        miss = census["missing"][label]
        if miss:
            print("%-18s: %d" % (label, len(miss)))
            for s in sorted(miss)[:12]:
                print("    %s" % s)
    print("wrote %s" % args.out)
    if args.portable_census_out:
        print("wrote %s" % args.portable_census_out)
    return 0 if not fatal and not module_errors else 1


if __name__ == "__main__":
    sys.exit(main())
