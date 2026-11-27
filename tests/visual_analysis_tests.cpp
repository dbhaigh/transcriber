#include "transcribe/visual_analysis.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <thread>

namespace {

using namespace std::chrono_literals;
using namespace transcribe;
using namespace transcribe::visual;

ProjectFretboardCalibration calibration() {
    ProjectFretboardCalibration value;
    value.reference_epoch = 0;
    value.reference_frame = 0;
    value.reference_fret = 12;
    value.string_count = 6;
    value.nut_treble_edge = {0.1, 0.2};
    value.nut_bass_edge = {0.1, 0.8};
    value.reference_treble_edge = {0.9, 0.2};
    value.reference_bass_edge = {0.9, 0.8};
    return value;
}

video::CapturedVideoFrame captured_frame(
    std::uint64_t index,
    media::MonotonicTime presentation,
    media::MonotonicTime arrival,
    std::string stream_id = "test-camera",
    std::uint64_t epoch = 0) {
    auto storage = std::make_shared<video::VideoFrameBuffer>();
    storage->format = {2, 2, 30, "RGB32"};
    storage->stride = 8;
    storage->bytes.resize(16);
    media::VideoFrameTiming timing;
    timing.frame_index = index;
    timing.presentation_time = presentation;
    timing.arrival_time = arrival;
    return {timing, std::move(storage), std::move(stream_id), epoch};
}

VisualAnalysisContext context_for(std::size_t frame_count = 4) {
    VisualAnalysisContext context;
    context.video_id = "take-video";
    context.calibration = calibration();
    context.segment.stream_id = "test-camera";
    context.segment.epoch = 0;
    for (std::size_t index = 0; index < frame_count; ++index) {
        media::VideoFrameTiming timing;
        timing.frame_index = index;
        timing.presentation_time =
            std::chrono::milliseconds(static_cast<std::int64_t>(index) * 100);
        timing.arrival_time = timing.presentation_time;
        context.segment.frames.push_back(timing);
    }
    context.mapping.stream_id = context.segment.stream_id;
    context.mapping.epoch = context.segment.epoch;
    context.mapping.provenance = media::ClockMappingProvenance::CalibrationEvent;
    context.mapping.stream_origin = 0ns;
    context.mapping.valid_stream_start = 0ns;
    context.mapping.valid_stream_end =
        std::chrono::milliseconds(static_cast<std::int64_t>(frame_count - 1) * 100);
    context.mapping.audio_time_at_stream_origin_seconds = 0;
    context.mapping.valid_audio_start_seconds = 0;
    context.mapping.valid_audio_end_seconds =
        static_cast<double>(frame_count - 1) / 10.0;
    context.mapping.residual_error_seconds = 0.001;
    context.audio_sample_rate = 48000;
    context.open_string_midi = {40, 45, 50, 55, 59, 64};
    context.calibration_for_frame = [](const video::CapturedVideoFrame& frame) {
        auto current = calibration();
        current.reference_epoch = frame.epoch;
        current.reference_frame = frame.timing.frame_index;
        return std::optional<ProjectFretboardCalibration>(current);
    };
    return context;
}

class FakeVisualBackend final : public VisualAnalysisBackend {
public:
    explicit FakeVisualBackend(std::chrono::milliseconds delay = 0ms)
        : delay_(delay) {
        metadata_.definition.id = "fake-landmarks";
        metadata_.definition.input_width = 16;
        metadata_.definition.input_height = 16;
    }

    const VisualModelMetadata& metadata() const noexcept override {
        return metadata_;
    }

    ModelOperation load() override {
        loaded_ = true;
        return std::monostate{};
    }

    void release() noexcept override {
        loaded_ = false;
    }

    InferenceResult<VisualAnalysisOutput> infer(
        const video::VideoFrameBuffer&) override {
        if (!loaded_) {
            return InferenceError{InferenceErrorCode::NotLoaded,
                                  "fake backend is not loaded"};
        }
        calls_.fetch_add(1, std::memory_order_relaxed);
        if (delay_ > 0ms) std::this_thread::sleep_for(delay_);
        return VisualAnalysisOutput{{{0.5, 0.2, 0.85}}};
    }

    VisualModelResources resources() const noexcept override {
        return {loaded_, 0, calls_.load(std::memory_order_relaxed), 0};
    }

    std::uint64_t calls() const noexcept {
        return calls_.load(std::memory_order_relaxed);
    }

private:
    VisualModelMetadata metadata_;
    std::chrono::milliseconds delay_;
    bool loaded_{};
    std::atomic<std::uint64_t> calls_{};
};

} // namespace

TEST_CASE("visual calibration maps normalized fingertips to guitar positions",
          "[visual][fingering]") {
    const auto value = calibration();
    const double fret_five_fraction =
        (1.0 - std::exp2(-5.0 / 12.0)) / (1.0 - std::exp2(-1.0));
    const auto treble = map_fingertip_to_position(
        value, {0.1 + 0.8 * fret_five_fraction, 0.2, 0.85});
    REQUIRE(treble.has_value());
    CHECK(treble->string_number == 1);
    CHECK(treble->fret == 5);
    REQUIRE(treble->raw_score.has_value());
    CHECK(std::abs(*treble->raw_score - 0.85) < 1e-12);

    const auto bass = map_fingertip_to_position(value, {0.5, 0.8, 0.7});
    REQUIRE(bass.has_value());
    CHECK(bass->string_number == 6);

    CHECK_FALSE(map_fingertip_to_position(value, {-0.1, 0.2, 0.8}));
    auto degenerate = value;
    degenerate.reference_treble_edge = degenerate.nut_treble_edge;
    degenerate.reference_bass_edge = degenerate.nut_bass_edge;
    CHECK_FALSE(map_fingertip_to_position(degenerate, {0.5, 0.5, 0.8}));
}

TEST_CASE("offline visual analysis uses calibrated onset frame uncertainty",
          "[visual][offline]") {
    FakeVisualBackend backend;
    auto context = context_for();
    context.notes = {
        {"note-a", 64, 4800},
        {"note-b", 64, 4810},
        {"note-c", 64, 9600}
    };
    std::vector<std::uint64_t> requested_frames;
    const auto result = analyze_offline(
        backend, context,
        [&](const media::VideoFrameMatch& match)
            -> std::optional<video::CapturedVideoFrame> {
            requested_frames.push_back(match.frame_index);
            return captured_frame(
                match.frame_index,
                std::chrono::milliseconds(
                    static_cast<std::int64_t>(match.frame_index) * 100),
                std::chrono::milliseconds(
                    static_cast<std::int64_t>(match.frame_index) * 100));
        });

    REQUIRE(std::holds_alternative<VisualOfflineResult>(result));
    const auto& output = std::get<VisualOfflineResult>(result);
    REQUIRE(output.observations.size() == 3);
    CHECK(output.unique_frames_analyzed == 2);
    CHECK(backend.calls() == 2);
    CHECK(requested_frames[0] == 1);
    CHECK(requested_frames[1] == 1);
    CHECK(requested_frames[2] == 2);
    CHECK(output.observations.front().source == "Model:fake-landmarks");
    CHECK(output.observations.front().state ==
          VisualFingeringObservationState::Visible);
    CHECK(output.observations.front().first_frame <= 1);
    CHECK(output.observations.front().last_frame >= 1);
    REQUIRE(output.observations.front().calibration.has_value());
    CHECK(output.observations.front().calibration->reference_fret == 12);

    const auto missing = analyze_offline(
        backend, context,
        [](const media::VideoFrameMatch&) {
            return std::optional<video::CapturedVideoFrame>{};
        });
    REQUIRE(std::holds_alternative<VisualOfflineResult>(missing));
    CHECK(std::get<VisualOfflineResult>(missing).notes_without_frame == 3);

    context.calibration_for_frame = {};
    context.notes = {{"uncalibrated-note", 64, 4800}};
    const auto uncalibrated = analyze_offline(
        backend, context,
        [](const media::VideoFrameMatch& match)
            -> std::optional<video::CapturedVideoFrame> {
            return captured_frame(
                match.frame_index,
                std::chrono::milliseconds(
                    static_cast<std::int64_t>(match.frame_index) * 100),
                std::chrono::milliseconds(
                    static_cast<std::int64_t>(match.frame_index) * 100));
        });
    REQUIRE(std::holds_alternative<VisualOfflineResult>(uncalibrated));
    CHECK(std::get<VisualOfflineResult>(uncalibrated)
              .notes_without_calibration == 1);
    CHECK(std::get<VisualOfflineResult>(uncalibrated).observations.empty());
}

TEST_CASE("visual analysis worker skips stale latest frames without touching recording",
          "[visual][worker][video]") {
    video::FakeVideoScenario scenario;
    scenario.frame_count = 20;
    scenario.frame_interval = 1ms;
    scenario.pace_realtime = true;
    video::FakeVideoSource source(scenario, 32);
    const auto device = source.enumerate_devices().front();
    (void)source.open(device.id, device.supported_formats.front());
    source.start_recording();

    auto backend = std::make_unique<FakeVisualBackend>(5ms);
    VisualAnalysisWorker worker(std::move(backend));
    auto context = context_for(20);
    context.segment.stream_id = "fake:camera";
    context.mapping.stream_id = context.segment.stream_id;
    for (std::size_t index = 0; index < 20; ++index) {
        context.segment.frames[index].presentation_time =
            std::chrono::milliseconds(static_cast<std::int64_t>(index));
        context.segment.frames[index].arrival_time =
            std::chrono::milliseconds(static_cast<std::int64_t>(index));
    }
    context.mapping.valid_stream_end = 19ms;
    context.mapping.valid_audio_end_seconds = 0.019;
    for (std::size_t index = 0; index < 20; ++index) {
        context.notes.push_back({
            "note-" + std::to_string(index), 64,
            static_cast<std::uint64_t>(index * 48)});
    }
    std::atomic<std::uint64_t> emitted{};
    const auto started = worker.start(
        source,
        [context](const video::CapturedVideoFrame&)
            -> std::optional<VisualAnalysisContext> { return context; },
        [&emitted](VisualFingeringObservation) {
            emitted.fetch_add(1, std::memory_order_relaxed);
        });
    REQUIRE(std::holds_alternative<std::monostate>(started));
    source.wait_for_completion();
    std::this_thread::sleep_for(30ms);
    worker.stop();
    source.stop();

    const auto stats = worker.metrics();
    CHECK(stats.frames_inferred > 0);
    CHECK(stats.frames_superseded > 0);
    CHECK(stats.frames_stale == 0);
    CHECK(stats.observations_emitted == emitted.load(std::memory_order_relaxed));
    CHECK(source.source_drops() == 0);
    CHECK(source.handoff_stats().recording_drops == 0);
    std::size_t recorded = 0;
    while (source.wait_take_recording(0ms)) ++recorded;
    CHECK(recorded == scenario.frame_count);
}

TEST_CASE("visual ONNX registration requires explicit provenance and integrity metadata",
          "[visual][model]") {
    VisualModelRegistry registry;
    VisualModelDefinition definition;
    definition.id = "onnx:test-hand";
    definition.path = "user-supplied.onnx";
    definition.sha256 = std::string(64, 'a');
    definition.provenance = "user-supplied test model";
    definition.license = "user-declared license";
    definition.input_tensor = "image";
    definition.output_tensor = "landmarks";
    auto added = registry.add_onnx(definition);
#if defined(TRANSCRIBE_ENABLE_VIDEO) && defined(TRANSCRIBE_ENABLE_ONNX)
    CHECK(std::holds_alternative<std::monostate>(added));
#else
    REQUIRE(std::holds_alternative<InferenceError>(added));
    CHECK(std::get<InferenceError>(added).code ==
          InferenceErrorCode::Unsupported);
#endif

    definition.sha256 = "not-a-hash";
    auto invalid = registry.add_onnx(definition);
    REQUIRE(std::holds_alternative<InferenceError>(invalid));
    CHECK(std::get<InferenceError>(invalid).code ==
          InferenceErrorCode::InvalidArgument);
}

TEST_CASE("visual analysis reports stale frames through its metrics callback",
          "[visual][worker][stale]") {
    video::FakeVideoScenario scenario;
    scenario.frame_count = 1;
    scenario.frame_interval = 1ms;
    scenario.pace_realtime = true;
    video::FakeVideoSource source(scenario, 2);
    const auto device = source.enumerate_devices().front();
    (void)source.open(device.id, device.supported_formats.front());
    source.start_recording();

    VisualAnalysisOptions options;
    options.maximum_frame_age = 1ms;
    options.monotonic_now = [] {
        return std::chrono::duration_cast<media::MonotonicTime>(
                   std::chrono::steady_clock::now().time_since_epoch()) +
            1s;
    };
    VisualAnalysisWorker worker(std::make_unique<FakeVisualBackend>(), options);
    auto context = context_for(1);
    context.notes.push_back({"stale-note", 64, 0});
    std::atomic<std::uint64_t> reported_stale{};
    const auto started = worker.start(
        source,
        [context](const video::CapturedVideoFrame&)
            -> std::optional<VisualAnalysisContext> { return context; },
        [](VisualFingeringObservation) {},
        [&reported_stale](const VisualAnalysisMetrics& metrics) {
            reported_stale.store(metrics.frames_stale,
                                 std::memory_order_relaxed);
        });
    REQUIRE(std::holds_alternative<std::monostate>(started));
    source.wait_for_completion();
    std::this_thread::sleep_for(10ms);
    worker.stop();
    source.stop();

    CHECK(worker.metrics().frames_stale == 1);
    CHECK(reported_stale.load(std::memory_order_relaxed) == 1);
    CHECK(worker.metrics().frames_inferred == 0);
    CHECK(source.handoff_stats().recording_drops == 0);
}
