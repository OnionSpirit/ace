#!/usr/bin/env python3
import subprocess
import sys


def main():
    if len(sys.argv) < 2:
        print(f"usage: {sys.argv[0]} EXECUTABLE [EXPECTED_EXIT [ARG ...]]", file=sys.stderr)
        return 2

    expected = int(sys.argv[2]) if len(sys.argv) > 2 else 126
    result = subprocess.run(
        [sys.argv[1], *sys.argv[3:]],
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != expected:
        print(
            f"expected exit {expected}, got {result.returncode}\n"
            f"stdout:\n{result.stdout}\n"
            f"stderr:\n{result.stderr}",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
