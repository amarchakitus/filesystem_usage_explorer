"""Behavioral tests for largest-files reporting (`--top N`)."""

from __future__ import annotations

import os

import pytest

from tests.conftest import FueEnv
from tests.helpers import split_csv_sections, write_file


def test_top_lists_n_largest_regular_files_by_allocated_size(fue: FueEnv) -> None:
    write_file(fue.root / "tiny.bin", 1024)
    p_med = write_file(fue.root / "a" / "med.bin", 32768)
    p_big = write_file(fue.root / "b" / "big.bin", 131072)
    p_huge = write_file(fue.root / "c" / "huge.bin", 262144)
    # Symlink pointing to the huge file must NOT appear in --top.
    (fue.root / "huge_symlink").symlink_to(p_huge)

    res = fue.run(["--top", "3", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    totals, top_rows = split_csv_sections(res.stdout)

    assert len(totals) == 1
    assert [r["file_path"] for r in top_rows] == [
        os.path.realpath(p_huge),
        os.path.realpath(p_big),
        os.path.realpath(p_med),
    ]
    assert int(top_rows[0]["total_size_bytes"]) == 262144
    assert int(top_rows[0]["total_blocks"]) == os.lstat(p_huge).st_blocks


@pytest.mark.parametrize("threads", ["1", "8"])
def test_top_tie_breaks_deterministically_by_path(fue: FueEnv, threads: str) -> None:
    paths = [
        write_file(fue.root / "z_dir" / "equal.bin", 32768),
        write_file(fue.root / "a_dir" / "equal.bin", 32768),
        write_file(fue.root / "m_dir" / "equal.bin", 32768),
        write_file(fue.root / "b_dir" / "equal.bin", 32768),
    ]
    expected_top_2 = sorted(os.path.realpath(p) for p in paths)[:2]

    res = fue.run(["-j", threads, "--top", "2", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    _, top_rows = split_csv_sections(res.stdout)
    assert [r["file_path"] for r in top_rows] == expected_top_2


def test_top_larger_than_file_count_returns_only_existing_regular_files(fue: FueEnv) -> None:
    p1 = write_file(fue.root / "one.bin", 8192)
    (fue.root / "empty_subdir").mkdir()

    res = fue.run(["--top", "10", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    _, top_rows = split_csv_sections(res.stdout)
    assert [r["file_path"] for r in top_rows] == [os.path.realpath(p1)]


def test_top_zero_disables_largest_files_section(fue: FueEnv) -> None:
    write_file(fue.root / "data.bin", 16384)

    text_res = fue.run(["--no-cache", "--top", "0", str(fue.root)])
    assert text_res.returncode == 0, text_res.stderr
    assert "Largest " not in text_res.stdout

    csv_res = fue.run(["--no-cache", "--top", "0", "--csv", str(fue.root)])
    assert csv_res.returncode == 0, csv_res.stderr
    assert "file_path,total_size_bytes,total_blocks" not in csv_res.stdout


def test_top_combines_with_depth_in_text_and_csv(fue: FueEnv) -> None:
    p_big = write_file(fue.root / "dir_a" / "big.bin", 65536)
    write_file(fue.root / "dir_b" / "small.bin", 4096)

    text_res = fue.run(["--depth", "1", "--top", "1", str(fue.root)])
    assert text_res.returncode == 0, text_res.stderr
    assert "dir_a/" in text_res.stdout
    assert "Largest 1 files (by allocated size):" in text_res.stdout
    assert os.path.realpath(p_big) in text_res.stdout

    csv_res = fue.run(["--depth", "1", "--top", "1", "--csv", str(fue.root)])
    assert csv_res.returncode == 0, csv_res.stderr
    breakdown, top_rows = split_csv_sections(csv_res.stdout)
    assert len(breakdown) == 3  # root + dir_a + dir_b
    assert [r["file_path"] for r in top_rows] == [os.path.realpath(p_big)]
