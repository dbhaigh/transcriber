#include "live_capture_controller.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>

namespace {

using namespace transcribe;
using namespace transcribe::gui;

using namespace std::chrono_literals;

struct TestDirectory {
    std::filesystem::path path;

    TestDirectory() {
        static std::atomic<std::uint64_t> next{};
        path = std::filesystem::temp_directory_path() /
            ("transcriber-live-video-" +
             std::to_string(std::chrono::steady_clock::now()
                                .time_since_epoch().count()) +
             "-" + std::to_string(next.fetch_add(1)));
        std::filesystem::create_directory(path);
    }

    ~TestDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

class ControllerMockEncoder final : public video::VideoEncoder {
public:
    explicit ControllerMockEncoder(std::chrono::milliseconds flush_delay = 0ms)
        : flush_delay_(flush_delay) {}

    video::VideoEncoderInfo begin(const std::filesystem::path& output_path,
                                  const video::VideoFormat& input_format) override {
        output_path_ = output_path;
        input_format_ = input_format;
        output_.open(output_path_, std::ios::binary);
        if (!output_) throw std::runtime_error("could not create mock video");
        output_.write("mock-mp4", 8);
        return {"Controller mock encoder", "H.264",
                {input_format.width, input_format.height,
                 input_format.frames_per_second, "H264"},
                false, false};
    }

    bool write_frame(const video::CapturedVideoFrame&,
                     media::MonotonicTime timestamp) override {
        output_.put('F');
        if (!output_) throw std::runtime_error("could not write mock video");
        ++frame_count_;
        last_timestamp_ = timestamp;
        return true;
    }

    video::VideoEncoderOutput finalize() override {
        close();
        if (flush_delay_ > 0ms) std::this_thread::sleep_for(flush_delay_);
        const auto frame_duration = std::chrono::duration<double>(
            1.0 / input_format_.frames_per_second);
        return {frame_count_,
                static_cast<double>(last_timestamp_.count()) / 1'000'000'000.0 +
                    frame_duration.count(),
                {input_format_.width, input_format_.height,
                 input_format_.frames_per_second, "H264"},
                "H.264"};
    }

    std::optional<video::VideoEncoderOutput> finalize_partial() noexcept override {
        try {
            return finalize();
        } catch (...) {
            return std::nullopt;
        }
    }

    void abort() noexcept override { close(); }

private:
    void close() noexcept {
        if (output_.is_open()) {
            output_.flush();
            output_.close();
        }
    }

    std::chrono::milliseconds flush_delay_{};
    std::filesystem::path output_path_;
    video::VideoFormat input_format_;
    std::ofstream output_;
    std::uint64_t frame_count_{};
    media::MonotonicTime last_timestamp_{};
};

struct ControllerFixture {
    Request request;
    std::shared_ptr<LiveBridgeState> bridge{
        std::make_shared<LiveBridgeState>(8000)};
    LiveCaptureCallbacks callbacks;

    ControllerFixture() {
        request.use_asio = true;
        request.proposal_only = true;
        request.capture_seconds = 2.0;
        request.asio_capture_options.sample_rate = 8000;
        request.asio_capture_options.channels = 1;
        request.realtime_options.input_sample_rate = 8000;
        bridge->document.add_manual_note(
            transcribe::live::LiveNote{
                .id = "existing",
                .midi_pitch = 69,
                .sample_rate = 8000,
                .onset_frame = 0,
                .offset_frame = 8000},
            "fixture", "existing");
        callbacks.events_available = [state = bridge] {
            std::lock_guard lock(state->mutex);
            state->final_batch_applied = true;
            state->drained.notify_all();
        };
        callbacks.analysis_paused = [] { return false; };
        callbacks.take_edits = [] {
            return std::deque<std::vector<LiveEditCommand>>{};
        };
        callbacks.capture = [state = bridge](
            double, transcribe::live::LiveTranscriptionSession& session,
            std::stop_token, const std::function<void(double)>&,
            const AsioCaptureOptions&, const std::function<void()>& update) {
            session.begin_input(0);
            const std::array<float, 1> sample{0.0F};
            REQUIRE(session.push({session.options().format, 0, sample, {}, false}) ==
                    transcribe::live::PushStatus::Accepted);
            update();
            session.end_input(1);
            return LiveCaptureReport{.frames_delivered = 1};
        };
    }

    LiveCaptureOutcome run() {
        LiveCaptureOutcome outcome;
        LiveCaptureController::run(request, {}, {}, callbacks, bridge, outcome);
        return outcome;
    }
};

void configure_video_capture(ControllerFixture& fixture,
                             const std::filesystem::path& output_path,
                             video::FakeVideoScenario scenario = {},
                             bool require_video = false,
                             std::chrono::milliseconds flush_delay = 0ms,
                             std::chrono::microseconds wake_delay_per_block = 0us) {
    fixture.request.capture_seconds = 0.4;
    fixture.request.video_capture = LiveVideoCaptureRequest{
        .require_video = require_video,
        .device_id = "fake:camera",
        .requested_format = {16, 16, 100.0, "RGB32"},
        .output_path = output_path};
    fixture.callbacks.create_video_source = [scenario = std::move(scenario)] {
        return video::make_fake_video_source(scenario);
    };
    fixture.callbacks.create_video_encoder = [flush_delay] {
        return std::make_unique<ControllerMockEncoder>(flush_delay);
    };
    fixture.callbacks.capture = [wake_delay_per_block](
        double, transcribe::live::LiveTranscriptionSession& session,
        std::stop_token, const std::function<void(double)>&,
        const AsioCaptureOptions& options, const std::function<void()>& update) {
        if (options.stream_opened) options.stream_opened(80, 0);
        session.begin_input(0);
        std::array<float, 160> samples{};
        const auto audio_origin = std::chrono::steady_clock::now();
        std::uint64_t first = 0;
        for (; first < 3200; first += samples.size()) {
            std::this_thread::sleep_for(
                wake_delay_per_block *
                static_cast<std::int64_t>(first / samples.size()));
            // The synthetic audio clock advances by frames, not scheduler wake-up time.
            const auto nominal_time = audio_origin +
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(
                        static_cast<double>(first) / 8000.0));
            const auto captured = std::chrono::duration_cast<
                transcribe::live::Nanoseconds>(
                    nominal_time.time_since_epoch());
            const auto pushed = session.push({
                session.options().format, first, samples, captured, false});
            if (pushed != transcribe::live::PushStatus::Accepted) {
                throw std::runtime_error("mock audio block was rejected");
            }
            if (options.timing_observer) {
                options.timing_observer->observe({first, captured});
            }
            update();
            const auto deadline = audio_origin +
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(
                        static_cast<double>(first + samples.size()) / 8000.0));
            std::this_thread::sleep_until(deadline);
        }
        session.end_input(first);
        return LiveCaptureReport{
            .frames_delivered = first,
            .frames_accepted = first};
    };
}

} // namespace

TEST_CASE("live capture controller starts and drains through injected producer",
          "[live][live-controller]") {
    ControllerFixture fixture;
    std::atomic<bool> producer_called{false};
    auto production_capture = fixture.callbacks.capture;
    fixture.callbacks.capture = [&producer_called, production_capture](
        double seconds, transcribe::live::LiveTranscriptionSession& session,
        std::stop_token token, const std::function<void(double)>& progress,
        const AsioCaptureOptions& options, const std::function<void()>& update) {
        producer_called.store(true, std::memory_order_release);
        return production_capture(seconds, session, token, progress, options, update);
    };

    const auto outcome = fixture.run();
    REQUIRE(producer_called.load(std::memory_order_acquire));
    REQUIRE(fixture.bridge->session->state() ==
            transcribe::live::LiveState::Finished);
    REQUIRE(outcome.document.has_value());
    REQUIRE(outcome.backend_id == "builtin:yin");
    REQUIRE(outcome.recording.sample_rate == 8000);
    REQUIRE(outcome.result.score.notes.size() == 1);
}

TEST_CASE("live capture controller cancellation remains explicit",
          "[live][live-controller]") {
    ControllerFixture fixture;
    fixture.callbacks.capture = [state = fixture.bridge](
        double, transcribe::live::LiveTranscriptionSession& session,
        std::stop_token, const std::function<void(double)>&,
        const AsioCaptureOptions&, const std::function<void()>& update) {
        session.begin_input(0);
        const std::array<float, 1> sample{0.0F};
        REQUIRE(session.push({session.options().format, 0, sample, {}, false}) ==
                transcribe::live::PushStatus::Accepted);
        session.end_input(1);
        update();
        state->cancel_requested.store(true, std::memory_order_release);
        return LiveCaptureReport{.frames_delivered = 1};
    };

    LiveCaptureOutcome outcome;
    REQUIRE_THROWS_AS(
        LiveCaptureController::run(
            fixture.request, {}, {}, fixture.callbacks, fixture.bridge, outcome),
        std::runtime_error);
    REQUIRE(outcome.cancelled);
    REQUIRE(fixture.bridge->session->state() ==
            transcribe::live::LiveState::Cancelled);
}

TEST_CASE("live capture controller rolls back invalid edit transactions",
          "[live][live-controller]") {
    ControllerFixture fixture;
    fixture.callbacks.take_edits = [] {
        LiveEditCommand command;
        command.kind = LiveEditKind::Update;
        command.note_id = "existing";
        command.midi_pitch = 69;
        command.onset_seconds = 0.0;
        command.duration_seconds = 0.01;
        return std::deque<std::vector<LiveEditCommand>>{{command}};
    };
    std::string status;
    fixture.callbacks.status = [&status](std::string value) {
        status = std::move(value);
    };

    const auto outcome = fixture.run();
    const auto unchanged = fixture.bridge->document.note("existing");
    REQUIRE(unchanged);
    REQUIRE(unchanged->midi_pitch == 69);
    REQUIRE(unchanged->offset_frame == 8000);
    REQUIRE(status.find("Live edit error:") != std::string::npos);
    REQUIRE(outcome.result.score.notes.size() == 1);
}

TEST_CASE("live capture controller propagates analysis worker failure",
          "[live][live-controller]") {
    ControllerFixture fixture;
    fixture.request.capture_seconds = 2.0;
    fixture.callbacks.analysis_hook = [](std::uint64_t) {
        throw std::runtime_error("scripted analysis failure");
    };
    fixture.callbacks.capture = [](
        double, transcribe::live::LiveTranscriptionSession& session,
        std::stop_token, const std::function<void(double)>&,
        const AsioCaptureOptions&, const std::function<void()>& update) {
        session.begin_input(0);
        std::array<float, 4096> samples{};
        for (std::uint64_t first = 0; first < 8192; first += samples.size()) {
            const auto result = session.push(
                {session.options().format, first, samples, {}, false});
            REQUIRE(result == transcribe::live::PushStatus::Accepted);
        }
        session.end_input(8192);
        update();
        return LiveCaptureReport{.frames_delivered = 8192};
    };

    LiveCaptureOutcome outcome;
    REQUIRE_THROWS_AS(
        LiveCaptureController::run(
            fixture.request, {}, {}, fixture.callbacks, fixture.bridge, outcome),
        std::runtime_error);
}

TEST_CASE("live controller coordinates synchronized video segments without changing audio",
          "[live][video][live-controller]") {
    TestDirectory directory;
    ControllerFixture with_video;
    video::FakeVideoScenario scenario;
    scenario.frame_count = 20;
    scenario.frame_interval = 20ms;
    scenario.pace_realtime = true;
    scenario.disconnect_before_frames = {7};
    scenario.supported_formats = {{16, 16, 50.0, "RGB32"}};
    configure_video_capture(with_video, directory.path / "take.mp4",
                            scenario, true, 0ms, 500us);
    auto video_outcome = with_video.run();

    REQUIRE(video_outcome.video_recording);
    REQUIRE(video_outcome.video_recording->degraded);
    REQUIRE(video_outcome.video_recording->project_video);
    REQUIRE(video_outcome.video_recording->project_video->segments.size() == 2);
    INFO(with_video.bridge->video_health->mapping_provenance);
    INFO(with_video.bridge->video_health->status);
    INFO(with_video.bridge->video_health->synchronization_observations);
    const auto synchronized_segment = std::find_if(
        video_outcome.video_recording->project_video->segments.begin(),
        video_outcome.video_recording->project_video->segments.end(),
        [](const auto& segment) {
            return segment.clock_mapping.provenance ==
                media::ClockMappingProvenance::ArrivalTimeEstimate;
        });
    REQUIRE(synchronized_segment !=
            video_outcome.video_recording->project_video->segments.end());
    REQUIRE(std::abs(synchronized_segment->clock_mapping.drift_ppm) < 10.0);
    ProjectDocument project;
    project.id = "synchronized-live-take";
    project.score = video_outcome.result.score;
    const auto project_path = directory.path / "take.transcriber";
    const auto saved = save_project_with_video_copy(
        project_path, std::move(project),
        *video_outcome.video_recording->project_video,
        video_outcome.video_recording->output_path);
    const auto reopened = load_project_file(project_path);
    REQUIRE(saved.videos.size() == 1);
    REQUIRE(reopened.videos.size() == 1);
    REQUIRE(reopened.videos.front().policy == ProjectVideoPolicy::ProjectCopy);
    REQUIRE(reopened.videos.front().segments.size() == 2);
    REQUIRE(std::any_of(
        reopened.videos.front().segments.begin(),
        reopened.videos.front().segments.end(),
        [](const auto& segment) {
            return segment.clock_mapping.provenance ==
                media::ClockMappingProvenance::ArrivalTimeEstimate;
        }));
    REQUIRE(video_outcome.degraded);
    REQUIRE(with_video.bridge->video_health);
    REQUIRE(with_video.bridge->video_health->recording_drops == 0);

    ControllerFixture audio_only;
    audio_only.request.capture_seconds = with_video.request.capture_seconds;
    audio_only.callbacks.capture = with_video.callbacks.capture;
    const auto audio_outcome = audio_only.run();
    REQUIRE(video_outcome.recording.sample_rate == audio_outcome.recording.sample_rate);
    REQUIRE(video_outcome.recording.samples == audio_outcome.recording.samples);
    REQUIRE(video_outcome.document->notes().size() ==
            audio_outcome.document->notes().size());
    REQUIRE(video_outcome.document->notes().front().id ==
            audio_outcome.document->notes().front().id);
    REQUIRE(video_outcome.document->notes().front().midi_pitch ==
            audio_outcome.document->notes().front().midi_pitch);
}

TEST_CASE("live controller continues audio after optional video startup failure",
          "[live][video][live-controller]") {
    ControllerFixture fixture;
    fixture.request.video_capture = LiveVideoCaptureRequest{
        .require_video = false,
        .device_id = "missing",
        .requested_format = {},
        .output_path = "missing.mp4"};
    fixture.callbacks.create_video_source = [] {
        return std::unique_ptr<video::VideoCaptureSource>{};
    };
    fixture.callbacks.create_video_encoder = [] {
        return std::make_unique<ControllerMockEncoder>();
    };

    const auto outcome = fixture.run();
    REQUIRE(outcome.degraded);
    REQUIRE(outcome.video_recording);
    REQUIRE(outcome.video_recording->degraded);
    REQUIRE(outcome.recording.sample_rate == 8000);
    REQUIRE(fixture.bridge->video_health);
    REQUIRE(fixture.bridge->video_health->encoder_state == "failed");
}

TEST_CASE("required video startup failure prevents audio recording",
          "[live][video][live-controller]") {
    ControllerFixture fixture;
    fixture.request.video_capture = LiveVideoCaptureRequest{
        .require_video = true,
        .device_id = "missing",
        .requested_format = {},
        .output_path = "missing.mp4"};
    std::atomic<bool> audio_started{false};
    fixture.callbacks.create_video_source = [] {
        return std::unique_ptr<video::VideoCaptureSource>{};
    };
    fixture.callbacks.create_video_encoder = [] {
        return std::make_unique<ControllerMockEncoder>();
    };
    fixture.callbacks.capture = [&audio_started](
        double, transcribe::live::LiveTranscriptionSession&,
        std::stop_token, const std::function<void(double)>&,
        const AsioCaptureOptions&, const std::function<void()>&) {
        audio_started.store(true, std::memory_order_release);
        return LiveCaptureReport{};
    };

    LiveCaptureOutcome outcome;
    REQUIRE_THROWS_AS(
        LiveCaptureController::run(
            fixture.request, {}, {}, fixture.callbacks, fixture.bridge, outcome),
        std::runtime_error);
    REQUIRE_FALSE(audio_started.load(std::memory_order_acquire));
    REQUIRE(outcome.degraded);
    REQUIRE(outcome.video_recording);
    REQUIRE(fixture.bridge->session->state() ==
            transcribe::live::LiveState::Cancelled);
}

TEST_CASE("live controller waits for video encoder flush when cancelling both legs",
          "[live][video][live-controller]") {
    TestDirectory directory;
    ControllerFixture fixture;
    video::FakeVideoScenario scenario;
    scenario.frame_count = 10;
    scenario.frame_interval = 20ms;
    scenario.pace_realtime = true;
    scenario.supported_formats = {{16, 16, 50.0, "RGB32"}};
    configure_video_capture(fixture, directory.path / "cancel.mp4",
                            scenario, false, 60ms);
    auto capture = fixture.callbacks.capture;
    fixture.callbacks.capture = [state = fixture.bridge, capture](
        double seconds, transcribe::live::LiveTranscriptionSession& session,
        std::stop_token token, const std::function<void(double)>& progress,
        const AsioCaptureOptions& options, const std::function<void()>& update) {
        auto report = capture(seconds, session, token, progress, options, update);
        state->cancel_requested.store(true, std::memory_order_release);
        return report;
    };

    LiveCaptureOutcome outcome;
    REQUIRE_THROWS_AS(
        LiveCaptureController::run(
            fixture.request, {}, {}, fixture.callbacks, fixture.bridge, outcome),
        std::runtime_error);
    REQUIRE(outcome.cancelled);
    REQUIRE(outcome.video_recording);
    REQUIRE(outcome.video_recording->degraded);
}
