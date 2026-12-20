"""Run two deployments of the exact same Open-VINC reader and check Host cleanup."""

from hashlib import sha256
from pathlib import Path
import subprocess
import sys
import time


def verify(program, plugin):
    script = Path(__file__).with_name("exercise.tcl").resolve()
    reader = program.parent / "modules" / "native" / "LinkReader" / plugin
    digest = sha256(reader.read_bytes()).hexdigest()
    for mode in ("local", "link"):
        if sha256(reader.read_bytes()).hexdigest() != digest:
            raise RuntimeError("Reader binary changed between deployments")
        print(f"{mode} reader SHA-256 {digest}", flush=True)
        started = time.monotonic()
        result = subprocess.run(
            [program, "--shell-port", "0", "-S", script, mode],
            cwd=program.parent, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, timeout=40, encoding="utf-8", errors="replace",
        )
        print(result.stdout, flush=True)
        print(f"{mode} elapsed {time.monotonic() - started:.3f} s")
        if result.returncode or f"PASS {mode}" not in result.stdout:
            raise RuntimeError(f"{mode} failed with exit status {result.returncode}")
        if "All module processes exited" not in result.stdout:
            raise RuntimeError("No confirmation of App cleanup")


if __name__ == "__main__":
    verify(Path(sys.argv[1]).resolve(), sys.argv[2])
