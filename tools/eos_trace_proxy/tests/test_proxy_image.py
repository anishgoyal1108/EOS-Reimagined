#!/usr/bin/env python3
"""Compile-only proxy export check; never loads the DLL."""

from __future__ import annotations

import argparse
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "scripts"))
from pe import PeImage  # noqa: E402


DECLARATION = re.compile(r"EOS_DECLARE_FUNC\s*\([^;]*?\)\s*(EOS_[A-Za-z0-9_]+)\s*\(", re.DOTALL)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--proxy", required=True, type=pathlib.Path)
    parser.add_argument("--headers", required=True, type=pathlib.Path)
    parser.add_argument("--wrapped", required=True, type=pathlib.Path)
    parser.add_argument("--forward-module", required=True)
    args = parser.parse_args()
    expected = set()
    for path in args.headers.glob("*.h"):
        expected.update(DECLARATION.findall(path.read_text(encoding="utf-8")))
    wrapped = {line.strip() for line in args.wrapped.read_text().splitlines()
               if line.strip() and not line.lstrip().startswith("#")}
    image = PeImage(args.proxy)
    exports = {item.name: item for item in image.exports() if item.name}
    assert image.is_64_bit and image.machine == 0x8664
    assert set(exports) == expected, (sorted(expected - set(exports)), sorted(set(exports) - expected))
    assert wrapped <= expected
    for name, item in exports.items():
        assert item.forwarder is None, (name, item.forwarder)
    print(f"validated {len(exports)} locally implemented Windows x64 exports "
          f"({len(wrapped)} detailed wrappers)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
