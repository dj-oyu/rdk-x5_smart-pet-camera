"""CPU regressions for inference preprocessing and request-scoped thresholds."""
import importlib.util
import sys
from types import SimpleNamespace

import cv2
import numpy as np
import pytest


@pytest.fixture
def detector(monkeypatch):
    # Only stub the vendor loader on machines lacking the native SDK.
    sdk_modules = ("hobot_dnn", "hobot_dnn_rdkx5")
    if not any(name in sys.modules or importlib.util.find_spec(name) for name in sdk_modules):
        monkeypatch.setitem(sys.modules, "hobot_dnn", SimpleNamespace(pyeasy_dnn=None))
    from detection.yolo_detector import YoloDetector
    return YoloDetector.__new__(YoloDetector)


def test_ir_uses_current_image_and_independent_roi_cadence(detector):
    detector.clahe = cv2.createCLAHE(clipLimit=2.0, tileGridSize=(8, 8))
    detector._clahe_phases = {}
    detector.clahe_frequency = 3
    stats = {"clahe_time_total_ms": 0, "frames_clahe_applied": 0, "frames_clahe_skipped": 0}
    detector._brightness_stats = stats
    for i in range(7):
        for roi, offset in (("left", 0), ("right", 100)):
            pixels = np.full((64, 64), offset + i, np.uint8)
            pixels[:, i:i+8] += 30
            result = detector._prepare_ir_nv12(pixels, roi)
            apply = i % 3 == 0
            expected = detector.clahe.apply(cv2.medianBlur(pixels, 3)) if apply else pixels
            np.testing.assert_array_equal(result[:pixels.size].reshape(pixels.shape), expected)
            assert np.all(result[pixels.size:] == 128)
            assert stats["last_clahe_applied"] == apply
    assert (stats["frames_clahe_applied"], stats["frames_clahe_skipped"]) == (6, 8)
    detector.clear_clahe_cache()
    detector._prepare_ir_nv12(pixels, "right")
    assert stats["last_clahe_applied"]


@pytest.mark.parametrize("model_type", ["legacy", "yolo26"])
def test_readonly_threshold_applies_to_both_filters_and_preserves_live_state(detector, model_type):
    detector.score_threshold = 0.65
    detector.model_type = model_type
    detector.reg = 2
    detector.weights_static = np.arange(2, dtype=np.float32)
    detector.input_w = detector.input_h = 32
    detector.strides = [8, 16, 32]
    detector.grids = [np.ones((1, 2), np.float32) for _ in detector.strides]
    detector.grids_yolo26 = dict(zip(detector.strides, detector.grids))
    detector._postprocess_debug_logged = True
    detector.nms_threshold = 0.5
    outputs = []
    for i in range(3):
        cls = np.full((1, 80), -20, dtype=np.float32)
        if i == 0:
            cls[0, 15] = 0  # Cat with probability 0.5.
        if model_type == "legacy":
            outputs.extend([cls, np.zeros((1, 8), np.float32)])
        else:
            outputs.extend([np.ones((1, 4), np.float32), cls])
    detector._forward = lambda tensor: outputs
    image = bytes(32 * 32 * 3 // 2)
    assert detector.detect_nv12_readonly(image, 32, 32) == []
    assert len(detector.detect_nv12_readonly(image, 32, 32, score_threshold=0.3)) == 1
    assert detector.score_threshold == 0.65
    assert detector.detect_nv12_readonly(image, 32, 32) == []
    detector.score_threshold = 0.3
    assert detector.conf_thres_raw == pytest.approx(np.log(0.3 / 0.7))
    assert len(detector.detect_nv12_readonly(image, 32, 32)) == 1
    assert detector.detect_nv12_readonly(image, 32, 32, score_threshold=0.8) == []
    with pytest.raises(ValueError):
        detector.score_threshold = float("nan")
    assert detector.score_threshold == 0.3
