#!/usr/bin/env python3

"""Integration test for retargeted symlinks in compiler dependencies."""

import os
from pathlib import Path
import subprocess
import time

import pytest

NINJA_PATH = Path("./ninja").resolve()


@pytest.mark.skipif(os.name == "nt", reason="requires Unix symlink timestamps")
def test_retarget_depfile_symlink(tmp_path):
    def run(*args):
        return subprocess.run(
            args, cwd=tmp_path, check=True, capture_output=True, text=True
        ).stdout

    (tmp_path / "inc").mkdir()
    (tmp_path / "ext").mkdir()
    (tmp_path / "ext/a.h").write_text("#define VAL 11\n")
    second_header = tmp_path / "ext/b.h"
    second_header.write_text("#define VAL 99999\n")
    os.utime(second_header, (1_000_000_000, 1_000_000_000))
    link = tmp_path / "inc/val.h"
    link.symlink_to("../ext/a.h")
    (tmp_path / "main.c").write_text(
        '#include <stdio.h>\n#include "val.h"\n'
        'int main(void) { printf("%d\\n", VAL); return 0; }\n'
    )
    (tmp_path / "build.ninja").write_text(
        """\
rule cc
  command = cc -MMD -MF $out.d -Iinc -c $in -o $out
  depfile = $out.d
  deps = gcc
rule link
  command = cc $in -o $out
build main.o: cc main.c
build app: link main.o
"""
    )

    run(NINJA_PATH)
    assert run("./app") == "11\n"
    assert "inc/val.h" in run(NINJA_PATH, "-t", "deps", "main.o")
    object_mtime = (tmp_path / "main.o").stat().st_mtime_ns

    time.sleep(1.1)
    link.unlink()
    link.symlink_to("../ext/b.h")
    assert link.stat().st_mtime_ns < object_mtime < link.lstat().st_mtime_ns

    run(NINJA_PATH)
    assert run("./app") == "99999\n"
    assert run(NINJA_PATH).strip() == "ninja: no work to do."
