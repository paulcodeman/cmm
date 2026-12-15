"""Run: python tests/autojump_scratch.py ./c--64"""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    compiler = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="cmm-aj-test-") as dirname:
        root = Path(dirname)
        scratch = root / "temp с пробелом"
        scratch.mkdir()
        (root / "c--.ini").write_text("J0\n", encoding="ascii")
        source = "one source.c"
        header = "#define MEMSIZE 4096\n#jumptomain NONE\ndword a, b;\nvoid main() {\n"
        body = "if (a) {\n" + "b++;\n" * 85 + "}\n$ret\n}\n"
        (root / source).write_text(header + body, encoding="ascii")
        sentinels = {root / ("one source" + suffix): ("marker" + suffix).encode()
                     for suffix in (".ajp", ".ajp.out", ".ajp.rc")}
        for path, data in sentinels.items():
            path.write_bytes(data)
        env = dict(os.environ, TMPDIR=str(scratch), TEMP=str(scratch), TMP=str(scratch))

        def compile_one(output, flags, active_env=env, input_name=source):
            return subprocess.run(
                [str(compiler), input_name, "-W-", "-B32", "-ONAME=" + output, *flags],
                cwd=root, env=active_env, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT, timeout=30,
            )

        def expect_ok(result):
            assert result.returncode == 0, result.stdout
            assert b"Errors: 0" in result.stdout, result.stdout

        expect_ok(compile_one("expected.bin", ["-AJ"]))
        expected = (root / "expected.bin").read_bytes()
        # The oversized explicit short IF must succeed only with relaxation.
        (root / "long-if.c").write_text(header + body.replace("if (", "IF (", 1), encoding="ascii")
        short_only = compile_one("short-only.bin", [], input_name="long-if.c")
        assert short_only.returncode != 0 and b"jump distance too large" in short_only.stdout
        expect_ok(compile_one("short-relaxed.bin", ["-AJ"], input_name="long-if.c"))
        with ThreadPoolExecutor(max_workers=8) as pool:
            jobs = list(pool.map(lambda i: compile_one(f"output {i}.bin", ["-AJ"]), range(24)))
        for i, result in enumerate(jobs):
            expect_ok(result)
            assert (root / f"output {i}.bin").read_bytes() == expected
        for path, data in sentinels.items():
            assert path.read_bytes() == data, path
        assert not list(scratch.iterdir()), "owned scratch directories were not removed"

        # Ensure a real parser failure stays a failure and still cleans up.
        (root / "broken.c").write_text("void main() {\n", encoding="ascii")
        failed = compile_one("unexpected.bin", ["-AJ"], input_name="broken.c")
        assert failed.returncode != 0, failed.stdout
        assert not (root / "unexpected.bin").exists()
        assert not list(scratch.iterdir()), "failed compilation left scratch behind"

        if os.name == "posix":
            # A file is not a usable temporary directory, even when running as root.
            denied = root / "not-a-directory"
            denied.write_bytes(b"leave this alone")
            badenv = dict(env, TMPDIR=str(denied))
            expect_ok(compile_one("plain.bin", []))
            fallback = compile_one("fallback.bin", ["-AJ"], badenv)
            expect_ok(fallback)
            assert b"could not create a private temporary directory" in fallback.stdout
            assert (root / "fallback.bin").read_bytes() == (root / "plain.bin").read_bytes()
            assert denied.read_bytes() == b"leave this alone"
        print("PASS: sentinels, 24 concurrent builds, failure cleanup, and POSIX fallback")


if __name__ == "__main__":
    main()
