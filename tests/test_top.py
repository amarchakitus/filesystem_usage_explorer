"""Behavioral tests for largest-files reporting (`--top N`)."""

from __future__ import annotations

import os
import unittest

from tests.helpers import FueTestCase, split_csv_sections, write_file


class TestTopLargestFiles(FueTestCase):
    def test_top_lists_n_largest_regular_files_by_allocated_size(self) -> None:
        write_file(self.root / "tiny.bin", 1024)
        p_med = write_file(self.root / "a" / "med.bin", 32768)
        p_big = write_file(self.root / "b" / "big.bin", 131072)
        p_huge = write_file(self.root / "c" / "huge.bin", 262144)
        # Symlink pointing to the huge file must NOT appear in --top.
        (self.root / "huge_symlink").symlink_to(p_huge)

        res = self.run_fue(["--top", "3", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        totals, top_rows = split_csv_sections(res.stdout)

        self.assertEqual(len(totals), 1)
        self.assertEqual(
            [r["file_path"] for r in top_rows],
            [os.path.realpath(p_huge), os.path.realpath(p_big), os.path.realpath(p_med)],
        )
        self.assertEqual(int(top_rows[0]["total_size_bytes"]), 262144)
        self.assertEqual(int(top_rows[0]["total_blocks"]), os.lstat(p_huge).st_blocks)

    def test_top_tie_breaks_deterministically_by_path_across_thread_counts(self) -> None:
        paths = [
            write_file(self.root / "z_dir" / "equal.bin", 32768),
            write_file(self.root / "a_dir" / "equal.bin", 32768),
            write_file(self.root / "m_dir" / "equal.bin", 32768),
            write_file(self.root / "b_dir" / "equal.bin", 32768),
        ]
        expected_top_2 = sorted(os.path.realpath(p) for p in paths)[:2]

        for threads in ("1", "8"):
            with self.subTest(threads=threads):
                res = self.run_fue(["-j", threads, "--top", "2", "--csv", str(self.root)])
                self.assertEqual(res.returncode, 0, res.stderr)
                _, top_rows = split_csv_sections(res.stdout)
                self.assertEqual([r["file_path"] for r in top_rows], expected_top_2)

    def test_top_larger_than_file_count_returns_only_existing_regular_files(self) -> None:
        p1 = write_file(self.root / "one.bin", 8192)
        (self.root / "empty_subdir").mkdir()

        res = self.run_fue(["--top", "10", "--csv", str(self.root)])
        self.assertEqual(res.returncode, 0, res.stderr)
        _, top_rows = split_csv_sections(res.stdout)
        self.assertEqual([r["file_path"] for r in top_rows], [os.path.realpath(p1)])

    def test_top_zero_disables_largest_files_section(self) -> None:
        write_file(self.root / "data.bin", 16384)

        text_res = self.run_fue(["--no-cache", "--top", "0", str(self.root)])
        self.assertEqual(text_res.returncode, 0, text_res.stderr)
        self.assertNotIn("Largest ", text_res.stdout)

        csv_res = self.run_fue(["--no-cache", "--top", "0", "--csv", str(self.root)])
        self.assertEqual(csv_res.returncode, 0, csv_res.stderr)
        self.assertNotIn("file_path,total_size_bytes,total_blocks", csv_res.stdout)

    def test_top_combines_with_depth_in_text_and_csv(self) -> None:
        p_big = write_file(self.root / "dir_a" / "big.bin", 65536)
        write_file(self.root / "dir_b" / "small.bin", 4096)

        text_res = self.run_fue(["--depth", "1", "--top", "1", str(self.root)])
        self.assertEqual(text_res.returncode, 0, text_res.stderr)
        self.assertIn("dir_a/", text_res.stdout)
        self.assertIn("Largest 1 files (by allocated size):", text_res.stdout)
        self.assertIn(os.path.realpath(p_big), text_res.stdout)

        csv_res = self.run_fue(["--depth", "1", "--top", "1", "--csv", str(self.root)])
        self.assertEqual(csv_res.returncode, 0, csv_res.stderr)
        breakdown, top_rows = split_csv_sections(csv_res.stdout)
        self.assertEqual(len(breakdown), 3)  # root + dir_a + dir_b
        self.assertEqual([r["file_path"] for r in top_rows], [os.path.realpath(p_big)])


if __name__ == "__main__":
    unittest.main()
