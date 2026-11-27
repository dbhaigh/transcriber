#include "live_capture_controller.hpp"

#include "transcribe/musicxml.hpp"
#include "transcribe/output.hpp"
#include "transcribe/score.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace transcribe::gui {
namespace {

using namespace transcribe::live;

std::unique_ptr<ModelBackend> create_live_backend(const Request& request,
                                                  std::string& backend_id) {
    if (request.live_backend == "yin") return {};
    backend_id = request.live_backend == "spectral"
        ? "builtin:spectral" : "onnx:basic-pitch-v1";
    ModelRegistry registry(request.model_path);
    auto created = registry.create(backend_id);
    if (const auto* failure = std::get_if<InferenceError>(&created)) {
        throw std::runtime_error(failure->message);
    }
    return std::move(std::get<std::unique_ptr<ModelBackend>>(created));
}

LiveOptions make_live_options(const Request& request,
                              const LiveCaptureCallbacks& callbacks) {
    const auto rate = request.asio_capture_options.sample_rate;
    LiveOptions options;
    options.format = {rate, request.asio_capture_options.channels};
    options.yin.realtime = request.realtime_options;
    options.yin.realtime.input_sample_rate = rate;
    options.yin.stabilization_seconds =
        std::max(0.04, request.realtime_options.latency_ms / 1000.0);
    options.max_recording_seconds = request.capture_seconds;
    options.audio_source_id = "asio-live";
    options.lag_policy = LagPolicy::SkipAhead;
    options.events_available = callbacks.events_available;
    options.analysis_hook = callbacks.analysis_hook;
    return options;
}

void configure_window_backend(LiveOptions& options, const Request& request,
                              const ModelBackend& backend) {
    const auto& metadata = backend.metadata();
    double model_window = 1.0;
    if (metadata.window_samples > 0 && metadata.analysis_sample_rate > 0) {
        model_window = static_cast<double>(metadata.window_samples) /
                       metadata.analysis_sample_rate;
    }
    options.backend = LiveBackendKind::OverlappingWindow;
    options.window.window_seconds = std::clamp(model_window, 0.5, 8.0);
    options.window.hop_seconds = request.live_hop_ms / 1000.0;
    options.window.left_guard_seconds =
        std::min(0.08, options.window.window_seconds / 8.0);
    options.window.right_guard_seconds =
        std::min(0.08, options.window.window_seconds / 8.0);
    if (options.window.window_seconds <
        options.window.hop_seconds + options.window.left_guard_seconds +
            options.window.right_guard_seconds) {
        throw std::invalid_argument(
            "The live hop interval is too large for this model's analysis window.");
    }
    options.window.confirmations = 2;
    options.window.request.analysis.instrument = request.instrument;
    options.window.request.analysis.fast_preview = request.fast_preview;
    options.window.request.analysis.polyphonic = metadata.polyphonic;
    options.window.request.onnx.polyphonic = metadata.polyphonic;
    options.window.request.onnx.independent_probabilities = metadata.polyphonic;
    options.window.request.onnx.execution_provider = OnnxExecutionProvider::Cpu;
    options.window.request.retain_evidence = true;
    options.window.decoding.minimum_duration_seconds =
        options.window.minimum_duration_seconds;
    options.model_load.fast_preview = request.fast_preview;
}

void emit_capture_state(const LiveCaptureCallbacks& callbacks,
                        const std::shared_ptr<LiveBridgeState>& bridge,
                        bridge::CaptureState state, std::string status) {
    if (callbacks.capture_state) {
        callbacks.capture_state(state, std::move(status));
    } else {
        std::lock_guard lock(bridge->mutex);
        bridge->capture_state = state;
        bridge->status = std::move(status);
    }
}

void emit_status(const LiveCaptureCallbacks& callbacks, std::string status) {
    if (callbacks.status) callbacks.status(std::move(status));
}

std::deque<std::vector<LiveEditCommand>> take_edits(
    const LiveCaptureCallbacks& callbacks) {
    return callbacks.take_edits ? callbacks.take_edits()
                                : std::deque<std::vector<LiveEditCommand>>{};
}

class AudioTimingRing final : public AudioCaptureTimingObserver {
public:
    void observe(AudioCaptureTiming timing) noexcept override {
        const auto write = write_.load(std::memory_order_relaxed);
        const auto read = read_.load(std::memory_order_acquire);
        if (write - read >= entries_.size()) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        entries_[static_cast<std::size_t>(write % entries_.size())] = timing;
        write_.store(write + 1, std::memory_order_release);
    }

    std::optional<AudioCaptureTiming> take() noexcept {
        const auto read = read_.load(std::memory_order_relaxed);
        const auto write = write_.load(std::memory_order_acquire);
        if (read == write) return std::nullopt;
        const auto result =
            entries_[static_cast<std::size_t>(read % entries_.size())];
        read_.store(read + 1, std::memory_order_release);
        return result;
    }

    std::uint64_t dropped() const noexcept {
        return dropped_.load(std::memory_order_relaxed);
    }

private:
    std::array<AudioCaptureTiming, 4096> entries_{};
    std::atomic<std::uint64_t> write_{};
    std::atomic<std::uint64_t> read_{};
    std::atomic<std::uint64_t> dropped_{};
};

class LiveClockTracker {
public:
    explicit LiveClockTracker(std::uint32_t audio_sample_rate)
        : audio_sample_rate_(audio_sample_rate) {}

    void observe_audio(AudioCaptureTiming timing) {
        std::lock_guard lock(mutex_);
        latest_audio_ = timing;
    }

    void observe_video(const transcribe::video::CapturedVideoFrame& frame) {
        transcribe::live::bridge::VideoHealth health;
        {
            std::lock_guard lock(mutex_);
            auto& segment = segments_[frame.epoch];
            const auto format = frame.handle
                ? frame.handle->format
                : transcribe::video::VideoFormat{};
            if (segment.media.stream_id.empty() ||
                segment.media.stream_id != frame.stream_id ||
                segment.format != format) {
                segment = {};
                segment.media.stream_id = frame.stream_id;
                segment.media.epoch = frame.epoch;
                segment.format = format;
            }
            if (!segment.media.frames.empty()) {
                const auto& previous = segment.media.frames.back();
                if (frame.timing.frame_index <= previous.frame_index ||
                    frame.timing.presentation_time <= previous.presentation_time ||
                    frame.timing.discontinuity ||
                    frame.timing.frame_index != previous.frame_index + 1) {
                    segment = {};
                    segment.media.stream_id = frame.stream_id;
                    segment.media.epoch = frame.epoch;
                    segment.format = format;
                }
            }
            if (segment.media.frames.size() >= maximum_timing_frames_) {
                constexpr auto prune_count = maximum_timing_frames_ / 2;
                segment.media.frames.erase(
                    segment.media.frames.begin(),
                    segment.media.frames.begin() +
                        static_cast<std::ptrdiff_t>(prune_count));
                const auto first_retained =
                    segment.media.frames.front().frame_index;
                std::erase_if(segment.observations,
                    [first_retained](const auto& observation) {
                        return observation.video.frame_index < first_retained;
                    });
            }
            segment.media.frames.push_back(frame.timing);
            if (latest_audio_ &&
                std::chrono::abs(
                    frame.timing.arrival_time - latest_audio_->capture_time) <
                    std::chrono::seconds(2)) {
                segment.observations.push_back({
                    latest_audio_->capture_time,
                    latest_audio_->first_frame,
                    frame.timing});
                if (segment.observations.size() > maximum_observations_) {
                    segment.observations.erase(segment.observations.begin());
                }
            }
            health.active = true;
            health.width = format.width;
            health.height = format.height;
            health.nominal_fps = format.frames_per_second;
            health.segment_count = segments_.size();
            health.synchronization_observations =
                segment.observations.size();
            if (segment.media.frames.size() >= 2) {
                const auto& first = segment.media.frames.front();
                const auto& last = segment.media.frames.back();
                const auto elapsed = std::chrono::duration<double>(
                    last.presentation_time - first.presentation_time).count();
                if (elapsed > 0) {
                    health.measured_fps =
                        static_cast<double>(segment.media.frames.size() - 1) /
                        elapsed;
                }
            }
            if (segment.observations.size() >= 3 &&
                (segment.observations.size() != segment.last_estimated_count ||
                 frame.timing.arrival_time - segment.last_estimated_at >=
                     std::chrono::milliseconds(250))) {
                segment.last_estimated_count = segment.observations.size();
                segment.last_estimated_at = frame.timing.arrival_time;
                const auto estimate = transcribe::media::estimate_clock_mapping(
                    segment.media, segment.observations, audio_sample_rate_);
                if (const auto* fitted =
                        std::get_if<transcribe::media::ClockEstimate>(&estimate)) {
                    segment.mapping = fitted->mapping;
                    segment.estimate_error.clear();
                } else {
                    segment.estimate_error =
                        std::get<transcribe::media::ClockEstimateError>(estimate)
                            .message;
                }
            }
            if (segment.mapping) {
                health.mapping_provenance = "arrival-time-estimate";
                health.mapping_residual_seconds =
                    segment.mapping->residual_error_seconds;
            }
            health.status = segment.mapping
                ? "Arrival-time clock mapping estimated"
                : segment.estimate_error.empty()
                    ? "Waiting for stable audio/video timing observations"
                    : segment.estimate_error;
        }
        if (health_callback_) health_callback_(std::move(health));
    }

    void set_health_callback(
        std::function<void(transcribe::live::bridge::VideoHealth)> callback) {
        health_callback_ = std::move(callback);
    }

    std::map<std::uint64_t, transcribe::media::ClockMapping> mappings() const {
        std::lock_guard lock(mutex_);
        std::map<std::uint64_t, transcribe::media::ClockMapping> result;
        for (const auto& [epoch, segment] : segments_) {
            if (segment.mapping) result.emplace(epoch, *segment.mapping);
        }
        return result;
    }

    std::string diagnostic() const {
        std::lock_guard lock(mutex_);
        for (auto segment = segments_.rbegin(); segment != segments_.rend();
             ++segment) {
            if (!segment->second.estimate_error.empty()) {
                return segment->second.estimate_error;
            }
        }
        return "Too few valid paired audio/video clock observations.";
    }

private:
    struct Segment {
        transcribe::media::MediaSegment media;
        transcribe::video::VideoFormat format;
        std::vector<transcribe::media::PairedClockObservation> observations;
        std::optional<transcribe::media::ClockMapping> mapping;
        std::string estimate_error;
        std::size_t last_estimated_count{};
        transcribe::media::MonotonicTime last_estimated_at{};
    };

    static constexpr std::size_t maximum_timing_frames_ = 4096;
    static constexpr std::size_t maximum_observations_ = 256;
    std::uint32_t audio_sample_rate_{};
    mutable std::mutex mutex_;
    std::optional<AudioCaptureTiming> latest_audio_;
    std::map<std::uint64_t, Segment> segments_;
    std::function<void(transcribe::live::bridge::VideoHealth)> health_callback_;
};

} // namespace

Result build_live_result(const Request& request,
                         const TranscriptionDocument& live_document,
                         std::uint32_t sample_rate,
                         std::uint64_t recording_frames,
                         const LiveFingeringAssignments& fingerings) {
    if (sample_rate == 0) {
        throw std::invalid_argument("Live recording has an invalid sample rate.");
    }
    std::vector<CanonicalNoteEvent> events;
    std::unordered_map<std::string, LiveNote> original_notes;
    for (const auto& event : live_document.original_events()) {
        if (event.kind == LiveEventKind::NoteOn) {
            original_notes.try_emplace(event.note.id, event.note);
        }
    }
    const auto current_notes = live_document.notes();
    events.reserve(current_notes.size());
    for (const auto& note : current_notes) {
        const auto onset = note.onset_frame;
        const auto offset = std::max(
            note.offset_frame.value_or(recording_frames), onset + 1);
        CanonicalNoteEvent event;
        event.id = note.id;
        event.midi_pitch = note.midi_pitch;
        event.onset_seconds = static_cast<double>(onset) / sample_rate;
        event.offset_seconds = static_cast<double>(offset) / sample_rate;
        event.onset_sample = onset;
        event.offset_sample = offset;
        event.source_sample_rate = sample_rate;
        event.audio_source_id = "live-capture";
        event.source_model = note.source_model;
        event.detection_method = note.detection_method;
        event.evidence_kind = "live-backend-raw-strength";
        event.state = note.state;
        if (const auto original = original_notes.find(note.id);
            original != original_notes.end()) {
            event.evidence.push_back({
                original->second.onset_seconds(), original->second.midi_pitch,
                original->second.raw_strength, 0.0, std::nullopt,
                std::nullopt, original->second.midi_pitch,
                EvidenceSemantics::Unspecified, EvidenceSemantics::Unspecified,
                std::nullopt});
        } else {
            event.evidence.push_back({
                event.onset_seconds, note.midi_pitch, note.raw_strength, 0.0,
                std::nullopt, std::nullopt, note.midi_pitch,
                EvidenceSemantics::Unspecified, EvidenceSemantics::Unspecified,
                std::nullopt});
        }
        events.push_back(std::move(event));
    }
    if (events.empty()) {
        throw std::runtime_error("No live note events were detected in the recording.");
    }

    auto interpretation_options = request.interpretation_options;
    if (request.instrument == InstrumentPrior::Guitar) {
        interpretation_options.instrument = "Guitar";
    } else if (request.instrument == InstrumentPrior::Piano) {
        interpretation_options.instrument = "Piano";
    } else if (request.instrument == InstrumentPrior::Voice) {
        interpretation_options.instrument = "Voice";
    } else if (request.instrument == InstrumentPrior::Bass) {
        interpretation_options.instrument = "Bass";
    }
    const auto interpretation =
        interpret_note_events(events, interpretation_options);
    if (interpretation.hypotheses.empty()) {
        throw std::runtime_error(
            "Musical interpretation produced no live score hypothesis.");
    }

    Result result;
    result.metadata = metadata_for_hypothesis(interpretation.hypotheses.front());
    result.score = make_score_document(
        interpretation, 0, "live-capture", result.metadata,
        request.guitar_tab_options);
    result.score.source_sample_rate = sample_rate;
    result.audio_sample_rate = sample_rate;
    result.audio_frame_count = recording_frames;
    for (auto& note : result.score.notes) {
        if (note.source_event_ids.size() != 1) continue;
        const auto& source_id = note.source_event_ids.front();
        const auto source = std::find_if(
            result.score.source_events.begin(), result.score.source_events.end(),
            [&](const auto& candidate) { return candidate.id == source_id; });
        if (source != result.score.source_events.end() &&
            source->state == EventLifecycle::ManuallyCorrected) {
            note.user_authored = true;
            note.provenance = {ScoreEditOrigin::User, "score-editor",
                               "Live correction", {}};
        }
    }

    result.notes = score_notes(result.score);
    auto tab_options = request.guitar_tab_options;
    for (std::size_t index = 0; index < result.score.notes.size(); ++index) {
        const auto& note = result.score.notes[index];
        const auto& live_id = note.source_event_ids.empty()
            ? note.id : note.source_event_ids.front();
        if (const auto position = fingerings.find(live_id);
            position != fingerings.end()) {
            tab_options.position_overrides.push_back({
                index, position->second.first, position->second.second, true});
        }
    }
    result.fingering = assign_guitar_tab_fingerings(result.notes, tab_options);
    for (const auto& position : result.fingering.positions) {
        if (position.note_index >= result.score.notes.size()) {
            throw std::runtime_error(
                "Guitar tablature assignment returned an invalid live note index.");
        }
        auto tab = std::find_if(
            result.score.tab_notes.begin(), result.score.tab_notes.end(),
            [&](const auto& candidate) {
                return candidate.notation_note_id ==
                    result.score.notes[position.note_index].id;
            });
        if (tab != result.score.tab_notes.end() &&
            position.string_number > 0 && position.fret >= 0) {
            tab->string_number = position.string_number;
            tab->fret = position.fret;
            tab->manually_corrected = position.manually_corrected;
        }
    }
    return result;
}

void LiveCaptureController::run(
    const Request& request, std::stop_token stop_token,
    const ProgressCallback& progress_callback,
    const LiveCaptureCallbacks& callbacks,
    const std::shared_ptr<LiveBridgeState>& bridge,
    LiveCaptureOutcome& outcome) {
    if (!bridge) throw std::invalid_argument("Live capture requires shared bridge state.");
    if (!callbacks.capture) {
        throw std::invalid_argument("Live capture requires an injected capture producer.");
    }

    const auto rate = request.asio_capture_options.sample_rate;
    auto live_options = make_live_options(request, callbacks);
    std::string backend_id = "builtin:yin";
    auto backend = create_live_backend(request, backend_id);
    if (backend) configure_window_backend(live_options, request, *backend);

    if (stop_token.stop_requested()) {
        if (bridge->cancel_requested.load(std::memory_order_acquire)) {
            outcome.cancelled = true;
            throw std::runtime_error("Live capture cancelled.");
        }
        throw std::runtime_error("Capture was stopped before the input device opened.");
    }
    auto session = std::make_shared<LiveTranscriptionSession>(
        std::move(live_options), std::move(backend));
    {
        std::lock_guard lock(bridge->mutex);
        bridge->session = session;
    }
    const auto started = session->start();
    if (const auto* failure = std::get_if<InferenceError>(&started)) {
        throw std::runtime_error("Could not start live inference: " + failure->message);
    }
    std::stop_callback cancel_capture(stop_token, [session, bridge] {
        if (bridge->cancel_requested.load(std::memory_order_acquire)) {
            session->request_cancel();
        }
    });

    AudioTimingRing audio_timing;
    std::unique_ptr<transcribe::video::VideoCaptureSource> video_source;
    std::unique_ptr<transcribe::video::VideoRecorder> video_recorder;
    std::unique_ptr<LiveClockTracker> clock_tracker;
    bool video_started = false;
    const auto mark_video_failure = [&](std::string message) {
        outcome.degraded = true;
        if (outcome.degradation_reason.find(message) != std::string::npos) {
            return;
        }
        if (!outcome.degradation_reason.empty()) {
            outcome.degradation_reason += "; ";
        }
        outcome.degradation_reason += message;
        {
            std::lock_guard lock(bridge->mutex);
            if (!bridge->video_health) {
                bridge->video_health.emplace();
            }
            bridge->video_health->degraded = true;
            bridge->video_health->encoder_state = "failed";
            bridge->video_health->status = message;
        }
        if (callbacks.status) callbacks.status(message);
        if (!outcome.video_recording) {
            transcribe::video::VideoRecordingResult recording;
            recording.degraded = true;
            recording.error = message;
            outcome.video_recording = std::move(recording);
        } else {
            outcome.video_recording->degraded = true;
            if (outcome.video_recording->error.find(message) != std::string::npos) {
                return;
            }
            if (!outcome.video_recording->error.empty()) {
                outcome.video_recording->error += "; ";
            }
            outcome.video_recording->error += message;
        }
    };
    if (request.video_capture) {
        try {
            if (!callbacks.create_video_source ||
                !callbacks.create_video_encoder) {
                throw std::runtime_error(
                    "Video capture is unavailable in this build.");
            }
            if (request.video_capture->output_path.empty()) {
                throw std::invalid_argument(
                    "Choose an output path for the live video recording.");
            }
            video_source = callbacks.create_video_source();
            if (!video_source) {
                throw std::runtime_error(
                    "The video capture backend could not be created.");
            }
            const auto devices = video_source->enumerate_devices();
            const auto selected = request.video_capture->device_id.empty()
                ? devices.begin()
                : std::find_if(devices.begin(), devices.end(),
                    [&](const auto& device) {
                        return device.id == request.video_capture->device_id;
                    });
            if (selected == devices.end()) {
                throw std::runtime_error(
                    request.video_capture->device_id.empty()
                        ? "No camera is available."
                        : "The selected camera is no longer available.");
            }
            const auto negotiated = video_source->open(
                selected->id, request.video_capture->requested_format);
            clock_tracker = std::make_unique<LiveClockTracker>(rate);
            clock_tracker->set_health_callback(
                [bridge, source = video_source.get()](
                    transcribe::live::bridge::VideoHealth health) {
                    if (source) {
                        const auto stats = source->handoff_stats();
                        health.recording_drops = stats.recording_drops;
                        health.preview_skips = stats.preview_skipped;
                    }
                    std::lock_guard lock(bridge->mutex);
                    if (bridge->video_health) {
                        health.degraded |= bridge->video_health->degraded;
                        if (bridge->video_health->encoder_state == "failed") {
                            health.encoder_state = "failed";
                            health.status = bridge->video_health->status;
                        }
                    }
                    bridge->video_health = std::move(health);
                });
            transcribe::video::VideoRecorderOptions recorder_options;
            recorder_options.frame_observed =
                [tracker = clock_tracker.get()](const auto& frame) {
                    tracker->observe_video(frame);
                };
            recorder_options.event_observed =
                [bridge, source = video_source.get(), callbacks](
                    const transcribe::video::VideoCaptureEvent& event) {
                    if (event.kind == transcribe::video::VideoCaptureEventKind::SegmentStarted) {
                        return;
                    }
                    std::string status = event.message;
                    if (status.empty()) {
                        status = "Video capture reported a recording issue.";
                    }
                    {
                        std::lock_guard lock(bridge->mutex);
                        if (!bridge->video_health) {
                            bridge->video_health.emplace();
                        }
                        bridge->video_health->degraded = true;
                        bridge->video_health->status = status;
                        if (source) {
                            const auto stats = source->handoff_stats();
                            bridge->video_health->recording_drops =
                                stats.recording_drops;
                            bridge->video_health->preview_skips =
                                stats.preview_skipped;
                        }
                    }
                    if (callbacks.status) {
                        callbacks.status("Video: " + status);
                    }
                };
            video_recorder = std::make_unique<transcribe::video::VideoRecorder>(
                callbacks.create_video_encoder(), std::move(recorder_options));
            transcribe::live::bridge::VideoHealth health;
            health.width = negotiated.width;
            health.height = negotiated.height;
            health.nominal_fps = negotiated.frames_per_second;
            health.encoder_state = "ready";
            health.status = "Camera opened; waiting for ASIO stream";
            {
                std::lock_guard lock(bridge->mutex);
                bridge->video_health = std::move(health);
            }
        } catch (const std::exception& error) {
            const std::string message =
                std::string("Video capture could not be prepared: ") + error.what();
            mark_video_failure(message);
            if (request.video_capture->require_video) {
                session->cancel();
                throw;
            }
            video_recorder.reset();
            video_source.reset();
            clock_tracker.reset();
        }
    }

    auto last_preview = std::chrono::steady_clock::now() -
                        std::chrono::milliseconds(100);
    auto capture_options = request.asio_capture_options;
    if (request.video_capture && video_source) {
        capture_options.timing_observer = &audio_timing;
    }
    const auto original_stream_opened = capture_options.stream_opened;
    capture_options.stream_opened =
        [&](std::uint32_t buffer_frames, std::uint64_t driver_frames) {
            {
                std::lock_guard lock(bridge->mutex);
                bridge->callback_period_ms = 1000.0 * buffer_frames / rate;
                bridge->driver_input_latency_ms =
                    driver_frames ? 1000.0 * driver_frames / rate : -1;
            }
            if (original_stream_opened) {
                original_stream_opened(buffer_frames, driver_frames);
            }
            if (video_recorder && video_source) {
                try {
                    video_recorder->start(
                        *video_source, request.video_capture->output_path);
                    video_started = true;
                    std::lock_guard lock(bridge->mutex);
                    if (bridge->video_health) {
                        bridge->video_health->active = true;
                        bridge->video_health->encoder_state = "recording";
                        bridge->video_health->status = "Recording synchronized take";
                    }
                } catch (const std::exception& error) {
                    mark_video_failure(
                        std::string("Video recording could not start: ") +
                        error.what());
                    video_recorder.reset();
                    if (request.video_capture->require_video) throw;
                }
            }
            emit_capture_state(callbacks, bridge, bridge::CaptureState::Capturing,
                               "ASIO stream opened");
        };
    const auto update = [&] {
        if (bridge->notification_failed.load(std::memory_order_acquire)) {
            throw std::runtime_error("The interface could not receive live events.");
        }
        if (clock_tracker) {
            while (const auto timing = audio_timing.take()) {
                clock_tracker->observe_audio(*timing);
            }
        }
        session->pause_analysis(callbacks.analysis_paused &&
                                callbacks.analysis_paused());

        auto transactions = take_edits(callbacks);
        bool edited = false;
        {
            std::lock_guard bridge_lock(bridge->mutex);
            auto& document = bridge->document;
            auto& fingerings = bridge->fingerings;
            for (const auto& commands : transactions) {
                auto before = document;
                auto prior_fingerings = fingerings;
                const auto manual_upserts_before = bridge->manual_upserts.size();
                const auto manual_retractions_before =
                    bridge->manual_retractions.size();
                const bool previously_edited = edited;
                try {
                    for (const auto& command : commands) {
                        if (command.kind == LiveEditKind::Fingering) {
                            if (command.string_number == 0 && command.fret == -1) {
                                fingerings.erase(command.note_id);
                                edited = true;
                                continue;
                            }
                            const auto note = document.note(command.note_id);
                            if (!note) {
                                throw std::invalid_argument(
                                    "The selected string and fret do not match the note pitch.");
                            }
                            validate_live_fingering_position(
                                *note, command.string_number, command.fret,
                                request.guitar_tab_options);
                            fingerings[command.note_id] =
                                {command.string_number, command.fret};
                        } else if (command.kind == LiveEditKind::Delete) {
                            document.delete_manual_note(command.note_id,
                                                        "Live editor deletion");
                            fingerings.erase(command.note_id);
                        } else {
                            if (command.midi_pitch < 0 || command.midi_pitch > 127 ||
                                !std::isfinite(command.onset_seconds) ||
                                !std::isfinite(command.duration_seconds) ||
                                command.onset_seconds < 0 ||
                                command.duration_seconds < 0.05 ||
                                command.onset_seconds + command.duration_seconds >
                                    request.capture_seconds) {
                                throw std::invalid_argument(
                                    "Live note edits must be within the recording duration.");
                            }
                            LiveNote note;
                            if (command.kind == LiveEditKind::Update) {
                                const auto current = document.note(command.note_id);
                                if (!current) {
                                    throw std::invalid_argument(
                                        "The live note changed before the edit was applied.");
                                }
                                note = *current;
                            }
                            note.id = command.note_id;
                            note.midi_pitch = command.midi_pitch;
                            note.sample_rate = rate;
                            note.onset_frame = recording_sample_position(
                                command.onset_seconds, rate);
                            note.offset_frame = recording_sample_position(
                                command.onset_seconds + command.duration_seconds, rate);
                            note.state = EventLifecycle::ManuallyCorrected;
                            if (command.kind == LiveEditKind::Add) {
                                note.source_model = backend_id;
                                note.detection_method = "manual live edit";
                                document.add_manual_note(note,
                                    "Live editor insertion", command.note_id);
                            } else {
                                document.edit_manual_note(note,
                                    "Live editor correction");
                            }
                        }
                        edited = true;
                    }
                    validate_live_fingering_assignments(
                        document, fingerings, request.guitar_tab_options);
                    for (const auto& command : commands) {
                        if (command.kind == LiveEditKind::Fingering) continue;
                        bridge->manual_note_ids.insert(command.note_id);
                        if (const auto note = document.note(command.note_id)) {
                            if (note->state == EventLifecycle::Rejected) {
                                bridge->manual_retractions.emplace_back(
                                    note->id, note->revision);
                            } else {
                                bridge->manual_upserts.push_back(*note);
                            }
                        }
                    }
                } catch (const std::exception& error) {
                    document = std::move(before);
                    fingerings = std::move(prior_fingerings);
                    bridge->manual_upserts.resize(manual_upserts_before);
                    bridge->manual_retractions.resize(manual_retractions_before);
                    edited = previously_edited;
                    emit_status(callbacks,
                        std::string("Live edit error: ") + error.what());
                }
            }
        }

        const auto now = std::chrono::steady_clock::now();
        if (edited && callbacks.events_available) callbacks.events_available();
        if (now - last_preview >= std::chrono::milliseconds(150)) {
            const auto tail = session->recording_tail(
                static_cast<std::size_t>(rate) * 3);
            if (!tail.samples.empty() && callbacks.audio_preview) {
                const auto preview =
                    make_audio_preview(tail.samples, tail.sample_rate, 128, 40);
                const double offset = std::max(
                    0.0, static_cast<double>(session->ingested_frames()) / rate -
                             preview.duration_seconds);
                callbacks.audio_preview(offset, preview, true);
            }
            last_preview = now;
        }
    };

    emit_status(callbacks, "Connecting to ASIO input");
    transcribe::LiveCaptureReport capture;
    std::exception_ptr capture_error;
    try {
        capture = callbacks.capture(
            request.capture_seconds, *session, stop_token,
            [&](double progress) {
                if (progress_callback) {
                    progress_callback(progress, "Capturing live audio");
                }
            },
            capture_options, update);
    } catch (...) {
        capture_error = std::current_exception();
    }
    if (capture_error) {
        session->cancel();
        if (video_recorder && video_started) {
            outcome.video_recording = video_recorder->cancel();
        }
        std::rethrow_exception(capture_error);
    }
    const auto discard_queued_edits = [&] { (void)take_edits(callbacks); };
    if (bridge->cancel_requested.load(std::memory_order_acquire)) {
        discard_queued_edits();
        emit_capture_state(callbacks, bridge, bridge::CaptureState::Finishing,
                           "Discarding cancelled live capture");
        session->cancel();
    } else {
        emit_status(callbacks, "Stabilizing live note events");
        update();
        emit_capture_state(callbacks, bridge, bridge::CaptureState::Finishing,
                           "Finalizing live note events");
        session->finish();
        if (bridge->cancel_requested.load(std::memory_order_acquire) &&
            session->state() != LiveState::Finished) {
            discard_queued_edits();
            session->cancel();
        }
    }
    if (callbacks.events_available) callbacks.events_available();
    {
        std::unique_lock lock(bridge->mutex);
        while (!bridge->final_batch_applied &&
               !bridge->notification_failed.load(std::memory_order_acquire) &&
               !bridge->shutdown_requested.load(std::memory_order_acquire)) {
            bridge->drained.wait_for(lock, std::chrono::milliseconds(100));
        }
        if (!bridge->final_batch_applied) {
            throw std::runtime_error(
                bridge->notification_failed.load(std::memory_order_acquire)
                    ? "Could not notify the interface to drain final live events."
                    : "The interface closed before final live events were applied.");
        }
    }
    const bool cancelled =
        bridge->cancel_requested.load(std::memory_order_acquire) &&
        session->state() != LiveState::Finished;
    if (video_recorder && video_started) {
        try {
            outcome.video_recording = cancelled
                ? video_recorder->cancel()
                : video_recorder->finish();
            if (outcome.video_recording->project_video && clock_tracker) {
                const auto mappings = clock_tracker->mappings();
                for (auto& segment :
                     outcome.video_recording->project_video->segments) {
                    const auto mapping = mappings.find(segment.epoch);
                    if (mapping != mappings.end()) {
                        segment.clock_mapping = mapping->second;
                    }
                }
            }
            transcribe::live::bridge::VideoHealth health;
            {
                std::lock_guard lock(bridge->mutex);
                if (bridge->video_health) health = *bridge->video_health;
            }
            const auto stats = video_source->handoff_stats();
            health.active = false;
            health.degraded |= outcome.video_recording->degraded;
            health.recording_drops = outcome.video_recording->recording_drops;
            health.preview_skips = stats.preview_skipped;
            health.encoder_state = outcome.video_recording->degraded
                ? "degraded" : "finished";
            health.status = outcome.video_recording->error.empty()
                ? "Video recording finalized"
                : outcome.video_recording->error;
            if (health.mapping_provenance == "unestimated" && clock_tracker &&
                health.synchronization_observations >= 3) {
                health.status += "; clock mapping: " +
                    clock_tracker->diagnostic();
            }
            {
                std::lock_guard lock(bridge->mutex);
                bridge->video_health = health;
            }
            if (outcome.video_recording->degraded) {
                outcome.degraded = true;
                const auto message = outcome.video_recording->error.empty()
                    ? "The video recording completed with loss or degraded output."
                    : outcome.video_recording->error;
                if (outcome.degradation_reason.find(message) ==
                    std::string::npos) {
                    if (!outcome.degradation_reason.empty()) {
                        outcome.degradation_reason += "; ";
                    }
                    outcome.degradation_reason += message;
                }
                if (callbacks.status) {
                    callbacks.status("Video recording degraded: " + message);
                }
            }
        } catch (const std::exception& error) {
            mark_video_failure(
                std::string("Video recording finalization failed: ") +
                error.what());
        }
    }
    if (session->state() == LiveState::AnalysisFailed) {
        throw std::runtime_error("Live analysis failed: " + session->last_error());
    }
    if (cancelled) {
        outcome.cancelled = true;
        emit_capture_state(callbacks, bridge, bridge::CaptureState::Finished,
                           "Capture cancelled; captured notes were not accepted");
        throw std::runtime_error("Live capture cancelled.");
    }
    emit_capture_state(callbacks, bridge, bridge::CaptureState::Finished,
                       "Capture finished");
    if (capture.input_lost || capture.reconnects > 0 ||
        capture.blocks_refused > 0 || capture.null_input_frames > 0 ||
        capture.driver_overflows > 0) {
        std::ostringstream warning;
        warning << "Capture completed with input gaps";
        if (capture.reconnects)
            warning << " and " << capture.reconnects << " reconnect(s)";
        if (capture.blocks_refused)
            warning << "; " << capture.blocks_refused << " audio blocks were refused";
        if (capture.driver_overflows)
            warning << "; " << capture.driver_overflows << " driver overflow(s)";
        if (capture.null_input_frames)
            warning << "; " << capture.null_input_frames << " null-input frames";
        emit_status(callbacks, warning.str());
    }

    outcome.backend_id = backend_id;
    outcome.recording = session->recording();
    LiveFingeringAssignments fingerings;
    {
        std::lock_guard lock(bridge->mutex);
        outcome.document = bridge->document;
        fingerings = bridge->fingerings;
    }
    outcome.result = build_live_result(
        request, *outcome.document, rate, outcome.recording.samples.size(),
        fingerings);
    if (request.proposal_only) return;
    if (progress_callback) {
        progress_callback(0.0, "Writing live score exports");
    }
#ifdef TRANSCRIBE_ENABLE_VEROVIO
    write_musicxml(request.musicxml_path, outcome.result.score,
                   request.preserve_expressive_timing,
                   &outcome.result.musicxml_source);
#else
    write_musicxml(request.musicxml_path, outcome.result.score,
                   request.preserve_expressive_timing);
#endif
    write_guitar_tab(request.tab_path, outcome.result.score,
                     request.guitar_tab_options);
    if (!request.midi_path.empty()) {
        write_midi(request.midi_path, outcome.result.score);
    }
    write_output_atomic(request.json_path,
        serialize_score_document(outcome.result.score) + '\n');
    if (progress_callback) {
        progress_callback(1.0, "Live transcription complete");
    }
}

} // namespace transcribe::gui
