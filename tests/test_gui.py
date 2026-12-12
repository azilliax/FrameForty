"""The local web interface (`coolscan gui`)."""
import json
import os
import threading
import time
import urllib.error
import urllib.request
from http.server import ThreadingHTTPServer

import pytest

from coolscan.gui import App, make_handler


def test_commands_are_built_from_fixed_options(tmp_path):
    app = App(str(tmp_path), simulate=True)
    act, argv, _ = app.build({"action": "scan", "name": "slide1", "dpi": "1450", "film": "negative",
                              "rotate": 90, "dust": True, "color": True})
    assert act == "scan"
    assert argv[3:] == ["scan", "-o", "slide1.tif", "--proof", "--dpi", "1450", "--negative",
                        "--rotate", "90", "--dust", "--color", "--simulate"]
    _, argv, out = app.build({"action": "preview", "name": "slide1"})
    assert argv[3:6] == ["preview", "-o", "slide1-preview.png"] and out == ["slide1-preview.png"]
    _, argv, _ = app.build({"action": "strip", "name": "roll", "pictures": "1, 3", "dust": False, "color": False})
    assert "--pictures" in argv and "1,3" in argv and "--dust" not in argv and "--color" not in argv
    assert app.build({"action": "eject"})[1][3:] == ["eject", "--simulate"]


@pytest.mark.parametrize("req", [
    {"action": "scan", "name": "../evil"},
    {"action": "scan", "name": "a b"},
    {"action": "scan", "name": "x.tif"},
    {"action": "scan", "dpi": "1234"},
    {"action": "scan", "rotate": 45},
    {"action": "scan", "film": "slide; rm"},
    {"action": "strip", "pictures": "1;2"},
    {"action": "process", "input": "missing.tif"},
    {"action": "process", "input": "../x.tif"},
    {"action": "shell"},
])
def test_bad_requests_refused(tmp_path, req):
    with pytest.raises(ValueError):
        App(str(tmp_path)).build(req)


def test_process_needs_the_raw_scan(tmp_path):
    for f in ("a.tif", "a_final.tif", "a_ir.tif"):
        (tmp_path / f).write_bytes(b"")
    app = App(str(tmp_path))
    assert app.build({"action": "process", "input": "a.tif", "dust": False})[1][3:] == \
        ["process", "a.tif", "--proof", "--no-dust"]
    for bad in ("a_final.tif", "a_ir.tif"):
        with pytest.raises(ValueError):
            app.build({"action": "process", "input": bad})


def test_never_overwrites(tmp_path):
    for f in ("t1-preview.png", "roll_1.tif", "roll_2.tif", "x.tif", "y_final.tif"):
        (tmp_path / f).write_bytes(b"")
    app = App(str(tmp_path))
    assert [app.unique(n) for n in ("t1", "roll", "x", "y", "t1-preview", "new")] == \
        ["t1", "roll-2", "x-2", "y-2", "t1-preview-2", "new"]


@pytest.fixture
def server(tmp_path):
    app = App(str(tmp_path), simulate=True)
    httpd = ThreadingHTTPServer(("127.0.0.1", 0), make_handler(app))
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    yield app, f"http://127.0.0.1:{httpd.server_address[1]}"
    httpd.shutdown()
    httpd.server_close()


def call(url, body=None, token=None):
    req = urllib.request.Request(url, data=None if body is None else json.dumps(body).encode(),
                                 headers={"X-Token": token} if token else {})
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def test_token_required(server):
    app, base = server
    assert call(base + "/")[0] == 403
    assert call(base + "/?t=wrong")[0] == 403
    code, page = call(base + f"/?t={app.token}")
    assert code == 200 and b"<title>Coolscan</title>" in page
    # POST needs the header: a token in the address isn't enough (another page could link it)
    assert call(base + f"/api/run?t={app.token}", {"action": "probe"})[0] == 403
    assert call(base + "/file?name=../../etc/passwd", token=app.token)[0] == 400


def test_simulated_preview_end_to_end(server, tmp_path):
    app, base = server
    code, body = call(base + "/api/run", {"action": "preview", "name": "p"}, app.token)
    assert code == 200, body
    code, body = call(base + "/api/run", {"action": "probe"}, app.token)
    assert code == 400 and b"busy" in body                  # one job at a time
    for _ in range(200):
        state = json.loads(call(base + "/api/job", token=app.token)[1])
        if not state["running"]:
            break
        time.sleep(0.1)
    assert state["rc"] == 0, state["lines"]
    assert state["images"] == ["p-preview.png"]
    code, png = call(base + "/file?name=p-preview.png", token=app.token)
    assert code == 200 and png[:4] == b"\x89PNG"
    files = json.loads(call(base + "/api/files", token=app.token)[1])
    assert [f["name"] for f in files["files"]] == ["p-preview.png"] and files["simulate"]
    assert call(base + "/file?name=p-preview.png")[0] == 403   # no token
