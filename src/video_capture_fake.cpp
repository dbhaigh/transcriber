#include "transcribe/video_capture.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace transcribe::video {
namespace {

constexpr std::string_view fake_device_id = "fake:camera";

bool valid_format(const VideoFormat& format) {
    return format.width > 0 && format.width <= 16384 &&
        format.height > 0 && format.height <= 16384 &&
        std::isfinite(format.frames_per_second) &&
        format.frames_per_second > 0 && format.frames_per_second <= 1000 &&
        !format.subtype.empty() && format.subtype.size() <= 128;
}

long double format_distance(const VideoFormat& candidate,
                            const VideoFormat& requested) {
    long double distance = 0;
    if (requested.width != 0) {
        distance += std::abs(static_cast<long double>(candidate.width) -
                             requested.width);
    }
    if (requested.height != 0) {
        distance += std::abs(static_cast<long double>(candidate.height) -
                             requested.height);
    }
    if (requested.frames_per_second > 0) {
        distance += 10.0L * std::abs(
            candidate.frames_per_second - requested.frames_per_second);
    }
    if (!requested.subtype.empty() && candidate.subtype != requested.subtype) {
        distance += 1'000'000.0L;
    }
    return distance;
}

std::size_t fake_frame_bytes(const VideoFormat& format, std::int32_t& stride) {
    const std::uint64_t pixels =
        static_cast<std::uint64_t>(format.width) * format.height;
    std::uint64_t bytes{};
    if (format.subtype == "NV12") {
        if ((format.width % 2) != 0 || (format.height % 2) != 0) {
            throw std::invalid_argument("NV12 fake formats require even dimensions.");
        }
        stride = static_cast<std::int32_t>(format.width);
        bytes = pixels + pixels / 2;
    } else if (format.subtype == "YUY2") {
        if ((format.width % 2) != 0) {
            throw std::invalid_argument("YUY2 fake formats require an even width.");
        }
        stride = static_cast<std::int32_t>(format.width * 2);
        bytes = pixels * 2;
    } else if (format.subtype == "RGB24") {
        stride = static_cast<std::int32_t>(format.width * 3);
        bytes = pixels * 3;
    } else {
        stride = static_cast<std::int32_t>(format.width * 4);
        bytes = pixels * 4;
    }
    if (bytes > 128ULL * 1024 * 1024 ||
        bytes > std::numeric_limits<std::size_t>::max()) {
        throw std::length_error("Fake video frame exceeds the 128 MiB limit.");
    }
    return static_cast<std::size_t>(bytes);
}

} // namespace

FakeVideoSource::FakeVideoSource(FakeVideoScenario scenario,
                                 std::size_t recording_capacity)
    : VideoCaptureSource(recording_capacity), scenario_(std::move(scenario)) {
    if (scenario_.frame_count > 1'000'000 ||
        scenario_.frame_interval.count() <= 0 ||
        scenario_.frame_interval > std::chrono::seconds(1) ||
        scenario_.arrival_jitter.count() < 0 ||
        scenario_.arrival_jitter >= scenario_.frame_interval) {
        throw std::invalid_argument("Fake video scenario timing or size is invalid.");
    }
    if (scenario_.supported_formats.empty() ||
        std::any_of(scenario_.supported_formats.begin(),
                    scenario_.supported_formats.end(),
                    [](const auto& format) { return !valid_format(format); })) {
        throw std::invalid_argument("Fake video formats are invalid.");
    }
    if (std::any_of(scenario_.format_changes.begin(),
                    scenario_.format_changes.end(),
                    [this](const auto& change) {
                        return change.before_frame >= scenario_.frame_count ||
                            !valid_format(change.format);
                    })) {
        throw std::invalid_argument("Fake video format-change scenario is invalid.");
    }
    const auto bad_frame = [this](std::uint64_t frame) {
        return frame >= scenario_.frame_count;
    };
    if (std::any_of(scenario_.dropped_frames.begin(),
                    scenario_.dropped_frames.end(), bad_frame) ||
        std::any_of(scenario_.disconnect_before_frames.begin(),
                    scenario_.disconnect_before_frames.end(), bad_frame)) {
        throw std::invalid_argument("Fake video event references an out-of-range frame.");
    }
}

FakeVideoSource::~FakeVideoSource() {
    stop();
}

std::vector<VideoDeviceInfo> FakeVideoSource::enumerate_devices() {
    return {{std::string(fake_device_id), "Deterministic fake camera",
             scenario_.supported_formats}};
}

VideoFormat FakeVideoSource::open(std::string_view device_id,
                                  const VideoFormat& requested_format) {
    if (running()) {
        throw std::logic_error("Stop video capture before opening a device.");
    }
    if (device_id != fake_device_id) {
        throw std::invalid_argument("The requested fake video device does not exist.");
    }
    if (requested_format.width > 16384 || requested_format.height > 16384 ||
        !std::isfinite(requested_format.frames_per_second) ||
        requested_format.frames_per_second < 0 ||
        requested_format.frames_per_second > 1000 ||
        requested_format.subtype.size() > 128) {
        throw std::invalid_argument("Requested fake video format is invalid.");
    }
    const auto selected = std::min_element(
        scenario_.supported_formats.begin(), scenario_.supported_formats.end(),
        [&requested_format](const auto& first, const auto& second) {
            return format_distance(first, requested_format) <
                format_distance(second, requested_format);
        });
    std::lock_guard lock(format_mutex_);
    negotiated_ = *selected;
    std::int32_t ignored_stride{};
    (void)fake_frame_bytes(*negotiated_, ignored_stride);
    return *negotiated_;
}

VideoFormat FakeVideoSource::negotiated_format() const {
    std::lock_guard lock(format_mutex_);
    if (!negotiated_) {
        throw std::logic_error("Open a fake video device before querying its format.");
    }
    return *negotiated_;
}

void FakeVideoSource::wait_for_completion() {
    std::lock_guard lock(capture_mutex_);
    if (capture_.joinable()) capture_.join();
}

void FakeVideoSource::start_capture() {
    (void)negotiated_format();
    capture_ = std::jthread([this](std::stop_token token) { run(token); });
}

void FakeVideoSource::stop_capture() noexcept {
    std::lock_guard lock(capture_mutex_);
    if (!capture_.joinable()) return;
    capture_.request_stop();
    capture_.join();
}

void FakeVideoSource::run(std::stop_token stop_token) {
    const auto arrival_origin = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    auto format = negotiated_format();
    std::uint64_t epoch = 0;
    std::uint64_t segment_frame = 0;
    publish_event({VideoCaptureEventKind::SegmentStarted, epoch, segment_frame,
                   format, "Fake camera segment started.",
                   std::string(fake_device_id)});
    for (std::uint64_t sequence = 0;
         sequence < scenario_.frame_count && !stop_token.stop_requested();
         ++sequence) {
        const auto disconnected = std::find(
            scenario_.disconnect_before_frames.begin(),
            scenario_.disconnect_before_frames.end(), sequence) !=
                scenario_.disconnect_before_frames.end();
        if (disconnected) {
            publish_event({VideoCaptureEventKind::DeviceLost, epoch, segment_frame,
                           format, "Injected fake camera disconnect.",
                           std::string(fake_device_id)});
            ++epoch;
            segment_frame = 0;
            publish_event({VideoCaptureEventKind::SegmentStarted, epoch,
                           segment_frame, format,
                           "Fake camera reconnected in a new segment.",
                           std::string(fake_device_id)});
        }
        const auto format_change = std::find_if(
            scenario_.format_changes.begin(), scenario_.format_changes.end(),
            [sequence](const auto& change) {
                return change.before_frame == sequence;
            });
        if (format_change != scenario_.format_changes.end()) {
            format = format_change->format;
            {
                std::lock_guard lock(format_mutex_);
                negotiated_ = format;
            }
            ++epoch;
            segment_frame = 0;
            publish_event({VideoCaptureEventKind::FormatChanged, epoch,
                           segment_frame, format,
                           "Injected fake camera format change.",
                           std::string(fake_device_id)});
            publish_event({VideoCaptureEventKind::SegmentStarted, epoch,
                           segment_frame, format,
                           "Fake camera format change started a new segment.",
                           std::string(fake_device_id)});
        }

        const auto presentation =
            scenario_.frame_interval * static_cast<std::int64_t>(segment_frame);
        const auto arrival_elapsed = scenario_.pace_realtime
            ? scenario_.frame_interval * static_cast<std::int64_t>(sequence)
            : presentation;
        if (scenario_.pace_realtime) {
            const auto deadline = std::chrono::steady_clock::time_point(
                arrival_origin + arrival_elapsed);
            std::this_thread::sleep_until(deadline);
            if (stop_token.stop_requested()) break;
        }
        auto jitter = std::chrono::nanoseconds::zero();
        if (scenario_.arrival_jitter.count() != 0) {
            const auto phase = sequence % 3;
            if (phase == 1) jitter = scenario_.arrival_jitter;
            if (phase == 2) jitter = -scenario_.arrival_jitter;
        }
        const auto arrival = arrival_origin + arrival_elapsed + jitter;
        const auto dropped = std::find(
            scenario_.dropped_frames.begin(), scenario_.dropped_frames.end(),
            sequence) != scenario_.dropped_frames.end();
        if (dropped) {
            publish_event({VideoCaptureEventKind::SourceDrop, epoch, segment_frame,
                           format, "Injected fake source frame drop.",
                           std::string(fake_device_id)});
            ++segment_frame;
            continue;
        }

        auto buffer = std::make_shared<VideoFrameBuffer>();
        buffer->format = format;
        const auto byte_count = fake_frame_bytes(format, buffer->stride);
        buffer->bytes.resize(byte_count, static_cast<std::byte>(sequence & 0xff));
        media::VideoFrameTiming timing;
        timing.frame_index = segment_frame;
        timing.presentation_time = presentation;
        timing.device_timestamp = presentation;
        timing.arrival_time = arrival;
        publish_frame({timing, std::move(buffer), std::string(fake_device_id),
                       epoch});
        ++segment_frame;
    }
}

std::unique_ptr<VideoCaptureSource> make_fake_video_source(
    FakeVideoScenario scenario, std::size_t recording_capacity) {
    return std::make_unique<FakeVideoSource>(
        std::move(scenario), recording_capacity);
}

} // namespace transcribe::video
