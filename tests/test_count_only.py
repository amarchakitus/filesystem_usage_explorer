"""Behavioral tests for `--count-only` mode."""

from __future__ import annotations

import os
import unittest

from tests.helpers import FueTestCase, parse_csv_rows, write_file


class TestCountOnlyMode(FueTestCase):
    def test_count_only_matches_full_scan_counts_with_empty_csv_size_columns(self) -> None:
        write_file(self.root / "a.bin", 16384)
        write_file(self.root / "sub" / "b.bin", 32768)
        (self.root / "link").symlink_to(self.root / "a.bin")
        os.mkfifo(self.root / "fifo")

        full = parse_csv_rows(self.run_fue(["--no-cache", "--csv", str(self.root)]).stdout)[0]
        res = self.run_fue(["--count-only", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        counts = parse_csv_rows(res.stdout)[0]

        self.assertEqual(counts["canonical_path"], full["canonical_path"])
        self.assertEqual(counts["total_size_bytes"], "")
        self.assertEqual(counts["total_blocks"], "")
        for col in ("reg_files", "directories", "symlinks", "other", "perm_denied_errors"):
            self.assertEqual(counts[col], full[col], f"mismatch on column {col}")

    def test_count_only_human_report_omits_sizes_and_prints_total_entries(self) -> None:
        write_file(self.root / "one.txt", 4096)
        write_file(self.root / "two.txt", 4096)
        (self.root / "sym").symlink_to(self.root / "one.txt")

        res = self.run_fue(["--count-only", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("not measured (--count-only)", res.stdout)
        # 1 root dir + 2 regular files + 1 symlink = 4 total entries
        self.assertIn("Total Entries:            4", res.stdout)
        self.assertNotIn("Total Apparent Size:", res.stdout)

    def test_count_only_depth_sorts_by_entry_count_not_size(self) -> None:
        # `many_tiny` has 15 tiny files (few bytes) vs `one_large` with 1 large file.
        for i in range(15):
            write_file(self.root / "many_tiny" / f"f{i:02d}", 1)
        write_file(self.root / "one_large" / "huge.bin", 262144)

        res = self.run_fue(["--count-only", "--depth", "1", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        rows = parse_csv_rows(res.stdout)

        root_real = os.path.realpath(self.root)
        self.assertEqual(
            [r["path"] for r in rows],
            [root_real, f"{root_real}/many_tiny", f"{root_real}/one_large"],
        )
        for row in rows:
            self.assertEqual(row["total_size_bytes"], "")
            self.assertEqual(row["total_blocks"], "")

    def test_count_only_depth_human_table_shows_entries_column(self) -> None:
        write_file(self.root / "folder" / "x.txt", 64)

        res = self.run_fue(["--count-only", "--depth", "1", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("Entries", res.stdout)
        self.assertNotIn("Allocated", res.stdout)
        self.assertIn("  folder/", res.stdout)

    def test_count_only_neither_reads_nor_writes_cache(self) -> None:
        write_file(self.root / "first.bin", 4096)

        # Running --count-only alone creates no cache file.
        res1 = self.run_fue(["--count-only", str(self.root)])
        self.assertEqual(res1.returncode, 0, res1.stderr)
        self.assertEqual(list(self.cache_dir.glob("fue_cache_*.bin")), [])

        # Populate a real cache, add a file, and verify --count-only does not use stale cache
        # and does not clobber the existing cache.
        self.assertEqual(self.run_fue([str(self.root)]).returncode, 0)
        cache_files = list(self.cache_dir.glob("fue_cache_*.bin"))
        self.assertEqual(len(cache_files), 1)
        before_bytes = cache_files[0].read_bytes()

        write_file(self.root / "second.bin", 4096)
        res2 = self.run_fue(["--count-only", "--csv", str(self.root)])
        self.assertEqual(res2.returncode, 0, res2.stderr)
        self.assertEqual(res2.stderr, "")
        self.assertEqual(int(parse_csv_rows(res2.stdout)[0]["reg_files"]), 2)
        self.assertEqual(cache_files[0].read_bytes(), before_bytes)


if __name__ == "__main__":
    unittest.main()
