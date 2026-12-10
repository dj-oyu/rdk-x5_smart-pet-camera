"""Exercise the ROI producer/consumer lock on a synthetic SHM mapping."""

import ctypes
import fcntl
import mmap
import os
from pathlib import Path
import sys

import pytest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "src" / "capture"))
sys.path.insert(0, str(ROOT / "src" / "common" / "src"))
from real_shared_memory import CZeroCopyFrameBuffer, ZeroCopySharedMemory


def test_writer_and_copy_exclude_each_other(tmp_path):
    path = tmp_path / "roi"
    header = CZeroCopyFrameBuffer()
    header.frame.version = 1
    header.frame.frame_number = 17
    path.write_bytes(bytes(header))
    reader = ZeroCopySharedMemory()
    reader.fd = os.open(path, os.O_RDWR)
    reader.mmap_obj = mmap.mmap(reader.fd, ctypes.sizeof(header))
    try:
        with path.open("r+b") as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            with reader.locked_roi_frame() as frame:
                assert frame is None
            fcntl.flock(writer, fcntl.LOCK_UN)
            with pytest.raises(RuntimeError, match="copy failed"):
                with reader.locked_roi_frame() as frame:
                    assert frame.frame_number == 17
                    with pytest.raises(BlockingIOError):
                        fcntl.flock(writer, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    raise RuntimeError("copy failed")
            fcntl.flock(writer, fcntl.LOCK_EX | fcntl.LOCK_NB)
    finally:
        reader.close()
