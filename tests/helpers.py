"""Shared helpers for behavioral tests of the `fue` binary."""

from __future__ import annotations

import csv
import errno
import fcntl
import io
import os
import pty
import select
import stat
import struct
import subprocess
import tempfile
import termios
import time
import unittest
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_FUE_BIN = REPO_ROOT / "fue"


def fue_binary() -> str:
    """Return path to the `fue` executable under test."""
    return os.environ.get("FUE_BIN", str(DEFAULT_FUE_BIN))


def run_fue(
    args: list[str],
    *,
    tmpdir: str | Path,
    extra_env: dict[str, str] | None = None,
    timeout: float = 15.0,
) -> subprocess.CompletedProcess[str]:
    """Run `fue` with an isolated TMPDIR so cache files never leak across tests."""
    env = os.environ.copy()
    env["TMPDIR"] = str(tmpdir)
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        [fue_binary(), *args],
        capture_output=True,
        text=True,
        env=env,
        timeout=timeout,
    )


def write_file(path: Path, size: int, fill: bytes = b"x") -> Path:
    """Create a regular file with exact byte size `size` (non-sparse)."""
    path.parent.mkdir(parents=True, exist_ok=True)
    chunk = fill * 4096
    with open(path, "wb") as fh:
        remaining = size
        while remaining > 0:
            n = min(remaining, len(chunk))
            fh.write(chunk[:n])
            remaining -= n
    return path


def write_sparse_file(path: Path, apparent_size: int) -> Path:
    """Create a sparse file whose apparent size exceeds its allocated blocks."""
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "wb") as fh:
        fh.truncate(apparent_size)
        if apparent_size > 0:
            fh.seek(apparent_size - 1)
            fh.write(b"\x01")
    return path


@dataclass(frozen=True)
class StatTotals:
    total_size: int
    total_blocks: int
    reg_files: int
    directories: int
    symlinks: int
    other: int


def lstat_totals(target: Path) -> StatTotals:
    """Compute exact expected stats for `target` via os.lstat (no symlink following)."""
    size = 0
    blocks = 0
    regs = 0
    dirs = 0
    syms = 0
    other = 0

    def account(st: os.stat_result) -> None:
        nonlocal size, blocks, regs, dirs, syms, other
        size += st.st_size
        blocks += st.st_blocks
        mode = st.st_mode
        if stat.S_ISREG(mode):
            regs += 1
        elif stat.S_ISDIR(mode):
            dirs += 1
        elif stat.S_ISLNK(mode):
            syms += 1
        else:
            other += 1

    st_root = os.lstat(target)
    account(st_root)
    if stat.S_ISDIR(st_root.st_mode):
        stack = [target]
        while stack:
            cur = stack.pop()
            with os.scandir(cur) as it:
                for entry in it:
                    st = os.lstat(entry.path)
                    account(st)
                    if stat.S_ISDIR(st.st_mode):
                        stack.append(Path(entry.path))

    return StatTotals(size, blocks, regs, dirs, syms, other)


def parse_csv_rows(text: str) -> list[dict[str, str]]:
    """Parse a single CSV table into a list of dicts keyed by header column."""
    return list(csv.DictReader(io.StringIO(text)))


def split_csv_sections(text: str) -> tuple[list[dict[str, str]], list[dict[str, str]]]:
    """Split CSV output containing a primary table followed by a `--top` table."""
    lines = text.splitlines()
    top_header = "file_path,total_size_bytes,total_blocks"
    if top_header not in lines:
        return parse_csv_rows(text), []
    idx = lines.index(top_header)
    first = "\n".join(lines[:idx]) + "\n"
    second = "\n".join(lines[idx:]) + "\n"
    return parse_csv_rows(first), parse_csv_rows(second)


class TerminalScreen:
    """Minimal VT100/xterm screen buffer so TUI tests inspect actual visible text."""

    def __init__(self, rows: int, cols: int) -> None:
        self.rows = rows
        self.cols = cols
        self.grid = [[" "] * cols for _ in range(rows)]
        self.r = 0
        self.c = 0
        self._buf = ""
        self._last_char = " "

    def text(self) -> str:
        return "\n".join("".join(row).rstrip() for row in self.grid)

    def feed(self, chunk: str) -> None:
        data = self._buf + chunk
        self._buf = ""
        i = 0
        n = len(data)
        while i < n:
            ch = data[i]
            if ch == "\x1b":
                if i + 1 >= n:
                    self._buf = data[i:]
                    return
                nxt = data[i + 1]
                if nxt == "[":
                    j = i + 2
                    while j < n and not ("@" <= data[j] <= "~"):
                        j += 1
                    if j >= n:
                        self._buf = data[i:]
                        return
                    self._handle_csi(data[i + 2 : j], data[j])
                    i = j + 1
                elif nxt in "()*+":
                    if i + 2 >= n:
                        self._buf = data[i:]
                        return
                    i += 3
                else:
                    i += 2
            elif ch == "\r":
                self.c = 0
                i += 1
            elif ch == "\n":
                if self.r + 1 < self.rows:
                    self.r += 1
                i += 1
            elif ch == "\b":
                if self.c > 0:
                    self.c -= 1
                i += 1
            elif ch == "\t":
                self.c = min(self.cols - 1, (self.c // 8 + 1) * 8)
                i += 1
            elif ch >= " ":
                self._put(ch)
                i += 1
            else:
                i += 1

    def _put(self, ch: str) -> None:
        if 0 <= self.r < self.rows and 0 <= self.c < self.cols:
            self.grid[self.r][self.c] = ch
            self._last_char = ch
        if self.c + 1 < self.cols:
            self.c += 1

    def _handle_csi(self, params: str, cmd: str) -> None:
        if params.startswith("?"):
            return
        nums = [int(p) if p.isdigit() else 0 for p in params.split(";")] if params else []
        p0 = nums[0] if nums else 0
        p1 = nums[1] if len(nums) > 1 else 0

        if cmd in ("H", "f"):
            self.r = max(0, min(self.rows - 1, (p0 or 1) - 1))
            self.c = max(0, min(self.cols - 1, (p1 or 1) - 1))
        elif cmd == "A":
            self.r = max(0, self.r - (p0 or 1))
        elif cmd == "B":
            self.r = min(self.rows - 1, self.r + (p0 or 1))
        elif cmd == "C":
            self.c = min(self.cols - 1, self.c + (p0 or 1))
        elif cmd == "D":
            self.c = max(0, self.c - (p0 or 1))
        elif cmd == "G":
            self.c = max(0, min(self.cols - 1, (p0 or 1) - 1))
        elif cmd == "d":
            self.r = max(0, min(self.rows - 1, (p0 or 1) - 1))
        elif cmd == "K":
            if p0 == 0:
                for col in range(self.c, self.cols):
                    self.grid[self.r][col] = " "
            elif p0 == 1:
                for col in range(0, self.c + 1):
                    self.grid[self.r][col] = " "
            elif p0 == 2:
                self.grid[self.r] = [" "] * self.cols
        elif cmd == "J":
            if p0 == 2:
                self.grid = [[" "] * self.cols for _ in range(self.rows)]
            elif p0 == 0:
                for col in range(self.c, self.cols):
                    self.grid[self.r][col] = " "
                for row in range(self.r + 1, self.rows):
                    self.grid[row] = [" "] * self.cols
        elif cmd == "X":
            count = p0 or 1
            for col in range(self.c, min(self.cols, self.c + count)):
                self.grid[self.r][col] = " "
        elif cmd == "b":
            for _ in range(p0 or 1):
                self._put(self._last_char)


class FueTestCase(unittest.TestCase):
    """Base TestCase providing isolated fixture and cache directories."""

    def setUp(self) -> None:
        self._sandbox = tempfile.TemporaryDirectory(prefix="fue_test_")
        self.sandbox = Path(self._sandbox.name)
        self.root = self.sandbox / "tree"
        self.cache_dir = self.sandbox / "tmp"
        self.root.mkdir()
        self.cache_dir.mkdir()
        self._chmod_restore: list[tuple[Path, int]] = []

    def tearDown(self) -> None:
        for path, mode in reversed(self._chmod_restore):
            if path.exists():
                os.chmod(path, mode)
        self._sandbox.cleanup()

    def chmod_temporarily(self, path: Path, mode: int, restore: int = 0o700) -> None:
        """Change permissions on `path` and guarantee restoration before cleanup."""
        self._chmod_restore.append((path, restore))
        os.chmod(path, mode)

    def run_fue(
        self,
        args: list[str],
        *,
        extra_env: dict[str, str] | None = None,
        timeout: float = 15.0,
    ) -> subprocess.CompletedProcess[str]:
        return run_fue(args, tmpdir=self.cache_dir, extra_env=extra_env, timeout=timeout)


class PtySession:
    """Drive `fue --tui` inside a real pseudo-terminal and inspect the rendered screen."""

    def __init__(
        self,
        args: list[str],
        *,
        tmpdir: Path,
        rows: int = 24,
        cols: int = 100,
    ) -> None:
        self.args = args
        self.tmpdir = tmpdir
        self.rows = rows
        self.cols = cols
        self.master_fd: int | None = None
        self.proc: subprocess.Popen[bytes] | None = None
        self.screen = TerminalScreen(rows, cols)

    def __enter__(self) -> PtySession:
        master_fd, slave_fd = pty.openpty()
        winsize = struct.pack("HHHH", self.rows, self.cols, 0, 0)
        fcntl.ioctl(slave_fd, termios.TIOCSWINSZ, winsize)

        env = os.environ.copy()
        env["TMPDIR"] = str(self.tmpdir)
        env["TERM"] = "xterm"
        env["LC_ALL"] = "C.UTF-8"

        self.master_fd = master_fd
        try:
            self.proc = subprocess.Popen(
                [fue_binary(), *self.args],
                stdin=slave_fd,
                stdout=slave_fd,
                stderr=slave_fd,
                env=env,
                close_fds=True,
            )
        finally:
            os.close(slave_fd)
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        try:
            if self.proc is not None and self.proc.poll() is None:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=3.0)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait(timeout=3.0)
        finally:
            if self.master_fd is not None:
                os.close(self.master_fd)
                self.master_fd = None

    @property
    def text(self) -> str:
        return self.screen.text()

    def _read_available(self, timeout: float) -> bool:
        assert self.master_fd is not None
        ready, _, _ = select.select([self.master_fd], [], [], timeout)
        if not ready:
            return False
        try:
            chunk = os.read(self.master_fd, 65536)
        except OSError as err:
            if err.errno == errno.EIO:
                return False
            raise
        if not chunk:
            return False
        self.screen.feed(chunk.decode("utf-8", errors="replace"))
        return True

    def wait_until(
        self, predicate: Callable[[str], bool], *, description: str, timeout: float = 5.0
    ) -> str:
        """Read PTY output until `predicate(screen_text)` becomes True."""
        deadline = time.monotonic() + timeout
        while True:
            current = self.screen.text()
            if predicate(current):
                return current
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise AssertionError(
                    f"Timed out waiting for {description}.\nScreen:\n{current}"
                )
            got_data = self._read_available(min(remaining, 0.05))
            if not got_data and self.proc is not None and self.proc.poll() is not None:
                while self._read_available(0.01):
                    pass
                current = self.screen.text()
                if predicate(current):
                    return current
                raise AssertionError(
                    f"Process exited ({self.proc.returncode}) before {description}.\n"
                    f"Screen:\n{current}"
                )

    def wait_for(self, needle: str, *, timeout: float = 5.0) -> str:
        return self.wait_until(
            lambda screen: needle in screen,
            description=f"{needle!r} on screen",
            timeout=timeout,
        )

    def send(self, data: bytes) -> None:
        assert self.master_fd is not None
        os.write(self.master_fd, data)

    def wait_exit(self, timeout: float = 5.0) -> int:
        """Drain remaining output until the TUI process exits and return its exit code."""
        assert self.proc is not None
        deadline = time.monotonic() + timeout
        while self.proc.poll() is None:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise AssertionError(
                    f"Timed out waiting for TUI process to exit.\nScreen:\n{self.text}"
                )
            self._read_available(min(remaining, 0.05))
        while self._read_available(0.01):
            pass
        return self.proc.returncode


def fue_has_tui_support(tmpdir: Path) -> bool:
    """Return False if the tested binary was compiled with WITH_TUI=no."""
    res = run_fue(["--tui", str(tmpdir)], tmpdir=tmpdir)
    return "built without --tui support" not in res.stderr
