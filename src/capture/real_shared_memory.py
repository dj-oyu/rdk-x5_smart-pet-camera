"""
real_shared_memory.py - Python wrapper for C POSIX shared memory

Provides zero-copy frame access via hb_mem share_id.
Matches shared_memory.h structure layout.
"""

import ctypes
import fcntl
import mmap
import os
import time
from ctypes import (
    Structure,
    c_uint8,
    c_uint32,
    c_uint64,
    c_int,
    c_int32,
    c_double,
    c_float,
    c_long,
    sizeof,
    CDLL,
    c_void_p,
    addressof,
)
from contextlib import contextmanager
from collections.abc import Iterator
from dataclasses import dataclass
from typing import Optional

from common.types import DetectionDict

# Load librt for semaphore operations
librt = None
try:
    librt = CDLL("librt.so.1")
    librt.sem_post.argtypes = [c_void_p]
    librt.sem_post.restype = c_int
    librt.sem_trywait.argtypes = [c_void_p]
    librt.sem_trywait.restype = c_int
    librt.sem_timedwait.argtypes = [c_void_p, c_void_p]
    librt.sem_timedwait.restype = c_int
except OSError:
    try:
        librt = CDLL("libpthread.so.0")
        librt.sem_post.argtypes = [c_void_p]
        librt.sem_post.restype = c_int
        librt.sem_trywait.argtypes = [c_void_p]
        librt.sem_trywait.restype = c_int
        librt.sem_timedwait.argtypes = [c_void_p, c_void_p]
        librt.sem_timedwait.restype = c_int
    except OSError:
        import logging
        logging.warning("Failed to load librt/libpthread for semaphore support")

if librt is not None:
    librt.sem_init.argtypes = [c_void_p, c_int, ctypes.c_uint]
    librt.sem_init.restype = c_int

# Constants (must match shm_constants.h)
ZEROCOPY_MAX_PLANES = 2
HB_MEM_GRAPHIC_BUF_SIZE = 160
SHM_NAME_YOLO_ZC = "/pet_camera_yolo_zc"
SHM_NAME_DETECTIONS = os.getenv("SHM_NAME_DETECTIONS", "/pet_camera_detections")
MAX_DETECTIONS = 10
SHM_NAME_ROI_ZC_0 = "/pet_camera_roi_zc_0"
SHM_NAME_ROI_ZC_1 = "/pet_camera_roi_zc_1"
NUM_ROI_REGIONS = 2


# ============================================================================
# C structure definitions (must match shared_memory.h exactly)
# ============================================================================

class CTimespec(Structure):
    _fields_ = [
        ("tv_sec", c_long),
        ("tv_nsec", c_long),
    ]


class CZeroCopyFrame(Structure):
    _fields_ = [
        ("frame_number", c_uint64),
        ("timestamp", CTimespec),
        ("camera_id", c_int),
        ("width", c_int),
        ("height", c_int),
        ("brightness_avg", c_float),
        ("share_id", c_int32 * ZEROCOPY_MAX_PLANES),
        ("plane_size", c_uint64 * ZEROCOPY_MAX_PLANES),
        ("plane_cnt", c_int32),
        ("hb_mem_buf_data", c_uint8 * HB_MEM_GRAPHIC_BUF_SIZE),
        ("version", c_uint32),
    ]


class CZeroCopyFrameBuffer(Structure):
    _fields_ = [
        ("new_frame_sem", c_uint8 * 32),  # sem_t
        ("frame", CZeroCopyFrame),
    ]


# ============================================================================
# Detection structures (matching shared_memory.h)
# ============================================================================

class CBoundingBox(Structure):
    _fields_ = [("x", c_int), ("y", c_int), ("w", c_int), ("h", c_int)]

class CDetection(Structure):
    _fields_ = [
        ("class_name", c_uint8 * 32),  # char[32] as bytes
        ("confidence", c_float),
        ("bbox", CBoundingBox),
    ]

class CLatestDetectionResult(Structure):
    _fields_ = [
        ("frame_number", c_uint64),
        ("timestamp", c_double),
        ("num_detections", c_int),
        ("detections", CDetection * MAX_DETECTIONS),
        ("version", c_uint32),
        ("detection_update_sem", c_uint8 * 32),
    ]


# ============================================================================
# H.265 zero-copy structures (matching shared_memory.h H265ZeroCopyFrame /
# H265ZeroCopyBuffer). Used read-only by scripts/profile_shm.py — no
# production Python writer/reader exists for this SHM segment (the C
# encoder writes it, the Go streaming server reads it). Defined here, not in
# scripts/profile_shm.py, so there is exactly one ctypes mirror per C struct
# (see scripts/check_shm_layout.py, which verifies this file's mirrors stay
# in sync with shared_memory.h).
# ============================================================================

HB_MEM_COM_BUF_SIZE = 48  # sizeof(hb_mem_common_buf_t); shared_memory.h


class CH265ZeroCopyFrame(Structure):
    _fields_ = [
        ("frame_number", c_uint64),
        ("timestamp", CTimespec),
        ("camera_id", c_int),
        ("width", c_int),
        ("height", c_int),
        ("data_size", c_uint32),
        ("hb_mem_buf_data", c_uint8 * HB_MEM_COM_BUF_SIZE),
        ("version", c_uint32),
    ]


class CH265ZeroCopyBuffer(Structure):
    _fields_ = [
        ("new_frame_sem", c_uint8 * 32),  # sem_t
        ("consumed_sem", c_uint8 * 32),  # sem_t
        ("frame", CH265ZeroCopyFrame),
    ]


# ============================================================================
# Python dataclass for frame metadata
# ============================================================================

@dataclass
class ZeroCopyFrame:
    frame_number: int
    timestamp_sec: float
    camera_id: int
    width: int
    height: int
    brightness_avg: float
    share_id: list[int]
    plane_size: list[int]
    plane_cnt: int
    hb_mem_buf_data: bytes
    version: int


# ============================================================================
# ZeroCopySharedMemory — main interface for detector
# ============================================================================

class ZeroCopySharedMemory:
    """Zero-copy shared memory interface for VIO buffer sharing via share_id."""

    def __init__(self, shm_name: str = SHM_NAME_YOLO_ZC):
        self.shm_name = shm_name
        self.fd: Optional[int] = None
        self.mmap_obj: Optional[mmap.mmap] = None

    def open(self) -> bool:
        shm_path = f"/dev/shm{self.shm_name}"
        try:
            self.fd = os.open(shm_path, os.O_RDWR)
            expected_size = sizeof(CZeroCopyFrameBuffer)
            self.mmap_obj = mmap.mmap(
                self.fd, expected_size, mmap.MAP_SHARED,
                mmap.PROT_READ | mmap.PROT_WRITE,
            )
            return True
        except FileNotFoundError:
            return False
        except Exception as e:
            print(f"[Error] Failed to open ZeroCopy SHM {self.shm_name}: {e}")
            return False

    def close(self) -> None:
        if self.mmap_obj:
            self.mmap_obj.close()
            self.mmap_obj = None
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None

    def get_frame(self) -> Optional[ZeroCopyFrame]:
        if not self.mmap_obj:
            return None
        self.mmap_obj.seek(0)
        data = self.mmap_obj.read(sizeof(CZeroCopyFrameBuffer))
        buf = CZeroCopyFrameBuffer.from_buffer_copy(data)
        f = buf.frame

        if f.version == 0:
            return None

        ts = f.timestamp.tv_sec + f.timestamp.tv_nsec / 1e9

        return ZeroCopyFrame(
            frame_number=f.frame_number,
            timestamp_sec=ts,
            camera_id=f.camera_id,
            width=f.width,
            height=f.height,
            brightness_avg=f.brightness_avg,
            share_id=list(f.share_id),
            plane_size=list(f.plane_size),
            plane_cnt=f.plane_cnt,
            hb_mem_buf_data=bytes(f.hb_mem_buf_data),
            version=f.version,
        )

    @contextmanager
    def locked_roi_frame(self) -> Iterator[Optional[ZeroCopyFrame]]:
        """Hold the capture writer's ROI slot until the caller finishes copying."""
        if self.fd is None:
            yield None
            return
        try:
            fcntl.flock(self.fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        except BlockingIOError:
            yield None
            return
        try:
            yield self.get_frame()
        finally:
            fcntl.flock(self.fd, fcntl.LOCK_UN)

    def wait_for_frame(self, timeout_sec: float = 0.1) -> bool:
        if not self.mmap_obj or librt is None:
            return False
        sem_offset = CZeroCopyFrameBuffer.new_frame_sem.offset
        sem_buf = (c_uint8 * 32).from_buffer(self.mmap_obj, sem_offset)

        deadline = time.time() + timeout_sec
        ts_sec = int(deadline)
        ts_nsec = int((deadline - ts_sec) * 1e9)
        timespec_buf = CTimespec(tv_sec=ts_sec, tv_nsec=ts_nsec)

        ret = librt.sem_timedwait(addressof(sem_buf), addressof(timespec_buf))
        return ret == 0


def open_roi_readers() -> list["ZeroCopySharedMemory"]:
    """Open all ROI SHM readers for night camera (2 regions: VSE Ch3-4)."""
    names = [SHM_NAME_ROI_ZC_0, SHM_NAME_ROI_ZC_1]
    readers = []
    for name in names:
        r = ZeroCopySharedMemory(name)
        if r.open():
            readers.append(r)
        else:
            # Cleanup already-opened readers
            for opened in readers:
                opened.close()
            return []
    return readers


# ============================================================================
# DetectionWriter — writes YOLO results to detection SHM
# ============================================================================

# Byte range of the payload, i.e. everything up to detection_update_sem.
# Writing the whole struct would overwrite a live semaphore that the Go
# web_monitor is blocked on (see DetectionWriter.write_detection_result).
_DETECTION_PAYLOAD_SIZE = CLatestDetectionResult.detection_update_sem.offset
_DETECTION_SEM_OFFSET = CLatestDetectionResult.detection_update_sem.offset
_DETECTION_SEM_SIZE = CLatestDetectionResult.detection_update_sem.size


class DetectionWriter:
    def __init__(self, detection_shm_name: str = SHM_NAME_DETECTIONS):
        self.detection_shm_name = detection_shm_name
        self.detection_fd: Optional[int] = None
        self.detection_mmap: Optional[mmap.mmap] = None
        self.last_detection_version = 0
        # ctypes view onto the semaphore inside the mapping. Held for the
        # lifetime of the mapping so its address stays valid; must be released
        # before mmap.close() or Python refuses to unmap an exported buffer.
        self._sem_view: Optional[ctypes.Array] = None
        self._sem_warned = False
        self._negative_frame_warned = False

    def open(self) -> None:
        shm_path = f"/dev/shm{self.detection_shm_name}"
        created = False
        try:
            self.detection_fd = os.open(shm_path, os.O_RDWR)
        except FileNotFoundError:
            self.detection_fd = os.open(shm_path, os.O_CREAT | os.O_RDWR, 0o666)
            os.ftruncate(self.detection_fd, sizeof(CLatestDetectionResult))
            created = True
        self.detection_mmap = mmap.mmap(
            self.detection_fd, sizeof(CLatestDetectionResult),
            mmap.MAP_SHARED, mmap.PROT_WRITE | mmap.PROT_READ,
        )
        self._sem_view = (c_uint8 * _DETECTION_SEM_SIZE).from_buffer(
            self.detection_mmap, _DETECTION_SEM_OFFSET
        )
        if created and librt is not None:
            # Only when this process created the segment. The C side calls
            # sem_init in shm_detection_create; re-initialising a semaphore
            # someone else already set up would discard their state.
            librt.sem_init(addressof(self._sem_view), 1, 0)

    def close(self) -> None:
        # Release the exported view first, otherwise mmap.close() raises
        # BufferError ("cannot close exported pointers exist").
        self._sem_view = None
        if self.detection_mmap:
            self.detection_mmap.close()
            self.detection_mmap = None
        if self.detection_fd is not None:
            os.close(self.detection_fd)
            self.detection_fd = None

    def write_detection_result(
        self, frame_number: int, timestamp_sec: float, detections: list[DetectionDict],
    ) -> None:
        if not self.detection_mmap:
            return
        c_det = CLatestDetectionResult()
        if frame_number < 0:
            # frame_number is uint64_t on the C side, so a negative value does
            # not fail — it lands as 2**64-1. Readers match detections to frames
            # by number (the web monitor draws an overlay only when the two are
            # within 30 frames), so the mismatch is silent: detections keep
            # flowing and simply stop being drawn. Say so instead.
            if not self._negative_frame_warned:
                self._negative_frame_warned = True
                import logging

                logging.warning(
                    "DetectionWriter: negative frame_number %d — writing 0. "
                    "Detections will not match any frame until this is fixed.",
                    frame_number,
                )
            frame_number = 0
        c_det.frame_number = frame_number
        c_det.timestamp = timestamp_sec
        c_det.num_detections = min(len(detections), MAX_DETECTIONS)
        for i, det in enumerate(detections[:MAX_DETECTIONS]):
            c_detection = c_det.detections[i]
            name_bytes = det["class_name"].encode("utf-8")[:31]
            ctypes.memmove(c_detection.class_name, name_bytes, len(name_bytes))
            # bytes beyond len(name_bytes) up to index 31 are already zero
            # because CLatestDetectionResult() zero-initialises its buffer
            c_detection.confidence = det["confidence"]
            c_detection.bbox.x = det["bbox"]["x"]
            c_detection.bbox.y = det["bbox"]["y"]
            c_detection.bbox.w = det["bbox"]["w"]
            c_detection.bbox.h = det["bbox"]["h"]
        self.last_detection_version += 1
        c_det.version = self.last_detection_version
        # Write the payload only. The trailing detection_update_sem must not be
        # overwritten: the Go web_monitor blocks on it (sem_timedwait in
        # internal/webmonitor/shm.go), so rewriting those bytes would corrupt a
        # live synchronisation primitive and lose wakeups.
        self.detection_mmap.seek(0)
        self.detection_mmap.write(bytes(c_det)[:_DETECTION_PAYLOAD_SIZE])
        self.detection_mmap.flush()
        # Signal readers, matching the protocol that the C writer implements in
        # shm_detection_write (shared_memory.c). Without this the reader's
        # sem_timedwait always times out and falls back to version polling.
        if librt is not None and self._sem_view is not None:
            librt.sem_post(addressof(self._sem_view))
        elif not self._sem_warned:
            self._sem_warned = True
            import logging
            logging.warning(
                "librt unavailable: detection readers fall back to version polling"
            )
