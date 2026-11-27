#pragma once

#include "transcribe/media_sync.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace transcribe::video {

struct VideoFormat {
    std::uint32_t width{};
    std::uint32_t height{};
    double frames_per_second{};
    std::string subtype;

    friend bool operator==(const VideoFormat&, const VideoFormat&) = default;
};

struct VideoDeviceInfo {
    std::string id;
    std::string name;
    std::vector<VideoFormat> supported_formats;
};

struct VideoFrameBuffer {
    VideoFormat format;
    std::int32_t stride{};
    std::vector<std::byte> bytes;
};

using VideoFrameHandle = std::shared_ptr<const VideoFrameBuffer>;

struct CapturedVideoFrame {
    media::VideoFrameTiming timing;
    VideoFrameHandle handle;
    std::string stream_id;
    std::uint64_t epoch{};
};

struct FrameHandoffStats {
    std::uint64_t recording_drops{};
    std::uint64_t preview_skipped{};
    std::uint64_t analysis_skipped{};
    std::uint64_t last_recording_drop_frame{};
    std::uint64_t recording_high_watermark{};
    std::size_t recording_capacity{};
};

class BoundedFrameHandoff {
public:
    explicit BoundedFrameHandoff(std::size_t recording_capacity);

    bool publish(CapturedVideoFrame frame);
    std::optional<CapturedVideoFrame> take_recording();
    std::optional<CapturedVideoFrame> take_preview_latest();
    std::optional<CapturedVideoFrame> take_analysis_latest();
    FrameHandoffStats stats() const noexcept;

private:
    bool recording_pending() const noexcept;
    void record_drop(std::uint64_t frame_index) noexcept;

    std::vector<CapturedVideoFrame> recording_frames_;
    std::atomic<std::uint64_t> recording_write_{};
    std::atomic<std::uint64_t> recording_read_{};
#if defined(__cpp_lib_atomic_shared_ptr)
    std::atomic<std::shared_ptr<const CapturedVideoFrame>> preview_latest_;
    std::atomic<std::shared_ptr<const CapturedVideoFrame>> analysis_latest_;
#else
    std::shared_ptr<const CapturedVideoFrame> preview_latest_;
    std::shared_ptr<const CapturedVideoFrame> analysis_latest_;
#endif
    std::atomic<std::uint64_t> recording_drops_{};
    std::atomic<std::uint64_t> preview_skipped_{};
    std::atomic<std::uint64_t> analysis_skipped_{};
    std::atomic<std::uint64_t> last_recording_drop_frame_{};
    std::atomic<std::uint64_t> recording_high_watermark_{};

    friend class VideoCaptureSource;
};

enum class VideoCaptureEventKind {
    SegmentStarted,
    DeviceLost,
    FormatChanged,
    SourceDrop,
    RecordingDrop,
    CaptureError
};

struct VideoCaptureEvent {
    VideoCaptureEventKind kind{VideoCaptureEventKind::CaptureError};
    std::uint64_t epoch{};
    std::uint64_t frame_index{};
    VideoFormat format;
    std::string message;
    std::string stream_id;
};

class VideoCaptureSource {
public:
    using FrameCallback = std::function<void(CapturedVideoFrame)>;
    using EventCallback = std::function<void(const VideoCaptureEvent&)>;

    explicit VideoCaptureSource(std::size_t recording_capacity);
    virtual ~VideoCaptureSource() = default;

    virtual std::vector<VideoDeviceInfo> enumerate_devices() = 0;
    virtual VideoFormat open(std::string_view device_id,
                             const VideoFormat& requested_format) = 0;
    virtual VideoFormat negotiated_format() const = 0;

    void start(FrameCallback frame_callback, EventCallback event_callback = {});
    void start_recording(EventCallback event_callback = {});
    void stop() noexcept;
    bool running() const noexcept;
    FrameHandoffStats handoff_stats() const noexcept;
    std::optional<CapturedVideoFrame> wait_take_recording(
        std::chrono::milliseconds timeout);
    std::optional<CapturedVideoFrame> take_preview_latest();
    std::optional<CapturedVideoFrame> take_analysis_latest();
    std::uint64_t status_event_drops() const noexcept;
    std::uint64_t source_drops() const noexcept;
    std::string last_callback_error() const;

protected:
    virtual void start_capture() = 0;
    virtual void stop_capture() noexcept = 0;
    void publish_frame(CapturedVideoFrame frame);
    void publish_event(VideoCaptureEvent event);
    void report_callback_error(std::string message);

private:
    bool enqueue_event(VideoCaptureEvent event) noexcept;
    void start_impl(FrameCallback frame_callback,
                    EventCallback event_callback);
    std::optional<VideoCaptureEvent> take_event() noexcept;
    bool dispatch_pending() const noexcept;
    void notify_dispatch() noexcept;
    void dispatch_loop();
    void set_callback_error(std::string message);

    static constexpr std::size_t event_capacity = 128;
    BoundedFrameHandoff handoff_;
    std::array<VideoCaptureEvent, event_capacity> events_;
    std::atomic<std::uint64_t> event_write_{};
    std::atomic<std::uint64_t> event_read_{};
    std::atomic<std::uint64_t> status_event_drops_{};
    std::atomic<std::uint64_t> source_drops_{};
    std::counting_semaphore<> recording_ready_{0};
    std::atomic<bool> direct_recording_consumer_{};
    std::atomic<bool> running_{};
    std::atomic<bool> stopping_{};
    std::atomic<bool> wake_pending_{};
    std::binary_semaphore wake_{0};
    FrameCallback frame_callback_;
    EventCallback event_callback_;
    std::thread dispatcher_;
    mutable std::mutex callback_error_mutex_;
    std::string callback_error_;
};

struct FakeFormatChange {
    std::uint64_t before_frame{};
    VideoFormat format;
};

struct FakeVideoScenario {
    std::size_t frame_count{12};
    std::chrono::nanoseconds frame_interval{33'333'333};
    std::chrono::nanoseconds arrival_jitter{};
    bool pace_realtime{};
    std::vector<std::uint64_t> dropped_frames;
    std::vector<std::uint64_t> disconnect_before_frames;
    std::vector<FakeFormatChange> format_changes;
    std::vector<VideoFormat> supported_formats{
        {320, 240, 30.0, "RGB32"},
        {640, 480, 30.0, "NV12"}
    };
};

class FakeVideoSource final : public VideoCaptureSource {
public:
    explicit FakeVideoSource(FakeVideoScenario scenario = {},
                             std::size_t recording_capacity = 64);
    ~FakeVideoSource() override;

    std::vector<VideoDeviceInfo> enumerate_devices() override;
    VideoFormat open(std::string_view device_id,
                     const VideoFormat& requested_format) override;
    VideoFormat negotiated_format() const override;
    void wait_for_completion();

protected:
    void start_capture() override;
    void stop_capture() noexcept override;

private:
    void run(std::stop_token stop_token);

    FakeVideoScenario scenario_;
    mutable std::mutex format_mutex_;
    mutable std::mutex capture_mutex_;
    std::optional<VideoFormat> negotiated_;
    std::jthread capture_;
};

std::unique_ptr<VideoCaptureSource> make_fake_video_source(
    FakeVideoScenario scenario = {}, std::size_t recording_capacity = 64);

#if defined(TRANSCRIBE_ENABLE_VIDEO)
std::unique_ptr<VideoCaptureSource> make_media_foundation_video_source(
    std::size_t recording_capacity = 64);
#endif

} // namespace transcribe::video
