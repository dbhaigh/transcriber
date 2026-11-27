(() => {
  const $ = (id) => document.getElementById(id);
  const player = $("video-review-player");
  const stage = $("video-review-stage");
  const fretboardOverlay = $("fretboard-overlay");
  const fretboardPanel = $("fretboard-calibration");
  const fretboardMark = $("fretboard-mark-corners");
  const fretboardSave = $("fretboard-save");
  const fretboardClear = $("fretboard-clear");
  const fretboardReferenceFret = $("fretboard-reference-fret");
  const fretboardStringCount = $("fretboard-string-count");
  const fretboardStatus = $("fretboard-calibration-status");
  const fretboardPointList = $("fretboard-calibration-points");
  const observationState = $("visual-observation-state");
  const observationString = $("visual-observation-string");
  const observationFret = $("visual-observation-fret");
  const saveObservation = $("save-visual-observation");
  const observationStatus = $("visual-observation-status");
  const fretboardPointInputs = [
    ["nut_bass_edge", "fretboard-nut-bass-x", "fretboard-nut-bass-y"],
    ["nut_treble_edge", "fretboard-nut-treble-x", "fretboard-nut-treble-y"],
    ["reference_treble_edge", "fretboard-reference-treble-x", "fretboard-reference-treble-y"],
    ["reference_bass_edge", "fretboard-reference-bass-x", "fretboard-reference-bass-y"],
  ].map(([key, xId, yId]) => ({ key, x: $(xId), y: $(yId) }));
  const source = $("video-review-source");
  const status = $("video-review-status");
  const empty = $("video-review-empty");
  const relink = $("video-review-relink");
  const frameBack = $("video-frame-back");
  const frameForward = $("video-frame-forward");
  const slowMotion = $("video-slow-motion");
  const speed = $("video-review-rate");
  const calibrationPanel = $("video-calibration");
  const detectTaps = $("video-calibration-detect");
  const onsetSelect = $("video-calibration-onset");
  const frameSlider = $("video-calibration-frame");
  const frameLabel = $("video-calibration-frame-label");
  const markPair = $("video-calibration-mark");
  const removePair = $("video-calibration-remove");
  const fitCalibration = $("video-calibration-fit");
  const calibrationStatus = $("video-calibration-status");
  const pairList = $("video-calibration-pairs");
  const savedCalibration = $("video-calibration-saved");
  const savedPairList = $("video-calibration-saved-pairs");
  const previewPanel = $("video-calibration-preview");
  const previewResult = $("video-calibration-result");
  const residualList = $("video-calibration-residuals");
  const acceptCalibration = $("video-calibration-accept");
  const rejectCalibration = $("video-calibration-reject");
  const nudgeAmount = $("video-clock-nudge");
  const nudgeEarlier = $("video-clock-earlier");
  const nudgeLater = $("video-clock-later");
  const undoNudge = $("video-clock-undo");

  let assets = [];
  let notes = [];
  let asset = null;
  let selectedNoteId = "";
  let playbackSeconds = null;
  let playbackActive = false;
  let currentTarget = null;
  let loadedSourceUrl = "";
  let frameReady = false;
  let audioOnsets = [];
  let calibrationPairs = [];
  let calibrationPreview = null;
  let calibrationAwaiting = false;
  let hostBusy = false;
  let projectKey = null;
  let fretboardDraft = null;
  let fretboardArmed = false;
  let fretboardMarkIndex = 0;
  let fretboardDragging = null;
  let fretboardAwaiting = false;
  let observationAwaiting = false;
  let nextObservationId = 1;

  const fretboardCorners = [
    ["nut_bass_edge", "Nut · bass-string edge"],
    ["nut_treble_edge", "Nut · treble-string edge"],
    ["reference_treble_edge", "Reference fret · treble-string edge"],
    ["reference_bass_edge", "Reference fret · bass-string edge"],
  ];
  const svgNamespace = "http://www.w3.org/2000/svg";

  function setStatus(message) {
    if (status.textContent !== message) status.textContent = message;
  }

  function bigint(value) {
    try {
      return BigInt(value);
    } catch {
      return null;
    }
  }

  function gapFrames(selectedAsset, segment) {
    const first = bigint(segment.first_frame);
    const count = bigint(segment.frame_count);
    if (first === null || count === null) return [];
    const frames = new Set();
    for (const gap of selectedAsset.gaps || []) {
      const frame = bigint(gap.frame_index);
      if (String(gap.epoch) === String(segment.epoch) && frame !== null &&
          frame >= first && frame - first < count) {
        frames.add(frame.toString());
      }
    }
    return [...frames].map(value => BigInt(value))
      .sort((left, right) => left < right ? -1 : left > right ? 1 : 0);
  }

  function fileTimeForSourceFrame(selectedAsset, segmentIndex, sourceFrame, fps, gaps) {
    let offsetSeconds = 0;
    for (let index = 0; index < segmentIndex; index += 1) {
      const segment = selectedAsset.segments[index];
      const start = bigint(segment.first_presentation_time_ns);
      const end = bigint(segment.last_presentation_time_ns);
      if (start === null || end === null || end < start) return null;
      offsetSeconds += Number(end - start) / 1e9 + 1e-7;
    }
    const segment = selectedAsset.segments[segmentIndex];
    const first = bigint(segment.first_frame);
    if (first === null) return null;
    let firstEncoded = first;
    for (const gap of gaps) {
      if (gap !== firstEncoded) break;
      firstEncoded += 1n;
    }
    return offsetSeconds + Number(sourceFrame - firstEncoded) / fps;
  }

  function targetForSourceFrame(selectedAsset, segment, segmentIndex, sourceFrame) {
    const firstFrame = bigint(segment.first_frame);
    const frameCount = bigint(segment.frame_count);
    const fileFrameOffset = bigint(segment.file_frame_offset);
    if (firstFrame === null || frameCount === null || fileFrameOffset === null ||
        sourceFrame < firstFrame || sourceFrame >= firstFrame + frameCount) {
      return { kind: "outside-segment", segmentIndex, sourceFrame };
    }
    const matchingGaps = gapFrames(selectedAsset, segment);
    if (matchingGaps.some(frame => frame === sourceFrame)) {
      return { kind: "gap", segmentIndex, sourceFrame, segment };
    }
    const precedingGaps = matchingGaps.filter(frame => frame < sourceFrame).length;
    const fileFrame = fileFrameOffset + sourceFrame - firstFrame -
      BigInt(precedingGaps);
    const fps = Number(selectedAsset.nominal_fps);
    if (!Number.isFinite(fps) || fps <= 0 || fileFrame < 0n) {
      return { kind: "invalid-timing", segmentIndex, sourceFrame, segment };
    }
    const videoTime = fileTimeForSourceFrame(
      selectedAsset, segmentIndex, sourceFrame, fps, matchingGaps);
    if (videoTime === null || !Number.isFinite(videoTime) || videoTime < 0) {
      return { kind: "invalid-timing", segmentIndex, sourceFrame, segment };
    }
    const mapping = segment.mapping || {};
    const residual = Number(mapping.residual_error_seconds);
    const onsetUncertainty = Number(segment.calibration?.audio_uncertainty_seconds);
    const uncertaintySeconds = (Number.isFinite(residual) ? Math.max(0, residual) : 0) +
      (Number.isFinite(onsetUncertainty) ? Math.max(0, onsetUncertainty) : 0) +
      .5 / fps;
    return {
      kind: "frame",
      segmentIndex,
      segment,
      sourceFrame,
      fileFrame,
      videoTime,
      uncertaintySeconds,
      provenance: mapping.provenance || "unestimated",
    };
  }

  function targetForFileFrame(selectedAsset, fileFrame) {
    for (let index = 0; index < selectedAsset.segments.length; index += 1) {
      const segment = selectedAsset.segments[index];
      const first = bigint(segment.first_frame);
      const count = bigint(segment.frame_count);
      const offset = bigint(segment.file_frame_offset);
      if (first === null || count === null || offset === null) continue;
      const gaps = gapFrames(selectedAsset, segment);
      const encodedCount = count - BigInt(gaps.length);
      if (fileFrame < offset || fileFrame >= offset + encodedCount) continue;
      let sourceFrame = first + fileFrame - offset;
      for (const gap of gaps) {
        if (gap > sourceFrame) break;
        sourceFrame += 1n;
      }
      return targetForSourceFrame(selectedAsset, segment, index, sourceFrame);
    }
    return { kind: "no-segment" };
  }

  function mapAudioTime(selectedAsset, audioSeconds) {
    if (!selectedAsset || !selectedAsset.available) {
      return { kind: "missing" };
    }
    if (!Number.isFinite(audioSeconds) || audioSeconds < 0) {
      return { kind: "invalid-time" };
    }
    let sawUnestimatedMapping = false;
    for (let index = 0; index < selectedAsset.segments.length; index += 1) {
      const segment = selectedAsset.segments[index];
      const mapping = segment.mapping || {};
      if (audioSeconds < Number(mapping.valid_audio_start_seconds) ||
          audioSeconds > Number(mapping.valid_audio_end_seconds)) continue;
      if (mapping.provenance === "unestimated") {
        sawUnestimatedMapping = true;
        continue;
      }
      const driftScale = 1 + Number(mapping.drift_ppm || 0) / 1e6;
      const streamOrigin = bigint(mapping.stream_origin_ns);
      const streamStart = bigint(mapping.valid_stream_start_ns);
      const streamEnd = bigint(mapping.valid_stream_end_ns);
      const firstPresentation = bigint(segment.first_presentation_time_ns);
      const lastPresentation = bigint(segment.last_presentation_time_ns);
      const firstFrame = bigint(segment.first_frame);
      if (!(driftScale > 0) || streamOrigin === null || streamStart === null ||
          streamEnd === null || firstPresentation === null ||
          lastPresentation === null || firstFrame === null) {
        return { kind: "invalid-timing" };
      }
      const audioDeltaNs = (audioSeconds -
        Number(mapping.audio_time_at_stream_origin_seconds)) /
        driftScale * 1e9;
      if (!Number.isFinite(audioDeltaNs) ||
          Math.abs(audioDeltaNs) > Number.MAX_SAFE_INTEGER) {
        return { kind: "invalid-timing" };
      }
      const streamTime = streamOrigin + BigInt(Math.round(audioDeltaNs));
      if (streamTime < streamStart || streamTime > streamEnd ||
          streamTime < firstPresentation || streamTime > lastPresentation) {
        continue;
      }
      const fps = Number(selectedAsset.nominal_fps);
      if (!Number.isFinite(fps) || fps <= 0) return { kind: "invalid-timing" };
      const elapsedSeconds = Number(streamTime - firstPresentation) / 1e9;
      const sourceFrame = firstFrame + BigInt(Math.round(elapsedSeconds * fps));
      const target = targetForSourceFrame(selectedAsset, segment, index, sourceFrame);
      if (target.kind === "frame") {
        target.audioSeconds = audioSeconds;
        return target;
      }
      if (target.kind === "gap") return target;
    }
    return { kind: sawUnestimatedMapping ? "unestimated" : "no-segment" };
  }

  function clearPlayerSource() {
    player.pause();
    player.removeAttribute("src");
    player.load();
    loadedSourceUrl = "";
    stage.hidden = true;
    frameReady = false;
    delete player.dataset.targetTime;
  }

  function loadAssetSource(selectedAsset) {
    const url = selectedAsset?.available ? selectedAsset.source_url || "" : "";
    if (selectedAsset?.width > 0 && selectedAsset?.height > 0) {
      stage.style.aspectRatio = `${selectedAsset.width} / ${selectedAsset.height}`;
    }
    if (url === loadedSourceUrl) return;
    player.pause();
    if (url) {
      player.src = url;
      player.load();
    } else {
      player.removeAttribute("src");
      player.load();
    }
    loadedSourceUrl = url;
  }

  function setCalibrationStatus(message) {
    calibrationStatus.textContent = message;
  }

  function sendCalibration(action, fields = {}) {
    if (!window.chrome?.webview) {
      setCalibrationStatus("Calibration requires the native workstation.");
      return false;
    }
    window.dispatchEvent(new CustomEvent("transcribe:video-calibration-action", {
      detail: { action, fields },
    }));
    return true;
  }

  function resetCalibration(message) {
    audioOnsets = [];
    calibrationPairs = [];
    calibrationPreview = null;
    calibrationAwaiting = false;
    onsetSelect.replaceChildren(new Option("Detect audio taps first", ""));
    pairList.replaceChildren();
    previewPanel.hidden = true;
    residualList.replaceChildren();
    setCalibrationStatus(message ||
      "Calibration requires the original audio and a visible project video.");
  }

  function resetFretboardCalibration(message) {
    fretboardDraft = null;
    fretboardArmed = false;
    fretboardMarkIndex = 0;
    fretboardDragging = null;
    fretboardAwaiting = false;
    if (message) fretboardStatus.textContent = message;
    renderFretboardOverlay();
    updateFretboardControls();
  }

  function sameFretboardFrame(calibration) {
    return Boolean(calibration && currentTarget?.kind === "frame" &&
      String(calibration.reference_epoch) === String(currentTarget.segment.epoch) &&
      String(calibration.reference_frame) === currentTarget.sourceFrame.toString());
  }

  function syncFretboardPointInputs() {
    if (fretboardPointInputs.some(item =>
      item.x === document.activeElement || item.y === document.activeElement)) return;
    const calibration = sameFretboardFrame(fretboardDraft)
      ? fretboardDraft
      : sameFretboardFrame(asset?.fretboard_calibration)
        ? asset.fretboard_calibration : null;
    for (const item of fretboardPointInputs) {
      const point = calibration?.[item.key];
      item.x.value = point ? String(point.x) : "";
      item.y.value = point ? String(point.y) : "";
    }
  }

  function fretboardCalibrationForFrame() {
    if (sameFretboardFrame(fretboardDraft)) return fretboardDraft;
    if (sameFretboardFrame(asset?.fretboard_calibration)) {
      return asset.fretboard_calibration;
    }
    return null;
  }

  function validFretboardCorners(calibration) {
    const corners = [
      calibration?.nut_bass_edge,
      calibration?.reference_bass_edge,
      calibration?.reference_treble_edge,
      calibration?.nut_treble_edge,
    ];
    if (corners.some(point => !point ||
        !Number.isFinite(point.x) || !Number.isFinite(point.y) ||
        point.x < 0 || point.x > 1 || point.y < 0 || point.y > 1)) return false;
    let orientation = 0;
    for (let index = 0; index < corners.length; index += 1) {
      const first = corners[index];
      const second = corners[(index + 1) % corners.length];
      const third = corners[(index + 2) % corners.length];
      const cross = (second.x - first.x) * (third.y - second.y) -
        (second.y - first.y) * (third.x - second.x);
      if (Math.abs(cross) < 1e-8 ||
          (orientation !== 0 && cross * orientation <= 0)) return false;
      orientation = cross;
    }
    let twiceArea = 0;
    for (let index = 0; index < corners.length; index += 1) {
      const first = corners[index];
      const second = corners[(index + 1) % corners.length];
      twiceArea += first.x * second.y - second.x * first.y;
    }
    return Math.abs(twiceArea) >= 1e-5;
  }

  function fretboardTransform(calibration) {
    const p0 = calibration.nut_bass_edge;
    const p1 = calibration.reference_bass_edge;
    const p2 = calibration.reference_treble_edge;
    const p3 = calibration.nut_treble_edge;
    const dx1 = p1.x - p2.x;
    const dx2 = p3.x - p2.x;
    const dx3 = p0.x - p1.x + p2.x - p3.x;
    const dy1 = p1.y - p2.y;
    const dy2 = p3.y - p2.y;
    const dy3 = p0.y - p1.y + p2.y - p3.y;
    let g = 0;
    let h = 0;
    if (Math.abs(dx3) + Math.abs(dy3) > 1e-10) {
      const determinant = dx1 * dy2 - dx2 * dy1;
      if (Math.abs(determinant) < 1e-10) return null;
      g = (dx3 * dy2 - dx2 * dy3) / determinant;
      h = (dx1 * dy3 - dx3 * dy1) / determinant;
    }
    const transform = (u, v) => {
      const divisor = g * u + h * v + 1;
      if (Math.abs(divisor) < 1e-10) return null;
      const x = (p1.x - p0.x + g * p1.x) * u +
        (p3.x - p0.x + h * p3.x) * v + p0.x;
      const y = (p1.y - p0.y + g * p1.y) * u +
        (p3.y - p0.y + h * p3.y) * v + p0.y;
      return { x: x / divisor, y: y / divisor };
    };
    return transform;
  }

  function svgNode(name, attributes = {}) {
    const node = document.createElementNS(svgNamespace, name);
    for (const [key, value] of Object.entries(attributes)) {
      node.setAttribute(key, String(value));
    }
    return node;
  }

  function drawFretboardPath(transform, start, end, className) {
    const first = transform(...start);
    const last = transform(...end);
    if (!first || !last) return;
    fretboardOverlay.append(svgNode("path", {
      class: className,
      d: `M ${first.x * 1000} ${first.y * 1000} L ${last.x * 1000} ${last.y * 1000}`,
    }));
  }

  function renderFretboardOverlay() {
    fretboardOverlay.replaceChildren();
    fretboardOverlay.classList.toggle("armed", fretboardArmed);
    const frame = currentTarget?.kind === "frame" && frameReady &&
      player.paused && !playbackActive;
    const calibration = frame ? fretboardCalibrationForFrame() : null;
    if (frame && fretboardArmed) {
      fretboardOverlay.append(svgNode("rect", {
        class: "fretboard-capture-surface",
        x: 0, y: 0, width: 1000, height: 1000,
      }));
    }
    if (!calibration || !validFretboardCorners(calibration)) {
      fretboardPointList.replaceChildren();
      if (fretboardDraft) {
        for (const [key, label] of fretboardCorners) {
          const point = fretboardDraft[key];
          const item = document.createElement("li");
          item.textContent = point
            ? `${label}: ${(point.x * 100).toFixed(1)}%, ${(point.y * 100).toFixed(1)}%`
            : `${label}: not marked`;
          fretboardPointList.append(item);
        }
      }
      return;
    }

    const transform = fretboardTransform(calibration);
    if (!transform) return;
    const outline = [
      calibration.nut_bass_edge,
      calibration.reference_bass_edge,
      calibration.reference_treble_edge,
      calibration.nut_treble_edge,
    ].map(point => `${point.x * 1000},${point.y * 1000}`).join(" ");
    fretboardOverlay.append(svgNode("polygon", {
      class: "fretboard-outline",
      points: outline,
    }));

    const referenceFret = Number(calibration.reference_fret);
    const referenceDistance = 1 - 2 ** (-referenceFret / 12);
    for (let fret = 0; fret <= referenceFret; fret += 1) {
      const position = (1 - 2 ** (-fret / 12)) / referenceDistance;
      drawFretboardPath(transform, [position, 0], [position, 1],
        fret === 0 ? "fretboard-outline" : "fretboard-fret");
    }
    const stringCount = Number(calibration.string_count);
    for (let stringIndex = 0; stringIndex < stringCount; stringIndex += 1) {
      const position = stringIndex / (stringCount - 1);
      drawFretboardPath(transform, [0, position], [1, position], "fretboard-string");
    }

    fretboardPointList.replaceChildren();
    for (const [key, label] of fretboardCorners) {
      const point = calibration[key];
      const item = document.createElement("li");
      item.textContent =
        `${label}: ${(point.x * 100).toFixed(1)}%, ${(point.y * 100).toFixed(1)}%`;
      fretboardPointList.append(item);
      const handle = svgNode("circle", {
        class: "fretboard-handle",
        cx: point.x * 1000,
        cy: point.y * 1000,
        r: 12,
        "data-corner": key,
        tabindex: fretboardDraft ? 0 : -1,
        role: "slider",
        "aria-label": label,
        "aria-valuemin": 0,
        "aria-valuemax": 100,
        "aria-valuenow": Math.round(point.x * 100),
        "aria-valuetext": `${(point.x * 100).toFixed(1)}% across, ${(point.y * 100).toFixed(1)}% down`,
      });
      fretboardOverlay.append(handle);
    }
  }

  function updateFretboardControls() {
    const available = Boolean(asset?.available);
    const blocked = hostBusy || fretboardAwaiting || playbackActive;
    const readyFrame = available && currentTarget?.kind === "frame" &&
      frameReady && player.paused && !playbackActive;
    fretboardMark.disabled = !readyFrame || blocked;
    fretboardReferenceFret.disabled = blocked;
    fretboardStringCount.disabled = blocked;
    for (const item of fretboardPointInputs) {
      item.x.disabled = !readyFrame || blocked || !sameFretboardFrame(fretboardDraft);
      item.y.disabled = item.x.disabled;
    }
    const sameDraftFrame = sameFretboardFrame(fretboardDraft);
    const hasCorners = sameDraftFrame && validFretboardCorners(fretboardDraft);
    const referenceFret = Number(fretboardDraft?.reference_fret ??
      fretboardReferenceFret.value);
    const stringCount = Number(fretboardDraft?.string_count ??
      fretboardStringCount.value);
    fretboardSave.disabled = !readyFrame || blocked || !hasCorners ||
      !Number.isInteger(referenceFret) || referenceFret < 1 || referenceFret > 24 ||
      !Number.isInteger(stringCount) || stringCount < 2 || stringCount > 12;
    fretboardClear.disabled = blocked || !asset?.fretboard_calibration;
    syncFretboardPointInputs();
    renderFretboardOverlay();

    if (!available) {
      fretboardStatus.textContent =
        "Open a project with an available video to calibrate its fretboard geometry.";
    } else if (!readyFrame) {
      fretboardStatus.textContent = fretboardDraft
        ? `Geometry draft is tied to frame ${fretboardDraft.reference_frame}; return to that decoded, paused frame to edit or save it.`
        : "Pause on a decoded project-video frame to mark the fretboard.";
    } else if (fretboardAwaiting) {
      fretboardStatus.textContent = "Saving the fretboard calibration.";
    } else if (fretboardArmed) {
      const next = fretboardCorners[fretboardMarkIndex];
      fretboardStatus.textContent = next
        ? `Click ${next[1]} on the video. ${fretboardCorners.length - fretboardMarkIndex} point(s) remain.`
        : "All four corners are marked. Drag a handle to refine the overlay, then save.";
    } else if (sameFretboardFrame(fretboardDraft)) {
      fretboardStatus.textContent = hasCorners
        ? "Four corners are ready. Drag the handles to refine, then save the geometry."
        : "Mark all four corners in order: nut bass, nut treble, reference treble, reference bass.";
    } else if (sameFretboardFrame(asset.fretboard_calibration)) {
      fretboardStatus.textContent =
        "Saved overlay shown for this reference frame. Calibrations do not track guitar movement.";
    } else if (asset.fretboard_calibration) {
      fretboardStatus.textContent =
        `Saved geometry belongs to reference frame ${asset.fretboard_calibration.reference_frame}; it is hidden on other frames.`;
    } else {
      fretboardStatus.textContent =
        "Choose a reference fret and string count, then mark the four visible fretboard corners.";
    }
  }

  function pointerPoint(event) {
    const bounds = fretboardOverlay.getBoundingClientRect();
    if (!bounds.width || !bounds.height) return null;
    return {
      x: Math.max(0, Math.min(1, (event.clientX - bounds.left) / bounds.width)),
      y: Math.max(0, Math.min(1, (event.clientY - bounds.top) / bounds.height)),
    };
  }

  function startFretboardDraft() {
    if (!currentTarget?.segment || !frameReady || !player.paused) return;
    const saved = asset?.fretboard_calibration;
    fretboardDraft = sameFretboardFrame(saved)
      ? { ...saved }
      : {
          reference_epoch: String(currentTarget.segment.epoch),
          reference_frame: currentTarget.sourceFrame.toString(),
          reference_fret: Number(fretboardReferenceFret.value),
          string_count: Number(fretboardStringCount.value),
          nut_bass_edge: null,
          nut_treble_edge: null,
          reference_treble_edge: null,
          reference_bass_edge: null,
        };
    fretboardReferenceFret.value = String(fretboardDraft.reference_fret);
    fretboardStringCount.value = String(fretboardDraft.string_count);
    syncFretboardPointInputs();
    fretboardMarkIndex = 0;
    fretboardArmed = true;
    fretboardStatus.textContent =
      `Click ${fretboardCorners[0][1]} on the video. Four ordered corners define the overlay.`;
    updateFretboardControls();
  }

  function saveFretboardDraft() {
    if (fretboardSave.disabled || !fretboardDraft) return;
    const fields = {
      video_id: asset.id,
      reference_epoch: String(fretboardDraft.reference_epoch),
      reference_frame: String(fretboardDraft.reference_frame),
      reference_fret: String(fretboardDraft.reference_fret),
      string_count: String(fretboardDraft.string_count),
    };
    for (const [key] of fretboardCorners) {
      const point = fretboardDraft[key];
      fields[`${key === "nut_bass_edge" ? "nut_bass" :
        key === "nut_treble_edge" ? "nut_treble" :
          key === "reference_treble_edge" ? "reference_treble" :
            "reference_bass"}_x`] = String(point.x);
      fields[`${key === "nut_bass_edge" ? "nut_bass" :
        key === "nut_treble_edge" ? "nut_treble" :
          key === "reference_treble_edge" ? "reference_treble" :
            "reference_bass"}_y`] = String(point.y);
    }
    fretboardAwaiting = true;
    if (!sendCalibration("save-fretboard-calibration", fields)) {
      fretboardAwaiting = false;
    }
    updateControls();
  }

  function renderCalibrationPairs() {
    pairList.replaceChildren();
    for (const pair of calibrationPairs) {
      const item = document.createElement("li");
      item.textContent = `Audio ${pair.seconds.toFixed(3)} s · video frame ${pair.videoFrame} · segment ${pair.epoch}`;
      pairList.append(item);
    }
  }

  let savedCalibrationSegment = null;
  function renderSavedCalibration(segment) {
    if (savedCalibrationSegment === segment) return;
    savedCalibrationSegment = segment;
    savedPairList.replaceChildren();
    const saved = segment?.calibration;
    if (!saved) {
      savedCalibration.textContent = "";
      return;
    }
    savedCalibration.textContent =
      `Saved calibration: ${saved.events.length} marked pairs; ` +
      (saved.drift_estimated ? "drift fitted from a long baseline." :
        "drift not measured; prior drift or zero was used.");
    for (const event of saved.events) {
      const item = document.createElement("li");
      item.textContent = `Audio ${Number(event.audio_seconds).toFixed(3)} s · video frame ${event.video_frame} · residual ${(Number(event.residual_seconds) * 1000).toFixed(1)} ms`;
      savedPairList.append(item);
    }
  }

  function availableFileFrames(selectedAsset) {
    let total = 0n;
    for (const segment of selectedAsset?.segments || []) {
      const count = bigint(segment.frame_count);
      const offset = bigint(segment.file_frame_offset);
      if (count === null || offset === null) return null;
      const end = offset + count - BigInt(gapFrames(selectedAsset, segment).length);
      if (end > total) total = end;
    }
    return total;
  }

  function updateCalibrationControls() {
    const available = Boolean(asset?.available);
    const blocked = hostBusy || calibrationAwaiting || playbackActive;
    const total = available ? availableFileFrames(asset) : null;
    const sliderReady = total !== null && total > 0n &&
      total <= BigInt(Number.MAX_SAFE_INTEGER);
    frameSlider.disabled = !available || blocked || !sliderReady;
    frameSlider.max = sliderReady ? String(total - 1n) : "0";
    if (currentTarget?.kind === "frame" && currentTarget.fileFrame <=
        BigInt(Number.MAX_SAFE_INTEGER)) {
      frameSlider.value = currentTarget.fileFrame.toString();
      frameLabel.textContent =
        `Video frame ${currentTarget.sourceFrame} at ${currentTarget.videoTime.toFixed(3)} s · segment ${currentTarget.segment.epoch}` +
        (frameReady ? "" : " · waiting for decoded frame");
    } else {
      frameLabel.textContent = "No frame selected";
    }
    detectTaps.disabled = !available || blocked;
    onsetSelect.disabled = blocked || audioOnsets.length === 0;
    markPair.disabled = !available || blocked || Boolean(calibrationPreview) ||
      !onsetSelect.value || currentTarget?.kind !== "frame" ||
      !frameReady || !player.paused;
    removePair.disabled = blocked || Boolean(calibrationPreview) ||
      calibrationPairs.length === 0;
    fitCalibration.disabled = blocked || Boolean(calibrationPreview) ||
      calibrationPairs.length < 3;
    acceptCalibration.disabled = blocked || !calibrationPreview;
    rejectCalibration.disabled = blocked || !calibrationPreview;
    const segment = currentTarget?.segment;
    const hasMapping = segment?.mapping?.provenance &&
      segment.mapping.provenance !== "unestimated";
    nudgeEarlier.disabled = !available || blocked || Boolean(calibrationPreview) || !hasMapping;
    nudgeLater.disabled = nudgeEarlier.disabled;
    undoNudge.disabled = !available || blocked || Boolean(calibrationPreview) ||
      !segment?.manual_can_undo;
    renderSavedCalibration(segment || null);
    updateFretboardControls();
  }

  function updateControls() {
    source.disabled = hostBusy || assets.length < 2;
    const frameStepReady = Boolean(asset?.available && currentTarget?.segment &&
      currentTarget.sourceFrame !== undefined && !playbackActive);
    frameBack.disabled = !frameStepReady;
    frameForward.disabled = !frameStepReady;
    slowMotion.disabled = !asset?.available || !currentTarget ||
      currentTarget.kind !== "frame" || playbackActive;
    slowMotion.textContent = player.paused ? "Play slow motion" : "Pause slow motion";
    const visible = observationState.value === "visible";
    saveObservation.disabled = hostBusy || observationAwaiting || playbackActive ||
      !asset?.available || !currentTarget?.segment || !frameReady ||
      !player.paused || !selectedNoteId ||
      (visible && (!Number.isInteger(Number(observationString.value)) ||
        Number(observationString.value) < 1 ||
        !Number.isInteger(Number(observationFret.value)) ||
        Number(observationFret.value) < 0));
    observationString.disabled = !visible || observationAwaiting;
    observationFret.disabled = !visible || observationAwaiting;
    updateCalibrationControls();
  }

  function saveVisualObservation() {
    if (saveObservation.disabled || !asset || !currentTarget?.segment ||
        !selectedNoteId) return;
    const fields = {
      id: `visual-observation-${Date.now()}-${nextObservationId++}`,
      note_id: selectedNoteId,
      video_id: asset.id,
      epoch: String(currentTarget.segment.epoch),
      first_frame: currentTarget.sourceFrame.toString(),
      last_frame: currentTarget.sourceFrame.toString(),
      state: observationState.value,
    };
    if (observationState.value === "visible") {
      fields.string = String(Number(observationString.value));
      fields.fret = String(Number(observationFret.value));
    }
    observationAwaiting = true;
    observationStatus.textContent = "Saving review evidence without changing the score…";
    if (!sendCalibration("save-visual-fingering-observation", fields)) {
      observationAwaiting = false;
    }
    updateControls();
  }

  function syncLabel(target) {
    if (target.provenance === "arrival-time-estimate") {
      return `Approximate synchronization (arrival-time estimate) · video seek uncertainty ±${Math.round(target.uncertaintySeconds * 1000)} ms.`;
    }
    if (target.provenance === "calibration-event") {
      return `Calibrated synchronization · video seek uncertainty ±${Math.round(target.uncertaintySeconds * 1000)} ms.`;
    }
    if (target.provenance === "manual-adjustment") {
      return `Manual clock adjustment (user-adjusted) · video seek uncertainty ±${Math.round(target.uncertaintySeconds * 1000)} ms.`;
    }
    return "Synchronization is unavailable.";
  }

  function applyTarget(target, { seekingNote = false, stepping = false, calibrating = false } = {}) {
    currentTarget = target;
    frameReady = false;
    if (!target || target.kind !== "frame") {
      player.pause();
      stage.hidden = true;
      delete player.dataset.targetTime;
      if (target?.kind === "gap") {
        setStatus("No video at this time (recorded frame gap). A neighboring frame is not shown.");
      } else if (target?.kind === "missing" || (asset && !asset.available)) {
        setStatus(asset?.status_message ||
          "Video is missing or changed. Locate the video to relink this project asset.");
      } else if (target?.kind === "unestimated") {
        setStatus("No video at this time: the project clock mapping is unestimated.");
      } else if (target?.kind === "invalid-time") {
        setStatus("No video at this time: the audio playback position is invalid.");
      } else {
        setStatus("No video at this time (outside a mapped recording segment).");
      }
      updateControls();
      return;
    }

    loadAssetSource(asset);
    stage.hidden = false;
    empty.hidden = true;
    player.dataset.targetTime = target.videoTime.toFixed(6);
    if (loadedSourceUrl) {
      const difference = target.videoTime - Number(player.currentTime || 0);
      try {
        if (playbackActive) player.playbackRate = 1;
        if (!playbackActive || Math.abs(difference) > .12) {
          player.currentTime = target.videoTime;
        } else {
          player.playbackRate = Math.max(.97, Math.min(1.03, 1 + difference * .08));
        }
      } catch (error) {
        player.pause();
        setStatus(`Video seek failed: ${error.message}`);
        updateControls();
        return;
      }
      frameReady = !playbackActive && player.readyState >= 2 && !player.seeking &&
        Math.abs(player.currentTime - target.videoTime) < .5 / Number(asset.nominal_fps);
    }
    if (playbackActive && player.paused) {
      player.play().catch(error => {
        setStatus(`Synchronized video playback failed: ${error.message}`);
      });
    } else if (!playbackActive) {
      player.pause();
    }
    const provenance = syncLabel(target);
    if (seekingNote) {
      const note = notes.find(item => item.id === selectedNoteId);
      const onset = Number(note?.start);
      setStatus(`Selected note onset ${Number.isFinite(onset) ? `${onset.toFixed(3)} s` : ""}: ${provenance}`);
    } else if (calibrating) {
      setStatus(`Calibration frame at ${target.videoTime.toFixed(3)} s; score/audio cursor unchanged. ${provenance}`);
    } else if (stepping) {
      setStatus(`Frame-step review at ${target.videoTime.toFixed(3)} s; score/audio cursor unchanged. ${provenance}`);
    } else {
      setStatus(provenance);
    }
    updateControls();
  }

  function showAssetState() {
    source.replaceChildren();
    for (const candidate of assets) {
      const option = document.createElement("option");
      option.value = candidate.id;
      option.textContent = candidate.camera_description ||
        `Camera ${Number(candidate.asset_index) + 1}`;
      source.append(option);
    }
    source.disabled = assets.length < 2;
    if (!assets.length) {
      asset = null;
      source.add(new Option("No project video", ""));
      relink.hidden = true;
      empty.hidden = false;
      empty.textContent = "Open a project containing a video recording to review the take.";
      clearPlayerSource();
      currentTarget = null;
      setStatus("Video follows the audio/score playback cursor; selecting a note seeks to its onset.");
      updateControls();
      return;
    }
    const matching = assets.find(candidate => candidate.id === asset?.id);
    asset = matching || assets[0];
    source.value = asset.id;
    empty.hidden = asset.available;
    if (!asset.available) {
      empty.textContent = asset.status_message ||
        "This video is missing or no longer matches the saved project reference.";
      relink.hidden = false;
      clearPlayerSource();
      currentTarget = null;
      setStatus(`${empty.textContent} Other project features remain available.`);
    } else {
      relink.hidden = true;
      loadAssetSource(asset);
      if (playbackSeconds !== null) {
        applyTarget(mapAudioTime(asset, playbackSeconds));
      } else if (selectedNoteId) {
        seekSelectedNote();
      } else {
        currentTarget = null;
        stage.hidden = true;
        empty.textContent =
          "Select a score note or start playback to seek the synchronized take video.";
        empty.hidden = false;
        setStatus("Video follows the audio/score playback cursor; selecting a note seeks to its onset.");
      }
    }
    updateControls();
  }

  function seekSelectedNote() {
    if (!asset?.available || !selectedNoteId) return;
    const note = notes.find(item => item.id === selectedNoteId);
    const onset = Number(note?.start);
    if (!Number.isFinite(onset) || onset < 0) return;
    playbackSeconds = onset;
    playbackActive = false;
    player.pause();
    applyTarget(mapAudioTime(asset, onset), { seekingNote: true });
  }

  function stepFrame(direction) {
    if (!asset?.available || !currentTarget?.segment ||
        currentTarget.sourceFrame === undefined || playbackActive) return;
    const nextFrame = currentTarget.sourceFrame + BigInt(direction);
    const target = targetForSourceFrame(
      asset, currentTarget.segment, currentTarget.segmentIndex, nextFrame);
    applyTarget(target, { stepping: true });
  }

  function toggleSlowMotion() {
    if (!asset?.available || currentTarget?.kind !== "frame" || playbackActive) return;
    if (!player.paused) {
      player.pause();
      setStatus("Video-only slow motion paused; score/audio cursor unchanged.");
      updateControls();
      return;
    }
    player.playbackRate = Number(speed.value);
    player.play().then(() => {
      setStatus(`Video-only slow motion at ${speed.value}×; score/audio cursor is not advanced.`);
      updateControls();
    }).catch(error => {
      setStatus(`Slow-motion video playback failed: ${error.message}`);
      updateControls();
    });
  }

  source.addEventListener("change", () => {
    if (calibrationPreview) sendCalibration("discard-video-calibration");
    asset = assets.find(candidate => candidate.id === source.value) || null;
    currentTarget = null;
    resetCalibration();
    showAssetState();
  });
  relink.addEventListener("click", () => {
    if (asset?.id) {
      window.dispatchEvent(new CustomEvent("transcribe:relink-video", {
        detail: { video_id: asset.id },
      }));
    }
  });
  frameBack.addEventListener("click", () => stepFrame(-1));
  frameForward.addEventListener("click", () => stepFrame(1));
  slowMotion.addEventListener("click", toggleSlowMotion);
  calibrationPanel.addEventListener("toggle", () => {
    if (calibrationPanel.open && asset?.available && !playbackActive &&
        currentTarget?.kind !== "frame") {
      applyTarget(targetForFileFrame(asset, BigInt(frameSlider.value)), { calibrating: true });
    }
  });
  frameSlider.addEventListener("input", () => {
    if (frameSlider.disabled || !asset) return;
    applyTarget(targetForFileFrame(asset, BigInt(frameSlider.value)), { calibrating: true });
  });
  detectTaps.addEventListener("click", () => {
    if (detectTaps.disabled) return;
    resetCalibration("Detecting estimated audio onsets near the start and end of the recording…");
    calibrationAwaiting = true;
    if (!sendCalibration("detect-video-calibration", { video_id: asset.id })) {
      calibrationAwaiting = false;
    }
    updateControls();
  });
  onsetSelect.addEventListener("change", updateControls);
  markPair.addEventListener("click", () => {
    if (markPair.disabled) return;
    const onset = audioOnsets.find(item => item.audio_frame === onsetSelect.value);
    if (!onset || !currentTarget?.segment) return;
    const epoch = String(currentTarget.segment.epoch);
    const videoFrame = currentTarget.sourceFrame.toString();
    if (calibrationPairs.length && calibrationPairs[0].epoch !== epoch) {
      setCalibrationStatus("Calibrate one video segment at a time; remove the existing pairs first.");
      return;
    }
    if (calibrationPairs.some(pair =>
      pair.audioFrame === onset.audio_frame || pair.videoFrame === videoFrame)) {
      setCalibrationStatus("Each audio candidate and marked video frame can be paired only once.");
      return;
    }
    calibrationPairs.push({
      audioFrame: onset.audio_frame,
      seconds: Number(onset.seconds),
      videoFrame,
      epoch,
    });
    renderCalibrationPairs();
    const next = audioOnsets.find(item =>
      !calibrationPairs.some(pair => pair.audioFrame === item.audio_frame));
    if (next) onsetSelect.value = next.audio_frame;
    setCalibrationStatus(`${calibrationPairs.length} pair(s) marked. Mark at least three, then preview the fit.`);
    updateControls();
  });
  removePair.addEventListener("click", () => {
    if (removePair.disabled) return;
    calibrationPairs.pop();
    renderCalibrationPairs();
    setCalibrationStatus("Last pair removed; the current clock mapping was not changed.");
    updateControls();
  });
  fitCalibration.addEventListener("click", () => {
    if (fitCalibration.disabled) return;
    calibrationAwaiting = true;
    const fields = {
      video_id: asset.id,
      epoch: calibrationPairs[0].epoch,
      pairs: calibrationPairs.map(pair => `${pair.audioFrame},${pair.videoFrame}`).join(";"),
    };
    if (!sendCalibration("preview-video-calibration", fields)) calibrationAwaiting = false;
    else setCalibrationStatus("Fitting the marked pairs; the existing mapping remains unchanged.");
    updateControls();
  });
  acceptCalibration.addEventListener("click", () => {
    if (acceptCalibration.disabled) return;
    calibrationAwaiting = true;
    if (!sendCalibration("accept-video-calibration")) calibrationAwaiting = false;
    updateControls();
  });
  rejectCalibration.addEventListener("click", () => {
    if (rejectCalibration.disabled) return;
    calibrationAwaiting = true;
    if (!sendCalibration("discard-video-calibration")) calibrationAwaiting = false;
    updateControls();
  });
  function nudgeClock(direction) {
    const milliseconds = Number(nudgeAmount.value);
    if (!Number.isFinite(milliseconds) || milliseconds < .1 || milliseconds > 10000) {
      setCalibrationStatus("Choose a nudge between 0.1 and 10,000 ms.");
      return;
    }
    calibrationAwaiting = true;
    if (!sendCalibration("nudge-video-clock", {
      video_id: asset.id,
      epoch: String(currentTarget.segment.epoch),
      milliseconds: String(direction * milliseconds),
    })) calibrationAwaiting = false;
    updateControls();
  }
  nudgeEarlier.addEventListener("click", () => nudgeClock(-1));
  nudgeLater.addEventListener("click", () => nudgeClock(1));
  undoNudge.addEventListener("click", () => {
    if (undoNudge.disabled) return;
    calibrationAwaiting = true;
    if (!sendCalibration("undo-video-clock-nudge", {
      video_id: asset.id, epoch: String(currentTarget.segment.epoch),
    })) calibrationAwaiting = false;
    updateControls();
  });
  fretboardMark.addEventListener("click", () => {
    if (fretboardMark.disabled) return;
    if (fretboardArmed) {
      fretboardArmed = false;
      fretboardStatus.textContent = "Corner marking cancelled; unsaved geometry remains editable.";
      updateControls();
      return;
    }
    startFretboardDraft();
  });
  fretboardReferenceFret.addEventListener("change", () => {
    if (fretboardDraft) fretboardDraft.reference_fret =
      Number(fretboardReferenceFret.value);
    updateControls();
  });
  fretboardStringCount.addEventListener("change", () => {
    if (fretboardDraft) fretboardDraft.string_count =
      Number(fretboardStringCount.value);
    updateControls();
  });
  for (const item of fretboardPointInputs) {
    const updatePoint = () => {
      if (!sameFretboardFrame(fretboardDraft)) return;
      const x = item.x.value === "" ? NaN : Number(item.x.value);
      const y = item.y.value === "" ? NaN : Number(item.y.value);
      fretboardDraft[item.key] = Number.isFinite(x) && Number.isFinite(y)
        ? { x, y } : null;
      updateControls();
    };
    item.x.addEventListener("input", updatePoint);
    item.y.addEventListener("input", updatePoint);
  }
  fretboardSave.addEventListener("click", saveFretboardDraft);
  fretboardClear.addEventListener("click", () => {
    if (fretboardClear.disabled || !asset?.id) return;
    fretboardAwaiting = true;
    if (!sendCalibration("clear-fretboard-calibration", {
      video_id: asset.id,
    })) fretboardAwaiting = false;
    updateControls();
  });
  saveObservation.addEventListener("click", saveVisualObservation);
  observationState.addEventListener("change", updateControls);
  observationString.addEventListener("input", updateControls);
  observationFret.addEventListener("input", updateControls);
  fretboardOverlay.addEventListener("pointerdown", event => {
    if (!frameReady || !player.paused || playbackActive || hostBusy ||
        fretboardAwaiting || !fretboardDraft) return;
    const corner = event.target?.dataset?.corner;
    if (corner && fretboardDraft[corner]) {
      fretboardDragging = corner;
      fretboardOverlay.setPointerCapture(event.pointerId);
      event.preventDefault();
      return;
    }
    if (!fretboardArmed || fretboardMarkIndex >= fretboardCorners.length) return;
    const point = pointerPoint(event);
    if (!point) return;
    const [key] = fretboardCorners[fretboardMarkIndex];
    fretboardDraft[key] = point;
    fretboardMarkIndex += 1;
    if (fretboardMarkIndex === fretboardCorners.length) {
      fretboardArmed = false;
      fretboardStatus.textContent =
        "Four corners marked. Drag handles to refine the overlay, then save.";
    }
    updateControls();
    event.preventDefault();
  });
  fretboardOverlay.addEventListener("pointermove", event => {
    if (!fretboardDragging || !fretboardDraft) return;
    const point = pointerPoint(event);
    if (!point) return;
    fretboardDraft[fretboardDragging] = point;
    updateControls();
  });
  const stopFretboardDrag = () => { fretboardDragging = null; };
  fretboardOverlay.addEventListener("pointerup", stopFretboardDrag);
  fretboardOverlay.addEventListener("pointercancel", stopFretboardDrag);
  fretboardOverlay.addEventListener("keydown", event => {
    const corner = event.target?.dataset?.corner;
    if (!corner || !fretboardDraft?.[corner]) return;
    const step = event.shiftKey ? .01 : .001;
    const delta = {
      ArrowLeft: [-step, 0],
      ArrowRight: [step, 0],
      ArrowUp: [0, -step],
      ArrowDown: [0, step],
    }[event.key];
    if (!delta) return;
    fretboardDraft[corner] = {
      x: Math.max(0, Math.min(1, fretboardDraft[corner].x + delta[0])),
      y: Math.max(0, Math.min(1, fretboardDraft[corner].y + delta[1])),
    };
    updateControls();
    event.preventDefault();
  });
  fretboardPanel.addEventListener("toggle", () => {
    if (fretboardPanel.open && asset?.available && !playbackActive &&
        currentTarget?.kind !== "frame") {
      applyTarget(targetForFileFrame(asset, BigInt(frameSlider.value)), { calibrating: true });
    }
  });
  function confirmDecodedFrame() {
    if (!loadedSourceUrl || playbackActive || currentTarget?.kind !== "frame") return;
    frameReady = player.readyState >= 2 && !player.seeking &&
      Math.abs(player.currentTime - currentTarget.videoTime) < .5 / Number(asset.nominal_fps);
    updateControls();
  }
  player.addEventListener("seeked", confirmDecodedFrame);
  player.addEventListener("loadeddata", confirmDecodedFrame);
  player.addEventListener("timeupdate", confirmDecodedFrame);
  player.addEventListener("error", () => {
    player.pause();
    stage.hidden = true;
    frameReady = false;
    setStatus("The registered project video could not be decoded or read. The score and audio remain available.");
    updateControls();
  });
  window.addEventListener("transcribe:project-active", event => {
    const nextKey = `${event.detail?.id || ""}|${event.detail?.path || ""}`;
    if (projectKey !== null && nextKey !== projectKey) {
      resetCalibration();
      resetFretboardCalibration();
    }
    projectKey = nextKey;
  });
  window.addEventListener("transcribe:project-videos", event => {
    const previousId = asset?.id;
    const previousAvailability = asset?.available;
    const previousFileFrame = currentTarget?.fileFrame;
    assets = Array.isArray(event.detail) ? event.detail : [];
    showAssetState();
    if (previousId !== asset?.id || previousAvailability !== asset?.available) {
      resetCalibration();
      resetFretboardCalibration();
      updateControls();
    } else if ((calibrationPanel.open || fretboardPanel.open) && asset?.available &&
        previousFileFrame !== undefined && !playbackActive) {
      applyTarget(targetForFileFrame(asset, previousFileFrame), { calibrating: true });
    }
  });
  window.addEventListener("transcribe:selected-note", event => {
    selectedNoteId = String(event.detail?.id || "");
    observationStatus.textContent = selectedNoteId
      ? "Pause on a decoded frame to save visual evidence for this note."
      : "Select a score note and pause on a decoded frame.";
    updateControls();
  });
  window.addEventListener("transcribe:visual-fingering-updated", event => {
    observationAwaiting = false;
    if (event.detail?.message) observationStatus.textContent = event.detail.message;
    updateControls();
  });
  window.addEventListener("transcribe:host-error", event => {
    if (!observationAwaiting) return;
    observationAwaiting = false;
    observationStatus.textContent = event.detail ||
      "Visual fingering observation could not be saved.";
    updateControls();
  });
  window.addEventListener("transcribe:fretboard-calibration-updated", event => {
    fretboardDraft = null;
    fretboardArmed = false;
    fretboardAwaiting = false;
    fretboardMarkIndex = 0;
    fretboardStatus.textContent = event.detail?.message ||
      "Fretboard geometry updated.";
    updateControls();
  });
  window.addEventListener("transcribe:host-error", event => {
    if (!fretboardAwaiting) return;
    fretboardAwaiting = false;
    fretboardStatus.textContent = event.detail ||
      "Fretboard calibration could not be saved.";
    updateControls();
  });
  window.addEventListener("transcribe:busy", event => {
    hostBusy = Boolean(event.detail?.busy);
    updateControls();
  });
  window.addEventListener("transcribe:video-calibration-started", () => {
    setCalibrationStatus("Detecting estimated audio onsets near the start and end of the recording…");
  });
  window.addEventListener("transcribe:video-calibration-onsets", event => {
    const message = event.detail || {};
    calibrationAwaiting = false;
    if (message.video_id !== asset?.id) {
      resetCalibration("The selected video changed; detect the audio taps again.");
    } else if (!message.success) {
      resetCalibration(`Audio onset detection failed: ${message.error || "Unknown error."}`);
    } else {
      audioOnsets = Array.isArray(message.onsets) ? message.onsets : [];
      onsetSelect.replaceChildren();
      for (let index = 0; index < audioOnsets.length; index += 1) {
        const onset = audioOnsets[index];
        onsetSelect.add(new Option(
          `Candidate ${index + 1} · ${Number(onset.seconds).toFixed(3)} s (estimate)`,
          String(onset.audio_frame)));
      }
      if (!audioOnsets.length) {
        onsetSelect.add(new Option("No audio onsets detected", ""));
        setCalibrationStatus("No calibration taps were detected. Record clear isolated taps and try again.");
      } else {
        setCalibrationStatus(`${audioOnsets.length} estimated onset candidate(s) found. Select each tap and pair it with the matching visible frame.`);
      }
    }
    updateControls();
  });
  window.addEventListener("transcribe:video-calibration-preview", event => {
    const message = event.detail || {};
    calibrationAwaiting = false;
    if (message.video_id !== asset?.id) {
      sendCalibration("discard-video-calibration");
      resetCalibration("The selected video changed; preview calibration again.");
      updateControls();
      return;
    }
    calibrationPreview = message;
    previewPanel.hidden = false;
    const drift = message.drift_estimated
      ? "fitted from the marked events"
      : "not measured; prior drift or zero was used";
    previewResult.textContent =
      `Offset at segment start: ${(Number(message.offset_seconds) * 1000).toFixed(1)} ms · ` +
      `drift: ${Number(message.drift_ppm).toFixed(1)} ppm (${drift}) · ` +
      `RMS residual: ${(Number(message.rms_residual_seconds) * 1000).toFixed(1)} ms · ` +
      `audio onset uncertainty: ±${(Number(message.audio_uncertainty_seconds) * 1000).toFixed(1)} ms.`;
    residualList.replaceChildren();
    for (const pair of message.events || []) {
      const item = document.createElement("li");
      item.textContent = `Audio ${Number(pair.audio_seconds).toFixed(3)} s · video frame ${pair.video_frame} · residual ${(Number(pair.residual_seconds) * 1000).toFixed(1)} ms`;
      residualList.append(item);
    }
    setCalibrationStatus("Review the fit and residuals. Accept or reject it; the current mapping has not changed.");
    updateControls();
  });
  window.addEventListener("transcribe:video-calibration-discarded", () => {
    calibrationAwaiting = false;
    calibrationPreview = null;
    previewPanel.hidden = true;
    setCalibrationStatus("Calibration rejected; the existing mapping is unchanged.");
    updateControls();
  });
  window.addEventListener("transcribe:video-calibration-updated", event => {
    calibrationAwaiting = false;
    calibrationPreview = null;
    calibrationPairs = [];
    pairList.replaceChildren();
    previewPanel.hidden = true;
    setCalibrationStatus(event.detail?.message || "Video clock changed; save the project.");
    updateControls();
  });
  window.addEventListener("transcribe:host-error", event => {
    if (!calibrationAwaiting) return;
    calibrationAwaiting = false;
    setCalibrationStatus(`Calibration failed: ${event.detail}`);
    updateControls();
  });
  window.addEventListener("transcribe:accepted-score", event => {
    notes = Array.isArray(event.detail?.notes) ? event.detail.notes : [];
  });
  window.addEventListener("transcribe:score-selection", event => {
    selectedNoteId = event.detail?.id || "";
    observationStatus.textContent = selectedNoteId
      ? "Pause on a decoded frame to save visual evidence for this note."
      : "Select a score note and pause on a decoded frame.";
    seekSelectedNote();
    updateControls();
  });
  window.addEventListener("transcribe:visual-observation-seek", event => {
    const observation = event.detail || {};
    const selectedAsset = assets.find(item => item.id === observation.video_id);
    if (!selectedAsset?.available) {
      observationStatus.textContent =
        selectedAsset?.status_message || "The observation video is not available.";
      return;
    }
    let frame;
    try {
      frame = BigInt(observation.frame);
    } catch {
      observationStatus.textContent = "The saved observation frame is invalid.";
      return;
    }
    const segmentIndex = selectedAsset.segments.findIndex(
      item => String(item.epoch) === String(observation.epoch));
    if (segmentIndex < 0) {
      observationStatus.textContent = "The observation segment is no longer available.";
      return;
    }
    asset = selectedAsset;
    playbackActive = false;
    player.pause();
    showAssetState();
    const segment = asset.segments[segmentIndex];
    applyTarget(targetForSourceFrame(asset, segment, segmentIndex, frame), {
      seekingNote: true,
    });
    calibrationPanel.open = false;
    fretboardPanel.open = true;
    $("view-tab-video-review").click();
  });
  window.addEventListener("transcribe:playback-start", event => {
    playbackActive = true;
    const seconds = Number(event.detail?.seconds);
    playbackSeconds = Number.isFinite(seconds) ? seconds : 0;
    applyTarget(mapAudioTime(asset, seconds));
  });
  window.addEventListener("transcribe:playback-time", event => {
    const seconds = Number(event.detail);
    if (!Number.isFinite(seconds)) return;
    playbackSeconds = seconds;
    if (playbackActive) applyTarget(mapAudioTime(asset, seconds));
  });
  window.addEventListener("transcribe:playback-paused", event => {
    const seconds = Number(event.detail);
    if (Number.isFinite(seconds)) {
      playbackSeconds = seconds;
      applyTarget(mapAudioTime(asset, seconds));
    }
    playbackActive = false;
    player.pause();
    updateControls();
  });
  window.addEventListener("transcribe:playback-stop", () => {
    playbackActive = false;
    player.pause();
    updateControls();
  });

  window.TranscribeVideoReview = Object.freeze({ mapAudioTime });
  showAssetState();
})();
