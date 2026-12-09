"""Behavioral tests for `--count-only` mode."""

from __future__ import annotations

import os

from tests.conftest import FueEnv
from tests.helpers import parse_csv_rows, write_file


def test_count_only_matches_full_scan_counts_with_empty_csv_size_columns(fue: FueEnv) -> None:
    write_file(fue.root / "a.bin", 16384)
    write_file(fue.root / "sub" / "b.bin", 32768)
    (fue.root / "link").symlink_to(fue.root / "a.bin")
    os.mkfifo(fue.root / "fifo")

    full = parse_csv_rows(fue.run(["--no-cache", "--csv", str(fue.root)]).stdout)[0]
    res = fue.run(["--count-only", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    counts = parse_csv_rows(res.stdout)[0]

    assert counts["canonical_path"] == full["canonical_path"]
    assert counts["total_size_bytes"] == ""
    assert counts["total_blocks"] == ""
    for col in ("reg_files", "directories", "symlinks", "other", "perm_denied_errors"):
        assert counts[col] == full[col], f"mismatch on column {col}"


def test_count_only_human_report_omits_sizes_and_prints_total_entries(fue: FueEnv) -> None:
    write_file(fue.root / "one.txt", 4096)
    write_file(fue.root / "two.txt", 4096)
    (fue.root / "sym").symlink_to(fue.root / "one.txt")

    res = fue.run(["--count-only", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert "not measured (--count-only)" in res.stdout
    # 1 root dir + 2 regular files + 1 symlink = 4 total entries
    assert "Total Entries:            4" in res.stdout
    assert "Total Apparent Size:" not in res.stdout


def test_count_only_depth_sorts_by_entry_count_not_size(fue: FueEnv) -> None:
    # `many_tiny` has 15 tiny files vs `one_large` with 1 large file.
    for i in range(15):
        write_file(fue.root / "many_tiny" / f"f{i:02d}", 1)
    write_file(fue.root / "one_large" / "huge.bin", 262144)

    res = fue.run(["--count-only", "--depth", "1", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    rows = parse_csv_rows(res.stdout)

    root_real = os.path.realpath(fue.root)
    assert [r["path"] for r in rows] == [
        root_real,
        f"{root_real}/many_tiny",
        f"{root_real}/one_large",
    ]
    for row in rows:
        assert row["total_size_bytes"] == ""
        assert row["total_blocks"] == ""


def test_count_only_depth_human_table_shows_entries_column(fue: FueEnv) -> None:
    write_file(fue.root / "folder" / "x.txt", 64)

    res = fue.run(["--count-only", "--depth", "1", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert "Entries" in res.stdout
    assert "Allocated" not in res.stdout
    assert "  folder/" in res.stdout


def test_count_only_neither_reads_nor_writes_cache(fue: FueEnv) -> None:
    write_file(fue.root / "first.bin", 4096)

    # Running --count-only alone creates no cache file.
    res1 = fue.run(["--count-only", str(fue.root)])
    assert res1.returncode == 0, res1.stderr
    assert list(fue.cache_dir.glob("fue_cache_*.bin")) == []

    # Populate a real cache, add a file, and verify --count-only ignores and preserves it.
    assert fue.run([str(fue.root)]).returncode == 0
    cache_files = list(fue.cache_dir.glob("fue_cache_*.bin"))
    assert len(cache_files) == 1
    before_bytes = cache_files[0].read_bytes()

    write_file(fue.root / "second.bin", 4096)
    res2 = fue.run(["--count-only", "--csv", str(fue.root)])
    assert res2.returncode == 0, res2.stderr
    assert res2.stderr == ""
    assert int(parse_csv_rows(res2.stdout)[0]["reg_files"]) == 2
    assert cache_files[0].read_bytes() == before_bytes
