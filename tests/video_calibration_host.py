"""Opt-in real WebView2 calibration and project-video resource journey."""
import argparse
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import urllib.request

from workstation_host import DevTools, until


def close_host(process, connection):
    if connection:
        connection.evaluate("window.chrome.webview.postMessage('stop-playback|')")
        connection.close()
    user = ctypes.WinDLL("user32", use_last_error=True)
    callback_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]

    def close(handle, _):
        pid = wintypes.DWORD()
        user.GetWindowThreadProcessId(handle, ctypes.byref(pid))
        if pid.value == process.pid:
            user.PostMessageW(handle, 0x0010, 0, 0)
        return True

    user.EnumWindows(callback_type(close), 0)
    try:
        process.wait(timeout=10)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()
    time.sleep(2)


def exercise(executable, fixture, directory):
    generated = subprocess.run([str(fixture), str(directory)], capture_output=True, text=True)
    if generated.returncode:
        raise RuntimeError(f"Fixture generation failed:\n{generated.stdout}\n{generated.stderr}")
    project = directory / "calibration.transcribe"
    video_bytes = (directory / "camera.mp4").read_bytes()
    original = json.loads(project.read_text(encoding="utf-8"))
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    environment = dict(os.environ,
        WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS=f"--remote-debugging-port={port}",
        WEBVIEW2_USER_DATA_FOLDER=str(directory / "profile"),
        LOCALAPPDATA=str(directory / "appdata"))
    process = subprocess.Popen([str(executable)], env=environment)
    connection = None
    try:
        def target():
            if process.poll() is not None:
                raise RuntimeError("WebView application exited before startup")
            try:
                with urllib.request.urlopen(f"http://127.0.0.1:{port}/json/list", timeout=1) as response:
                    return next((page.get("webSocketDebuggerUrl") for page in json.load(response)
                                 if "appassets.transcribe/index.html" in page.get("url", "")), None)
            except (OSError, ValueError):
                return None

        connection = DevTools(until(target))
        connection.command("Network.enable", {})
        until(lambda: connection.evaluate("Boolean(window.transcribeConfig)"))
        connection.evaluate("""(() => {
          window.__videoMessages = [];
          window.chrome.webview.addEventListener('message', e => window.__videoMessages.push(e.data));
          window.addEventListener('transcribe:project-videos', e => window.__projectVideos = e.detail);
        })()""")

        def open_project():
            previous = connection.evaluate("""window.__videoMessages.filter(
              message => message.type === 'complete' && message.project_opened).length""")
            connection.evaluate(f"""window.chrome.webview.postMessage('open-project|' +
              new URLSearchParams({{path:{json.dumps(str(project))}}}).toString())""")
            until(lambda: connection.evaluate(f"""Boolean(window.__projectVideos?.length) &&
              window.__videoMessages.filter(message =>
                message.type === 'complete' && message.project_opened).length > {previous}"""))

        def save_project():
            previous = connection.evaluate("""window.__videoMessages.filter(
              message => message.type === 'exported' && message.project_saved).length""")
            connection.evaluate(f"""window.dispatchEvent(new CustomEvent('transcribe:project-save',
              {{detail:{{path:{json.dumps(str(project))},scoreOnly:false}}}}))""")
            until(lambda: connection.evaluate(f"""document.getElementById('save-state').textContent ===
              'No unsaved edits' && window.__videoMessages.filter(message =>
                message.type === 'exported' && message.project_saved).length > {previous}"""))

        open_project()
        asset = connection.evaluate("window.__projectVideos[0]")
        assert asset["available"] and len(asset["gaps"]) == 1, asset
        save_project()
        assert json.loads(project.read_text(encoding="utf-8"))["score"] == original["score"], \
            "An unchanged project save altered the inferred score"
        assert connection.evaluate("""(() => {
          document.querySelector('.note-row').click();
          document.getElementById('edit-pitch').value = '67';
          document.getElementById('apply-note-edit').click();
          return document.getElementById('detected-pitch').textContent.includes('67');
        })()"""), "The fixture score could not be edited before calibration"

        resources = connection.evaluate("""(async () => {
          async function get(path, options) {
            try {
              const response = await fetch(path, {cache: 'no-store', ...options});
              const bytes = new Uint8Array(await response.arrayBuffer());
              return {status: response.status, range: response.headers.get('content-range'),
                length: response.headers.get('content-length'),
                size: bytes.length, bytes: Array.from(bytes.slice(0, 32))};
            } catch (error) {
              return {error: String(error)};
            }
          }
          const base = 'https://projectvideo.transcribe';
          return {
            full: await get(`${base}/project-video/0`, {method: 'HEAD'}),
            partial: await get(`${base}/project-video/0`, {headers: {Range: 'bytes=16-31'}}),
            suffix: await get(`${base}/project-video/0`, {headers: {Range: 'bytes=-8'}}),
            unsatisfiable: await get(`${base}/project-video/0`, {headers: {Range: 'bytes=999999999-'}}),
            unknown: await get(`${base}/project-video/999`, {}),
            traversal: await get(`${base}/project-video/0%2f..%2f1`, {})
          };
        })()""")
        assert resources["full"].get("status") == 200, resources
        partial = resources["partial"]
        assert partial["status"] == 206 and partial["range"] == f"bytes 16-31/{len(video_bytes)}", partial
        assert partial["length"] == "16" and partial["size"] == 16 and \
            bytes(partial["bytes"]) == video_bytes[16:32], \
            f"Range body was not exactly the requested bytes: {partial!r}"
        suffix = resources["suffix"]
        assert suffix["status"] == 206 and suffix["size"] == 8 and \
            bytes(suffix["bytes"]) == video_bytes[-8:], suffix
        assert resources["unsatisfiable"]["status"] == 416, resources
        assert resources["unknown"]["status"] == resources["traversal"]["status"] == 404, resources

        connection.evaluate("""(() => {
          document.getElementById('view-tab-video-review').click();
          document.getElementById('video-calibration').open = true;
          document.getElementById('video-calibration').scrollIntoView({block:'center'});
        })()""")
        until(lambda: connection.evaluate("!document.getElementById('video-calibration-detect').disabled"))
        connection.evaluate("document.getElementById('video-calibration-detect').click()")
        until(lambda: connection.evaluate("""(() => {
          const status = document.getElementById('video-calibration-status').textContent;
          if (status.startsWith('Audio onset detection failed') || status.startsWith('Calibration failed'))
            throw Error(status);
          return document.getElementById('video-calibration-onset').options.length === 3;
        })()"""))

        def expect_bridge_error(action, fields, expected):
            previous = connection.evaluate(
                "window.__videoMessages.filter(message => message.type === 'error').length")
            connection.evaluate(f"""window.chrome.webview.postMessage({json.dumps(action + '|')} +
              new URLSearchParams({json.dumps(fields)}).toString())""")
            until(lambda: connection.evaluate(f"""window.__videoMessages.filter(
              message => message.type === 'error').length > {previous}"""))
            error = connection.evaluate(
                "window.__videoMessages.filter(message => message.type === 'error').at(-1).message")
            assert expected in error.lower(), error

        fields = {"video_id": asset["id"], "epoch": "0"}
        expect_bridge_error("preview-video-calibration",
            {**fields, "pairs": "123,30;96000,60;144000,90"}, "not a detected candidate")
        expect_bridge_error("preview-video-calibration",
            {**fields, "pairs": "48000,20;96000,60;144000,90"}, "gap")

        def mark_pair(audio_frame, encoded_frame, expected_time):
            connection.evaluate(f"""(() => {{
              const onset = document.getElementById('video-calibration-onset');
              onset.value = {json.dumps(str(audio_frame))};
              onset.dispatchEvent(new Event('change'));
              const slider = document.getElementById('video-calibration-frame');
              slider.value = {json.dumps(str(encoded_frame))};
              slider.dispatchEvent(new Event('input', {{bubbles:true}}));
            }})()""")
            until(lambda: connection.evaluate("""(() => {
              const player = document.getElementById('video-review-player');
              if (player.error) throw Error(`Video decoding failed: ${player.error.code}`);
              return player.readyState >= 2 && !player.seeking &&
                !document.getElementById('video-calibration-mark').disabled;
            })()"""))
            player = connection.evaluate("""(() => {
              const player = document.getElementById('video-review-player');
              return {target: Number(player.dataset.targetTime), current: player.currentTime,
                width: player.videoWidth, height: player.videoHeight};
            })()""")
            assert abs(player["target"] - expected_time) < .001 and \
                abs(player["current"] - expected_time) < .017 and \
                player["width"] > 0 and player["height"] > 0, player
            connection.evaluate("document.getElementById('video-calibration-mark').click()")

        mark_pair(48000, 29, 1)
        mark_pair(96000, 59, 2)
        mark_pair(144000, 119, 4)
        connection.evaluate("document.getElementById('video-calibration-fit').click()")
        until(lambda: connection.evaluate(
            "document.getElementById('video-calibration-status').textContent.startsWith('Calibration failed:')"))
        assert "residual" in connection.evaluate(
            "document.getElementById('video-calibration-status').textContent").lower()
        connection.evaluate("document.getElementById('video-calibration-remove').click()")
        mark_pair(144000, 89, 3)
        connection.evaluate("document.getElementById('video-calibration-fit').click()")
        until(lambda: connection.evaluate("!document.getElementById('video-calibration-preview').hidden"))
        preview = connection.evaluate("""window.__videoMessages.filter(
          message => message.type === 'video-calibration-preview').at(-1)""")
        assert len(preview["events"]) == 3 and not preview["drift_estimated"], preview
        assert abs(preview["offset_seconds"]) < .002 and preview["rms_residual_seconds"] < .002, preview
        connection.evaluate("document.getElementById('video-calibration-reject').click()")
        until(lambda: connection.evaluate(
            "document.getElementById('video-calibration-status').textContent.includes('unchanged')"))
        assert connection.evaluate("window.__projectVideos[0].segments[0].mapping.provenance") == \
            "arrival-time-estimate"
        expect_bridge_error("accept-video-calibration", {}, "no calibration preview")
        connection.evaluate("document.getElementById('video-calibration-fit').click()")
        until(lambda: connection.evaluate("!document.getElementById('video-calibration-preview').hidden"))
        connection.evaluate("document.getElementById('video-calibration-accept').click()")
        until(lambda: connection.evaluate(
            "window.__projectVideos[0].segments[0].mapping.provenance === 'calibration-event'"))
        assert connection.evaluate("document.getElementById('save-state').dataset.dirty") == "true"
        connection.evaluate("document.getElementById('video-clock-later').click()")
        until(lambda: connection.evaluate(
            "window.__projectVideos[0].segments[0].mapping.provenance === 'manual-adjustment'"))
        save_project()
        saved = json.loads(project.read_text(encoding="utf-8"))
        original_note = original["score"]["notes"][0]
        saved_note = saved["score"]["notes"][0]
        assert saved_note["sounding_midi_pitch"] == 67, \
            "Calibration overwrote the unsaved score edit"
        for field in ("measured_onset_seconds", "measured_offset_seconds"):
            assert saved_note[field] == original_note[field], \
                f"Calibration changed score timing: {field}"
        saved_segment = saved["videos"][0]["segments"][0]
        assert len(saved_segment["calibration"]["events"]) == 3
        assert saved_segment["manual_adjustment_prior"]["provenance"] == "calibration"
        open_project()
        until(lambda: connection.evaluate("!document.getElementById('video-clock-undo').disabled"))
        connection.evaluate("document.getElementById('video-clock-undo').click()")
        until(lambda: connection.evaluate(
            "window.__projectVideos[0].segments[0].mapping.provenance === 'calibration-event'"))
        save_project()
        restored = json.loads(project.read_text(encoding="utf-8"))
        changed = {key: (saved["score"].get(key), restored["score"].get(key))
                   for key in saved["score"] if saved["score"].get(key) != restored["score"].get(key)}
        assert not changed, f"Clock undo changed the edited score: {changed}"
        assert restored["videos"][0]["segments"][0]["manual_adjustment_prior"] is None

        def update_fretboard(action, fields):
            previous_updates = connection.evaluate("""window.__videoMessages.filter(
              message => message.type === 'fretboard-calibration-updated').length""")
            previous_errors = connection.evaluate("""window.__videoMessages.filter(
              message => message.type === 'error').length""")
            connection.evaluate(f"""window.chrome.webview.postMessage(
              {json.dumps(action + '|')} +
              new URLSearchParams({json.dumps(fields)}).toString())""")
            until(lambda: connection.evaluate(f"""window.__videoMessages.filter(message =>
              message.type === 'fretboard-calibration-updated').length > {previous_updates} ||
              window.__videoMessages.filter(message =>
                message.type === 'error').length > {previous_errors}"""))
            errors = connection.evaluate(f"""window.__videoMessages.filter(message =>
              message.type === 'error').slice({previous_errors})""")
            assert not errors, errors

        geometry_fields = {
            "video_id": asset["id"],
            "reference_epoch": str(asset["segments"][0]["epoch"]),
            "reference_frame": str(int(asset["segments"][0]["first_frame"]) + 89),
            "reference_fret": "12",
            "string_count": "6",
            "nut_bass_x": ".2", "nut_bass_y": ".75",
            "nut_treble_x": ".2", "nut_treble_y": ".25",
            "reference_treble_x": ".8", "reference_treble_y": ".2",
            "reference_bass_x": ".8", "reference_bass_y": ".8",
        }
        update_fretboard("save-fretboard-calibration", geometry_fields)
        assert connection.evaluate(
            "Boolean(window.__projectVideos[0].fretboard_calibration)")
        save_project()
        geometry = json.loads(project.read_text(encoding="utf-8"))["videos"][0][
            "fretboard_calibration"]
        assert geometry["reference_fret"] == 12 and geometry["string_count"] == 6, geometry
        assert geometry["nut_bass_edge"] == {"x": .2, "y": .75}, geometry
        open_project()
        until(lambda: connection.evaluate(
            "Boolean(window.__projectVideos[0].fretboard_calibration)"))
        update_fretboard("clear-fretboard-calibration", {"video_id": asset["id"]})
        assert connection.evaluate(
            "window.__projectVideos[0].fretboard_calibration === null")
        save_project()
        cleared = json.loads(project.read_text(encoding="utf-8"))["videos"][0][
            "fretboard_calibration"]
        assert cleared is None, cleared
        print("Actual WebView2 video: exact Range responses, scoped paths, decoded seeks across a gap, "
              "residual rejection, accept/reject, save/reopen and nudge undo, plus fretboard "
              "calibration save/reopen/clear passed.")
    except Exception:
        if connection:
            print("Actual video-host failure state:", connection.evaluate("""({
              status: document.getElementById('status-text').textContent,
              result: document.getElementById('result-message').textContent,
              video: document.getElementById('video-review-status').textContent,
              calibration: document.getElementById('video-calibration-status').textContent,
              frame: document.getElementById('video-calibration-frame-label').textContent,
              fretboard: document.getElementById('fretboard-calibration-status').textContent,
              fretboardSaveDisabled: document.getElementById('fretboard-save').disabled,
              fretboardPoints: document.getElementById('fretboard-calibration-points').textContent,
              bridgeErrors: window.__videoMessages?.filter(message =>
                message.type === 'error').slice(-3),
              messages: window.__videoMessages?.slice(-4).map(message =>
                ({type: message.type, message: message.message}))
            })"""))
            print("Video network failures:", [
                event["params"] for event in connection.events
                if event["method"] == "Network.loadingFailed"
            ])
        raise
    finally:
        close_host(process, connection)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("webview", type=Path)
    parser.add_argument("fixture", type=Path)
    args = parser.parse_args()
    if os.name != "nt" or os.environ.get("TRANSCRIBE_WEBVIEW2_VIDEO_SMOKE") != "1":
        print("Set TRANSCRIBE_WEBVIEW2_VIDEO_SMOKE=1 on Windows to run the real WebView2 video test.")
        return 77
    temporary = tempfile.TemporaryDirectory(prefix="transcriber-video-host-")
    try:
        exercise(args.webview.resolve(), args.fixture.resolve(), Path(temporary.name))
    finally:
        def cleanup():
            try:
                temporary.cleanup()
                return True
            except PermissionError:
                return False
        until(cleanup, seconds=20)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
