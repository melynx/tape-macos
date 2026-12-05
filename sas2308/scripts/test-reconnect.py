#!/usr/bin/env python3
"""Exercise the installed SAS2308 driver using the public tape CLI."""
import argparse
import hashlib
import re
import subprocess
from pathlib import Path

TAPE = Path(__file__).resolve().parents[1] / "build" / "sas-tape"


def run(*args):
    return subprocess.run([TAPE, *args], check=True, stdout=subprocess.PIPE).stdout


def compare_record(object_number, expected):
    run("seek", str(object_number))
    actual = run("read-record")
    if actual != expected:
        raise SystemExit(f"Readback mismatch at logical object {object_number}")
    print(f"Verified {len(actual)} bytes at logical object {object_number}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--object", type=int, help="existing logical object in the current partition")
    mode.add_argument("--append", action="store_true", help="append one record to scratch media")
    parser.add_argument("reference", type=Path, help="file containing the expected record")
    args = parser.parse_args()
    expected = args.reference.read_bytes()
    if not 0 < len(expected) <= 8 << 20:
        parser.error("reference must contain one nonempty record of at most 8 MiB")
    if args.object is not None and not 0 <= args.object < 2**64:
        parser.error("object must be an unsigned 64-bit number")

    run("status")
    object_number = args.object
    if args.append:
        result = run("append-record", args.reference)
        match = re.fullmatch(rb"Verified (\d+) bytes against the input file at logical object (\d+)\n", result)
        if not match or int(match[1]) != len(expected):
            raise SystemExit(f"Could not identify appended record from {result!r}")
        object_number = int(match[2])
    compare_record(object_number, expected)
    run("safe-disconnect")
    try:
        offline = subprocess.run([TAPE, "status"], capture_output=True)
        if offline.returncode != 1 or b"SCSI error=0x0 service=1 status=0x05 " not in offline.stderr:
            raise SystemExit(f"Expected an offline SCSI delivery failure, got {offline!r}")
    finally:
        run("reconnect")
    run("status")
    compare_record(object_number, expected)
    print(f"Software cycle passed; SHA-256 {hashlib.sha256(expected).hexdigest()}")


if __name__ == "__main__":
    main()
