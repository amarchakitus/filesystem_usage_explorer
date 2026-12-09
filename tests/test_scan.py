"""Behavioral tests for core filesystem scanning, output formats, and edge cases."""

from __future__ import annotations

import os
import unittest

from tests.helpers import (
    FueTestCase,
    lstat_totals,
    parse_csv_rows,
    write_file,
    write_sparse_file,
)


class TestCoreScanning(FueTestCase):
    def assert_csv_matches_lstat(self, target, csv_row: dict[str, str], perm_denied: int = 0) -> None:
        expected = lstat_totals(target)
        self.assertEqual(csv_row["canonical_path"], os.path.realpath(target))
        self.assertEqual(int(csv_row["total_size_bytes"]), expected.total_size)
        self.assertEqual(int(csv_row["total_blocks"]), expected.total_blocks)
        self.assertEqual(int(csv_row["reg_files"]), expected.reg_files)
        self.assertEqual(int(csv_row["directories"]), expected.directories)
        self.assertEqual(int(csv_row["symlinks"]), expected.symlinks)
        self.assertEqual(int(csv_row["other"]), expected.other)
        self.assertEqual(int(csv_row["perm_denied_errors"]), perm_denied)

    def test_empty_directory_reports_single_directory_and_exact_stats(self) -> None:
        res = self.run_fue(["--no-cache", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        rows = parse_csv_rows(res.stdout)
        self.assertEqual(len(rows), 1)
        self.assert_csv_matches_lstat(self.root, rows[0])

    def test_single_regular_file_target(self) -> None:
        target = write_file(self.root / "solo.bin", 12345)

        res = self.run_fue(["--no-cache", "--csv", str(target)])
        self.assertEqual(res.returncode, 0, res.stderr)
        rows = parse_csv_rows(res.stdout)
        self.assertEqual(len(rows), 1)
        self.assert_csv_matches_lstat(target, rows[0])

    def test_mixed_file_types_including_fifo_and_symlinks(self) -> None:
        write_file(self.root / "a.txt", 4096)
        write_file(self.root / "sub" / "b.txt", 8192)
        (self.root / "link_to_file").symlink_to(self.root / "a.txt")
        (self.root / "dangling_link").symlink_to(self.root / "nonexistent")
        os.mkfifo(self.root / "pipe_node")

        res = self.run_fue(["--no-cache", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        rows = parse_csv_rows(res.stdout)
        self.assertEqual(len(rows), 1)
        self.assertEqual(int(rows[0]["reg_files"]), 2)
        self.assertEqual(int(rows[0]["directories"]), 2)
        self.assertEqual(int(rows[0]["symlinks"]), 2)
        self.assertEqual(int(rows[0]["other"]), 1)
        self.assert_csv_matches_lstat(self.root, rows[0])

    def test_symlink_loop_is_counted_and_not_followed(self) -> None:
        nested = self.root / "a" / "b"
        nested.mkdir(parents=True)
        write_file(nested / "payload.bin", 2048)
        (nested / "loop_to_root").symlink_to(self.root)
        (nested / "loop_to_parent").symlink_to(self.root / "a")

        res = self.run_fue(["--no-cache", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        rows = parse_csv_rows(res.stdout)
        self.assertEqual(len(rows), 1)
        self.assertEqual(int(rows[0]["symlinks"]), 2)
        self.assert_csv_matches_lstat(self.root, rows[0])

    def test_target_symlink_resolves_to_canonical_path(self) -> None:
        write_file(self.root / "data.bin", 1024)
        alias = self.sandbox / "alias_to_root"
        alias.symlink_to(self.root)

        res = self.run_fue(["--no-cache", "--csv", str(alias)])
        self.assertEqual(res.returncode, 0, res.stderr)
        rows = parse_csv_rows(res.stdout)
        self.assertEqual(rows[0]["canonical_path"], os.path.realpath(self.root))
        self.assert_csv_matches_lstat(self.root, rows[0])

    def test_sparse_file_distinguishes_apparent_and_allocated_size(self) -> None:
        sparse = write_sparse_file(self.root / "sparse.img", 4 * 1024 * 1024)
        st = os.lstat(sparse)
        if st.st_blocks * 512 >= st.st_size:
            self.skipTest("Filesystem does not allocate sparse holes")

        res = self.run_fue(["--no-cache", "--csv", str(sparse)])
        self.assertEqual(res.returncode, 0, res.stderr)
        row = parse_csv_rows(res.stdout)[0]
        apparent = int(row["total_size_bytes"])
        allocated = int(row["total_blocks"]) * 512
        self.assertEqual(apparent, 4 * 1024 * 1024)
        self.assertLess(allocated, apparent)

    def test_deeply_nested_tree_traverses_iteratively(self) -> None:
        cur = self.root
        depth = 30
        for i in range(depth):
            cur = cur / f"d{i}"
        cur.mkdir(parents=True)
        write_file(cur / "leaf.txt", 128)

        res = self.run_fue(["--no-cache", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        row = parse_csv_rows(res.stdout)[0]
        self.assertEqual(int(row["directories"]), depth + 1)
        self.assertEqual(int(row["reg_files"]), 1)
        self.assert_csv_matches_lstat(self.root, row)

    def test_special_and_utf8_filenames(self) -> None:
        write_file(self.root / "space name.txt", 500)
        write_file(self.root / "日本語_файл_αβγ.dat", 700)
        write_file(self.root / "sub dir" / "file-with-dashes.bin", 900)

        res = self.run_fue(["--no-cache", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assert_csv_matches_lstat(self.root, parse_csv_rows(res.stdout)[0])

    def test_human_readable_report_contains_expected_fields(self) -> None:
        write_file(self.root / "hello.txt", 2048)

        res = self.run_fue(["--no-cache", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("Disk Usage Analysis Report", res.stdout)
        self.assertIn(f"Canonical Path:           {os.path.realpath(self.root)}", res.stdout)
        self.assertIn("Total Apparent Size:", res.stdout)
        self.assertIn("Total Allocated Blocks:", res.stdout)
        self.assertIn("Regular Files Count:      1", res.stdout)
        self.assertIn("Directories Count:        1", res.stdout)
        self.assertIn("Permission Denied Errors: 0", res.stdout)

    def test_sync_size_matches_default_mode(self) -> None:
        write_file(self.root / "a.bin", 16384)
        write_file(self.root / "sub" / "b.bin", 4096)

        lazy = self.run_fue(["--no-cache", "--csv", str(self.root)])
        synced = self.run_fue(["--no-cache", "--sync-size", "--csv", str(self.root)])
        self.assertEqual(lazy.returncode, 0, lazy.stderr)
        self.assertEqual(synced.returncode, 0, synced.stderr)
        self.assertEqual(lazy.stdout, synced.stdout)

    def test_progress_flag_keeps_csv_stdout_clean(self) -> None:
        # Progress updates every 100 entries, so 100 files + root guarantees an update.
        for i in range(100):
            (self.root / f"f{i:03d}").touch()

        res = self.run_fue(["--no-cache", "--progress", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        rows = parse_csv_rows(res.stdout)
        self.assertEqual(len(rows), 1)
        self.assertEqual(int(rows[0]["reg_files"]), 100)
        self.assertIn("Processed:", res.stderr)

    def test_multithreaded_scans_match_serial_scan(self) -> None:
        for d in range(8):
            for f in range(4):
                write_file(self.root / f"dir_{d:02d}" / f"file_{f:02d}.bin", 1024 * (f + 1))

        serial = self.run_fue(["--no-cache", "-j", "1", "--csv", str(self.root)])
        self.assertEqual(serial.returncode, 0, serial.stderr)
        for threads in ("4", "16"):
            with self.subTest(threads=threads):
                parallel = self.run_fue(["--no-cache", "-j", threads, "--csv", str(self.root)])
                self.assertEqual(parallel.returncode, 0, parallel.stderr)
                self.assertEqual(parallel.stdout, serial.stdout)

    @unittest.skipIf(os.geteuid() == 0, "Root bypasses chmod 000 permission checks")
    def test_unreadable_subdirectory_counts_permission_denied_and_continues(self) -> None:
        write_file(self.root / "readable" / "ok.bin", 4096)
        secret = self.root / "locked"
        write_file(secret / "hidden.bin", 8192)
        self.chmod_temporarily(secret, 0o000)

        res = self.run_fue(["--no-cache", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        row = parse_csv_rows(res.stdout)[0]
        # `locked` itself is stat'd as a directory, then opendir() fails with EACCES.
        self.assertEqual(int(row["reg_files"]), 1)
        self.assertEqual(int(row["directories"]), 3)
        self.assertEqual(int(row["perm_denied_errors"]), 1)


if __name__ == "__main__":
    unittest.main()
