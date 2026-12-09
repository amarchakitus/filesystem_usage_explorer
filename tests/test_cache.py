"""Behavioral tests for result caching, invalidation, and cache file safety."""

from __future__ import annotations

import os
import stat

from tests.conftest import FueEnv
from tests.helpers import parse_csv_rows, split_csv_sections, write_file


def test_first_run_creates_private_cache_file_and_second_run_hits_it(fue: FueEnv) -> None:
    write_file(fue.root / "initial.bin", 8192)

    first = fue.run([str(fue.root)])
    assert first.returncode == 0, first.stderr
    assert "Cache loaded" not in first.stdout

    cache_files = list(fue.cache_dir.glob("fue_cache_*.bin"))
    assert len(cache_files) == 1
    assert stat.S_IMODE(os.lstat(cache_files[0]).st_mode) == 0o600

    # Mutate the directory after caching; a cached run must still report the old count.
    write_file(fue.root / "added_later.bin", 16384)

    second = fue.run([str(fue.root)])
    assert second.returncode == 0, second.stderr
    assert "Cache loaded. Cache age:" in second.stdout
    assert "Regular Files Count:      1" in second.stdout


def test_csv_cache_hit_writes_notice_to_stderr_and_keeps_stdout_valid_csv(fue: FueEnv) -> None:
    write_file(fue.root / "a.bin", 4096)

    first = fue.run(["--csv", str(fue.root)])
    assert first.returncode == 0, first.stderr
    assert first.stderr == ""

    second = fue.run(["--csv", str(fue.root)])
    assert second.returncode == 0, second.stderr
    assert "Cache hit. Cache age:" in second.stderr
    assert second.stdout == first.stdout
    assert len(parse_csv_rows(second.stdout)) == 1


def test_no_cache_bypasses_reading_but_refreshes_cache(fue: FueEnv) -> None:
    write_file(fue.root / "one.bin", 4096)
    assert fue.run(["--csv", str(fue.root)]).returncode == 0

    write_file(fue.root / "two.bin", 4096)
    fresh = fue.run(["--no-cache", "--csv", str(fue.root)])
    assert fresh.returncode == 0, fresh.stderr
    assert fresh.stderr == ""
    assert int(parse_csv_rows(fresh.stdout)[0]["reg_files"]) == 2

    # Subsequent cached run should now observe the refreshed count of 2.
    cached = fue.run(["--csv", str(fue.root)])
    assert cached.returncode == 0, cached.stderr
    assert "Cache hit." in cached.stderr
    assert int(parse_csv_rows(cached.stdout)[0]["reg_files"]) == 2


def test_depth_and_top_always_rescan_and_refresh_cache(fue: FueEnv) -> None:
    write_file(fue.root / "sub" / "one.bin", 4096)
    assert fue.run(["--csv", str(fue.root)]).returncode == 0

    # Add a file and run --depth 1: must rescan and update the cache to 2 files.
    write_file(fue.root / "sub" / "two.bin", 4096)
    res_depth = fue.run(["--depth", "1", "--csv", str(fue.root)])
    assert res_depth.returncode == 0, res_depth.stderr
    assert int(parse_csv_rows(res_depth.stdout)[0]["reg_files"]) == 2

    cached_after_depth = fue.run(["--csv", str(fue.root)])
    assert "Cache hit." in cached_after_depth.stderr
    assert int(parse_csv_rows(cached_after_depth.stdout)[0]["reg_files"]) == 2

    # Add another file and run --top 1: must rescan and update the cache to 3 files.
    write_file(fue.root / "sub" / "three.bin", 8192)
    res_top = fue.run(["--top", "1", "--csv", str(fue.root)])
    assert res_top.returncode == 0, res_top.stderr

    cached_after_top = fue.run(["--csv", str(fue.root)])
    assert "Cache hit." in cached_after_top.stderr
    assert int(parse_csv_rows(cached_after_top.stdout)[0]["reg_files"]) == 3


def test_corrupt_or_incompatible_cache_is_ignored_and_replaced(fue: FueEnv) -> None:
    write_file(fue.root / "item.bin", 4096)
    assert fue.run(["--csv", str(fue.root)]).returncode == 0

    cache_file = next(fue.cache_dir.glob("fue_cache_*.bin"))
    original = bytearray(cache_file.read_bytes())

    # Truncated cache file
    cache_file.write_bytes(b"short")
    res = fue.run(["--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert "Cache hit" not in res.stderr
    assert int(parse_csv_rows(res.stdout)[0]["reg_files"]) == 1

    # Wrong magic/version header
    bad_header = bytearray(original)
    bad_header[0:8] = b"\x00" * 8
    cache_file.write_bytes(bad_header)
    res = fue.run(["--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert "Cache hit" not in res.stderr

    # Cache should now be repaired and usable on the next run.
    repaired = fue.run(["--csv", str(fue.root)])
    assert "Cache hit." in repaired.stderr


def test_symlink_at_cache_path_is_not_followed(fue: FueEnv) -> None:
    write_file(fue.root / "item.bin", 4096)
    # Run once to discover the exact cache filename for this canonical path.
    assert fue.run(["--csv", str(fue.root)]).returncode == 0
    cache_file = next(fue.cache_dir.glob("fue_cache_*.bin"))
    cache_file.unlink()

    victim = fue.sandbox / "victim.txt"
    victim.write_text("do not overwrite")
    cache_file.symlink_to(victim)

    res = fue.run(["--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert "Cache hit" not in res.stderr
    assert victim.read_text() == "do not overwrite"
    assert cache_file.is_symlink()


def test_depth_cache_hits_same_or_shallower_depth_and_rescans_deeper(fue: FueEnv) -> None:
    write_file(fue.root / "a" / "b" / "c" / "f1.bin", 8192)

    # First --depth 2 run populates tree cache up to depth 2.
    first = fue.run(["--depth", "2", "--csv", str(fue.root)])
    assert first.returncode == 0, first.stderr
    assert "Cache hit" not in first.stderr

    # Mutate directory; same depth (2) and shallower depth (1) should hit cache.
    write_file(fue.root / "a" / "b" / "c" / "f2.bin", 16384)

    hit_d2 = fue.run(["--depth", "2", "--csv", str(fue.root)])
    assert hit_d2.returncode == 0, hit_d2.stderr
    assert "Cache hit." in hit_d2.stderr
    assert hit_d2.stdout == first.stdout

    hit_d1 = fue.run(["--depth", "1", "--csv", str(fue.root)])
    assert hit_d1.returncode == 0, hit_d1.stderr
    assert "Cache hit." in hit_d1.stderr
    d1_rows = parse_csv_rows(hit_d1.stdout)
    assert [int(r["depth"]) for r in d1_rows] == [0, 1]
    assert int(d1_rows[0]["reg_files"]) == 1

    # Deeper request (--depth 3) exceeds cached depth 2 -> must rescan and see 2 files.
    miss_d3 = fue.run(["--depth", "3", "--csv", str(fue.root)])
    assert miss_d3.returncode == 0, miss_d3.stderr
    assert "Cache hit" not in miss_d3.stderr
    d3_rows = parse_csv_rows(miss_d3.stdout)
    assert max(int(r["depth"]) for r in d3_rows) == 3
    assert int(d3_rows[0]["reg_files"]) == 2


def test_top_cache_hits_same_or_smaller_count_and_rescans_larger(fue: FueEnv) -> None:
    write_file(fue.root / "f1.bin", 65536)
    write_file(fue.root / "f2.bin", 32768)
    write_file(fue.root / "f3.bin", 16384)

    first = fue.run(["--top", "3", "--csv", str(fue.root)])
    assert first.returncode == 0, first.stderr
    assert "Cache hit" not in first.stderr

    # Add a huge file; --top 3 and --top 2 should hit cache.
    huge = write_file(fue.root / "huge.bin", 262144)

    hit_top3 = fue.run(["--top", "3", "--csv", str(fue.root)])
    assert hit_top3.returncode == 0, hit_top3.stderr
    assert "Cache hit." in hit_top3.stderr
    assert hit_top3.stdout == first.stdout

    hit_top2 = fue.run(["--top", "2", "--csv", str(fue.root)])
    assert hit_top2.returncode == 0, hit_top2.stderr
    assert "Cache hit." in hit_top2.stderr
    _, top2 = split_csv_sections(hit_top2.stdout)
    assert len(top2) == 2

    # Requesting --top 5 exceeds cached top 3 -> must rescan and include huge.bin.
    miss_top5 = fue.run(["--top", "5", "--csv", str(fue.root)])
    assert miss_top5.returncode == 0, miss_top5.stderr
    assert "Cache hit" not in miss_top5.stderr
    _, top5 = split_csv_sections(miss_top5.stdout)
    assert top5[0]["file_path"] == os.path.realpath(huge)


def test_corrupt_tree_cache_body_falls_back_to_fresh_scan(fue: FueEnv) -> None:
    write_file(fue.root / "sub" / "a.bin", 8192)
    assert fue.run(["--depth", "1", "--csv", str(fue.root)]).returncode == 0

    cache_file = next(fue.cache_dir.glob("fue_cache_*.bin"))
    data = cache_file.read_bytes()
    # Truncate body while keeping the header intact.
    cache_file.write_bytes(data[:-4])

    res = fue.run(["--depth", "1", "--csv", str(fue.root)])
    assert res.returncode == 0, res.stderr
    assert "Cache hit" not in res.stderr
    rows = parse_csv_rows(res.stdout)
    assert len(rows) == 2
    assert int(rows[0]["reg_files"]) == 1


def test_tui_uses_full_tree_cache_and_updates_cached_tree_after_delete(
    fue: FueEnv, require_tui: None
) -> None:
    doomed = fue.root / "old_dir"
    write_file(doomed / "big.bin", 65536)
    write_file(fue.root / "keep_dir" / "small.bin", 4096)

    # First TUI run scans and caches the full directory tree + top files.
    with fue.pty(["--tui", str(fue.root)]) as pty:
        screen = pty.wait_for("Enter open")
        assert "old_dir/" in screen
        pty.send(b"q")
        assert pty.wait_exit() == 0

    # --depth 1 should now be served directly from the TUI-populated cache.
    d1 = fue.run(["--depth", "1", "--csv", str(fue.root)])
    assert d1.returncode == 0, d1.stderr
    assert "Cache hit." in d1.stderr
    assert len(parse_csv_rows(d1.stdout)) == 3  # root + old_dir + keep_dir

    # Reopen TUI (hits cache), delete `old_dir/`, and quit.
    with fue.pty(["--tui", "--allow-delete", str(fue.root)]) as pty:
        pty.wait_for("Enter open")
        pty.send(b" ")
        pty.wait_for("M review marked (1)")
        pty.send(b"M")
        pty.wait_for("D/Ctrl-R delete marked")
        pty.send(b"D")
        pty.wait_for("Type 'yes'")
        pty.send(b"yes\r")
        pty.wait_for("Deleted 1 marked item(s)")
        pty.send(b"q")
        assert pty.wait_exit() == 0

    # Updated cache should now reflect only `keep_dir` on a --depth 1 cache hit.
    d1_after = fue.run(["--depth", "1", "--csv", str(fue.root)])
    assert d1_after.returncode == 0, d1_after.stderr
    assert "Cache hit." in d1_after.stderr
    rows_after = parse_csv_rows(d1_after.stdout)
    assert len(rows_after) == 2
    assert os.path.basename(rows_after[1]["path"]) == "keep_dir"
