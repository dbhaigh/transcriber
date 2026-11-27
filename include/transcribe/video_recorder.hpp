#pragma once

#include "transcribe/project.hpp"
#include "transcribe/video_capture.hpp"

#include <atomic>
#include <array>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace transcribe::video {

struct VideoEncoderInfo {
    std::string name;
    std::string codec;
    VideoFormat output_format;
    bool hardware_accelerated{};
    bool pass_through{};
};

struct VideoEncoderOutput {
    std::uint64_t frame_count{};
    double duration_seconds{};
    VideoFormat format;
    std::string codec;
};

class VideoEncoder {
public:
    virtual ~VideoEncoder() = default;

    virtual VideoEncoderInfo begin(const std::filesystem::path& output_path,
                                   const VideoFormat& input_format) = 0;
    virtual bool write_frame(const CapturedVideoFrame& frame,
                             media::MonotonicTime output_timestamp) = 0;
    virtual VideoEncoderOutput finalize() = 0;
    virtual std::optional<VideoEncoderOutput> finalize_partial() noexcept = 0;
    virtual void abort() noexcept = 0;
};

#if defined(TRANSCRIBE_ENABLE_VIDEO)
std::unique_ptr<VideoEncoder> make_media_foundation_video_encoder();
#endif

struct VideoRecorderOptions {
    std::size_t maximum_gap_records{1'000'000};
    std::function<void(const CapturedVideoFrame&)> frame_observed;
    std::function<void(const VideoCaptureEvent&)> event_observed;
};

struct VideoRecordingResult {
    bool completed{};
    bool degraded{};
    std::string error;
    std::filesystem::path output_path;
    std::optional<ProjectVideo> project_video;
    VideoEncoderInfo encoder;
    std::uint64_t recording_drops{};
    std::uint64_t unrecorded_gap_count{};
    std::uint64_t recording_queue_high_watermark{};
    std::size_t recording_queue_capacity{};
};

class VideoRecorder {
public:
    explicit VideoRecorder(std::unique_ptr<VideoEncoder> encoder,
                           VideoRecorderOptions options = {});
    ~VideoRecorder();

    VideoRecorder(const VideoRecorder&) = delete;
    VideoRecorder& operator=(const VideoRecorder&) = delete;

    void start(VideoCaptureSource& source,
               const std::filesystem::path& final_path);
    VideoRecordingResult finish();
    VideoRecordingResult cancel();
    bool running() const noexcept;

private:
    struct SegmentSummary {
        std::string stream_id;
        std::uint64_t first_frame{};
        std::uint64_t last_frame{};
        media::MonotonicTime first_time{};
        media::MonotonicTime last_time{};
        std::optional<media::MonotonicTime> previous_time;
        std::uint64_t encoded_frame_count{};
        bool has_frame{};
    };

    static constexpr std::size_t event_capacity = 128;
    void worker_loop();
    void on_event(const VideoCaptureEvent& event) noexcept;
    void process_events();
    void process_event(const VideoCaptureEvent& event);
    bool process_frame(const CapturedVideoFrame& frame);
    void add_gap(std::uint64_t epoch, std::uint64_t frame_index,
                 ProjectVideoGapKind kind);
    void append_error(std::string message);
    void stop_source() noexcept;
    void mark_degraded(std::string message);
    std::optional<ProjectVideo> make_project_video(
        const VideoEncoderOutput& output,
        const std::filesystem::path& published_path) const;
    VideoRecordingResult finish_impl(bool cancelled);

    std::unique_ptr<VideoEncoder> encoder_;
    VideoRecorderOptions options_;
    VideoCaptureSource* source_{};
    std::filesystem::path final_path_;
    std::filesystem::path temporary_path_;
    VideoEncoderInfo encoder_info_;
    VideoRecordingResult result_;
    std::map<std::uint64_t, SegmentSummary> segments_;
    std::vector<ProjectVideoGap> gaps_;
    std::set<std::pair<std::uint64_t, std::uint64_t>> gap_keys_;
    std::uint64_t unrecorded_gap_count_{};
    std::uint64_t accepted_frames_{};
    std::uint64_t encoder_drops_{};
    std::uint64_t received_source_drops_{};
    std::uint64_t received_recording_drops_{};
    std::size_t error_message_count_{};
    bool errors_omitted_{};
    std::optional<media::MonotonicTime> last_output_time_;
    std::optional<media::MonotonicTime> current_epoch_input_origin_;
    std::optional<media::MonotonicTime> current_epoch_output_origin_;
    std::optional<std::uint64_t> current_epoch_;
    std::atomic<std::uint64_t> event_write_{};
    std::atomic<std::uint64_t> event_read_{};
    std::array<VideoCaptureEvent, event_capacity> events_;
    std::atomic<bool> event_overflow_{};
    std::atomic<bool> terminal_event_{};
    std::atomic<bool> worker_running_{};
    std::atomic<bool> degraded_{};
    std::mutex lifecycle_mutex_;
    std::mutex source_stop_mutex_;
    bool source_stopped_{};
    std::mutex state_mutex_;
    std::condition_variable state_changed_;
    bool encoder_ready_{};
    bool capture_started_{};
    bool stop_requested_{};
    bool cancelled_{};
    bool finished_{};
    std::exception_ptr encoder_start_error_;
    std::thread worker_;
};

} // namespace transcribe::video
