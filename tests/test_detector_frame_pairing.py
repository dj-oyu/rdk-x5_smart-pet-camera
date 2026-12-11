"""Frame publication identity, ROI ownership and camera-specific thresholds."""
from contextlib import contextmanager
from types import SimpleNamespace
from unittest.mock import Mock

import numpy as np
import pytest

from test_detection_filtering import yolo_detector_daemon as module


def frame(camera=1, number=10, version=10, timestamp=100.0):
    return module.ZeroCopyFrame(
        frame_number=number, timestamp_sec=timestamp, camera_id=camera,
        width=2, height=2, brightness_avg=10, share_id=[1, 1],
        plane_size=[4, 2], plane_cnt=2, hb_mem_buf_data=b"buf", version=version,
    )


def test_single_slot_credit_backlog_and_restart(monkeypatch):
    daemon = module.YoloDetectorDaemon("unused")
    published = [
        frame(version=2**32 - 1),
        frame(version=2**32 - 1),
        frame(number=11, version=1),
        frame(number=0, version=1, timestamp=101.0),
        frame(camera=0, number=0, version=1, timestamp=101.0),
    ]
    reader = Mock()
    reader.wait_for_frame.return_value = True
    reader.get_frame.side_effect = published
    daemon.shm_zerocopy = reader
    importer = Mock(return_value=(np.arange(6), np.arange(2), Mock()))
    monkeypatch.setattr(module, "import_nv12_graph_buf", importer)
    frames = daemon._frame_iter()
    assert [next(frames).zc_frame for _ in range(4)] == [published[i] for i in (0, 2, 3, 4)]
    assert importer.call_count == 4


class RoiReader:
    def __init__(self, frames):
        self.frames = iter(frames)
        self.held = False

    @contextmanager
    def locked_roi_frame(self):
        self.held = True
        try:
            yield next(self.frames)
        finally:
            self.held = False

    def wait_for_frame(self, timeout_sec):
        assert not self.held


def test_roi_retries_busy_lock_and_copies_while_held(monkeypatch):
    main = frame()
    roi = frame(version=7)
    reader = RoiReader([None, frame(number=9, timestamp=99), roi])
    y = np.arange(6, dtype=np.uint8)
    released = []

    def release():
        assert reader.held
        released.append(True)
        y[:] = 0

    def import_buf(*_):
        assert reader.held
        return y, y[4:], SimpleNamespace(release=release)

    monkeypatch.setattr(module, "import_nv12_graph_buf", import_buf)
    result = module.YoloDetectorDaemon._read_matching_roi(reader, main, module.time.monotonic() + 1)
    assert result[0] is roi
    np.testing.assert_array_equal(result[1], np.arange(6))
    assert released == [True]
    assert not reader.held


@pytest.mark.parametrize("roi", [
    frame(number=11, timestamp=101), frame(camera=0),
    frame(timestamp=0), frame(version=8, timestamp=99),
])
def test_unmatched_roi_is_never_imported(monkeypatch, roi):
    importer = Mock()
    monkeypatch.setattr(module, "import_nv12_graph_buf", importer)
    assert module.YoloDetectorDaemon._read_matching_roi(RoiReader([roi]), frame(), 0) is None
    importer.assert_not_called()


def test_night_threshold_survives_adaptive_expiry_and_camera_switch(monkeypatch):
    daemon = module.YoloDetectorDaemon("unused", score_threshold=0.5)
    daemon.detector = Mock(score_threshold=0.5)
    daemon.detector.get_roi_regions_720p.return_value = []
    daemon.detector.get_roi_regions.return_value = []
    monkeypatch.setattr(daemon, "_open_roi_readers", lambda: None)
    clock = [20.0]
    monkeypatch.setattr(module.time, "monotonic", lambda: clock[0])
    night = SimpleNamespace(camera_id=1, width=1280, height=720)
    daemon._handle_camera_switch(night)
    assert daemon.detector.score_threshold == pytest.approx(0.35)
    daemon._update_adaptive_threshold(True)
    clock[0] += 4
    daemon._update_adaptive_threshold(True)
    assert daemon.detector.score_threshold == pytest.approx(0.30)
    clock[0] += 30
    daemon._update_adaptive_threshold(False)
    assert daemon.detector.score_threshold == pytest.approx(0.35)
    daemon._handle_camera_switch(SimpleNamespace(camera_id=0, width=640, height=360))
    assert daemon.detector.score_threshold == pytest.approx(0.5)


@pytest.mark.parametrize("moving, expected_readers", [(False, 1), (True, 2)])
def test_night_fetches_other_roi_only_when_yolo_is_due(monkeypatch, moving, expected_readers):
    daemon = module.YoloDetectorDaemon("unused")
    daemon.detector = Mock()
    daemon.detector.get_last_timing.return_value = {"total": 0.0}
    daemon.detection_writer = Mock()
    daemon.scale_x = daemon.scale_y = 1.0
    daemon.roi_readers = [Mock(), Mock()]
    daemon.motion_cooldown = 4 if moving else 0
    read_roi = Mock(return_value=None)
    monkeypatch.setattr(daemon, "_read_matching_roi", read_roi)
    main = frame()
    handle = Mock()

    daemon._run_night_iteration(np.zeros(6, dtype=np.uint8), main, handle, False)

    assert [call.args[0] for call in read_roi.call_args_list] == daemon.roi_readers[:expected_readers]
    handle.release.assert_called_once()
