"""Compile the regression programs and run their MIPS in the course simulator."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile


def compile_source(compiler, workdir, source, *options):
    (workdir / "testfile.txt").write_bytes(source.read_bytes())
    result = subprocess.run([compiler, *options], cwd=workdir, stdin=subprocess.DEVNULL,
                            capture_output=True, timeout=20)
    assert result.returncode == 0, (source.name, result.stderr)
    return (workdir / "error.txt").read_bytes().replace(b"\r\n", b"\n")


def run_mars(jar, workdir, input_data):
    result = subprocess.run(
        ["java", "-jar", jar, "--no-copyright", "--messages-to-stderr",
         "--warnings-are-errors", "--assemble-error-exit-code=2",
         "--simulate-error-exit-code=3", "--max-steps=1000000",
         "--instruction-statistics=stats.json", "mips.txt"],
        cwd=workdir, input=input_data, capture_output=True, timeout=20,
    )
    assert result.returncode == 0, result.stderr.decode(errors="replace")
    stats = json.loads((workdir / "stats.json").read_bytes())
    return result.stdout.replace(b"\r\n", b"\n"), stats["totalInstructionCount"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--mars", type=Path, required=True)
    args = parser.parse_args()
    compiler, jar = args.compiler.resolve(), args.mars.resolve()
    folder = Path(__file__).resolve().parent
    cases = sorted((folder.parent / "codegen").glob("*.sy")) + sorted(folder.glob("*.sy"))
    with tempfile.TemporaryDirectory(prefix="compiler-mips-") as directory:
        workdir = Path(directory)
        assembly = workdir / "mips.txt"
        for case in cases:
            infile = case.with_suffix(".in")
            input_data = infile.read_bytes() if infile.exists() else b""
            expected = case.with_suffix(".out").read_bytes().replace(b"\r\n", b"\n")
            counts = []
            flags = ["--bitwise"] if case.name.endswith(".bitwise.sy") else []
            for options in [("--no-opt",), ()]:
                errors = compile_source(compiler, workdir, case, *options, *flags)
                assert not errors and assembly.stat().st_size > 0, (case.name, options, errors)
                actual, count = run_mars(jar, workdir, input_data)
                assert actual == expected, (case.name, options, expected, actual)
                counts.append(count)
            if case.stem == "local-registers":
                assert counts[1] < counts[0], (case.name, counts)
            print(f"PASS {case.stem}: {counts[0]} -> {counts[1]} instructions")

        malformed = folder.parent / "parser-combined-errors.sy"
        errors = compile_source(compiler, workdir, malformed)
        assert errors and assembly.read_bytes() == b"", (malformed.name, errors)
        print(f"PASS {len(cases)} MARS cases in both modes + stale-output check")


if __name__ == "__main__":
    main()
