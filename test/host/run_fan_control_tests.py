"""Compile and test the firmware fan controller on the host."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    args = parser.parse_args()
    host_dir = Path(__file__).resolve().parent
    thermal_dir = host_dir.parents[1] / "main" / "thermal"

    with tempfile.TemporaryDirectory(prefix="bitaxe-fan-control-") as temp:
        executable = Path(temp) / "fan_control_test.exe"
        subprocess.run([
            args.cc, "-std=c17", "-Wall", "-Wextra", "-Werror",
            "-I", str(thermal_dir),
            str(thermal_dir / "fan_control.c"),
            str(host_dir / "fan_control_test.c"),
            "-lm", "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True, timeout=10)


if __name__ == "__main__":
    main()
