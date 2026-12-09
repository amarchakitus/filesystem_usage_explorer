"""Behavioral tests for per-directory breakdown (`-d` / `--depth`)."""

from __future__ import annotations

import os
import unittest

from tests.helpers import FueTestCase, lstat_totals, parse_csv_rows, write_file


class TestDepthBreakdown(FueTestCase):
    def test_depth_1_rolls_up_deeper_subtrees_and_sorts_largest_first(self) -> None:
        # `big` has its weight nested at depth 3; `small` is at depth 1.
        write_file(self.root / "small" / "a.bin", 4096)
        write_file(self.root / "big" / "nested" / "deep" / "b.bin", 131072)
        write_file(self.root / "medium" / "c.bin", 32768)

        res = self.run_fue(["--depth", "1", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        rows = parse_csv_rows(res.stdout)

        root_real = os.path.realpath(self.root)
        self.assertEqual(
            [(int(r["depth"]), r["path"]) for r in rows],
            [
                (0, root_real),
                (1, f"{root_real}/big"),
                (1, f"{root_real}/medium"),
                (1, f"{root_real}/small"),
            ],
        )

        # Each row must equal the full subtree totals for that directory.
        for row in rows:
            expected = lstat_totals(self.sandbox / row["path"])
            self.assertEqual(int(row["total_size_bytes"]), expected.total_size)
            self.assertEqual(int(row["total_blocks"]), expected.total_blocks)
            self.assertEqual(int(row["reg_files"]), expected.reg_files)
            self.assertEqual(int(row["directories"]), expected.directories)

    def test_depth_2_prints_children_in_depth_first_order(self) -> None:
        write_file(self.root / "alpha" / "small_sub" / "f.bin", 4096)
        write_file(self.root / "alpha" / "big_sub" / "f.bin", 65536)
        write_file(self.root / "beta" / "only_sub" / "too_deep" / "f.bin", 16384)

        res = self.run_fue(["-d", "2", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        rows = parse_csv_rows(res.stdout)

        root_real = os.path.realpath(self.root)
        self.assertEqual(
            [(int(r["depth"]), r["path"]) for r in rows],
            [
                (0, root_real),
                (1, f"{root_real}/alpha"),
                (2, f"{root_real}/alpha/big_sub"),
                (2, f"{root_real}/alpha/small_sub"),
                (1, f"{root_real}/beta"),
                (2, f"{root_real}/beta/only_sub"),
            ],
        )

    def test_equal_size_siblings_break_ties_alphabetically(self) -> None:
        for name in ("zebra", "apple", "mango"):
            write_file(self.root / name / "same.bin", 16384)

        res = self.run_fue(["--depth", "1", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        rows = parse_csv_rows(res.stdout)
        names = [os.path.basename(r["path"]) for r in rows[1:]]
        self.assertEqual(names, ["apple", "mango", "zebra"])

    def test_human_readable_breakdown_indents_subdirs_with_trailing_slash(self) -> None:
        write_file(self.root / "parent_dir" / "child_dir" / "data.bin", 8192)

        res = self.run_fue(["--depth", "2", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("Allocated", res.stdout)
        self.assertIn("  parent_dir/", res.stdout)
        self.assertIn("    child_dir/", res.stdout)
        self.assertNotIn("totals that include them are undercounts", res.stdout)

    @unittest.skipIf(os.geteuid() == 0, "Root bypasses chmod 000 permission checks")
    def test_human_readable_breakdown_shows_denied_footnote_when_errors_occur(self) -> None:
        locked = self.root / "restricted"
        write_file(locked / "secret.bin", 4096)
        self.chmod_temporarily(locked, 0o000)

        res = self.run_fue(["--depth", "1", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("restricted/", res.stdout)
        self.assertIn("totals that include them are undercounts", res.stdout)

    def test_multithreaded_depth_breakdown_is_deterministic(self) -> None:
        for i in range(6):
            for j in range(4):
                write_file(self.root / f"d{i}" / f"s{j}" / "f.bin", 4096 * ((i + j) % 3 + 1))

        serial = self.run_fue(["-j", "1", "--depth", "2", "--csv", str(self.root)])
        parallel = self.run_fue(["-j", "8", "--depth", "2", "--csv", str(self.root)])
        self.assertEqual(serial.returncode, 0, serial.stderr)
        self.assertEqual(parallel.returncode, 0, parallel.stderr)
        self.assertEqual(parallel.stdout, serial.stdout)


if __name__ == "__main__":
    unittest.main()
