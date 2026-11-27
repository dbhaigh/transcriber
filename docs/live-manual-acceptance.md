# Live ASIO and video manual acceptance

Release hardware qualification: **Pending**. Individual local camera-frame and
synthetic encoder smoke tests do not establish synchronized ASIO/video or
long-take acceptance; record those results below.

Use this checklist with an ASIO interface attached to a Windows workstation
build configured with `TRANSCRIBE_ENABLE_ASIO=ON`,
`TRANSCRIBE_ENABLE_WEBVIEW2=ON`, and `TRANSCRIBE_BUILD_TESTS=ON`. Record the
driver/device and workstation build before testing. Do not treat the
hardware-independent callback replay as a substitute for these checks.
For checks 11-20, also configure with `TRANSCRIBE_ENABLE_VIDEO=ON`.

## Test record

- Tester: ______________________________
- Date: ________________________________
- Workstation build/commit: ______________
- ASIO driver and version: _______________
- Interface/device: _____________________
- Device firmware: ______________________
- Camera(s), driver and negotiated format: _________________________________
- Encoder/codec and workstation build: ____________________________________
- Overall result: ________________________

## Checklist

For each step, record **Pass**, **Fail**, or **Not run**, and include observed
details. Attach logs or screenshots when useful.

| # | Check | Result | Notes |
|---|---|---|---|
| 1 | Launch the workstation with the interface connected. Confirm the intended ASIO device appears by name and can be selected. | __________ | ______________________________ |
| 2 | Select a supported sample rate and input channel count. Start capture and confirm the selected format is used; an unsupported format must fail explicitly rather than silently selecting another one. | __________ | ______________________________ |
| 3 | Play a slow, clean scale into the selected input. Confirm provisional notes appear, stabilize in place, and finalize after Stop. Check notation, tablature and timeline stay aligned while following live. | __________ | ______________________________ |
| 4 | While playing, unplug or disable the interface. Confirm capture enters the interrupted/reconnecting state, reports the input gap, and does not claim missing audio was captured. | __________ | ______________________________ |
| 5 | Reconnect or re-enable the same device within the retry window. Confirm capture resumes or reports a clear failure after the retry limit, and that notes before and after the interruption are not silently joined across the gap. | __________ | ______________________________ |
| 6 | Change the device buffer size, then start a new capture. Confirm the negotiated buffer period and driver latency are reported accurately, or latency is shown as unknown when the driver does not report it. | __________ | ______________________________ |
| 7 | Stop a capture with a note still sounding. Confirm queued audio drains, the note receives finalization, and the capture status becomes Finished. | __________ | ______________________________ |
| 8 | Run **Refine recording**. Confirm a proposal is presented for review and the live/accepted score is not replaced without approval. | __________ | ______________________________ |
| 9 | Accept appropriate proposal changes and export MusicXML, tablature, MIDI and JSON. Confirm exports reflect the accepted document and the original live event stream remains available. | __________ | ______________________________ |
| 10 | Cancel a separate capture. Confirm it is discarded without finalized-note claims and the previously accepted score is restored. | __________ | ______________________________ |

## Video-assisted take acceptance

Run this section on a Windows workstation configured with the video and ASIO
features. Record camera identity, driver, negotiated pixel format/resolution/
frame rate, encoder/codec, ASIO device/rate/buffer, project path, and software
build. A passing fake-source CI test is not a substitute for these hardware
checks.

| # | Check | Result | Notes |
|---|---|---|---|
| 11 | Select each intended camera and supported format; start/stop preview and confirm the displayed camera matches the selection. | __________ | ______________________________ |
| 12 | Record a take with ASIO audio and video enabled. Confirm both streams are retained and the project reports their timing provenance and explicit gaps. | __________ | ______________________________ |
| 13 | Calibrate A/V timing, then measure and record offset at the beginning and end. Include fitted drift, residual uncertainty, and the measurement method. | __________ | ______________________________ |
| 14 | Disconnect the camera during a take. Confirm the resulting video gap/degraded state is explicit and audio follows the configured optional/required-video policy. | __________ | ______________________________ |
| 15 | Exercise encoder failure and a controlled low-disk condition using disposable test output. Confirm failure is surfaced, partial output is not presented as complete, and audio gaps are reported. | __________ | ______________________________ |
| 16 | Save the project, close/reopen it, and verify video sidecar availability. Relink a valid moved sidecar and reject a mismatched replacement without changing the score. | __________ | ______________________________ |
| 17 | Select notes near the start, middle, end and a known gap. Seek from each note and record actual sync offset and uncertainty; confirm gaps are not silently filled. | __________ | ______________________________ |
| 18 | Apply fretboard geometry on a paused frame and verify the overlay against visible frets/strings. Confirm it is hidden on other frames and does not claim motion tracking. | __________ | ______________________________ |
| 19 | Create a manual visual-fingering observation and save/reopen the project. Confirm it remains separate evidence and does not silently change tablature. | __________ | ______________________________ |
| 20 | Run the paired long-take procedure below. Complete 30 minutes at 1080p/60 where supported; record a lower supported mode without marking 1080p/60 as passed when unavailable. | __________ | ______________________________ |

### Long-take measurement record

Use the same ASIO device, sample rate, buffer, audio input, workstation and
workload for both 30-minute runs. Do not compare unlike configurations.

| Run | Actual video mode/codec | ASIO gaps | Video drops | Start/end A/V offset | Drift / residual uncertainty | CPU avg/peak | Memory avg/peak |
|---|---|---:|---:|---|---|---|---|
| ASIO only | N/A | __________ | N/A | N/A | N/A | __________ | __________ |
| ASIO + video | __________ | __________ | __________ | __________ | __________ | __________ | __________ |

Record run duration and machine/device identifiers. Report any increase in
ASIO gap count with video enabled and disposition it; do not describe an
unreported increase as a successful result. If 1080p/60 is not supported, note
the highest tested mode and keep that acceptance check pending.

## Machine-readable manual acceptance schema

`python/release_report.py` reads version 1 and version 2 records. Version 1
requires the original six live checks and remains readable; the generated
report adds all video checks with `not_run`, so an older all-pass record cannot
imply video acceptance. Version 2 has the same six required checks and accepts
the ten video check IDs shown in the schema example below. Omitted video IDs
default to `{"status":"not_run"}`. Use only `pass`, `fail`, or `not_run`;
include measurement details in each check's optional `evidence` field. Example:

```json
{
  "schema_version": 2,
  "operator": "tester",
  "date": "YYYY-MM-DD",
  "checks": {
    "live_input_and_recording": {"status": "not_run"},
    "real_time_notation": {"status": "not_run"},
    "tablature_synchronization": {"status": "not_run"},
    "editing_and_undo_redo": {"status": "not_run"},
    "playback_cursor_synchronization": {"status": "not_run"},
    "export_round_trip": {"status": "not_run"},
    "video_camera_selection_preview": {"status": "not_run"},
    "video_synchronized_asio_take": {"status": "not_run"},
    "video_start_end_av_offset": {"status": "not_run"},
    "video_disconnect_during_take": {"status": "not_run"},
    "video_disk_or_encoder_failure": {"status": "not_run"},
    "video_save_reopen_relink": {"status": "not_run"},
    "video_seek_from_note": {"status": "not_run"},
    "video_fretboard_calibration_overlay": {"status": "not_run"},
    "video_manual_fingering_observation": {"status": "not_run"},
    "video_long_take_measurements": {"status": "not_run"}
  }
}
```

## Defects and follow-up

- Defect/issue references: ________________________________________________
- Logs/screenshots location: _____________________________________________
- Retest date and result: ________________________________________________
