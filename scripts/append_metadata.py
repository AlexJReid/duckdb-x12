#!/usr/bin/env python3
"""Turn a shared library into a loadable DuckDB extension by appending the metadata footer.

DuckDB reads the last 512 bytes of the file: eight 32-byte fields, last field first, then a
256-byte signature (zero for an unsigned build). The 22 bytes before them make the footer a
WebAssembly custom section, as the official tooling writes it.
"""

import argparse
import os
import shutil


def field(value: str) -> bytes:
    data = value.encode("ascii")
    if len(data) > 32:
        raise SystemExit(f"metadata field too long: {value!r}")
    return data.ljust(32, b"\0")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("library")
    parser.add_argument("output")
    parser.add_argument("--platform", required=True, help="such as osx_arm64 or linux_amd64")
    parser.add_argument("--api-version", required=True, help="C API version, such as v1.5.6")
    parser.add_argument("--extension-version", required=True)
    args = parser.parse_args()

    tmp = f"{args.output}.tmp"
    shutil.copyfile(args.library, tmp)
    with open(tmp, "ab") as out:
        out.write(b"\x00\x93\x04\x10duckdb_signature\x80\x04")
        out.write(field("") * 3)
        out.write(field("C_STRUCT"))
        out.write(field(args.extension_version))
        out.write(field(args.api_version))
        out.write(field(args.platform))
        out.write(field("4"))  # Metadata format version.
        out.write(b"\0" * 256)
    os.replace(tmp, args.output)


if __name__ == "__main__":
    main()
