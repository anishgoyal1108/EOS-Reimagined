#!/usr/bin/env python3
"""Inventory normal and delay-loaded imports without executing an image."""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

from pe import PeError, PeImage


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("image", type=pathlib.Path)
    parser.add_argument("--dll", help="case-insensitive DLL-name filter")
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--output", type=pathlib.Path,
                        help="write UTF-8 output directly (avoids PowerShell redirection encoding)")
    args = parser.parse_args()
    try:
        image = PeImage(args.image)
        imports = image.imports()
    except (OSError, PeError) as error:
        print(error, file=sys.stderr)
        return 2
    if args.dll:
        imports = [item for item in imports if item.dll.casefold() == args.dll.casefold()]
    imports.sort(key=lambda item: (item.dll.casefold(), item.name or "", item.ordinal or 0, item.delayed))
    payload = {
        "format": "portable_executable",
        "image": str(args.image),
        "machine": f"0x{image.machine:04x}",
        "is_64_bit": image.is_64_bit,
        "imports": [
            {"dll": item.dll, "name": item.name, "ordinal": item.ordinal,
             "native_symbol": item.name if item.name is not None else f"#{item.ordinal}",
             "import_kind": "name" if item.name is not None else "ordinal",
             "delayed": item.delayed}
            for item in imports
        ],
    }
    if args.json:
        rendered = json.dumps(payload, indent=2) + "\n"
    else:
        rendered = "".join(
            f"{item.dll}\t{item.name or f'#{item.ordinal}'}\t"
            f"{'delay' if item.delayed else 'normal'}\n"
            for item in imports
        )
    try:
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(rendered, encoding="utf-8", newline="\n")
        else:
            print(rendered, end="")
    except OSError as error:
        print(error, file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
