import hashlib
import http.server
import json
import os
import re
import shlex
import threading
import time
import urllib.parse

from desktop_gpu import (
    open_vm_and_shell,
    parse_json_array,
    parse_wm_log,
    read_wm_pid,
    wait_for_session,
)
from gpu_vkcube import (
    extract_ctx_ids,
    parse_surface_buffers,
)
from gpu_wayland_egl import classify_renderer
from gpu_wgpu_window import exact_window_rect

FIREFOX_DIR = "/tmp/firefox-gpu"
CHANNEL_DIFF_TOL = 8
MAX_DIFF_FRACTION = 0.02
ANIM_FRAMES = 60
STOP_POLL_LIMIT = 150
WINDOW_POLL_LIMIT = 240
BEACON_TIMEOUT_S = 120.0
ANIM_TIMEOUT_S = 120.0
MAX_BEACONS = 64
MAX_FRAME_SAMPLES = 4096
TRACE_EVENTS = (
    "virtio_gpu_cmd_ctx_submit",
    "virtio_gpu_fence_resp",
    "virtio_gpu_cmd_set_scanout_blob",
    "virtio_gpu_cmd_res_create_blob",
)
NON_GFX_PREFS = (
    'user_pref("datareporting.policy.firstRunURL", "");',
    'user_pref("datareporting.policy.dataSubmissionEnabled", false);',
    'user_pref("browser.startup.homepage_override.mstone", "ignore");',
    'user_pref("browser.aboutwelcome.enabled", false);',
    'user_pref("browser.shell.checkDefaultBrowser", false);',
    'user_pref("ui.prefersReducedMotion", 1);',
)


def build_test_page(anim_frames, probe_webgl=False):
    webgl_fn = (
        """function probeWebGL() {
  var out = { webgl_context: false, webgl_renderer: "unknown", webgl_unmasked_renderer: "unknown" };
  try {
    var c = document.createElement("canvas");
    var gl = c.getContext("webgl2") || c.getContext("webgl");
    if (gl) {
      out.webgl_context = true;
      var r = gl.getParameter(gl.RENDERER);
      if (r) out.webgl_renderer = String(r);
      var ext = gl.getExtension("WEBGL_debug_renderer_info");
      if (ext) {
        var ur = gl.getParameter(ext.UNMASKED_RENDERER_WEBGL);
        if (ur) out.webgl_unmasked_renderer = String(ur);
      }
    }
  } catch (e) {
    out.webgl_error = String(e);
  }
  return out;
}
"""
        if probe_webgl
        else ""
    )
    static_payload = '{ stage: "static", webgl: probeWebGL() }' if probe_webgl else '{ stage: "static" }'
    return f"""<!doctype html>
<html>
<head>
<meta charset="utf-8">
<title>ferrion-firefox-gpu-check</title>
<style>
html, body {{
  margin: 0;
  padding: 0;
  width: 100%;
  height: 100%;
  overflow: hidden;
  background: #1f8a4c;
  font-family: sans-serif;
}}
#header {{
  padding: 24px 32px;
  color: #ffffff;
  font-size: 36px;
  font-weight: 700;
}}
#bands {{
  display: flex;
  gap: 16px;
  padding: 0 32px;
  height: 160px;
}}
.band {{
  flex: 1;
}}
#b1 {{ background: #d97706; }}
#b2 {{ background: #2563eb; }}
#b3 {{ background: #dc2626; }}
#track {{
  margin: 32px;
  height: 48px;
  background: #111827;
  position: relative;
}}
#bar {{
  position: absolute;
  left: 0;
  top: 4px;
  width: 80px;
  height: 40px;
  background: #facc15;
}}
</style>
</head>
<body>
<div id="header">FerrionOS GP9</div>
<div id="bands">
  <div id="b1" class="band"></div>
  <div id="b2" class="band"></div>
  <div id="b3" class="band"></div>
</div>
<div id="track"><div id="bar"></div></div>
<script>
{webgl_fn}function postBeacon(payload) {{
  return fetch("/beacon", {{
    method: "POST",
    headers: {{ "Content-Type": "application/json" }},
    body: JSON.stringify(payload)
  }}).catch(function() {{}});
}}

function runAnim(targetFrames) {{
  var bar = document.getElementById("bar");
  var track = document.getElementById("track");
  var maxLeft = Math.max(16, track.clientWidth - 88);
  var deltas = [];
  var lastTs = null;
  var count = 0;
  function step(ts) {{
    if (lastTs !== null) {{
      deltas.push(ts - lastTs);
    }}
    lastTs = ts;
    var pos = Math.round(((count % 30) / 29) * maxLeft);
    bar.style.left = pos + "px";
    count += 1;
    if (count <= targetFrames) {{
      requestAnimationFrame(step);
    }} else {{
      deltas.sort(function(a, b) {{ return a - b; }});
      var sum = 0;
      for (var i = 0; i < deltas.length; i++) sum += deltas[i];
      var p50 = deltas.length ? deltas[Math.floor(deltas.length * 0.5)] : 0;
      var p95 = deltas.length ? deltas[Math.min(deltas.length - 1, Math.floor(deltas.length * 0.95))] : 0;
      var mean = deltas.length ? (sum / deltas.length) : 0;
      postBeacon({{
        stage: "anim",
        frames: deltas.length,
        raf_p50_ms: Number(p50.toFixed(3)),
        raf_p95_ms: Number(p95.toFixed(3)),
        raf_mean_ms: Number(mean.toFixed(3)),
        raf_max_ms: deltas.length ? Number(deltas[deltas.length - 1].toFixed(3)) : 0
      }});
    }}
  }}
  requestAnimationFrame(step);
}}

var pollCount = 0;
function pollAnim() {{
  pollCount += 1;
  if (pollCount > 480) return;
  fetch("/stage").then(function(r) {{ return r.text(); }}).then(function(txt) {{
    if (txt.trim() === "anim") {{
      runAnim({anim_frames});
    }} else {{
      setTimeout(pollAnim, 250);
    }}
  }}).catch(function() {{
    setTimeout(pollAnim, 250);
  }});
}}

window.addEventListener("load", function() {{
  requestAnimationFrame(function() {{
    requestAnimationFrame(function() {{
      postBeacon({static_payload});
      setTimeout(pollAnim, 250);
    }});
  }});
}});
</script>
</body>
</html>
"""


class PageServer:
    def __init__(self, page_html):
        self.page_bytes = page_html.encode("utf-8")
        self.stage = "static"
        self.beacons = []
        self._lock = threading.Lock()
        self._event = threading.Event()
        parent = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                return

            def do_GET(self):
                path = urllib.parse.urlsplit(self.path).path
                if path == "/page.html":
                    self.send_response(200)
                    self.send_header("Content-Type", "text/html; charset=utf-8")
                    self.send_header("Cache-Control", "no-store")
                    self.send_header("Content-Length", str(len(parent.page_bytes)))
                    self.end_headers()
                    self.wfile.write(parent.page_bytes)
                    return
                if path == "/stage":
                    with parent._lock:
                        body = (parent.stage + "\n").encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "text/plain")
                    self.send_header("Cache-Control", "no-store")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()

            def do_POST(self):
                path = urllib.parse.urlsplit(self.path).path
                if path != "/beacon":
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                length = int(self.headers.get("Content-Length", "0"))
                if length > 262144:
                    self.send_response(413)
                    self.end_headers()
                    return
                raw = self.rfile.read(length) if length > 0 else b""
                try:
                    payload = json.loads(raw.decode("utf-8"))
                except (UnicodeDecodeError, ValueError):
                    payload = {"raw": raw.decode("utf-8", errors="replace")}
                with parent._lock:
                    if len(parent.beacons) < MAX_BEACONS:
                        parent.beacons.append(payload)
                parent._event.set()
                body = b"ok\n"
                self.send_response(200)
                self.send_header("Content-Type", "text/plain")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

        self._server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self._server.daemon_threads = True
        self.port = self._server.server_address[1]
        self._thread = threading.Thread(target=self._server.serve_forever, daemon=True)
        self._thread.start()

    def reset(self):
        with self._lock:
            self.stage = "static"
            self.beacons = []
            self._event.clear()

    def set_stage(self, stage):
        with self._lock:
            self.stage = stage

    def wait_beacon(self, stage_name, timeout_s):
        deadline = time.monotonic() + timeout_s
        for _ in range(WINDOW_POLL_LIMIT * 4):
            with self._lock:
                for item in self.beacons:
                    if isinstance(item, dict) and item.get("stage") == stage_name:
                        return item
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            self._event.wait(min(0.25, remaining))
            self._event.clear()
        return None

    def close(self):
        self._server.shutdown()
        self._server.server_close()
        self._thread.join(timeout=5)


def parse_glxtest_output(output):
    lines = [line.strip() for line in output.splitlines() if line.strip() != ""]
    known_keys = {
        "VENDOR",
        "RENDERER",
        "VERSION",
        "TFP",
        "DRI_DRIVER",
        "TEST_TYPE",
        "MESA_ACCELERATED",
        "MESA_VENDOR_ID",
        "MESA_DEVICE_ID",
        "PCI_VENDOR_ID",
        "PCI_DEVICE_ID",
        "WARNING",
        "ERROR",
        "DRM_RENDERDEVICE",
    }
    parsed = {
        "warnings": [],
        "errors": [],
        "values": {},
    }
    idx = 0
    while idx < len(lines):
        key = lines[idx]
        if key in known_keys and idx + 1 < len(lines):
            val = lines[idx + 1]
            if key == "WARNING":
                parsed["warnings"].append(val)
            elif key == "ERROR":
                parsed["errors"].append(val)
            else:
                parsed["values"][key] = val
            idx += 2
        else:
            idx += 1
    renderer = parsed["values"].get("RENDERER", "")
    parsed["test_type"] = parsed["values"].get("TEST_TYPE")
    parsed["dri_driver"] = parsed["values"].get("DRI_DRIVER")
    parsed["mesa_accelerated"] = parsed["values"].get("MESA_ACCELERATED")
    parsed["renderer"] = renderer
    parsed["renderer_kind"] = classify_renderer(renderer)
    parsed["pci_ids_empty"] = (
        "PCI_VENDOR_ID" not in parsed["values"] and "PCI_DEVICE_ID" not in parsed["values"]
    )
    return parsed


def parse_process_log(text):
    rows = []
    gpu_pids = []
    for line in text.splitlines()[:MAX_FRAME_SAMPLES]:
        low = line.lower()
        if "process" not in low and "pid" not in low and "gpu" not in low:
            continue
        rows.append(line.strip())
        if re.search(r"\btype\s*=\s*gpu\b|\bgpu\s+process\b|\(gpu\)", low):
            gpu_pids.append(line.strip())
    return {
        "line_count": len(rows),
        "gpu_process_lines": gpu_pids,
        "gpu_process_started": len(gpu_pids) > 0,
    }


def parse_firefox_render_log(text):
    egl_hits = []
    swgl_hits = []
    native_hits = []
    dmabuf_notes = []
    firefox_dmabuf_state = "disabled"
    wr_procs = set()
    for line in text.splitlines():
        if "RenderCompositorEGL::RenderCompositorEGL" in line:
            egl_hits.append(line.strip())
        if "RenderCompositorSWGL::RenderCompositorSWGL" in line:
            swgl_hits.append(line.strip())
        if "RenderCompositorNative" in line and "::Create" in line:
            native_hits.append(line.strip())
        if "RenderCompositor" in line:
            proc_match = re.search(r"\[(Parent|GPU)\s+\d+:", line)
            if proc_match:
                wr_procs.add(proc_match.group(1).lower())
        if "DMABuf is enabled" in line:
            firefox_dmabuf_state = "enabled"
            if len(dmabuf_notes) < 8:
                dmabuf_notes.append(line.strip())
        elif any(
            marker in line
            for marker in (
                "missing DRM render device",
                "dmabuf isn't available",
                "GbmLib is not available",
                "failed to init DMABufDevice",
            )
        ):
            if firefox_dmabuf_state != "enabled":
                firefox_dmabuf_state = "disabled"
            if len(dmabuf_notes) < 8:
                dmabuf_notes.append(line.strip())
    mode = "unknown"
    if egl_hits and not swgl_hits:
        mode = "webrender-egl"
    elif swgl_hits and not egl_hits:
        mode = "webrender-software"
    elif egl_hits and swgl_hits:
        mode = "mixed"
    return {
        "compositor_mode": mode,
        "egl_compositor_count": len(egl_hits),
        "swgl_compositor_count": len(swgl_hits),
        "native_compositor_count": len(native_hits),
        "native_compositor_off": len(native_hits) == 0,
        "firefox_dmabuf_feature": firefox_dmabuf_state,
        "firefox_dmabuf_notes": dmabuf_notes,
        "webrender_processes": sorted(wr_procs),
    }


def parse_wm_frames_since(wm_log, start_idx):
    pattern = re.compile(
        r"FERRION_FRAME\s+frame=(\d+)\s+started_us=(\d+)\s+completed_us=(\d+)\s+"
        r"mode=(\S+)\s+composite_us=(\d+)\s+sync_wait_us=(\d+)\s+copy_us=(\d+)"
    )
    frames = []
    for match in pattern.finditer(wm_log):
        frame_no = int(match.group(1))
        if frame_no < start_idx:
            continue
        started = int(match.group(2))
        completed = int(match.group(3))
        frames.append(
            {
                "frame": frame_no,
                "frame_us": max(0, completed - started),
                "composite_us": int(match.group(5)),
                "copy_us": int(match.group(7)),
            }
        )
        if len(frames) >= MAX_FRAME_SAMPLES:
            break
    if not frames:
        return {"count": 0}
    f_vals = sorted(item["frame_us"] for item in frames)
    c_vals = sorted(item["composite_us"] for item in frames)
    copy_max = max(item["copy_us"] for item in frames)
    n = len(frames)
    return {
        "count": n,
        "frame_p50_ms": round(f_vals[n // 2] / 1000.0, 3),
        "frame_p99_ms": round(f_vals[min(n - 1, int(n * 0.99))] / 1000.0, 3),
        "frame_mean_ms": round(sum(f_vals) / n / 1000.0, 3),
        "composite_p50_ms": round(c_vals[n // 2] / 1000.0, 3),
        "composite_p99_ms": round(c_vals[min(n - 1, int(n * 0.99))] / 1000.0, 3),
        "copy_us_max": copy_max,
    }


def latest_frame_number(wm_log):
    matches = re.findall(r"FERRION_FRAME\s+frame=(\d+)\b", wm_log)
    return int(matches[-1]) + 1 if matches else 0


def compare_two_crops(frame_a, rect_a, frame_b, rect_b):
    xa, ya, wa, ha = rect_a
    xb, yb, wb, hb = rect_b
    if (wa, ha) != (wb, hb):
        return {
            "comparable": False,
            "reason": f"window crop sizes differ: gpu={wa}x{ha} vs sw={wb}x{hb}",
        }
    total = wa * ha
    diff_pixels = 0
    max_channel_diff = 0
    page_green_a = 0
    page_green_b = 0
    rgb_a = frame_a.rgb
    rgb_b = frame_b.rgb
    stride_a = frame_a.width * 3
    stride_b = frame_b.width * 3
    hash_a = hashlib.sha256()
    hash_b = hashlib.sha256()
    for row in range(ha):
        off_a = (ya + row) * stride_a + xa * 3
        off_b = (yb + row) * stride_b + xb * 3
        row_a = rgb_a[off_a : off_a + wa * 3]
        row_b = rgb_b[off_b : off_b + wb * 3]
        hash_a.update(row_a)
        hash_b.update(row_b)
        for col in range(wa):
            ia = off_a + col * 3
            ib = off_b + col * 3
            ra, ga, ba = rgb_a[ia], rgb_a[ia + 1], rgb_a[ia + 2]
            rb, gb, bb = rgb_b[ib], rgb_b[ib + 1], rgb_b[ib + 2]
            if abs(ra - 0x1F) <= 12 and abs(ga - 0x8A) <= 12 and abs(ba - 0x4C) <= 12:
                page_green_a += 1
            if abs(rb - 0x1F) <= 12 and abs(gb - 0x8A) <= 12 and abs(bb - 0x4C) <= 12:
                page_green_b += 1
            d = max(abs(ra - rb), abs(ga - gb), abs(ba - bb))
            if d > max_channel_diff:
                max_channel_diff = d
            if d > CHANNEL_DIFF_TOL:
                diff_pixels += 1
    return {
        "comparable": True,
        "rect_gpu": [xa, ya, wa, ha],
        "rect_sw": [xb, yb, wb, hb],
        "sha256_gpu": hash_a.hexdigest(),
        "sha256_sw": hash_b.hexdigest(),
        "width": wa,
        "height": ha,
        "total_pixels": total,
        "diff_pixels": diff_pixels,
        "diff_fraction": round(diff_pixels / total, 6) if total > 0 else 1.0,
        "max_channel_diff": max_channel_diff,
        "channel_tol": CHANNEL_DIFF_TOL,
        "max_diff_fraction": MAX_DIFF_FRACTION,
        "page_green_pixels_gpu": page_green_a,
        "page_green_pixels_sw": page_green_b,
    }


def stop_wm(vm, run_status, guest_run, timeout):
    old_pid = read_wm_pid(vm, run_status, timeout)
    if old_pid is None:
        return False, "missing /tmp/ferrion-wm.pid"
    guest_run("ferrion-wm msg action quit --skip-confirmation", check=False)
    st_old, _ = run_status(vm, f"kill -0 {old_pid} 2>/dev/null", timeout)
    if st_old == 0:
        run_status(vm, f"kill {old_pid} 2>/dev/null || true", timeout)
    for _ in range(STOP_POLL_LIMIT):
        st_old, _ = run_status(vm, f"kill -0 {old_pid} 2>/dev/null", timeout)
        if st_old != 0:
            return True, None
        time.sleep(0.1)
    return False, f"ferrion-wm PID {old_pid} did not exit"


def run_firefox_phase(vm, run_status, guest_run, out, server, phase_name, expect_gpu, timeout, probe_webgl=False):
    phase = {
        "expect_gpu": expect_gpu,
        "problems": [],
    }
    _, pre_wm_log = run_status(vm, "cat /tmp/ferrion-wm.log 2>/dev/null || true", 20)
    pre_wm_parsed = parse_wm_log(pre_wm_log)
    wm_renderer = pre_wm_parsed.get("renderer") or ""
    buf_cursor = len(parse_surface_buffers(pre_wm_log))
    pre_submits = vm.trace("virtio_gpu_cmd_ctx_submit")
    pre_submit_count = len(pre_submits)
    pre_ctx_ids = extract_ctx_ids(pre_submits)

    phase["wm_dmabuf_v3"] = "FERRION_DMABUF global=v3" in pre_wm_log
    phase["wm_renderer_kind"] = classify_renderer(wm_renderer)

    glx_status, glx_out = guest_run("/usr/lib/firefox/glxtest -w -f 1 2>&1", check=False, timeout=60)
    (out / f"glxtest-{phase_name}.txt").write_text(glx_out)
    glx_info = parse_glxtest_output(glx_out)
    glx_info["rc"] = glx_status
    glx_info["same_device_as_compositor"] = bool(
        glx_info["renderer"]
        and wm_renderer
        and glx_info["renderer"].strip() == wm_renderer.strip()
    )
    phase["glxtest"] = {
        "rc": glx_info["rc"],
        "test_type": glx_info["test_type"],
        "dri_driver": glx_info["dri_driver"],
        "mesa_accelerated": glx_info["mesa_accelerated"],
        "renderer_kind": glx_info["renderer_kind"],
        "same_device_as_compositor": glx_info["same_device_as_compositor"],
        "pci_ids_empty": glx_info["pci_ids_empty"],
        "warnings": glx_info["warnings"],
        "errors": glx_info["errors"],
    }

    if glx_info["test_type"] != "EGL" or glx_info["errors"]:
        phase["problems"].append(
            f"{phase_name} glxtest failed: test_type={glx_info['test_type']} errors={glx_info['errors']}"
        )
    if expect_gpu:
        if glx_info["renderer_kind"] != "zink+venus":
            phase["problems"].append(
                f"{phase_name} glxtest renderer_kind={glx_info['renderer_kind']} (expected zink+venus)"
            )
        if glx_info["mesa_accelerated"] == "FALSE":
            phase["problems"].append(f"{phase_name} glxtest reported MESA_ACCELERATED=FALSE")
        if not glx_info["same_device_as_compositor"]:
            phase["problems"].append(f"{phase_name} glxtest renderer did not match compositor renderer")
    else:
        if glx_info["renderer_kind"] != "llvmpipe":
            phase["problems"].append(
                f"{phase_name} glxtest renderer_kind={glx_info['renderer_kind']} (expected llvmpipe)"
            )

    profile_dir = f"{FIREFOX_DIR}/profile-{phase_name}"
    proc_log = f"{FIREFOX_DIR}/{phase_name}-proc.log"
    ff_log = f"{FIREFOX_DIR}/{phase_name}-firefox.log"
    pid_file = f"{FIREFOX_DIR}/{phase_name}-firefox.pid"
    prefs_lines = "\\n".join(NON_GFX_PREFS)
    setup_cmd = (
        f"rm -rf {profile_dir} {proc_log} {ff_log} {pid_file} && "
        f"mkdir -p {profile_dir} && "
        f"printf '{prefs_lines}\\n' > {profile_dir}/user.js"
    )
    st_setup, _ = run_status(vm, f"bash -c {shlex.quote(setup_cmd)}", 30)
    if st_setup != 0:
        phase["problems"].append(f"{phase_name} failed to prepare profile directory")
        return phase, None, None

    server.reset()
    url = f"http://10.0.2.2:{server.port}/page.html"
    launch_cmd = (
        "(source /tmp/ferrion-wm-session; "
        f"MOZ_GFX_DEBUG=1 "
        f"MOZ_LOG='RenderThread:5,WidgetWayland:5,Dmabuf:5' "
        f"MOZ_PROCESS_LOG={proc_log} "
        f"firefox --no-remote --profile {profile_dir} {url} "
        f"> {ff_log} 2>&1 & echo $! > {pid_file})"
    )
    run_status(vm, "bash -c " + shlex.quote(launch_cmd), 20)

    def firefox_alive():
        st_alive, _ = run_status(
            vm,
            f"bash -c 'pid=$(cat {pid_file} 2>/dev/null); [ -n \"$pid\" ] && kill -0 \"$pid\" 2>/dev/null'",
            45,
        )
        return st_alive == 0

    def wait_beacon_while_alive(stage, max_seconds):
        deadline = time.monotonic() + max_seconds
        polls = 0
        max_polls = int(max_seconds / 15.0) + 2
        while polls < max_polls and time.monotonic() < deadline:
            polls += 1
            step = min(15.0, max(0.1, deadline - time.monotonic()))
            got = server.wait_beacon(stage, step)
            if got is not None:
                return got, True
            if not firefox_alive():
                return None, False
        return None, firefox_alive()

    static_beacon, ff_still_alive = wait_beacon_while_alive("static", min(BEACON_TIMEOUT_S, float(timeout)))
    phase["static_beacon_received"] = static_beacon is not None
    if static_beacon is None:
        if not ff_still_alive:
            phase["problems"].append(f"{phase_name} Firefox exited before emitting static page beacon")
        else:
            phase["problems"].append(f"{phase_name} Firefox did not emit static page beacon within {BEACON_TIMEOUT_S}s")
    elif probe_webgl:
        wg = static_beacon.get("webgl") if isinstance(static_beacon, dict) else {}
        if not isinstance(wg, dict):
            wg = {}
        phase["webgl_probe"] = {
            "context_ok": bool(wg.get("webgl_context")),
            "renderer_kind": classify_renderer(wg.get("webgl_renderer") or ""),
            "unmasked_kind": classify_renderer(wg.get("webgl_unmasked_renderer") or ""),
            "error": wg.get("webgl_error"),
        }
        if not phase["webgl_probe"]["context_ok"]:
            phase["problems"].append(f"{phase_name} WebGL probe did not obtain a context ({phase['webgl_probe']})")

    win_obj = None
    if ff_still_alive:
        for _ in range(WINDOW_POLL_LIMIT):
            st_w, raw_wins = guest_run("ferrion-wm msg --json windows", check=False, timeout=20)
            if st_w == 0:
                try:
                    wins = parse_json_array(raw_wins)
                except RuntimeError:
                    wins = []
                for item in wins:
                    title = (item.get("title") or "").lower()
                    app_id = (item.get("app_id") or "").lower()
                    if "firefox" in title or "firefox" in app_id or "ferrionos gp9" in title:
                        win_obj = item
                        break
                if win_obj is None and wins:
                    win_obj = wins[0]
                if win_obj is not None:
                    break
            if not firefox_alive():
                ff_still_alive = False
                break
            time.sleep(0.2)

    static_frame = None
    win_rect = None
    if win_obj is None:
        phase["problems"].append(f"{phase_name} Firefox window did not map in ferrion-wm")
    else:
        time.sleep(1.0)
        static_frame = vm.screenshot()
        static_frame.save_png(out / f"firefox-{phase_name}-static.png")
        win_rect = exact_window_rect(win_obj, static_frame.width, static_frame.height)
        phase["window_rect"] = list(win_rect) if win_rect else None
        if win_rect is None:
            phase["problems"].append(f"{phase_name} could not determine Firefox window rect")

    _, mid_wm_log = run_status(vm, "cat /tmp/ferrion-wm.log 2>/dev/null || true", 20)
    anim_frame_start = latest_frame_number(mid_wm_log)
    anim_beacon = None
    if static_beacon is not None and ff_still_alive:
        server.set_stage("anim")
        anim_beacon, ff_still_alive = wait_beacon_while_alive("anim", min(ANIM_TIMEOUT_S, float(timeout)))
    phase["anim_beacon"] = anim_beacon
    if anim_beacon is None:
        if not ff_still_alive:
            phase["problems"].append(f"{phase_name} Firefox exited before animation finished")
        else:
            phase["problems"].append(f"{phase_name} Firefox animation did not finish within {ANIM_TIMEOUT_S}s")

    _, ps_out = run_status(vm, "ps 2>/dev/null || true", 20)
    (out / f"ps-{phase_name}.txt").write_text(ps_out)
    _, proc_log_text = run_status(vm, f"cat {proc_log} 2>/dev/null || true", 20)
    (out / f"proc-log-{phase_name}.txt").write_text(proc_log_text)
    proc_info = parse_process_log(proc_log_text)
    phase["processes"] = proc_info
    phase["gpu_process_started"] = proc_info["gpu_process_started"]
    if proc_info["gpu_process_started"]:
        phase["problems"].append(
            f"{phase_name} unexpected GPU process started (lines={proc_info['gpu_process_lines']})"
        )

    guest_run("ferrion-wm msg action close-window", check=False, timeout=15)
    time.sleep(1.0)
    run_status(vm, "pkill -f '/usr/lib/firefox/firefox' 2>/dev/null || pkill firefox 2>/dev/null || true", 15)
    time.sleep(1.0)

    _, ff_log_text = run_status(vm, f"cat {ff_log} 2>/dev/null || true", 30)
    (out / f"firefox-{phase_name}.log").write_text(ff_log_text)
    dl_tls_oob = len(re.findall(r"dl-tls: __tls_get_addr requested out-of-bounds", ff_log_text))
    phase["dl_tls_oob_warnings"] = dl_tls_oob
    if probe_webgl and dl_tls_oob != 0:
        phase["problems"].append(f"{phase_name} saw {dl_tls_oob} dl-tls out-of-bounds warning(s)")
    render_info = parse_firefox_render_log(ff_log_text)
    wr_procs = render_info["webrender_processes"]
    render_info["webrender_process"] = wr_procs[0] if len(wr_procs) == 1 else ",".join(wr_procs)
    phase["webrender"] = render_info
    phase["webrender_process"] = render_info["webrender_process"]

    _, post_wm_log = run_status(vm, "cat /tmp/ferrion-wm.log 2>/dev/null || true", 20)
    (out / f"ferrion-wm-{phase_name}.log").write_text(post_wm_log)
    new_bufs = parse_surface_buffers(post_wm_log)[buf_cursor:]
    content_rows = [
        entry
        for entry in new_bufs
        if entry.get("role") == "subsurface"
        and "firefox" in entry["app_id"].lower()
        and (entry["dmabuf_commits"] > 0 or entry["shm_commits"] > 0)
    ]
    toplevel_rows = [
        entry
        for entry in new_bufs
        if entry.get("role") == "toplevel" and "firefox" in entry["app_id"].lower()
    ]
    aux_rows = [
        entry
        for entry in new_bufs
        if entry not in content_rows and entry not in toplevel_rows
    ]
    dmabuf_commits = sum(entry["dmabuf_commits"] for entry in content_rows)
    shm_commits = sum(entry["shm_commits"] for entry in content_rows)
    client_imports = max((entry["client_dmabuf_imports"] for entry in content_rows), default=0)
    toplevel_shm_commits = sum(entry["shm_commits"] for entry in toplevel_rows)
    auxiliary_shm_commits = sum(entry["shm_commits"] for entry in aux_rows)
    wm_frames = parse_wm_frames_since(post_wm_log, anim_frame_start)
    post_submits = vm.trace("virtio_gpu_cmd_ctx_submit")
    new_ctx_ids = sorted(set(extract_ctx_ids(post_submits)) - set(pre_ctx_ids))

    phase["surface_buffers"] = {
        "content_rows": content_rows,
        "toplevel_rows": toplevel_rows,
        "auxiliary_rows": aux_rows,
        "dmabuf_commits": dmabuf_commits,
        "shm_commits": shm_commits,
        "client_dmabuf_imports": client_imports,
        "toplevel_shm_commits": toplevel_shm_commits,
        "auxiliary_shm_commits": auxiliary_shm_commits,
    }
    phase["wm_frames_anim"] = wm_frames
    phase["trace"] = {
        "submits_before": pre_submit_count,
        "submits_after": len(post_submits),
        "new_ctx_ids": new_ctx_ids,
    }

    if expect_gpu:
        if render_info["egl_compositor_count"] <= 0 or render_info["swgl_compositor_count"] != 0:
            phase["problems"].append(
                f"{phase_name} expected RenderCompositorEGL>0 and RenderCompositorSWGL==0, "
                f"got egl={render_info['egl_compositor_count']} swgl={render_info['swgl_compositor_count']}"
            )
        if not render_info["native_compositor_off"]:
            phase["problems"].append(f"{phase_name} unexpected native compositor active")
        if render_info["webrender_process"] != "parent":
            phase["problems"].append(
                f"{phase_name} expected WebRender in parent, got {render_info['webrender_process']}"
            )
        if not content_rows:
            phase["problems"].append(
                f"{phase_name} missing Firefox subsurface row in FERRION_SURFACE_BUFFERS (rows={new_bufs})"
            )
        if dmabuf_commits <= 0:
            phase["problems"].append(f"{phase_name} Firefox content subsurface dmabuf_commits={dmabuf_commits} (expected > 0)")
        if shm_commits != 0:
            phase["problems"].append(f"{phase_name} Firefox content subsurface shm_commits={shm_commits} (expected 0)")
        if client_imports <= 0:
            phase["problems"].append(f"{phase_name} Firefox content subsurface client_dmabuf_imports={client_imports} (expected > 0)")
        if wm_frames.get("copy_us_max", 0) != 0:
            phase["problems"].append(f"{phase_name} compositor copy_us_max={wm_frames.get('copy_us_max')} (expected 0)")
        if len(post_submits) <= pre_submit_count or not new_ctx_ids:
            phase["problems"].append(
                f"{phase_name} missing client Venus submits/context (new_ctx={new_ctx_ids})"
            )
    else:
        if render_info["swgl_compositor_count"] <= 0 or render_info["egl_compositor_count"] != 0:
            phase["problems"].append(
                f"{phase_name} expected RenderCompositorSWGL>0 and RenderCompositorEGL==0, "
                f"got swgl={render_info['swgl_compositor_count']} egl={render_info['egl_compositor_count']}"
            )
        if not content_rows:
            phase["problems"].append(
                f"{phase_name} missing Firefox subsurface row in FERRION_SURFACE_BUFFERS (rows={new_bufs})"
            )
        if shm_commits <= 0 or dmabuf_commits != 0:
            phase["problems"].append(
                f"{phase_name} expected content subsurface shm>0 and dmabuf==0, got shm={shm_commits} dmabuf={dmabuf_commits}"
            )

    return phase, static_frame, win_rect


def run_firefox_gpu(args, out, vm_cls, root_shell, run_status):
    if args.arch != "x86_64":
        return False, f"firefox-gpu requires x86_64 (got {args.arch})"
    if not os.path.exists("/dev/dri"):
        return False, "host has no /dev/dri for Venus 3D"

    make_extra = list(args.make)
    if not any(item.startswith("QEMU_MEM=") for item in make_extra):
        make_extra.append("QEMU_MEM=4096")
    args.make = make_extra

    probe_webgl = os.environ.get("FERRION_FIREFOX_WEBGL_PROBE") == "1"
    record = {
        "config": args.config,
        "arch": args.arch,
        "claim": "hardware WebRender in the parent, presented through Mesa's dmabuf buffers, without the native compositor (unsandboxed master Firefox, root test session)",
        "webgl_probe_enabled": probe_webgl,
        "webgl_note": (
            "WebGL probe enabled via FERRION_FIREFOX_WEBGL_PROBE=1"
            if probe_webgl
            else "WebGL is not covered and currently crashes the GPU session (relibc issue 23)"
        ),
        "page": "local static geometric test page with solid color bands and heading (fixed 2% / channel-8 tolerance pre-stated before first run)",
        "tolerance": {
            "channel_tol": CHANNEL_DIFF_TOL,
            "max_diff_fraction": MAX_DIFF_FRACTION,
        },
        "load_before": [round(x, 2) for x in os.getloadavg()],
        "phases": {},
        "problems": [],
    }

    server = PageServer(build_test_page(ANIM_FRAMES, probe_webgl=probe_webgl))
    directory = None
    vm = None
    qmp_sock = None
    qmp_stream = None
    gpu_frame = None
    gpu_rect = None
    sw_frame = None
    sw_rect = None
    try:
        directory, vm, qmp_sock, qmp_stream, _ = open_vm_and_shell(
            args, out, "venus", TRACE_EVENTS, vm_cls, root_shell
        )
        record["vk_driver_mode"] = getattr(vm, "vk_driver_mode", None)

        def guest_run(command, check=True, timeout=None):
            status, output = run_status(
                vm,
                "bash -c " + shlex.quote("source /tmp/ferrion-wm-session; " + command),
                args.timeout if timeout is None else timeout,
            )
            if check and status != 0:
                raise RuntimeError(f"guest command failed ({status}): {command}: {output[-500:]}")
            return status, output

        if not wait_for_session(vm, run_status, max(args.timeout, 90), out):
            record["problems"].append("initial FERRION_WM_GPU=1 ferrion-wm session did not start")
        else:
            gpu_phase, gpu_frame, gpu_rect = run_firefox_phase(
                vm, run_status, guest_run, out, server, "gpu", True, max(args.timeout, 120), probe_webgl=probe_webgl
            )
            record["phases"]["gpu"] = gpu_phase
            record["problems"].extend(gpu_phase["problems"])

            stopped, stop_err = stop_wm(vm, run_status, guest_run, args.timeout)
            if not stopped:
                record["problems"].append(stop_err)
            else:
                run_status(vm, "rm -f /tmp/ferrion-wm-session /tmp/ferrion-wm.log /tmp/ferrion-wm.pid", 20)
                run_status(
                    vm,
                    "(FERRION_WM_GPU=0 /bin/bash /usr/lib/ferrion-wm-test-session </dev/null >/dev/null 2>&1 &)",
                    20,
                )
                if not wait_for_session(vm, run_status, max(args.timeout, 90), out):
                    record["problems"].append("FERRION_WM_GPU=0 software session did not start")
                else:
                    sw_phase, sw_frame, sw_rect = run_firefox_phase(
                        vm, run_status, guest_run, out, server, "software", False, max(args.timeout, 120), probe_webgl=probe_webgl
                    )
                    record["phases"]["software"] = sw_phase
                    record["problems"].extend(sw_phase["problems"])

        if gpu_frame is not None and gpu_rect is not None and sw_frame is not None and sw_rect is not None:
            cmp_info = compare_two_crops(gpu_frame, gpu_rect, sw_frame, sw_rect)
            record["screenshot_comparison"] = cmp_info
            if not cmp_info.get("comparable"):
                record["problems"].append(cmp_info.get("reason", "screenshots not comparable"))
            else:
                if cmp_info["page_green_pixels_gpu"] < 1000 or cmp_info["page_green_pixels_sw"] < 1000:
                    record["problems"].append(
                        f"test page background missing in screenshot "
                        f"(gpu_px={cmp_info['page_green_pixels_gpu']}, sw_px={cmp_info['page_green_pixels_sw']})"
                    )
                if cmp_info["diff_fraction"] > MAX_DIFF_FRACTION:
                    record["problems"].append(
                        f"GPU vs software screenshot diff {cmp_info['diff_fraction']:.4%} > {MAX_DIFF_FRACTION:.2%} "
                        f"(channel_tol={CHANNEL_DIFF_TOL})"
                    )
        else:
            record["problems"].append("missing GPU or software screenshot for pixel comparison")
    finally:
        server.close()
        if qmp_stream is not None:
            qmp_stream.close()
        if qmp_sock is not None:
            qmp_sock.close()
        if vm is not None:
            vm.close()
        if directory is not None:
            directory.cleanup()

    record["load_after"] = [round(x, 2) for x in os.getloadavg()]
    summary_path = out / "firefox-gpu.json"
    summary_path.write_text(json.dumps(record, indent=2) + "\n")
    if record["problems"]:
        return False, "; ".join(record["problems"]) + f"; see {summary_path}"

    gp = record["phases"]["gpu"]
    sp = record["phases"]["software"]
    cmp_info = record["screenshot_comparison"]
    gpu_raf = (gp.get("anim_beacon") or {}).get("raf_p50_ms")
    sw_raf = (sp.get("anim_beacon") or {}).get("raf_p50_ms")
    gpu_wm_ms = (gp.get("wm_frames_anim") or {}).get("frame_p50_ms")
    sw_wm_ms = (sp.get("wm_frames_anim") or {}).get("frame_p50_ms")
    return (
        True,
        f"glxtest={gp['glxtest']['renderer_kind']} webrender={gp['webrender']['compositor_mode']} "
        f"native_comp_off={gp['webrender']['native_compositor_off']} "
        f"ff_dmabuf={gp['webrender']['firefox_dmabuf_feature']} "
        f"gpu_proc={gp['processes']['gpu_process_started']} wr_procs={gp['webrender']['webrender_processes']} "
        f"same_device={gp['glxtest']['same_device_as_compositor']} "
        f"dmabuf={gp['surface_buffers']['dmabuf_commits']} shm={gp['surface_buffers']['shm_commits']} "
        f"imports={gp['surface_buffers']['client_dmabuf_imports']} "
        f"diff={cmp_info['diff_fraction']:.4%} (tol={CHANNEL_DIFF_TOL}, max={MAX_DIFF_FRACTION:.0%}) "
        f"raf_p50_ms={gpu_raf}/{sw_raf} wm_p50_ms={gpu_wm_ms}/{sw_wm_ms} unsandboxed; see {summary_path}",
    )
