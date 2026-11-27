#include "transcribe/video_capture.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {

transcribe::video::CapturedVideoFrame frame(std::uint64_t index) {
    auto storage = std::make_shared<transcribe::video::VideoFrameBuffer>();
    storage->format = {2, 2, 30, "RGB32"};
    storage->stride = 8;
    storage->bytes.resize(16, static_cast<std::byte>(index));
    transcribe::media::VideoFrameTiming timing;
    timing.frame_index = index;
    timing.presentation_time = std::chrono::milliseconds(index * 33);
    timing.arrival_time = std::chrono::milliseconds(index * 33);
    return {timing, std::move(storage), "test-camera", 0};
}

bool device_smoke_enabled() {
#ifdef _WIN32
    char* value = nullptr;
    std::size_t length = 0;
    const auto status = _dupenv_s(&value, &length, "TRANSCRIBE_VIDEO_DEVICE_SMOKE");
    const bool enabled = status == 0 && value != nullptr &&
        std::string_view(value) == "1";
    std::free(value);
    return enabled;
#else
    const auto* value = std::getenv("TRANSCRIBE_VIDEO_DEVICE_SMOKE");
    return value != nullptr && std::string_view(value) == "1";
#endif
}

} // namespace

TEST_CASE("bounded video handoff separates recording loss from preview skips",
          "[video][handoff]") {
    transcribe::video::BoundedFrameHandoff handoff(2);
    REQUIRE(handoff.publish(frame(0)));
    REQUIRE(handoff.publish(frame(1)));
    REQUIRE_FALSE(handoff.publish(frame(2)));
    REQUIRE_FALSE(handoff.publish(frame(3)));
    REQUIRE_FALSE(handoff.publish(frame(4)));

    const auto stats = handoff.stats();
    REQUIRE(stats.recording_drops == 3);
    REQUIRE(stats.last_recording_drop_frame == 4);
    REQUIRE(stats.preview_skipped == 4);
    REQUIRE(stats.analysis_skipped == 4);
    const auto recorded_first = handoff.take_recording();
    const auto recorded_second = handoff.take_recording();
    REQUIRE(recorded_first.has_value());
    REQUIRE(recorded_second.has_value());
    REQUIRE(recorded_first->timing.frame_index == 0);
    REQUIRE(recorded_second->timing.frame_index == 1);
    REQUIRE_FALSE(handoff.take_recording());
    const auto preview = handoff.take_preview_latest();
    const auto analysis = handoff.take_analysis_latest();
    REQUIRE(preview.has_value());
    REQUIRE(analysis.has_value());
    REQUIRE(preview->timing.frame_index == 4);
    REQUIRE(analysis->timing.frame_index == 4);
    REQUIRE_FALSE(handoff.take_preview_latest());
}

TEST_CASE("fake video capture negotiates formats and reports injected loss and segments",
          "[video][fake]") {
    using namespace std::chrono_literals;
    transcribe::video::FakeVideoScenario scenario;
    scenario.frame_count = 7;
    scenario.frame_interval = 10ms;
    scenario.arrival_jitter = 1ms;
    scenario.dropped_frames = {1, 5};
    scenario.disconnect_before_frames = {3};
    scenario.format_changes = {
        {4, {320, 240, 30, "RGB32"}}
    };

    transcribe::video::FakeVideoSource source(scenario, 16);
    const auto devices = source.enumerate_devices();
    REQUIRE(devices.size() == 1);
    REQUIRE(devices.front().supported_formats.size() == 2);
    const auto actual = source.open(devices.front().id, {800, 600, 24, "YUY2"});
    REQUIRE((actual == transcribe::video::VideoFormat{640, 480, 30, "NV12"}));

    std::mutex mutex;
    std::vector<transcribe::video::CapturedVideoFrame> frames;
    std::vector<transcribe::video::VideoCaptureEvent> events;
    std::atomic<bool> valid_handles{true};
    source.start(
        [&mutex, &frames, &valid_handles](auto captured) {
            if (!captured.handle) valid_handles.store(false, std::memory_order_relaxed);
            std::lock_guard lock(mutex);
            frames.push_back(std::move(captured));
        },
        [&mutex, &events](const auto& event) {
            std::lock_guard lock(mutex);
            events.push_back(event);
        });
    source.wait_for_completion();
    source.stop();

    REQUIRE_FALSE(source.running());
    REQUIRE(source.source_drops() == 2);
    REQUIRE(source.status_event_drops() == 0);
    REQUIRE(source.last_callback_error().empty());
    REQUIRE(valid_handles.load(std::memory_order_relaxed));
    REQUIRE(source.negotiated_format().subtype == "RGB32");
    {
        std::lock_guard lock(mutex);
        REQUIRE(frames.size() == 5);
        REQUIRE(events.size() == 7);
        REQUIRE(frames[0].timing.frame_index == 0);
        REQUIRE(frames[1].timing.frame_index == 2);
        REQUIRE(frames[2].timing.frame_index == 0);
        REQUIRE(frames[3].timing.frame_index == 0);
        REQUIRE(frames[3].timing.presentation_time == 0ns);
        REQUIRE((frames[3].handle->format ==
                 transcribe::video::VideoFormat{320, 240, 30, "RGB32"}));
        REQUIRE(frames[0].timing.device_timestamp.has_value());
        REQUIRE(frames[0].stream_id == "fake:camera");
        REQUIRE(frames[0].epoch == 0);
        REQUIRE(frames[2].epoch == 1);
        REQUIRE(frames[3].epoch == 2);
        const auto actual_delta =
            frames[1].timing.arrival_time - frames[0].timing.arrival_time;
        const auto nominal_delta =
            frames[1].timing.presentation_time -
            frames[0].timing.presentation_time;
        REQUIRE(actual_delta != nominal_delta);
        REQUIRE(std::count_if(events.begin(), events.end(), [](const auto& event) {
            return event.kind ==
                transcribe::video::VideoCaptureEventKind::DeviceLost;
        }) == 1);
        REQUIRE(std::count_if(events.begin(), events.end(), [](const auto& event) {
            return event.kind ==
                transcribe::video::VideoCaptureEventKind::FormatChanged;
        }) == 1);
        REQUIRE(std::count_if(events.begin(), events.end(), [](const auto& event) {
            return event.kind ==
                transcribe::video::VideoCaptureEventKind::SegmentStarted;
        }) == 3);
        REQUIRE(std::count_if(events.begin(), events.end(), [](const auto& event) {
            return event.kind ==
                transcribe::video::VideoCaptureEventKind::SourceDrop;
        }) == 2);
        REQUIRE(events.back().stream_id == "fake:camera");
    }
}

TEST_CASE("fake preview overwrites do not count as recording loss",
          "[video][fake][handoff]") {
    transcribe::video::FakeVideoScenario scenario;
    scenario.frame_count = 6;
    transcribe::video::FakeVideoSource source(scenario, 2);
    const auto device = source.enumerate_devices().front();
    (void)source.open(device.id, device.supported_formats.front());
    std::atomic<std::uint64_t> callback_frames{};
    std::mutex events_mutex;
    std::vector<transcribe::video::VideoCaptureEvent> events;
    source.start([&callback_frames](auto) {
        callback_frames.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }, [&events_mutex, &events](const auto& event) {
        std::lock_guard lock(events_mutex);
        events.push_back(event);
    });
    source.wait_for_completion();
    source.stop();

    const auto stats = source.handoff_stats();
    REQUIRE(stats.recording_drops > 0);
    REQUIRE(stats.preview_skipped == 5);
    REQUIRE(stats.analysis_skipped == 5);
    REQUIRE(callback_frames.load(std::memory_order_relaxed) +
            stats.recording_drops == 6);
    REQUIRE(source.source_drops() == 0);
    const auto preview = source.take_preview_latest();
    const auto analysis = source.take_analysis_latest();
    REQUIRE(preview.has_value());
    REQUIRE(analysis.has_value());
    REQUIRE(preview->timing.frame_index == 5);
    REQUIRE(analysis->timing.frame_index == 5);
    {
        std::lock_guard lock(events_mutex);
        const auto recording_drop = std::find_if(
            events.begin(), events.end(), [](const auto& event) {
                return event.kind ==
                    transcribe::video::VideoCaptureEventKind::RecordingDrop;
            });
        REQUIRE(recording_drop != events.end());
        REQUIRE(recording_drop->stream_id == "fake:camera");
        REQUIRE(recording_drop->epoch == 0);
    }
}

TEST_CASE("video recording callback failures are surfaced and counted as recording loss",
          "[video][handoff]") {
    transcribe::video::FakeVideoScenario scenario;
    scenario.frame_count = 3;
    transcribe::video::FakeVideoSource source(scenario, 8);
    const auto device = source.enumerate_devices().front();
    (void)source.open(device.id, device.supported_formats.front());
    std::atomic<std::uint64_t> callback_drop_events{};
    source.start(
        [](auto) { throw std::runtime_error("injected recording consumer failure"); },
        [&callback_drop_events](const auto& event) {
            if (event.kind ==
                transcribe::video::VideoCaptureEventKind::RecordingDrop) {
                callback_drop_events.fetch_add(1, std::memory_order_relaxed);
            }
        });
    source.wait_for_completion();
    source.stop();

    REQUIRE(source.handoff_stats().recording_drops == 3);
    REQUIRE(callback_drop_events.load(std::memory_order_relaxed) == 3);
    REQUIRE(source.last_callback_error() == "injected recording consumer failure");
}

#if defined(TRANSCRIBE_ENABLE_VIDEO)
TEST_CASE("Media Foundation camera smoke test is opt-in and skippable",
          "[video][hardware]") {
    if (!device_smoke_enabled()) {
        SKIP("Set TRANSCRIBE_VIDEO_DEVICE_SMOKE=1 to run the hardware smoke test.");
    }
    auto enumerator = transcribe::video::make_media_foundation_video_source();
    const auto devices = enumerator->enumerate_devices();
    if (std::none_of(devices.begin(), devices.end(), [](const auto& device) {
            return !device.supported_formats.empty();
        })) {
        SKIP("No Media Foundation camera with a supported format is available.");
    }
    for (const auto& device : devices) {
        INFO("Camera: " << device.name);
        if (device.supported_formats.empty()) {
            WARN("Camera has no supported Media Foundation format: " << device.name);
            continue;
        }
        auto source = transcribe::video::make_media_foundation_video_source();
        const auto format = source->open(device.id, device.supported_formats.front());
        INFO("Format: " << format.width << "x" << format.height << " "
             << format.frames_per_second << " fps " << format.subtype);
        std::atomic<std::uint64_t> frames{};
        std::atomic<bool> valid_frames{true};
        std::string capture_events;
        source->start([&frames, &valid_frames](auto frame) {
            if (!frame.handle || frame.handle->format.width == 0 ||
                frame.handle->format.height == 0 || frame.handle->bytes.empty()) {
                valid_frames.store(false, std::memory_order_relaxed);
            }
            frames.fetch_add(1, std::memory_order_relaxed);
        }, [&capture_events](const auto& event) {
            if (event.kind == transcribe::video::VideoCaptureEventKind::DeviceLost ||
                event.kind == transcribe::video::VideoCaptureEventKind::CaptureError) {
                if (!capture_events.empty()) capture_events += "; ";
                capture_events += event.message;
            }
        });
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::seconds(5);
        while (frames.load(std::memory_order_relaxed) == 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        source->stop();
        const auto callback_error = source->last_callback_error();
        INFO("Capture events: " << capture_events);
        INFO("Capture callback error: " << callback_error);
        CHECK(frames.load(std::memory_order_relaxed) > 0);
        CHECK(valid_frames.load(std::memory_order_relaxed));
        CHECK(callback_error.empty());
    }
}
#endif
