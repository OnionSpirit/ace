"""Compile the bounded deferred-parameter contract, including diagnostic failures."""

import pathlib
import subprocess
import sys


def main():
    root = pathlib.Path(sys.argv[1])
    compiler = sys.argv[2:]
    includes = [root / "include", root / "subprojects/nukes/include"]
    includes += [root / "subprojects/nukes/include/nukes" / directory
                 for directory in ("details", "bounded", "dynamic")]
    command = compiler + ["-std=c++23", "-fsyntax-only"]
    command += ["-I" + str(path) for path in includes]
    command += [str(root / "tests/kernel_storage_contract.cpp")]
    cases = {
        None: None,
        "ACE_KERNEL_STORAGE_OVERSIZED": "kernel deferred parameter tuple exceeds",
        "ACE_KERNEL_STORAGE_OVERALIGNED": "kernel deferred parameter tuple alignment exceeds",
        "ACE_KERNEL_STORAGE_THROWING": "kernel deferred parameter tuple construction must be noexcept",
    }
    for macro, diagnostic in cases.items():
        result = subprocess.run(command + (["-D" + macro] if macro else []),
                                text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=60)
        if diagnostic is None:
            valid = result.returncode == 0
        else:
            valid = result.returncode != 0 and diagnostic in result.stdout
        if not valid:
            print(f"Unexpected compile result for {macro or 'supported wrappers'}:")
            print(result.stdout)
            return 1
        print(f"PASS: {macro or 'supported wrappers'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
