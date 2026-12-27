# SPDX-License-Identifier: GPL-2.0-only
"""`coolscan gui`: a local web interface for the scanner.

A small HTTP server on 127.0.0.1 serves one page (gui.html) and runs the same `coolscan`
commands the CLI does, one at a time, as child processes: the tested command paths, the
keep-awake handling and the error handling stay exactly the same, and a scan that fails
can't take the interface down with it.

Safety: the server only listens on this computer, and every request needs a random token
that is part of the page's address, so other web pages can't start scans. Commands are
built from a fixed set of options (never passed through as text), file names are checked,
and a new scan never overwrites an existing one (it gets a numbered name instead).
"""
from __future__ import annotations

import json
import os
import re
import secrets
import subprocess
import sys
import threading
import time
import webbrowser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_.-]{0,63}$")  # scan names: no paths, no options
SHOW_EXT = (".png", ".jpg", ".jpeg")                  # files the page may display
LIST_EXT = (".tif", ".tiff", ".png", ".jpg", ".jpeg")  # files listed in the folder
# The resolution menu: the LS-40's 2900 dpi divided by 1 to 10 (rounded down), each one a
# resolution it really scans at (tests/test_resolutions.py checks them).
DPIS = (2900, 1450, 966, 725, 580, 483, 414, 362, 322, 290)


class Job:
    """One running (or finished) coolscan command and its output."""

    def __init__(self, action: str, argv: list[str], cwd: str, outputs: list[str]):
        self.action = action
        self.argv = argv
        self.cwd = cwd
        self.outputs = outputs          # files the command is expected to write (for display)
        self.lines: list[str] = []
        self.rc: int | None = None
        self.started = time.time()
        self.ended: float | None = None
        self.stopped = False
        env = dict(os.environ, PYTHONUNBUFFERED="1")
        # the scans folder is the working directory: make sure this copy of the package is found
        pkg_parent = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        env["PYTHONPATH"] = os.pathsep.join(filter(None, [pkg_parent, env.get("PYTHONPATH")]))
        self.proc = subprocess.Popen(argv, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, bufsize=1, env=env)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        assert self.proc.stdout is not None
        for line in self.proc.stdout:
            self.lines.append(line.rstrip("\n"))
        self.rc = self.proc.wait()
        self.ended = time.time()

    @property
    def running(self) -> bool:
        return self.rc is None

    def stop(self):
        """Terminate the command (the page warns that this can leave the scanner hung)."""
        if self.running:
            self.stopped = True
            self.proc.terminate()

    def state(self, since: int = 0) -> dict:
        """The job's state for the page, with the output lines from line `since` on."""
        return dict(action=self.action, running=self.running, rc=self.rc, stopped=self.stopped,
                    lines=self.lines[since:], total=len(self.lines),
                    seconds=round((self.ended or time.time()) - self.started, 1),
                    command=" ".join(self.argv[2:]),
                    images=[f for f in self._images() if os.path.exists(os.path.join(self.cwd, f))])

    def _images(self) -> list[str]:
        """Pictures this job wrote so far, best first: final proofs, proofs, survey, preview."""
        found = []
        for line in self.lines:
            m = re.search(r"Saved [^:]*: (\S+\.png)", line)
            if m:
                found.append(os.path.relpath(os.path.join(self.cwd, m.group(1)), self.cwd))
        found += [o for o in self.outputs if o.lower().endswith(SHOW_EXT)]
        rank = lambda f: (0 if "_final_proof" in f else 1 if "_proof" in f else 2 if "_survey" in f else 3)
        seen, out = set(), []
        for f in sorted(found, key=rank):
            if f not in seen:
                seen.add(f)
                out.append(f)
        return out


class App:
    """The interface's state: the scans folder, the access token and the current job."""

    def __init__(self, folder: str, simulate: bool = False, sim_args: list[str] | None = None):
        self.folder = os.path.abspath(folder)
        self.simulate = simulate
        self.sim_args = sim_args or []
        self.token = secrets.token_urlsafe(18)
        self.job: Job | None = None
        self.lock = threading.Lock()

    # ------------------------------------------------------------ commands
    def unique(self, name: str) -> str:
        """`name`, or name-2, name-3 ... so no earlier scan is overwritten. A scan's files are
        NAME.tif / .png, NAME_<picture>.tif (strips) and NAME[_<picture>]_final / _ir / _proof /
        _survey / _mask; previews are NAME-preview.png."""
        def taken(n):
            pat = re.compile(re.escape(n) + r"(\.|_(\d+|final|ir|proof|survey|mask)\b)", re.I)
            return any(pat.match(f) for f in os.listdir(self.folder))
        if not taken(name):
            return name
        k = 2
        while taken(f"{name}-{k}"):
            k += 1
        return f"{name}-{k}"

    def build(self, req: dict) -> tuple[str, list[str], list[str]]:
        """(action, argv, expected outputs) from a request, or ValueError."""
        action = req.get("action")
        base = [sys.executable, "-m", "coolscan"]
        common = (["--simulate"] + self.sim_args) if self.simulate else []
        if action in ("probe", "devices", "eject", "load"):
            return action, base + [action] + common, []

        film = req.get("film", "auto")
        if film not in ("auto", "negative", "positive"):
            raise ValueError("film must be auto, negative or positive")
        film_args = {"auto": [], "negative": ["--negative"], "positive": ["--positive"]}[film]

        if action == "process":
            src = req.get("input", "")
            path = self.inside(src)
            if not src.lower().endswith((".tif", ".tiff")) or not os.path.isfile(path):
                raise ValueError("choose a raw scan (.tif) to process")
            if re.search(r"_(final|ir)\.tiff?$", src, re.I):
                raise ValueError("choose the raw scan, not its _final or _ir file")
            args = ["process", src, "--proof"] + film_args
            if not req.get("dust", True):
                args.append("--no-dust")
            if not req.get("color", True):
                args.append("--no-color")
            stem = os.path.splitext(src)[0]
            return action, base + args, [stem + "_final_proof.png"]

        name = req.get("name") or time.strftime("scan_%Y%m%d_%H%M%S")
        if not NAME_RE.match(name) or name.lower().endswith(LIST_EXT):
            raise ValueError("name: letters, digits, - _ and . only (no extension)")
        dpi = req.get("dpi")
        dpi_args = []
        if dpi not in (None, "", "auto"):
            if int(dpi) not in DPIS:
                raise ValueError(f"dpi must be one of {DPIS}")
            dpi_args = ["--dpi", str(int(dpi))]
        rotate = int(req.get("rotate", 0))
        if rotate not in (0, 90, 180, 270):
            raise ValueError("rotate must be 0, 90, 180 or 270")
        rot_args = ["--rotate", str(rotate)] if rotate else []

        if action == "preview":
            name = self.unique(name + "-preview")
            return action, base + ["preview", "-o", name + ".png"] + dpi_args + film_args + rot_args + common, \
                [name + ".png"]

        if action in ("scan", "strip"):
            name = self.unique(name)
            args = [action, "-o", name + ".tif", "--proof"] + dpi_args + film_args + rot_args
            if req.get("dust", True):
                args.append("--dust")           # implies --infrared
            elif req.get("infrared"):
                args.append("--infrared")
            if req.get("color", True):
                args.append("--color")
            if action == "strip":
                pics = str(req.get("pictures") or "").replace(" ", "")
                if pics:
                    if not re.fullmatch(r"\d{1,2}(,\d{1,2})*", pics):
                        raise ValueError("pictures: numbers separated by commas, e.g. 1,3")
                    args += ["--pictures", pics]
                if req.get("survey_only"):
                    args.append("--survey-only")
            return action, base + args + common, []
        raise ValueError(f"unknown action {action!r}")

    def start(self, req: dict) -> dict:
        """Start the job a request asks for; ValueError if one is still running or the request is bad."""
        with self.lock:
            if self.job and self.job.running:
                raise ValueError("the scanner is busy: wait for the current job to finish")
            action, argv, outputs = self.build(req)
            self.job = Job(action, argv, self.folder, outputs)
            return self.job.state()

    def inside(self, rel: str) -> str:
        """Absolute path of `rel`, which must lie in the folder (one subfolder deep at most)."""
        if not rel or rel.startswith(("/", "\\")) or ".." in rel.replace("\\", "/").split("/"):
            raise ValueError("bad file name")
        path = os.path.abspath(os.path.join(self.folder, rel))
        if os.path.commonpath([path, self.folder]) != self.folder or rel.count("/") > 1:
            raise ValueError("bad file name")
        return path

    def files(self) -> list[dict]:
        """Pictures in the folder and its subfolders (one level), newest first, at most 400."""
        out = []
        for root in [self.folder] + [os.path.join(self.folder, d) for d in sorted(os.listdir(self.folder))
                                     if os.path.isdir(os.path.join(self.folder, d)) and not d.startswith(".")]:
            for f in os.listdir(root):
                if f.lower().endswith(LIST_EXT) and not f.startswith("."):
                    p = os.path.join(root, f)
                    st = os.stat(p)
                    out.append(dict(name=os.path.relpath(p, self.folder), size=st.st_size, mtime=st.st_mtime))
        out.sort(key=lambda d: -d["mtime"])
        return out[:400]


def make_handler(app: App):
    """The HTTP request handler class for `app`."""
    page = open(os.path.join(os.path.dirname(__file__), "gui.html"), encoding="utf-8").read()

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *a):  # quiet
            pass

        def _send(self, code, body, ctype="application/json"):
            data = body if isinstance(body, bytes) else (json.dumps(body) if ctype == "application/json"
                                                         else body).encode()
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            self.end_headers()
            self.wfile.write(data)

        def _authorised(self, q):
            """Whether the request carries the token (X-Token header, or ?t= in `q`)."""
            tok = self.headers.get("X-Token") or (q.get("t") or [""])[0]
            return secrets.compare_digest(tok, app.token)

        def do_GET(self):
            u = urlparse(self.path)
            q = parse_qs(u.query)
            if not self._authorised(q):
                return self._send(403, "Open the address printed by `coolscan gui`.", "text/plain")
            try:
                if u.path == "/":
                    return self._send(200, page, "text/html; charset=utf-8")
                if u.path == "/api/job":
                    since = int((q.get("since") or ["0"])[0])
                    return self._send(200, app.job.state(since) if app.job else {"running": False, "none": True})
                if u.path == "/api/files":
                    return self._send(200, {"folder": app.folder, "files": app.files(),
                                            "simulate": app.simulate, "dpis": DPIS})
                if u.path == "/file":
                    rel = (q.get("name") or [""])[0]
                    path = app.inside(rel)
                    if not rel.lower().endswith(SHOW_EXT) or not os.path.isfile(path):
                        return self._send(404, {"error": "not found"})
                    ctype = "image/png" if rel.lower().endswith(".png") else "image/jpeg"
                    return self._send(200, open(path, "rb").read(), ctype)
            except ValueError as e:
                return self._send(400, {"error": str(e)})
            return self._send(404, {"error": "not found"})

        def do_POST(self):
            u = urlparse(self.path)
            if not self._authorised({}):        # header only for POST
                return self._send(403, {"error": "forbidden"})
            try:
                n = int(self.headers.get("Content-Length") or 0)
                req = json.loads(self.rfile.read(n) or b"{}") if n else {}
                if u.path == "/api/run":
                    return self._send(200, app.start(req))
                if u.path == "/api/stop":
                    if app.job:
                        app.job.stop()
                    return self._send(200, {"ok": True})
            except (ValueError, json.JSONDecodeError) as e:
                return self._send(400, {"error": str(e)})
            return self._send(404, {"error": "not found"})

    return Handler


def serve(folder: str = ".", port: int = 0, browser: bool = True, simulate: bool = False,
          sim_args: list[str] | None = None) -> int:
    """Run the interface until Ctrl+C; port 0 = any free port. Returns the exit code."""
    app = App(folder, simulate, sim_args)
    httpd = ThreadingHTTPServer(("127.0.0.1", port), make_handler(app))
    url = f"http://127.0.0.1:{httpd.server_address[1]}/?t={app.token}"
    print(f"Coolscan is running at {url}")
    print(f"Scans are saved in {app.folder}. Press Ctrl+C to quit.", flush=True)
    if browser:
        threading.Timer(0.5, lambda: webbrowser.open(url)).start()
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping.")
        if app.job and app.job.running:
            print("A job is still running; it is left to finish.")
    finally:
        httpd.server_close()
    return 0
