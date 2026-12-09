"""Behavioral tests for core filesystem scanning, output formats, and edge cases."""

from __future__ import annotations

import os
from pathlib import Path

import pytest

from tests.conftest import FueEnv
from tests.helpers import lstat_totals, parse_csv_rows, write_file, write_sparse_file


def assert_csv_matches_lstat(target: Path, row: dict[str, str], perm_denied: int = 0) -> None:
    expected = lstat_totals(target)
    assert row["canonical_path"] == os.path.realpath(target)
    assert int(row["total_size_bytes"]) == expected.total_size
    assert int(row["total_blocks"]) == expected.total_blocks
    assert int(row["reg_files"]) == expected.reg_files
    assert int(row["directories"]) == expected.directories
    assert int(row["symlinks"]) == expected.symlinks
    assert int(row["other"]) == expected.other
    assert int(row["perm_denied_errors"]) == perm_denied


def test_empty_directory_reports_single_directory_and_exact_stats(fue: FueEnv) -> None:
    res = fue.run(["--no-cache", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    rows = parse_csv_rows(res.stdout)
    assert len(rows) == 1
    assert_csv_matches_lstat(fue.root, rows[0])


def test_single_regular_file_target(fue: FueEnv) -> None:
    target = write_file(fue.root / "solo.bin", 12345)

    res = fue.run(["--no-cache", "--csv", str(target)])
    assert res.returncode == 0, res.stderr
    rows = parse_csv_rows(res.stdout)
    assert len(rows) == 1
    assert_csv_matches_lstat(target, rows[0])


def test_mixed_file_types_including_fifo_and_symlinks(fue: FueEnv) -> None:
    write_file(fue.root / "a.txt", 4096)
    write_file(fue.root / "sub" / "b.txt", 8192)
    (fue.root / "link_to_file").symlink_to(fue.root / "a.txt")
    (fue.root / "dangling_link").symlink_to(fue.root / "nonexistent")
    os.mkfifo(fue.root / "pipe_node")

    res = fue.run(["--no-cache", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    rows = parse_csv_rows(res.stdout)
    assert len(rows) == 1
    assert int(rows[0]["reg_files"]) == 2
    assert int(rows[0]["directories"]) == 2
    assert int(rows[0]["symlinks"]) == 2
    assert int(rows[0]["other"]) == 1
    assert_csv_matches_lstat(fue.root, rows[0])


def test_symlink_loop_is_counted_and_not_followed(fue: FueEnv) -> None:
    nested = fue.root / "a" / "b"
    nested.mkdir(parents=True)
    write_file(nested / "payload.bin", 2048)
    (nested / "loop_to_root").symlink_to(fue.root)
    (nested / "loop_to_parent").symlink_to(fue.root / "a")

    res = fue.run(["--no-cache", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    rows = parse_csv_rows(res.stdout)
    assert len(rows) == 1
    assert int(rows[0]["symlinks"]) == 2
    assert_csv_matches_lstat(fue.root, rows[0])


def test_target_symlink_resolves_to_canonical_path(fue: FueEnv) -> None:
    write_file(fue.root / "data.bin", 1024)
    alias = fue.sandbox / "alias_to_root"
    alias.symlink_to(fue.root)

    res = fue.run(["--no-cache", "--csv", str(alias)])
    assert res.returncode == 0, res.stderr
    rows = parse_csv_rows(res.stdout)
    assert rows[0]["canonical_path"] == os.path.realpath(fue.root)
    assert_csv_matches_lstat(fue.root, rows[0])


def test_sparse_file_distinguishes_apparent_and_allocated_size(fue: FueEnv) -> None:
    sparse = write_sparse_file(fue.root / "sparse.img", 4 * 1024 * 1024)
    st = os.lstat(sparse)
    if st.st_blocks * 512 >= st.st_size:
        pytest.skip("Filesystem does not allocate sparse holes")

    res = fue.run(["--no-cache", "--csv", str(sparse)])
    assert res.returncode == 0, res.stderr
    row = parse_csv_rows(res.stdout)[0]
    apparent = int(row["total_size_bytes"])
    allocated = int(row["total_blocks"]) * 512
    assert apparent == 4 * 1024 * 1024
    assert allocated < apparent


def test_deeply_nested_tree_traverses_iteratively(fue: FueEnv) -> None:
    cur = fue.root
    depth = 30
    for i in range(depth):
        cur = cur / f"d{i}"
    cur.mkdir(parents=True)
    write_file(cur / "leaf.txt", 128)

    res = fue.run(["--no-cache", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    row = parse_csv_rows(res.stdout)[0]
    assert int(row["directories"]) == depth + 1
    assert int(row["reg_files"]) == 1
    assert_csv_matches_lstat(fue.root, row)


def test_special_and_utf8_filenames(fue: FueEnv) -> None:
    write_file(fue.root / "space name.txt", 500)
    write_file(fue.root / "日本語_файл_αβγ.dat", 700)
    write_file(fue.root / "sub dir" / "file-with-dashes.bin", 900)

    res = fue.run(["--no-cache", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert_csv_matches_lstat(fue.root, parse_csv_rows(res.stdout)[0])


def test_human_readable_report_contains_expected_fields(fue: FueEnv) -> None:
    write_file(fue.root / "hello.txt", 2048)

    res = fue.run(["--no-cache", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert "Disk Usage Analysis Report" in res.stdout
    assert f"Canonical Path:           {os.path.realpath(fue.root)}" in res.stdout
    assert "Total Apparent Size:" in res.stdout
    assert "Total Allocated Blocks:" in res.stdout
    assert "Regular Files Count:      1" in res.stdout
    assert "Directories Count:        1" in res.stdout
    assert "Permission Denied Errors: 0" in res.stdout


def test_sync_size_matches_default_mode(fue: FueEnv) -> None:
    write_file(fue.root / "a.bin", 16384)
    write_file(fue.root / "sub" / "b.bin", 4096)

    lazy = fue.run(["--no-cache", "--csv", str(fue.root)])
    synced = fue.run(["--no-cache", "--sync-size", "--csv", str(fue.root)])
    assert lazy.returncode == 0, lazy.stderr
    assert synced.returncode == 0, synced.stderr
    assert lazy.stdout == synced.stdout


def test_progress_flag_keeps_csv_stdout_clean(fue: FueEnv) -> None:
    # Progress updates every 100 entries, so 100 files + root guarantees an update.
    for i in range(100):
        (fue.root / f"f{i:03d}").touch()

    res = fue.run(["--no-cache", "--progress", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    rows = parse_csv_rows(res.stdout)
    assert len(rows) == 1
    assert int(rows[0]["reg_files"]) == 100
    assert "Processed:" in res.stderr


@pytest.mark.parametrize("threads", ["4", "16"])
def test_multithreaded_scans_match_serial_scan(fue: FueEnv, threads: str) -> None:
    for d in range(8):
        for f in range(4):
            write_file(fue.root / f"dir_{d:02d}" / f"file_{f:02d}.bin", 1024 * (f + 1))

    serial = fue.run(["--no-cache", "-j", "1", "--csv", str(fue.root)])
    parallel = fue.run(["--no-cache", "-j", threads, "--csv", str(fue.root)])
    assert serial.returncode == 0, serial.stderr
    assert parallel.returncode == 0, parallel.stderr
    assert parallel.stdout == serial.stdout


def test_large_flat_directory_parallel_statx_matches_serial_and_lstat(fue: FueEnv) -> None:
    # > 256 + 512 entries triggers flat-directory batch dispatching across workers.
    for i in range(900):
        (fue.root / f"item_{i:04d}.txt").touch()
    write_file(fue.root / "big_0.bin", 65536)
    write_file(fue.root / "big_1.bin", 32768)
    (fue.root / "link_0").symlink_to(fue.root / "big_0.bin")
    write_file(fue.root / "nested" / "inside.bin", 16384)

    serial = fue.run(["--no-cache", "-j", "1", "--top", "3", "--csv", str(fue.root)])
    parallel = fue.run(["--no-cache", "-j", "8", "--top", "3", "--csv", str(fue.root)])
    assert serial.returncode == 0, serial.stderr
    assert parallel.returncode == 0, parallel.stderr
    assert parallel.stdout == serial.stdout
    assert_csv_matches_lstat(fue.root, parse_csv_rows(parallel.stdout)[0])


def test_unreadable_subdirectory_counts_permission_denied_and_continues(
    fue: FueEnv, require_non_root: None
) -> None:
    write_file(fue.root / "readable" / "ok.bin", 4096)
    secret = fue.root / "locked"
    write_file(secret / "hidden.bin", 8192)
    fue.chmod_temporarily(secret, 0o000)

    res = fue.run(["--no-cache", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    row = parse_csv_rows(res.stdout)[0]
    # `locked` itself is stat'd as a directory, then opendir() fails with EACCES.
    assert int(row["reg_files"]) == 1
    assert int(row["directories"]) == 3
    assert int(row["perm_denied_errors"]) == 1
