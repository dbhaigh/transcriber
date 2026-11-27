# Video timing and synchronization model

This document describes the dependency-free media timing layer and the optional
video-capture and recording APIs. The default build does not open a camera or add Media
Foundation dependencies. Windows camera capture is enabled separately with
`TRANSCRIBE_ENABLE_VIDEO=ON`.

## Timeline and segments

Audio frame numbers remain the authoritative recording timeline. A
`MediaSegment` identifies one contiguous epoch of a secondary media stream by
`MediaStreamId` and epoch number. A camera reconnect starts a new segment and
must not reuse the previous segment's mapping. Frame indexes and presentation
timestamps increase within a segment. Dropped frames and discontinuities stay
explicit; conversions do not interpolate through them.

`VideoFrameTiming` keeps four distinct values: frame index, presentation
timestamp, optional device timestamp, and monotonic host arrival time. The
arrival timestamp uses nanoseconds from the same steady-clock domain as
`live::AudioFrameBlock::capture_time`. It records when software received a
frame, not when the camera sensor acquired it. Device timestamps are retained
as evidence but are not presumed to share a clock with audio.

## Clock mapping and provenance

A `ClockMapping` maps video presentation time to audio-recording seconds with
an affine clock model:

```
audio_time = audio_time_at_stream_origin
           + (video_presentation_time - stream_origin) * (1 + drift_ppm / 1e6)
```

Mappings are bound to one stream ID and epoch and have explicit valid stream
and audio ranges. They also carry provenance:

* `Unestimated`: no conversion is allowed.
* `ArrivalTimeEstimate`: estimated from paired audio-capture and video-arrival
  observations; includes an RMS residual.
* `CalibrationEvent`: fitted from explicitly accepted audio/video event pairs.
* `ManualAdjustment`: a user-supplied offset correction to an existing mapping.

Changing provenance requires an explicit mapping update. Missing calibration,
invalid input, or an out-of-range time never silently falls back to another
clock or to zero offset.

The estimator projects each paired audio frame to the video arrival time using
their monotonic timestamps, then fits video presentation time to that audio
time. It uses a median pairwise slope and median intercept to identify
outliers, rejects residuals beyond the larger of the configured minimum
tolerance and three scaled median absolute deviations, and performs a least
squares fit on the remaining points. Defaults require at least three valid
pairs, cap the input at 256 observations, use a 10 ms minimum outlier
tolerance, and reject drift above 10,000 ppm. The result reports the inlier
and rejected counts and RMS residual. Estimation fails explicitly when input
is invalid, too sparse, too large, or has implausible drift.

Arrival-time alignment is only an estimate: callback and frame-delivery
latencies are not sensor acquisition times and may differ between devices or
vary with load. Both audio and camera input latency remain unmeasured until a
calibration event supplies evidence for the relevant devices and configuration.
The estimated residual measures fit consistency; it does not measure absolute
end-to-end latency or remove sensor/driver delay.

## Conversion behavior

* Audio onset frame to video selects the nearest available presentation-time
  frame and returns a possible frame-index interval. The interval combines
  local half-frame spacing with the mapping residual when present.
* Video frame to audio uses the frame's presentation timestamp and rounds to
  the nearest audio frame.
* Both directions require a non-`Unestimated` mapping for the exact stream ID
  and epoch. They return no value outside the segment or the fitted support
  range, for dropped/discontinuous frames, or when the requested time crosses
  an explicit or inferred frame-index gap.

The conversions do not assert that a nearest frame is the true exposure time.
Consumers should preserve the returned uncertainty and mapping provenance
rather than presenting an arrival-time estimate as calibrated synchronization.

## Capture backends and bounded delivery

`transcribe/video_capture.hpp` defines the backend-neutral device, format,
frame-handle and capture-event API. The default build includes a deterministic
fake source for tests. The optional Windows backend uses Media Foundation's
asynchronous source reader and links `mfplat`, `mf`, `mfreadwrite` and `mfuuid`
only when enabled:

```powershell
cmake --preset windows-video
cmake --build --preset windows-video --target transcriber-tests
ctest --preset windows-video -R "video|preview|camera|recorder"
```

The source-reader callback copies a sample into an immutable frame handle and
publishes it to a bounded recording queue plus independent latest-frame preview
and analysis slots. It does not invoke consumer callbacks on the Media
Foundation reader thread. A full recording queue produces a `RecordingDrop`
event and increments its own counter; overwriting unread preview or analysis
frames increments those paths' skip counters instead. Source-reported stream
gaps have a separate count and event. Format changes, timestamp discontinuities,
and device loss are reported with segment/epoch boundaries.
Recording and status callbacks run on a separate dispatch worker; consumers
must not poll the recording queue and also install its callback. A consumer
that needs its own worker, such as the video recorder, starts capture without a
frame callback and waits directly on the bounded recording handoff. This avoids
adding another queue of frame buffers.

The fake source can negotiate from supported formats and inject deterministic
arrival jitter, source drops, disconnect/reconnects and format changes. Its
Catch2 `[video]` tests run without hardware. The `[video][hardware]` smoke test
is compiled only for the Media Foundation build and skips unless
`TRANSCRIBE_VIDEO_DEVICE_SMOKE=1`; it checks each detected camera with a
supported format sequentially and skips when none is available. The smoke test
verifies delivery of a nonempty frame, not image quality, simultaneous camera
operation, audiovisual synchronization or model inference.

## Workstation camera setup and preview

The WebView2 workstation lists cameras and each camera's supported capture
formats through allowlisted `list-cameras`, `start-preview`, and `stop-preview`
commands. The camera and format selectors, optional "Record video with take"
toggle, required-video toggle, and MP4 destination are part of ASIO setup.
Camera device, format, destination, and recording toggles are stored with local
workstation preferences and are not cleared by creating a new project.

Preview starts independently from a take and uses the capture backend's
latest-frame slot. Frames are downscaled to at most 640×360 off the audio
callback. When WebView2 exposes `ICoreWebView2Environment12` and
`ICoreWebView2_17`, read-only shared buffers carry the preview pixels. Otherwise
the workstation uses JPEG updates limited to 2 fps and labels the preview as
reduced. Neither preview transport shares the recording queue; preview skips
remain separate from recording drops. Starting an ASIO take stops the separate
preview source before opening the take's camera source.

The preview tab is keyboard navigable and announces its transport/status.
During capture the health strip reports measured video FPS, preview skips,
recording drops, segment count, encoder state, and synchronization provenance.
An arrival-time mapping is still an estimate and is not described as calibrated
sensor-to-audio latency. Hardware camera discovery and rendering require an
enabled Windows Media Foundation build; automated fake-source tests do not
claim physical-camera coverage.

## MP4 recording

`transcribe/video_recorder.hpp` provides a worker-based `VideoRecorder` and a
mockable `VideoEncoder` interface. On Windows, the optional Media Foundation
encoder writes H.264 in MP4, permits hardware transforms with software
fallback, passes native H.264 through when the sink writer supports it, and
reports the selected transform identity when Media Foundation exposes it.
Encoder output is read back through an `IMFSourceReader` to derive frame count,
duration, dimensions and frame rate from the finalized file.

The recorder consumes the capture source's bounded recording queue directly;
it does not accumulate a take or add a second frame queue. Frame presentation
timestamps remain the source of MP4 timestamps. Epoch changes are rebased only
to preserve a strictly increasing MP4 timeline; segment metadata retains the
original capture timestamps. Camera gaps, queue overflow, encoder-rejected
frames, device loss, cancellation and writer errors mark the result degraded.
When the encoder can finalize and verify a partial file, it is retained as a
degraded asset. A clean recording is flushed and published under an immutable
name; an existing destination is never replaced.

`VideoRecordingResult` includes the actual encoder identity, queue high-water
mark, drop counts, optional `ProjectVideo` metadata and any error. The live
controller opens the selected camera before starting ASIO, then starts the
video recorder after ASIO reports its stream open. Both legs are finalized in
order: audio capture and analysis first, then video flush/publication. A
required-video start failure prevents ASIO from starting; an optional-video
failure leaves audio running and marks the take degraded.

The ASIO callback reports accepted block frame/time pairs to a bounded,
lock-free timing handoff. The recorder worker pairs those with each video's
presentation/arrival times and updates an `ArrivalTimeEstimate` per contiguous
segment. Live metrics report negotiated format, measured frame rate, recording
drops, preview skips, segment count, encoder state, mapping provenance and fit
residual. Arrival-time mappings are estimates, never calibrated mappings.
Camera disconnects degrade the take; a source that reconnects continues in a
new segment. Capture errors stop the video leg and preserve a playable partial
when possible.

On project save, the controller's actual video metadata is attached through the
project video APIs and the immutable recording is copied into the project
directory. Until then, the metadata references the recorded external asset.
Video recording does not alter audio samples, note events, or the ASIO callback
work beyond a bounded lock-free timestamp observation.

The fake-encoder tests verify timestamp monotonicity, drop propagation,
failure-to-degraded transitions, immutable finalization, temporary-file cleanup
and bounded queue depth in a long synthetic run. For an opt-in real H.264/MP4
round-trip on Windows, set `TRANSCRIBE_VIDEO_ENCODER_SMOKE=1` before running the
`windows-video` test preset. The test writes synthetic frames and reads the
result with `IMFSourceReader`; it does not require a physical camera.

## Synchronized project review

The **Take video** display tab reviews only video assets registered in the
currently open project. WebView2 serves them through a dedicated
`projectvideo.transcribe` host and project-video route filtered to that endpoint;
this avoids the UI folder mapping intercepting video requests. The URL contains only the video's registered
project-array index, never an arbitrary filesystem path. The handler validates
the index against the open project, rechecks the saved file identity, and
supports single byte ranges for browser seeking. Cross-origin access is allowed
only from the local workstation UI origin. Unregistered indexes,
traversal-shaped paths, and unsatisfiable ranges are rejected. The UI folder
mapping and navigation allowlist are unchanged.

The score/audio playback cursor is authoritative. Each video seek uses its
persisted segment clock mapping, valid time ranges, drift, and mapping
provenance to select a frame. While audio or score playback runs, video drift
is corrected by a seek outside 120 ms or a playback-rate adjustment bounded to
3%; the HTML video clock never updates score timing. Selecting a score note
seeks to its onset and reports a frame/residual-based uncertainty. Frame-step
review and video-only slow motion do not move the audio cursor or edit score
timing.

An arrival-time mapping is labelled **Approximate synchronization**; a
calibration-event mapping is labelled **Calibrated synchronization**. Manual
adjustments are disclosed separately, and unestimated mappings are not used to
guess a frame. Explicit dropped/discontinuous frames and times outside mapped
segments display **No video** rather than a neighboring frame. A missing or
changed file offers **Locate video**; relinking updates the open project's
video reference and saves it without changing audio or score data. Other
project features remain usable if a video is unavailable.

## Calibrating a take

1. At the beginning of a recording, make three distinct, visible, audible
   events: tap the guitar body or strum muted strings. Keep the impact in the
   camera's view. Optionally repeat near the end of a long take to measure
   drift, rather than only an offset.
2. Open the saved project, select **Take video**, and expand **Calibrate
   audio/video synchronization**. Select **Detect audio taps**. This detects estimated transient
   candidates in the original audio, not in edited score notes. Choose each
   appropriate candidate and move the video-frame slider to the matching
   visible event. Wait until the frame is decoded, then select **Pair with visible
   frame**.
   Pair at least three different audio candidates and video frames in the
   same segment; remove an incorrect last pair before fitting.
3. Select **Preview fit** and inspect the proposed offset, drift, individual
   residuals and onset uncertainty. **Reject** leaves the existing mapping
   unchanged. Only **Accept** applies the fit, with `CalibrationEvent`
   provenance. Previewing and accepting do not retime audio or score notes.
4. If needed, use the millisecond nudge controls to move the video mapping
   earlier or later. A nudge records `ManualAdjustment` provenance and retains
   the immediately previous mapping for one **Undo nudge**, including after
   save/reopen. A subsequent nudge replaces that one-step snapshot; accepting a
   new calibration clears it.
5. These changes mark the project unsaved and are included in normal recovery
   autosave. Choose **Save** explicitly to update the named project.

Detection analyzes the whole recording when it is at most 24 seconds long,
otherwise only the first and last 12 seconds. The worker currently decodes the
whole original recording before analyzing those windows. The existing spectral
onset detector can mistake playing or background noise for a tap, so candidates
must be checked visually and paired deliberately. At most 256 candidates or
marked pairs are supported; excess candidates are reported rather than silently
truncated. The reported audio-onset uncertainty is one 1,024-sample analysis
window, not a sensor-latency measurement.

The fit rejects fewer than three pairs, repeated or out-of-order events, RMS
residuals above 25 ms, any individual residual above 50 ms, or drift above
10,000 ppm. Drift is fitted only when the marked video events span at least
30 seconds; otherwise the prior drift is retained, or zero is used when the
previous mapping was unestimated. The preview identifies that drift was not
measured. To estimate drift, mark events near both ends of a sufficiently long
segment.

Project metadata stores segment endpoints, nominal frame rate and explicit
gaps, not each encoded frame's exact timestamp or camera exposure time. Frame
presentation times and MP4 seeks are therefore estimates, especially with
variable frame rate, irregular timestamps, gaps or multiple segments. The UI
includes the onset window, half a nominal frame and fit residual in its
displayed seek uncertainty; this is a useful indicator, not a guaranteed
accuracy bound. A low residual does not prove correct pairing or eliminate
unmeasured camera/audio input latency. Review the visible event and recorded
pair list before accepting.

On a video-enabled Windows WebView2 test build, the optional real-host check
can be run with:

```powershell
$env:TRANSCRIBE_WEBVIEW2_VIDEO_SMOKE = "1"
ctest --test-dir out\build\msvc-video -C Release -R "^video_calibration_actual_host$" --output-on-failure
```

It generates a synthetic H.264 recording and audio, then exercises the real
resource handler, decoder and calibration bridge. It does not validate
physical-camera latency or a guitarist's ability to identify the visible taps.

## Calibrating fretboard geometry

Open **Take video**, seek to a clear, paused frame, and expand **Calibrate
fretboard geometry**. Choose the visible reference fret and number of strings,
then select **Mark or edit four corners**. Click, in order, the bass-string edge
at the nut, the treble-string edge at the nut, the treble-string edge at the
reference fret, and the bass-string edge at that fret. Drag the handles or focus
a handle and use the arrow keys to refine the quadrilateral. Select **Save
geometry** to update the project; use the normal project **Save** action to
persist it in the named project. Clearing geometry is also explicit.

The project stores the four points as normalized image coordinates along with
the reference video segment/frame, reference fret and string count. A
perspective transform draws the fret and string guide lines; fret spacing is
estimated using the equal-tempered scale between the nut and reference fret.
This is a manual geometric guide, not a fret detector: verify the overlay
against visible frets. It applies only to its marked frame and is hidden on
other frames. It does not follow a guitar that moves, estimate fretboard pose
over time, identify played notes, or alter the score. A new calibration replaces
the previous one for that video. Older projects migrate without an invented
geometry calibration.

## Optional automated visual analysis

The dependency-light `transcribe/visual_analysis.hpp` API supplies a
`VisualAnalysisBackend` registry, latest-frame worker and offline take analyzer.
The first ONNX adapter is intentionally a small, explicit contract rather than
a general arbitrary-model loader:

* Build both `TRANSCRIBE_ENABLE_VIDEO=ON` and `TRANSCRIBE_ENABLE_ONNX=ON`.
  The default build and video-only build do not include ONNX Runtime or load
  visual models.
* Register a user-provided ONNX file with its expected SHA-256, source
  provenance and license. No visual model weights are bundled, downloaded or
  represented as endorsed.
* The model takes one float32 `[1,height,width,3]` NHWC RGB tensor normalized
  to `[0,1]`. It returns one float32 `[1,landmarks,3]` tensor containing
  normalized `(x,y,raw_score)` triples. The adapter handles RGB32, RGB24,
  YUY2 and NV12 camera frames and uses CPU inference with one intra-op thread.
  Models with a different preprocessing or output contract need a separate
  explicit adapter; dimensions are never guessed from a file name.
* Raw landmark scores are ranking values, not probabilities that a fingering
  is correct. The mapper projects normalized fingertip landmarks through the
  saved four-corner fretboard calibration and emits `Model:<id>` observations
  with the calibration snapshot. No score position is changed automatically.
  Geometry remains frame-scoped: the analysis context must provide a
  calibration whose reference epoch and frame match the analyzed frame. A
  single saved calibration is not silently reused after the guitar or camera
  moves; this API does not include fretboard motion tracking.
* The worker consumes only `take_analysis_latest()` on its own thread. It
  drops frames older than the configured age limit and exposes metrics for
  capture-overwritten frames, stale frames, absent context or frame calibration,
  model failures, inference duration and emitted observations. A host should
  surface the `VisualAnalysisMetrics` snapshot as a
  `visual-analysis-metrics` WebView message; the UI has a receiver for those
  messages. The current workstation does not start the visual worker or publish
  its metrics, so the receiver is not evidence that visual analysis is
  integrated or available from the UI. Video analysis never executes on the
  ASIO callback or recording worker, and the recording queue remains
  independent.
* The offline analyzer accepts a frame lookup over a saved take. It maps each
  audio note onset through that take's `ClockMapping`, asks the reader for a
  frame inside the returned uncertainty interval, and reuses inference for
  notes sharing a frame. Missing calibration, invalid mapping or unavailable
  frames are reported as notes without a frame; there is no silent zero-offset
  fallback.

The dependency-free evaluator consumes manually labeled take records and
reports string, fret and exact-position accuracy against both visual candidates
and the audio-only ergonomic baseline. It groups results by explicit dataset
split, visible/occluded state, open strings, barre chords and performer. Every
dataset must identify its provenance and license, explicitly assign train,
validation and test samples, and keep performers disjoint across those splits.
For example:

```powershell
python python\visual_fingering_evaluation.py `
  --dataset path\to\annotated-takes.json `
  --output-json evaluation\visual-fingering.json `
  --output-markdown evaluation\visual-fingering.md
```

Use real, manually annotated recordings with documented rights for any
generalization claim. Synthetic or self-recorded fixture results are only
workflow checks. A benchmark report alone does not justify increasing
`visual_disagreement_cost`; retain its default of zero unless an independently
reviewed evaluation supports a change.

## Release and long-take acceptance

The Windows CI video lane compiles the Media Foundation feature and runs
deterministic fake-source/project tests. It deliberately does not access a
camera, exercise the operating-system H.264 encoder, or make hardware timing
claims. Record device and workstation results in the
[manual acceptance checklist](live-manual-acceptance.md).

For long-take qualification, run matched 30-minute ASIO-only and ASIO-plus-video
captures at 1080p/60 where the camera and encoder support that mode. Record the
actual negotiated format and codec; if 1080p/60 is unavailable, state the
highest tested mode and leave the 1080p/60 check pending. For both runs, capture
the ASIO gap count, CPU average/peak, process memory average/peak, and duration.
For video, also record start/end A/V offset after calibration, fitted drift,
residual uncertainty, recording drops and encoder status. Use the same audio
input, buffer configuration and workload for the paired runs. Report any
increase in ASIO gaps with video enabled; do not describe an unreported increase
as a successful run. Preserve the raw logs and machine/device identifiers with
the acceptance record.
