#!/usr/bin/env python3
"""Print a PE image's exports as deterministic JSON or text."""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

from pe import PeError, PeImage


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("image", type=pathlib.Path)
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()
    try:
        image = PeImage(args.image)
        exports = sorted(image.exports(), key=lambda item: item.ordinal)
    except (OSError, PeError) as error:
        print(error, file=sys.stderr)
        return 2
    if args.json:
        print(json.dumps({
            "image": str(args.image),
            "machine": f"0x{image.machine:04x}",
            "is_64_bit": image.is_64_bit,
            "exports": [
                {"name": item.name, "ordinal": item.ordinal, "forwarder": item.forwarder}
                for item in exports
            ],
        }, indent=2))
    else:
        for item in exports:
            print(f"{item.ordinal}\t{item.name or '<NONAME>'}\t{item.forwarder or ''}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

