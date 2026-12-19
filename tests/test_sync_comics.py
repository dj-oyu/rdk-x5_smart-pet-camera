"""scripts/sync-comics.sh must not lose a comic when the album is unreachable."""
from __future__ import annotations

import os
import shutil
import subprocess
import time
from pathlib import Path
from typing import Callable

import pytest

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "sync-comics.sh"

pytestmark = pytest.mark.skipif(shutil.which("rsync") is None, reason="rsync not installed")


class Env:
    def __init__(self, root: Path) -> None:
        self.comics = root / "rec" / "comics"
        self.album = root / "album"
        self.bin = root / "bin"
        self.down = root / "down"
        self.log = root / "log"
        self.events = root / "events"
        for d in (self.comics, self.album, self.bin):
            d.mkdir(parents=True)
        self.log.touch()
        self.events.touch()
        # Runs rsync's remote command locally, or fails like an unreachable host.
        self._tool("ssh", f'[ -e "{self.down}" ] && {{ echo "no route to host" >&2; exit 255; }}\nshift\nexec sh -c "$*"')
        self._tool("logger", f'echo "$*" >> "{self.log}"')
        self._tool("inotifywait", f'exec tail -n +1 -f "{self.events}"')
        self.env = os.environ | {
            "PATH": f"{self.bin}:{os.environ['PATH']}",
            "RSYNC_RSH": str(self.bin / "ssh"),
            "RECORDING_PATH": str(root / "rec"),
            "PET_ALBUM_HOST": "album",
            "PET_ALBUM_PHOTOS_DIR": str(self.album),
            "COMIC_SYNC_SWEEP_SEC": "1",
        }

    def _tool(self, name: str, body: str) -> None:
        path = self.bin / name
        path.write_text(f"#!/bin/sh\n{body}\n")
        path.chmod(0o755)

    def comic(self, name: str, age_sec: int = 600) -> Path:
        path = self.comics / name
        path.write_text(name)
        os.utime(path, (time.time() - age_sec,) * 2)
        return path

    def sweep(self, batch: int = 30) -> int:
        env = self.env | {"COMIC_SYNC_SWEEP_BATCH": str(batch)}
        return subprocess.run([SCRIPT, "--sweep-once"], env=env, timeout=30).returncode

    def local(self) -> list[str]:
        return sorted(p.name for p in self.comics.iterdir())

    def remote(self) -> list[str]:
        return sorted(p.name for p in self.album.iterdir())


@pytest.fixture
def env(tmp_path: Path) -> Env:
    return Env(tmp_path)


def wait_for(condition: Callable[[], bool]) -> None:
    deadline = time.monotonic() + 15
    while not condition():
        assert time.monotonic() < deadline, "condition not met"
        time.sleep(0.05)


def test_sweep_resends_oldest_first_in_batches(env: Env) -> None:
    for i in range(3):
        env.comic(f"comic_2026010{i}_000000_mike.jpg")
    env.comic("notes.txt")
    assert env.sweep(batch=2) == 0
    assert env.remote() == ["comic_20260100_000000_mike.jpg", "comic_20260101_000000_mike.jpg"]
    assert "Resent 2, 1 remaining" in env.log.read_text()
    assert env.sweep(batch=2) == 0
    assert env.local() == ["notes.txt"]


def test_files_already_in_album_are_kept_and_do_not_block_the_batch(env: Env) -> None:
    for i in range(3):
        env.comic(f"comic_2026010{i}_000000_mike.jpg")
        (env.album / f"comic_2026010{i}_000000_mike.jpg").write_text("album copy")
    env.comic("comic_20260201_000000_mike.jpg")
    assert env.sweep(batch=1) == 0
    assert "comic_20260201_000000_mike.jpg" in env.remote()
    assert len(env.local()) == 3
    assert (env.album / "comic_20260100_000000_mike.jpg").read_text() == "album copy"


def test_sweep_skips_files_still_being_written(env: Env) -> None:
    env.comic("comic_20260101_000000_mike.jpg", age_sec=0)
    assert env.sweep() == 0
    assert env.remote() == []


def test_unreachable_album_keeps_files_and_logs_the_reason(env: Env) -> None:
    env.comic("comic_20260101_000000_mike.jpg")
    env.down.touch()
    assert env.sweep() != 0
    assert env.local() == ["comic_20260101_000000_mike.jpg"]
    assert "no route to host" in env.log.read_text()


def test_watch_loop_recovers_after_an_outage(env: Env) -> None:
    env.down.touch()
    proc = subprocess.Popen([SCRIPT], env=env.env, start_new_session=True)
    try:
        env.comic("comic_20260101_000000_mike.jpg")
        with env.events.open("a") as f:
            f.write("comic_20260101_000000_mike.jpg\n")
        wait_for(lambda: "Failed, will resend" in env.log.read_text())
        assert env.remote() == []
        env.down.unlink()
        wait_for(lambda: env.local() == [])
        assert env.remote() == ["comic_20260101_000000_mike.jpg"]

        # A new comic goes out from its event, before it is old enough to sweep.
        env.comic("comic_20260102_000000_mike.jpg", age_sec=0)
        with env.events.open("a") as f:
            f.write("comic_20260102_000000_mike.jpg\n")
        wait_for(lambda: "OK: comic_20260102_000000_mike.jpg" in env.log.read_text())
        assert proc.poll() is None
    finally:
        os.killpg(proc.pid, 15)
        proc.wait(timeout=10)


def test_exits_when_the_watcher_dies(env: Env) -> None:
    env._tool("inotifywait", "exit 0")
    assert subprocess.run([SCRIPT], env=env.env, timeout=30).returncode == 1
