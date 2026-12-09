"""Behavioral tests for per-directory breakdown (`-d` / `--depth`)."""

from __future__ import annotations

import os
from pathlib import Path

from tests.conftest import FueEnv
from tests.helpers import lstat_totals, parse_csv_rows, write_file


def test_depth_1_rolls_up_deeper_subtrees_and_sorts_largest_first(fue: FueEnv) -> None:
    # `big` has its weight nested at depth 3; `small` is at depth 1.
    write_file(fue.root / "small" / "a.bin", 4096)
    write_file(fue.root / "big" / "nested" / "deep" / "b.bin", 131072)
    write_file(fue.root / "medium" / "c.bin", 32768)

    res = fue.run(["--depth", "1", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    rows = parse_csv_rows(res.stdout)

    root_real = os.path.realpath(fue.root)
    assert [(int(r["depth"]), r["path"]) for r in rows] == [
        (0, root_real),
        (1, f"{root_real}/big"),
        (1, f"{root_real}/medium"),
        (1, f"{root_real}/small"),
    ]

    for row in rows:
        expected = lstat_totals(Path(row["path"]))
        assert int(row["total_size_bytes"]) == expected.total_size
        assert int(row["total_blocks"]) == expected.total_blocks
        assert int(row["reg_files"]) == expected.reg_files
        assert int(row["directories"]) == expected.directories


def test_depth_2_prints_children_in_depth_first_order(fue: FueEnv) -> None:
    write_file(fue.root / "alpha" / "small_sub" / "f.bin", 4096)
    write_file(fue.root / "alpha" / "big_sub" / "f.bin", 65536)
    write_file(fue.root / "beta" / "only_sub" / "too_deep" / "f.bin", 16384)

    res = fue.run(["-d", "2", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    rows = parse_csv_rows(res.stdout)

    root_real = os.path.realpath(fue.root)
    assert [(int(r["depth"]), r["path"]) for r in rows] == [
        (0, root_real),
        (1, f"{root_real}/alpha"),
        (2, f"{root_real}/alpha/big_sub"),
        (2, f"{root_real}/alpha/small_sub"),
        (1, f"{root_real}/beta"),
        (2, f"{root_real}/beta/only_sub"),
    ]


def test_equal_size_siblings_break_ties_alphabetically(fue: FueEnv) -> None:
    for name in ("zebra", "apple", "mango"):
        write_file(fue.root / name / "same.bin", 16384)

    res = fue.run(["--depth", "1", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    rows = parse_csv_rows(res.stdout)
    names = [os.path.basename(r["path"]) for r in rows[1:]]
    assert names == ["apple", "mango", "zebra"]


def test_human_readable_breakdown_indents_subdirs_with_trailing_slash(fue: FueEnv) -> None:
    write_file(fue.root / "parent_dir" / "child_dir" / "data.bin", 8192)

    res = fue.run(["--depth", "2", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert "Allocated" in res.stdout
    assert "  parent_dir/" in res.stdout
    assert "    child_dir/" in res.stdout
    assert "totals that include them are undercounts" not in res.stdout


def test_human_readable_breakdown_shows_denied_footnote_when_errors_occur(
    fue: FueEnv, require_non_root: None
) -> None:
    locked = fue.root / "restricted"
    write_file(locked / "secret.bin", 4096)
    fue.chmod_temporarily(locked, 0o000)

    res = fue.run(["--depth", "1", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert "restricted/" in res.stdout
    assert "totals that include them are undercounts" in res.stdout


def test_multithreaded_depth_breakdown_is_deterministic(fue: FueEnv) -> None:
    for i in range(6):
        for j in range(4):
            write_file(fue.root / f"d{i}" / f"s{j}" / "f.bin", 4096 * ((i + j) % 3 + 1))

    serial = fue.run(["-j", "1", "--depth", "2", "--csv", str(fue.root)])
    parallel = fue.run(["-j", "8", "--depth", "2", "--csv", str(fue.root)])
    assert serial.returncode == 0, serial.stderr
    assert parallel.returncode == 0, parallel.stderr
    assert parallel.stdout == serial.stdout
