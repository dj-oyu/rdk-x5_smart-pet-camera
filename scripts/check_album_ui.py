# /// script
# requires-python = ">=3.10"
# dependencies = ["playwright"]
# ///
"""Browser regression checks against mocked APIs; never touches camera data or paid APIs.

Build src/ai-pyramid/ui first. Install Chromium with `uv run --with playwright
playwright install chromium`, then run `uv run scripts/check_album_ui.py`.
BROWSER_EXECUTABLE optionally selects an existing Chromium binary.
"""

import json
import os
import threading
from pathlib import Path
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs
from playwright.sync_api import sync_playwright, expect

ROOT = Path(__file__).resolve().parents[1]
DIST = ROOT / "src/ai-pyramid/ui/dist"
SVG = '<svg xmlns="http://www.w3.org/2000/svg" width="848" height="496"><rect width="848" height="496" fill="white"/></svg>'


class Static(BaseHTTPRequestHandler):
    def do_GET(self):
        path = urlparse(self.path).path
        f = (
            DIST / path.removeprefix("/app/")
            if path.startswith("/app/") and "." in path
            else DIST / "index.html"
        )
        if not f.is_file():
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header(
            "Content-Type",
            "text/css"
            if f.suffix == ".css"
            else "application/javascript"
            if f.suffix == ".js"
            else "text/html",
        )
        self.end_headers()
        self.wfile.write(f.read_bytes())

    def log_message(self, *args):
        pass


server = ThreadingHTTPServer(("127.0.0.1", 0), Static)
threading.Thread(target=server.serve_forever, daemon=True).start()
origin = f"http://127.0.0.1:{server.server_port}"
frame = dict(
    id=1,
    filename="feeding_00000001_848x496.webp",
    width=848,
    height=496,
    captured_at=None,
    status="pending",
    source="camera",
    annotation_count=1,
    created_at="2026-01-01",
    is_bg_ref=False,
    bg_score=None,
)
annotation = dict(
    id=1,
    frame_id=1,
    class_label="mike",
    x_center=0.5,
    y_center=0.5,
    width=0.4,
    height=0.4,
    created_at="2026-01-01",
)
event = dict(
    id=1,
    source_filename="comic.jpg",
    observed_at="2026-01-01T00:00:00Z",
    summary="test",
    status="valid",
    pet_id="mike",
    behavior="eating",
)
detection = dict(
    id=1,
    photo_id=1,
    panel_index=0,
    bbox_x=10,
    bbox_y=10,
    bbox_w=100,
    bbox_h=100,
    yolo_class="cat",
    pet_class="mike",
    pet_id_override="mike",
    confidence=0.9,
    detected_at="2026-01-01",
    det_level=2,
    model="test",
)
frames_fixture = [frame]
errors = []
writes = []
pending = []
delay = {"details": False, "save": False}
scans = []
empty_detections = {"enabled": False}


def api(route):
    req = route.request
    url = urlparse(req.url)
    path = url.path

    def respond(data, status=200):
        route.fulfill(
            status=status, content_type="application/json", body=json.dumps(data)
        )

    if req.method in ("PATCH", "PUT"):
        writes.append((path, req.post_data_json))
        if path.endswith("/status"):
            next(f for f in frames_fixture if f["id"] == int(path.split("/")[-2]))[
                "status"
            ] = req.post_data_json["status"]
        if delay["save"] and path.endswith("/annotations"):
            pending.append(route)
            return
        respond({"ok": True})
        return
    if path == "/api/events":
        route.fulfill(content_type="text/event-stream", body=": test\n\n")
        return
    if path.endswith("/image") or path == "/api/photos/comic.jpg":
        route.fulfill(content_type="image/svg+xml", body=SVG)
        return
    if path == "/api/photos":
        respond({"events": [event], "total": 1})
        return
    if path == "/api/detections/1":
        respond([] if empty_detections["enabled"] else [detection])
        return
    if path == "/api/event/1":
        respond(event)
        return
    if path == "/api/training/frames":
        status = parse_qs(url.query).get("status", [""])[0]
        frames = [
            dict(f) for f in frames_fixture if not status or status == f["status"]
        ]
        query = parse_qs(url.query)
        start = int(query.get("offset", ["0"])[0])
        limit = int(query.get("limit", ["50"])[0])
        respond({"frames": frames[start : start + limit], "total": len(frames)})
        return
    if path.startswith("/api/training/frames/") and path.split("/")[-1].isdigit():
        if delay["details"]:
            pending.append(route)
            return
        respond(
            {
                "frame": next(
                    f for f in frames_fixture if f["id"] == int(path.split("/")[-1])
                ),
                "annotations": [annotation],
            }
        )
        return
    if path.endswith("/motion"):
        respond({"motion_bboxes": [{"x": 200, "y": 100, "w": 400, "h": 250}]})
        return
    if path == "/api/training/stats":
        respond(
            {
                "total": 1,
                "pending": int(frame["status"] == "pending"),
                "approved": int(frame["status"] == "approved"),
                "rejected": 0,
                "total_annotations": 1,
                "class_counts": [],
            }
        )
        return
    if path == "/api/training/bg/status":
        respond({"model_exists": False, "bg_ref_count": 0, "stale": False})
        return
    if path == "/api/pet-names":
        respond({"mike": "三毛", "chatora": "茶トラ"})
        return
    if path == "/api/behaviors":
        respond([])
        return
    if path == "/api/daily-summary":
        respond({"summary": "test", "photo_count": 1})
        return
    if path.startswith("/api/detect-now/"):
        scans.append(path)
        respond({"ok": True})
        return
    respond({})


with sync_playwright() as p:
    browser = p.chromium.launch(
        executable_path=os.environ.get("BROWSER_EXECUTABLE"),
        headless=True,
        args=["--no-sandbox", "--disable-dev-shm-usage"],
    )
    page = browser.new_page(viewport={"width": 1280, "height": 1000})
    page.on("pageerror", lambda e: errors.append(str(e)))
    page.route("**/api/**", api)
    page.goto(origin + "/app?embed=petcamera")
    expect(page.locator(".compact-bar")).to_contain_text("Recent Events")
    page.locator(".event-card").first.click()
    page.locator(".detail-edit-btn").click(force=True)
    page.get_by_role("button", name="invalid", exact=True).click()
    page.locator(".edit-save").click()
    expect(page.locator(".detail-edit-btn")).to_be_visible()
    page.locator(".detail-edit-btn").click(force=True)
    page.get_by_role("button", name="valid", exact=True).click()
    page.locator(".edit-save").click()
    expect(page.locator(".detail-edit-btn")).to_be_visible()
    assert [
        body["is_valid"] for path, body in writes if path == "/api/photos/comic.jpg"
    ] == [False, True]
    page.goto(origin + "/app/identity-eval")
    expect(page.locator(".eval-card")).to_have_count(1)
    page.get_by_role("button", name="2匹とも", exact=True).click()
    assert writes[-1][1] == {"pet_id_override": "both"}
    page.goto(origin + "/app/annotate")
    expect(page.locator(".frame-card")).to_have_count(1)
    delay["details"] = True
    page.locator(".frame-thumb").click()
    expect(page.locator("canvas")).to_be_visible()
    page.keyboard.press("Control+s")
    page.wait_for_timeout(100)
    assert not any(x[0].endswith("/annotations") for x in writes), (
        "saved before loading annotations"
    )
    assert len(pending) == 1
    delay["details"] = False
    pending.pop().fulfill(
        content_type="application/json",
        body=json.dumps({"frame": frame, "annotations": [annotation]}),
    )
    expect(page.locator(".bbox-count")).to_contain_text("1 boxes")
    expect(page.locator(".btn-approve")).to_be_enabled()
    # Adding a second box with a touch pointer must preserve the first box's class.
    page.locator(".bbox-item").first.click()
    page.get_by_role("button", name="別の猫の枠を描く", exact=True).click()
    page.get_by_role("button", name="茶トラ", exact=True).click()
    canvas = page.locator("canvas")
    rect = canvas.bounding_box()
    assert rect["height"] > 200
    assert canvas.evaluate("e => getComputedStyle(e).touchAction") == "none"
    cdp = page.context.new_cdp_session(page)
    for kind, x, y in [
        ("touchStart", 0.4, 0.4),
        ("touchMove", 0.6, 0.6),
        ("touchEnd", 0.6, 0.6),
    ]:
        cdp.send(
            "Input.dispatchTouchEvent",
            {
                "type": kind,
                "touchPoints": []
                if kind == "touchEnd"
                else [
                    {
                        "x": rect["x"] + rect["width"] * x,
                        "y": rect["y"] + rect["height"] * y,
                    }
                ],
            },
        )
    expect(page.locator(".bbox-count")).to_contain_text("2 boxes")
    delay["save"] = True
    page.locator(".btn-save").click()
    expect(page.locator(".btn-save")).to_be_disabled()
    page.locator(".bbox-del").first.click()
    page.wait_for_timeout(100)
    expect(page.locator(".bbox-count")).to_contain_text("2 boxes")
    assert writes[-1][1][0]["class_label"] == "mike"
    assert writes[-1][1][1]["class_label"] == "chatora"
    delay["save"] = False
    pending.pop().fulfill(content_type="application/json", body="{}")
    expect(page.locator(".btn-approve")).to_be_enabled()
    page.locator(".btn-approve").click()
    expect(page.locator(".btn-approve")).to_have_class("btn-approve active")
    page.locator(".btn-back").click()
    expect(page.locator(".frame-card")).to_have_count(0)
    page.screenshot(path="/tmp/album-restored-training.png", full_page=True)
    empty_detections["enabled"] = True
    page.goto(origin + "/app?embed=petcamera")
    page.locator(".event-card").first.click()
    page.wait_for_timeout(7200)
    assert len(scans) == 1, f"empty detection repeated: {scans}"
    frame["status"] = "pending"
    page.goto(origin + "/app/annotate")
    delay["details"] = True
    page.locator(".frame-thumb").click()
    page.wait_for_timeout(100)
    pending.pop().fulfill(status=502, content_type="application/json", body="{}")
    expect(page.get_by_role("alert")).to_contain_text("アノテーションを読み込めません")
    before = len(writes)
    page.keyboard.press("Control+s")
    page.wait_for_timeout(100)
    assert len(writes) == before, "saved after annotation load failed"
    delay["details"] = False
    frames_fixture[:] = [
        dict(frame, id=i, status="pending", filename=f"feeding_{i:08}_848x496.webp")
        for i in range(1, 22)
    ]
    page.goto(origin + "/app/annotate")
    expect(page.locator(".frame-card")).to_have_count(20)
    page.get_by_role("button", name="Next", exact=True).click()
    expect(page.locator(".frame-card")).to_have_count(1)
    page.locator(".frame-thumb").click()
    expect(page.locator(".btn-approve")).to_be_enabled()
    page.locator(".btn-approve").click()
    expect(page.locator(".btn-approve")).to_have_class("btn-approve active")
    page.locator(".btn-back").click()
    expect(page.locator(".frame-card")).to_have_count(20)
    # Shrinking a filtered page must not skip or repeat a frame at its boundary.
    for f in frames_fixture:
        f["status"] = "pending"
    page.goto(origin + "/app/annotate")
    page.locator(".frame-thumb").first.click()
    expect(page.locator(".btn-approve")).to_be_enabled()
    page.locator(".btn-approve").click()
    expect(page.locator(".btn-approve")).to_have_class("btn-approve active")
    for i in range(19):
        page.locator(".btn-nav").last.click()
        expect(page.locator(".annotate-filename")).to_contain_text(
            f"feeding_{i + 2:08}"
        )
    page.locator(".btn-nav").last.click()
    expect(page.locator(".annotate-filename")).to_contain_text("feeding_00000021")
    page.locator(".btn-nav").first.click()
    expect(page.locator(".annotate-filename")).to_contain_text("feeding_00000020")
    page.locator(".btn-nav").last.click()
    expect(page.locator(".annotate-filename")).to_contain_text("feeding_00000021")
    page.locator(".btn-back").click()
    expect(page.locator(".frame-card")).to_have_count(20)
    # Two removals make the adjacent navigation windows overlap by two rows.
    frames_fixture[:] = [
        dict(frame, id=i, status="pending", filename=f"feeding_{i:08}_848x496.webp")
        for i in range(1, 23)
    ]
    page.goto(origin + "/app/annotate")
    page.locator(".frame-thumb").first.click()
    for i in range(2):
        expect(page.locator(".btn-approve")).to_be_enabled()
        page.locator(".btn-approve").click()
        expect(page.locator(".btn-approve")).to_have_class("btn-approve active")
        page.locator(".btn-nav").last.click()
        expect(page.locator(".annotate-filename")).to_contain_text(
            f"feeding_{i + 2:08}"
        )
    for i in range(18):
        page.locator(".btn-nav").last.click()
        expect(page.locator(".annotate-filename")).to_contain_text(
            f"feeding_{i + 4:08}"
        )
    page.locator(".btn-nav").first.click()
    expect(page.locator(".annotate-filename")).to_contain_text("feeding_00000020")
    page.locator(".btn-back").click()
    expect(page.locator(".frame-card")).to_have_count(20)
    assert not errors, errors
    print(
        json.dumps(
            {
                "status": "PASS",
                "checks": [
                    "embedded-render",
                    "metadata-save-and-revert",
                    "identity-label-both",
                    "no-save-before-load",
                    "touch-and-overlap-drawing",
                    "no-edits-during-save",
                    "approved-state-and-filter",
                    "filtered-last-page-clamps",
                    "filtered-page-boundary-navigation",
                    "filtered-offset-list-return",
                    "overlapping-previous-windows",
                    "empty-detection-scans-once",
                    "no-save-after-load-failure",
                ],
                "page_errors": errors,
            },
            ensure_ascii=False,
        )
    )
    browser.close()
server.shutdown()
