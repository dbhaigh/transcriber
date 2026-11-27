#include "transcribe/video_recorder.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(TRANSCRIBE_ENABLE_VIDEO) && defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#endif

namespace {

using namespace std::chrono_literals;
using namespace transcribe::video;

struct TestDirectory {
    std::filesystem::path path;

    TestDirectory() {
        static std::atomic<std::uint64_t> next{};
        path = std::filesystem::temp_directory_path() /
            ("transcriber-video-recorder-" +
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

struct EncoderObservation {
    std::mutex mutex;
    std::vector<std::chrono::nanoseconds> timestamps;
    std::size_t written_frames{};
};

class MockVideoEncoder final : public VideoEncoder {
public:
    explicit MockVideoEncoder(
        std::shared_ptr<EncoderObservation> observation,
        std::optional<std::uint64_t> reject_index = std::nullopt,
        std::optional<std::uint64_t> throw_index = std::nullopt,
        std::chrono::microseconds write_delay = 0us,
        bool partial_available = true,
        bool throw_on_finalize = false)
        : observation_(std::move(observation)),
          reject_index_(reject_index),
          throw_index_(throw_index),
          write_delay_(write_delay),
          partial_available_(partial_available),
          throw_on_finalize_(throw_on_finalize) {}

    VideoEncoderInfo begin(const std::filesystem::path& output_path,
                           const VideoFormat& input_format) override {
        output_path_ = output_path;
        input_format_ = input_format;
        output_.open(output_path_, std::ios::binary | std::ios::out);
        if (!output_) throw std::runtime_error("mock output open failed");
        output_.write("mock-mp4", 8);
        return {"Mock H.264 encoder", "H.264",
                {input_format.width, input_format.height,
                 input_format.frames_per_second, "H264"},
                false, false};
    }

    bool write_frame(const CapturedVideoFrame& frame,
                     std::chrono::nanoseconds output_timestamp) override {
        if (write_delay_ > 0us) std::this_thread::sleep_for(write_delay_);
        {
            std::lock_guard lock(observation_->mutex);
            observation_->timestamps.push_back(output_timestamp);
        }
        if (throw_index_ && frame.timing.frame_index == *throw_index_) {
            throw std::runtime_error("injected encoder write failure");
        }
        if (reject_index_ && frame.timing.frame_index == *reject_index_) {
            return false;
        }
        output_.put('F');
        if (!output_) throw std::runtime_error("mock disk write failed");
        ++frame_count_;
        last_timestamp_ = output_timestamp;
        return true;
    }

    VideoEncoderOutput finalize() override {
        close_output();
        if (throw_on_finalize_) {
            throw std::runtime_error("injected finalize failure");
        }
        if (frame_count_ == 0) return {};
        return output_metadata();
    }

    std::optional<VideoEncoderOutput> finalize_partial() noexcept override {
        try {
            close_output();
            if (!partial_available_ || frame_count_ == 0) return std::nullopt;
            return output_metadata();
        } catch (...) {
            return std::nullopt;
        }
    }

    void abort() noexcept override {
        if (output_.is_open()) output_.close();
    }

private:
    VideoEncoderOutput output_metadata() const {
        const auto duration = last_timestamp_.count() +
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::duration<double>(
                    1.0 / input_format_.frames_per_second)).count();
        return {frame_count_,
                static_cast<double>(duration) / 1'000'000'000.0,
                {input_format_.width, input_format_.height,
                 input_format_.frames_per_second, "H264"},
                "H.264"};
    }

    void close_output() {
        if (output_.is_open()) {
            output_.flush();
            output_.close();
        }
    }

    std::shared_ptr<EncoderObservation> observation_;
    std::optional<std::uint64_t> reject_index_;
    std::optional<std::uint64_t> throw_index_;
    std::chrono::microseconds write_delay_;
    bool partial_available_{};
    bool throw_on_finalize_{};
    std::filesystem::path output_path_;
    VideoFormat input_format_;
    std::ofstream output_;
    std::uint64_t frame_count_{};
    std::chrono::nanoseconds last_timestamp_{};
};

std::unique_ptr<FakeVideoSource> open_fake_source(
    std::size_t frame_count, std::size_t capacity,
    std::vector<std::uint64_t> dropped = {}) {
    FakeVideoScenario scenario;
    scenario.frame_count = frame_count;
    scenario.frame_interval = 33ms;
    scenario.dropped_frames = std::move(dropped);
    scenario.supported_formats = {{2, 2, 30, "RGB32"}};
    auto source = std::make_unique<FakeVideoSource>(scenario, capacity);
    const auto device = source->enumerate_devices().front();
    (void)source->open(device.id, device.supported_formats.front());
    return source;
}

std::vector<std::chrono::nanoseconds> timestamps(
    const std::shared_ptr<EncoderObservation>& observation) {
    std::lock_guard lock(observation->mutex);
    return observation->timestamps;
}

#if defined(TRANSCRIBE_ENABLE_VIDEO) && defined(_WIN32)
bool encoder_smoke_enabled() {
    char* value = nullptr;
    std::size_t length = 0;
    const auto status = _dupenv_s(&value, &length,
                                  "TRANSCRIBE_VIDEO_ENCODER_SMOKE");
    const bool enabled = status == 0 && value != nullptr &&
        std::string_view(value) == "1";
    std::free(value);
    return enabled;
}

class MediaFoundationTestRuntime {
public:
    MediaFoundationTestRuntime() {
        const auto com_status = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(com_status)) {
            com_initialized_ = true;
        } else if (com_status != RPC_E_CHANGED_MODE) {
            REQUIRE(SUCCEEDED(com_status));
        }
        const auto mf_status = MFStartup(MF_VERSION, MFSTARTUP_FULL);
        REQUIRE(SUCCEEDED(mf_status));
        mf_started_ = true;
    }

    ~MediaFoundationTestRuntime() {
        if (mf_started_) MFShutdown();
        if (com_initialized_) CoUninitialize();
    }

private:
    bool com_initialized_{};
    bool mf_started_{};
};
#endif

} // namespace

TEST_CASE("video recorder preserves capture timestamps and project gaps",
          "[video][recorder]") {
    TestDirectory directory;
    auto source = open_fake_source(6, 16, {2});
    auto observation = std::make_shared<EncoderObservation>();
    VideoRecorder recorder(std::make_unique<MockVideoEncoder>(observation));
    const auto path = directory.path / "take.mp4";

    recorder.start(*source, path);
    source->wait_for_completion();
    const auto result = recorder.finish();

    REQUIRE_FALSE(result.completed);
    REQUIRE(result.degraded);
    REQUIRE(result.recording_drops == 1);
    REQUIRE(result.output_path == path);
    REQUIRE(std::filesystem::exists(path));
    REQUIRE(result.project_video.has_value());
    REQUIRE(result.project_video->frame_count == 5);
    REQUIRE(result.project_video->gaps.size() == 1);
    REQUIRE(result.project_video->gaps.front().epoch == 0);
    REQUIRE(result.project_video->gaps.front().frame_index == 2);
    REQUIRE(result.project_video->segments.size() == 1);
    REQUIRE(result.project_video->segments.front().frame_count == 6);
    REQUIRE(transcribe::inspect_project_video(
        *result.project_video, directory.path / "take.transcriber").availability ==
        transcribe::ProjectVideoAvailability::Available);
    transcribe::ProjectDocument project;
    project.id = "recorded-video-project";
    project.score = transcribe::make_empty_score_document("recorded-video-score");
    project.videos.push_back(*result.project_video);
    REQUIRE_NOTHROW(transcribe::validate_project_document(project));
    const auto encoded_timestamps = timestamps(observation);
    REQUIRE(encoded_timestamps.size() == 5);
    REQUIRE(std::adjacent_find(
        encoded_timestamps.begin(), encoded_timestamps.end(),
        [](const auto earlier, const auto later) { return earlier >= later; }) ==
        encoded_timestamps.end());
    REQUIRE(encoded_timestamps[1] - encoded_timestamps[0] == 33ms);
    REQUIRE(encoded_timestamps[2] - encoded_timestamps[1] == 66ms);
    REQUIRE(result.recording_queue_high_watermark <=
            result.recording_queue_capacity);
}

TEST_CASE("video recorder finalizes immutable output and exposes encoder choice",
          "[video][recorder]") {
    TestDirectory directory;
    auto source = open_fake_source(4, 8);
    auto observation = std::make_shared<EncoderObservation>();
    VideoRecorder recorder(std::make_unique<MockVideoEncoder>(observation));
    const auto path = directory.path / "complete.mp4";

    recorder.start(*source, path);
    source->wait_for_completion();
    const auto result = recorder.finish();

    REQUIRE(result.completed);
    REQUIRE_FALSE(result.degraded);
    REQUIRE(result.encoder.name == "Mock H.264 encoder");
    REQUIRE(result.project_video.has_value());
    REQUIRE(result.project_video->container == "mp4");
    REQUIRE(result.project_video->codec == "H.264");
    REQUIRE(result.project_video->frame_count == 4);
    transcribe::ProjectDocument project;
    project.id = "complete-video-project";
    project.score = transcribe::make_empty_score_document("complete-video-score");
    project.videos.push_back(*result.project_video);
    REQUIRE_NOTHROW(transcribe::validate_project_document(project));
    REQUIRE(std::filesystem::file_size(path) > 8);
    std::size_t published_files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(directory.path)) {
        REQUIRE(entry.path() == path);
        ++published_files;
    }
    REQUIRE(published_files == 1);
    auto replacement_source = open_fake_source(1, 2);
    auto replacement_observation = std::make_shared<EncoderObservation>();
    VideoRecorder replacement(std::make_unique<MockVideoEncoder>(
        replacement_observation));
    REQUIRE_THROWS_AS(
        replacement.start(*replacement_source, path), std::invalid_argument);
}

TEST_CASE("video recorder preserves a degraded playable partial on encoder failure",
          "[video][recorder]") {
    TestDirectory directory;
    auto source = open_fake_source(8, 16);
    auto observation = std::make_shared<EncoderObservation>();
    VideoRecorder recorder(std::make_unique<MockVideoEncoder>(
        observation, std::nullopt, 2));
    const auto path = directory.path / "partial.mp4";

    recorder.start(*source, path);
    source->wait_for_completion();
    const auto result = recorder.finish();

    REQUIRE_FALSE(result.completed);
    REQUIRE(result.degraded);
    REQUIRE(result.output_path == path);
    REQUIRE(result.project_video.has_value());
    REQUIRE(result.project_video->frame_count == 2);
    REQUIRE(result.error.find("injected encoder write failure") !=
            std::string::npos);
}

TEST_CASE("video recorder publishes a playable partial after finalization failure",
          "[video][recorder]") {
    TestDirectory directory;
    auto source = open_fake_source(5, 8);
    auto observation = std::make_shared<EncoderObservation>();
    VideoRecorder recorder(std::make_unique<MockVideoEncoder>(
        observation, std::nullopt, std::nullopt, 0us, true, true));

    recorder.start(*source, directory.path / "finalize-partial.mp4");
    source->wait_for_completion();
    const auto result = recorder.finish();

    REQUIRE_FALSE(result.completed);
    REQUIRE(result.degraded);
    REQUIRE(result.project_video.has_value());
    REQUIRE(result.output_path.filename() == "finalize-partial.mp4");
    REQUIRE(result.project_video->frame_count == 5);
    REQUIRE(result.error.find("injected finalize failure") !=
            std::string::npos);
}

TEST_CASE("video recorder finalizes a degraded take on device loss or cancellation",
          "[video][recorder]") {
    SECTION("device loss closes the take and keeps segment identity") {
        TestDirectory directory;
        FakeVideoScenario scenario;
        scenario.frame_count = 8;
        scenario.frame_interval = 33ms;
        scenario.disconnect_before_frames = {4};
        scenario.supported_formats = {{2, 2, 30, "RGB32"}};
        auto source = std::make_unique<FakeVideoSource>(scenario, 16);
        const auto device = source->enumerate_devices().front();
        (void)source->open(device.id, device.supported_formats.front());
        auto observation = std::make_shared<EncoderObservation>();
        VideoRecorder recorder(std::make_unique<MockVideoEncoder>(observation));

        recorder.start(*source, directory.path / "device-loss.mp4");
        source->wait_for_completion();
        const auto result = recorder.finish();

        REQUIRE(result.degraded);
        REQUIRE_FALSE(result.completed);
        REQUIRE(result.project_video.has_value());
        REQUIRE(result.project_video->segments.size() == 2);
        REQUIRE(result.error.find("disconnected") != std::string::npos);
    }

    SECTION("user cancellation is never reported as a clean take") {
        TestDirectory directory;
        auto source = open_fake_source(8, 16);
        auto observation = std::make_shared<EncoderObservation>();
        VideoRecorder recorder(std::make_unique<MockVideoEncoder>(observation));

        recorder.start(*source, directory.path / "cancelled.mp4");
        source->wait_for_completion();
        const auto result = recorder.cancel();

        REQUIRE(result.degraded);
        REQUIRE_FALSE(result.completed);
        REQUIRE(result.project_video.has_value());
        REQUIRE(result.error.find("cancelled") != std::string::npos);
    }
}

TEST_CASE("video recorder reports rejected frames and removes unplayable temporary files",
          "[video][recorder]") {
    SECTION("encoder-rejected frames become explicit gaps") {
        TestDirectory directory;
        auto source = open_fake_source(5, 8);
        auto observation = std::make_shared<EncoderObservation>();
        VideoRecorder recorder(std::make_unique<MockVideoEncoder>(
            observation, 2));

        recorder.start(*source, directory.path / "rejected.mp4");
        source->wait_for_completion();
        const auto result = recorder.finish();

        REQUIRE(result.degraded);
        REQUIRE(result.project_video.has_value());
        REQUIRE(result.recording_drops == 1);
        REQUIRE(result.project_video->gaps.size() == 1);
        REQUIRE(result.project_video->gaps.front().frame_index == 2);
    }

    SECTION("unplayable output is not published and temporary files are removed") {
        TestDirectory directory;
        auto source = open_fake_source(4, 8);
        auto observation = std::make_shared<EncoderObservation>();
        VideoRecorder recorder(std::make_unique<MockVideoEncoder>(
            observation, std::nullopt, std::nullopt, 0us, false, true));

        recorder.start(*source, directory.path / "failed.mp4");
        source->wait_for_completion();
        const auto result = recorder.finish();

        REQUIRE_FALSE(result.completed);
        REQUIRE(result.degraded);
        REQUIRE(result.output_path.empty());
        REQUIRE_FALSE(std::filesystem::exists(directory.path / "failed.mp4"));
        for (const auto& entry : std::filesystem::directory_iterator(directory.path)) {
            REQUIRE(entry.path().extension() != ".mp4");
        }
    }
}

TEST_CASE("video recorder keeps the capture queue bounded in long synthetic runs",
          "[video][recorder][stress]") {
    TestDirectory directory;
    constexpr std::size_t capacity = 8;
    auto source = open_fake_source(20'000, capacity);
    auto observation = std::make_shared<EncoderObservation>();
    VideoRecorder recorder(std::make_unique<MockVideoEncoder>(
        observation, std::nullopt, std::nullopt, 100us));

    recorder.start(*source, directory.path / "bounded.mp4");
    source->wait_for_completion();
    const auto result = recorder.finish();

    REQUIRE(result.recording_queue_capacity == capacity);
    REQUIRE(result.recording_queue_high_watermark <= capacity);
    REQUIRE(result.recording_drops > 0);
    REQUIRE(result.degraded);
    REQUIRE(result.unrecorded_gap_count > 0);
}

#if defined(TRANSCRIBE_ENABLE_VIDEO) && defined(_WIN32)
TEST_CASE("Media Foundation video MP4 encoder smoke test",
          "[video][encoder-smoke]") {
    if (!encoder_smoke_enabled()) {
        SKIP("Set TRANSCRIBE_VIDEO_ENCODER_SMOKE=1 to run the real MP4 round-trip.");
    }

    TestDirectory directory;
    FakeVideoScenario scenario;
    scenario.frame_count = 8;
    scenario.frame_interval = 33ms;
    scenario.supported_formats = {{320, 240, 30, "RGB32"}};
    FakeVideoSource source(scenario, 32);
    const auto device = source.enumerate_devices().front();
    (void)source.open(device.id, device.supported_formats.front());
    VideoRecorder recorder(make_media_foundation_video_encoder());
    const auto path = directory.path / "round-trip.mp4";

    recorder.start(source, path);
    source.wait_for_completion();
    const auto result = recorder.finish();
    REQUIRE(result.completed);
    REQUIRE(result.project_video.has_value());

    MediaFoundationTestRuntime runtime;
    Microsoft::WRL::ComPtr<IMFSourceReader> reader;
    REQUIRE(SUCCEEDED(MFCreateSourceReaderFromURL(
        path.c_str(), nullptr, &reader)));
    std::uint64_t frame_count = 0;
    LONGLONG previous_timestamp = -1;
    for (;;) {
        DWORD flags{};
        LONGLONG timestamp{};
        Microsoft::WRL::ComPtr<IMFSample> sample;
        REQUIRE(SUCCEEDED(reader->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0,
            nullptr, &flags, &timestamp, &sample)));
        if (sample) {
            if (previous_timestamp >= 0) {
                REQUIRE(timestamp > previous_timestamp);
            }
            previous_timestamp = timestamp;
            ++frame_count;
        }
        if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) break;
    }
    REQUIRE(frame_count == scenario.frame_count);
    REQUIRE(result.project_video->frame_count == frame_count);
}
#endif
