"""Verify the Windows x64 M7 build against the published DLL (Python 3)."""

import argparse
import hashlib
from pathlib import Path
import re
import struct


EXPECTED_SHA256 = "d277548734827bebe7f827fe2e9642e1f2dd5183c8bab924a947edd1bd14d729"
ORIGINAL_LINK_TIME = 0x6B108763
STUB_OWNER = re.compile(rb"(\.\?AVstub_owner@\?A0x)([0-9a-fA-F]{8})(@eosr@@\x00)")


def verified_image(path):
    image = bytearray(path.read_bytes())
    raw_hash = hashlib.sha256(image).hexdigest()
    print("Compiler/linker output SHA-256:", raw_hash)
    if raw_hash == EXPECTED_SHA256:
        return image

    # These positions describe this particular Release image. Refuse a different layout.
    if (len(image) != 1121280 or image[:2] != b"MZ"
            or struct.unpack_from("<I", image, 0x3C)[0] != 0xF8
            or image[0xF8:0xFE] != b"PE\x00\x00\x64\x86"
            or struct.unpack_from("<II", image, 0xEC1CC) != (13, 0x3C8)):
        raise ValueError("Unexpected PE layout. Check the source, toolchain and Release configuration.")

    coff_time = 0x100
    debug_time = 0xEC1C4
    if image[coff_time:coff_time + 4] != image[debug_time:debug_time + 4]:
        raise ValueError("Expected the COFF and debug-directory timestamps to agree.")
    for offset in (coff_time, debug_time):
        struct.pack_into("<I", image, offset, ORIGINAL_LINK_TIME)

    matches = list(STUB_OWNER.finditer(image))
    if len(matches) != 1 or matches[0].start(2) != 0x10833B:
        raise ValueError("Expected one M7 stub_owner RTTI name at the recorded location.")
    start, end = matches[0].span(2)
    image[start:end] = b"9845332e"

    digest = hashlib.sha256(image).hexdigest()
    if digest != EXPECTED_SHA256:
        raise ValueError("Other bytes differ from the published DLL. Normalized SHA-256: " + digest)
    return image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dll", type=Path, help="raw DLL from the Release build")
    parser.add_argument("--write-exact", type=Path, metavar="PATH",
                        help="also write the verified, byte-identical image to a new file")
    args = parser.parse_args()
    try:
        image = verified_image(args.dll)
        print("Verified published DLL SHA-256:", EXPECTED_SHA256)
        if args.write_exact:
            if args.write_exact.exists():
                if args.write_exact.read_bytes() != image:
                    raise ValueError("The requested output file already exists with different bytes.")
            else:
                with args.write_exact.open("xb") as stream:
                    stream.write(image)
            print("Verified file:", args.write_exact)
    except (OSError, ValueError) as error:
        parser.exit(1, str(error) + "\n")


if __name__ == "__main__":
    main()
