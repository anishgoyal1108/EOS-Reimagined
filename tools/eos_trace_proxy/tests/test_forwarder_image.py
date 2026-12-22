#!/usr/bin/env python3
"""Static smoke test for the native PE forwarder syntax used by fallback exports."""

from __future__ import annotations

import argparse
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "scripts"))
from pe import PeImage  # noqa: E402


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--image", required=True, type=pathlib.Path)
    args = parser.parse_args()
    image = PeImage(args.image)
    exports = {(item.name, item.ordinal): item for item in image.exports()}
    assert image.is_64_bit and image.machine == 0x8664
    matches = [item for (name, _ordinal), item in exports.items() if name == "TestForward"]
    assert len(matches) == 1 and matches[0].forwarder == "EOSSDKOriginal.FooBar"
    ordinal = exports.get((None, 2))
    assert ordinal is not None and ordinal.forwarder == "EOSSDKOriginal.#7"
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
