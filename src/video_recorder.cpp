#include "transcribe/video_recorder.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <limits>
#include <iterator>
#include <stdexcept>
#include <system_error>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace transcribe::video {
namespace {

std::string path_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

std::filesystem::path temporary_path_for(const std::filesystem::path& final_path) {
    static std::atomic<std::uint64_t> sequence{};
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        const auto suffix = std::to_string(ticks) + "-" +
            std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
        auto candidate = final_path.parent_path() /
            (final_path.stem().native() + std::filesystem::path(
                ".partial-" + suffix + ".mp4").native());
        std::error_code error;
        const auto status = std::filesystem::symlink_status(candidate, error);
        if (error == std::errc::no_such_file_or_directory ||
            (!error && !std::filesystem::exists(status))) {
            return candidate;
        }
    }
    throw std::runtime_error("Could not reserve a unique temporary video path.");
}

void remove_temporary_file(const std::filesystem::path& path,
                           std::string& error_message) noexcept {
    std::error_code error;
    std::filesystem::remove(path, error);
    if (error) {
        if (!error_message.empty()) error_message += "; ";
        error_message += "Could not remove temporary video file: " + error.message();
    }
}

void flush_file_to_disk(const std::filesystem::path& path) {
#ifdef _WIN32
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throw std::system_error(static_cast<int>(GetLastError()),
                                std::system_category(),
                                "Could not open completed video for flushing");
    }
    const bool flushed = FlushFileBuffers(file) != 0;
    const auto error = GetLastError();
    CloseHandle(file);
    if (!flushed) {
        throw std::system_error(static_cast<int>(error), std::system_category(),
                                "Could not flush completed video");
    }
#else
    const int file = ::open(path.c_str(), O_RDONLY);
    if (file < 0) {
        throw std::system_error(errno, std::generic_category(),
                                "Could not open completed video");
    }
    const int flushed = ::fsync(file);
    const int error = errno;
    ::close(file);
    if (flushed != 0) {
        throw std::system_error(error, std::generic_category(),
                                "Could not flush completed video");
    }
#endif
}

std::string publish_immutable_file(const std::filesystem::path& temporary,
                                  const std::filesystem::path& final_path) {
#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(), final_path.c_str(),
                     MOVEFILE_WRITE_THROUGH)) {
        throw std::system_error(static_cast<int>(GetLastError()),
                                std::system_category(),
                                "Could not atomically publish recorded video");
    }
    return {};
#else
    std::filesystem::create_hard_link(temporary, final_path);
    std::error_code error;
    std::filesystem::remove(temporary, error);
    return error ? error.message() : std::string{};
#endif
}

std::string utf8_lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
    return value;
}

constexpr auto timestamp_resolution = std::chrono::nanoseconds(100);

} // namespace

VideoRecorder::VideoRecorder(std::unique_ptr<VideoEncoder> encoder,
                             VideoRecorderOptions options)
    : encoder_(std::move(encoder)), options_(options) {
    if (!encoder_) {
        throw std::invalid_argument("Video recording requires an encoder.");
    }
    if (options_.maximum_gap_records > 1'000'000) {
        throw std::invalid_argument(
            "Video gap metadata capacity cannot exceed one million records.");
    }
}

VideoRecorder::~VideoRecorder() {
    if (worker_.joinable()) (void)cancel();
}

void VideoRecorder::start(VideoCaptureSource& source,
                          const std::filesystem::path& final_path) {
    std::lock_guard lifecycle_lock(lifecycle_mutex_);
    if (worker_.joinable() || finished_ || source_ != nullptr) {
        throw std::logic_error("A video recorder instance can record only one take.");
    }
    const auto format = source.negotiated_format();
    if (format.width == 0 || format.height == 0 ||
        !std::isfinite(format.frames_per_second) ||
        format.frames_per_second <= 0 ||
        format.frames_per_second > 1000 ||
        format.subtype.empty()) {
        throw std::invalid_argument("The negotiated camera format is invalid.");
    }
    if (final_path.empty() || utf8_lower(path_utf8(final_path.extension())) != ".mp4") {
        throw std::invalid_argument("Video recordings must use an .mp4 output path.");
    }
    final_path_ = std::filesystem::absolute(final_path).lexically_normal();
    const auto directory = final_path_.parent_path();
    std::error_code error;
    if (!std::filesystem::is_directory(directory, error) || error) {
        throw std::invalid_argument("The video output directory does not exist.");
    }
    const auto target_status = std::filesystem::symlink_status(final_path_, error);
    if (!error && std::filesystem::exists(target_status)) {
        throw std::invalid_argument(
            "Video output names are immutable; the requested path already exists.");
    }
    if (error && error != std::errc::no_such_file_or_directory) {
        throw std::filesystem::filesystem_error(
            "Could not inspect requested video output.", final_path_, error);
    }
    temporary_path_ = temporary_path_for(final_path_);
    source_ = &source;
    source_stopped_ = false;
    encoder_ready_ = false;
    capture_started_ = false;
    stop_requested_ = false;
    cancelled_ = false;
    encoder_start_error_ = nullptr;
    result_ = {};
    degraded_.store(false, std::memory_order_release);
    event_overflow_.store(false, std::memory_order_release);
    terminal_event_.store(false, std::memory_order_release);

    worker_ = std::thread([this, format] {
        try {
            encoder_info_ = encoder_->begin(temporary_path_, format);
            if (encoder_info_.name.empty() || encoder_info_.codec.empty() ||
                encoder_info_.output_format.width == 0 ||
                encoder_info_.output_format.height == 0 ||
                !std::isfinite(encoder_info_.output_format.frames_per_second) ||
                encoder_info_.output_format.frames_per_second <= 0) {
                throw std::runtime_error(
                    "The encoder returned incomplete negotiated output metadata.");
            }
        } catch (...) {
            encoder_start_error_ = std::current_exception();
            encoder_->abort();
        }
        {
            std::lock_guard lock(state_mutex_);
            encoder_ready_ = true;
        }
        state_changed_.notify_all();
        if (encoder_start_error_) {
            std::string cleanup_error;
            remove_temporary_file(temporary_path_, cleanup_error);
            return;
        }
        {
            std::unique_lock lock(state_mutex_);
            state_changed_.wait(lock, [this] {
                return capture_started_ || stop_requested_;
            });
            if (!capture_started_) {
                encoder_->abort();
                std::string cleanup_error;
                remove_temporary_file(temporary_path_, cleanup_error);
                return;
            }
        }
        worker_running_.store(true, std::memory_order_release);
        worker_loop();
        worker_running_.store(false, std::memory_order_release);
    });

    {
        std::unique_lock state_lock(state_mutex_);
        state_changed_.wait(state_lock, [this] { return encoder_ready_; });
    }
    if (encoder_start_error_) {
        worker_.join();
        source_ = nullptr;
        std::rethrow_exception(encoder_start_error_);
    }
    result_.encoder = encoder_info_;

    try {
        source.start_recording([this](const VideoCaptureEvent& event) {
            on_event(event);
        });
    } catch (...) {
        stop_source();
        {
            std::lock_guard lock(state_mutex_);
            stop_requested_ = true;
        }
        state_changed_.notify_all();
        if (worker_.joinable()) worker_.join();
        source_ = nullptr;
        std::string cleanup_error;
        remove_temporary_file(temporary_path_, cleanup_error);
        throw;
    }
    {
        std::lock_guard lock(state_mutex_);
        capture_started_ = true;
    }
    state_changed_.notify_all();
}

VideoRecordingResult VideoRecorder::finish() {
    return finish_impl(false);
}

VideoRecordingResult VideoRecorder::cancel() {
    return finish_impl(true);
}

bool VideoRecorder::running() const noexcept {
    return worker_running_.load(std::memory_order_acquire);
}

void VideoRecorder::on_event(const VideoCaptureEvent& event) noexcept {
    try {
        if (event.kind == VideoCaptureEventKind::CaptureError) {
            terminal_event_.store(true, std::memory_order_release);
        }
        const auto write = event_write_.load(std::memory_order_relaxed);
        const auto read = event_read_.load(std::memory_order_acquire);
        if (write - read >= event_capacity) {
            event_overflow_.store(true, std::memory_order_release);
            degraded_.store(true, std::memory_order_release);
            return;
        }
        events_[static_cast<std::size_t>(write % event_capacity)] = event;
        event_write_.store(write + 1, std::memory_order_release);
    } catch (...) {
        event_overflow_.store(true, std::memory_order_release);
        degraded_.store(true, std::memory_order_release);
    }
}

void VideoRecorder::process_events() {
    for (;;) {
        const auto read = event_read_.load(std::memory_order_relaxed);
        const auto write = event_write_.load(std::memory_order_acquire);
        if (read == write) break;
        auto event = std::move(events_[static_cast<std::size_t>(read % event_capacity)]);
        event_read_.store(read + 1, std::memory_order_release);
        process_event(event);
    }
    if (event_overflow_.exchange(false, std::memory_order_acq_rel)) {
        ++unrecorded_gap_count_;
        mark_degraded("Capture status-event queue overflowed; some drop details are unavailable.");
    }
}

void VideoRecorder::process_event(const VideoCaptureEvent& event) {
    if (options_.event_observed) {
        try {
            options_.event_observed(event);
        } catch (const std::exception& error) {
            mark_degraded(std::string("Video event observer failed: ") +
                          error.what());
        } catch (...) {
            mark_degraded(
                "Video event observer failed with a non-standard exception.");
        }
    }
    switch (event.kind) {
    case VideoCaptureEventKind::SourceDrop:
        ++received_source_drops_;
        add_gap(event.epoch, event.frame_index, ProjectVideoGapKind::DroppedFrame);
        mark_degraded("The camera reported one or more dropped frames.");
        break;
    case VideoCaptureEventKind::RecordingDrop:
        ++received_recording_drops_;
        add_gap(event.epoch, event.frame_index, ProjectVideoGapKind::DroppedFrame);
        mark_degraded("The capture recording handoff dropped a frame.");
        break;
    case VideoCaptureEventKind::DeviceLost:
        mark_degraded("The camera was disconnected; recording will continue if it reconnects.");
        break;
    case VideoCaptureEventKind::CaptureError:
        mark_degraded(event.message.empty()
            ? "The camera reported a capture error."
            : "Camera capture failed: " + event.message);
        terminal_event_.store(true, std::memory_order_release);
        break;
    case VideoCaptureEventKind::SegmentStarted:
    case VideoCaptureEventKind::FormatChanged:
        break;
    }
}

bool VideoRecorder::process_frame(const CapturedVideoFrame& frame) {
    if (!frame.handle || frame.stream_id.empty() ||
        frame.timing.presentation_time.count() < 0) {
        ++encoder_drops_;
        add_gap(frame.epoch, frame.timing.frame_index,
                ProjectVideoGapKind::Discontinuity);
        mark_degraded("A captured frame had invalid timing or buffer data.");
        return false;
    }
    auto segment_it = segments_.find(frame.epoch);
    const bool inserted = segment_it == segments_.end();
    if (inserted && segments_.size() >= 4096) {
        ++encoder_drops_;
        mark_degraded("The video segment metadata limit was reached.");
        return false;
    }
    if (inserted) segment_it = segments_.try_emplace(frame.epoch).first;
    auto& segment = segment_it->second;
    if (inserted) {
        segment.stream_id = frame.stream_id;
        segment.first_frame = frame.timing.frame_index;
        segment.last_frame = frame.timing.frame_index;
        segment.first_time = frame.timing.presentation_time;
        segment.last_time = frame.timing.presentation_time;
        segment.has_frame = true;
    } else {
        if (segment.stream_id != frame.stream_id) {
            ++encoder_drops_;
            mark_degraded("A capture epoch was reused by a different video stream.");
            return false;
        }
        if (frame.timing.frame_index > segment.last_frame) {
            const auto first_missing = segment.last_frame + 1;
            const auto missing_count =
                frame.timing.frame_index - first_missing;
            auto known_gap = gap_keys_.lower_bound(
                {frame.epoch, first_missing});
            const auto range_end = gap_keys_.lower_bound(
                {frame.epoch, frame.timing.frame_index});
            const auto already_recorded = static_cast<std::uint64_t>(
                std::distance(known_gap, range_end));
            const auto new_missing_count = missing_count - already_recorded;
            const auto remaining_capacity =
                options_.maximum_gap_records - gaps_.size();
            const auto records_to_add = std::min<std::uint64_t>(
                new_missing_count, remaining_capacity);
            auto missing = first_missing;
            std::uint64_t added = 0;
            while (missing < frame.timing.frame_index &&
                   added < records_to_add) {
                if (known_gap != range_end && known_gap->second == missing) {
                    ++known_gap;
                } else {
                    add_gap(frame.epoch, missing,
                            ProjectVideoGapKind::DroppedFrame);
                    ++added;
                }
                ++missing;
            }
            if (new_missing_count > records_to_add) {
                unrecorded_gap_count_ += new_missing_count - records_to_add;
                mark_degraded("Frame-index gaps exceeded the video metadata capacity.");
            }
        } else if (frame.timing.frame_index < segment.last_frame) {
            ++encoder_drops_;
            add_gap(frame.epoch, frame.timing.frame_index,
                    ProjectVideoGapKind::Discontinuity);
            mark_degraded("Frame indexes moved backwards inside a capture segment.");
            return false;
        }
        segment.first_frame = std::min(segment.first_frame,
                                       frame.timing.frame_index);
        segment.last_frame = std::max(segment.last_frame,
                                      frame.timing.frame_index);
        segment.first_time = std::min(segment.first_time,
                                      frame.timing.presentation_time);
        segment.last_time = std::max(segment.last_time,
                                     frame.timing.presentation_time);
    }
    if (frame.timing.dropped || frame.timing.discontinuity) {
        ++encoder_drops_;
        add_gap(frame.epoch, frame.timing.frame_index,
                frame.timing.discontinuity
                    ? ProjectVideoGapKind::Discontinuity
                    : ProjectVideoGapKind::DroppedFrame);
        mark_degraded("Capture timing marked a frame as dropped or discontinuous.");
        return false;
    }
    if (segment.previous_time &&
        frame.timing.presentation_time <= *segment.previous_time) {
        ++encoder_drops_;
        add_gap(frame.epoch, frame.timing.frame_index,
                ProjectVideoGapKind::Discontinuity);
        mark_degraded("Non-monotonic presentation time was excluded from the MP4.");
        return false;
    }
    segment.previous_time = frame.timing.presentation_time;

    if (current_epoch_ != frame.epoch ||
        !current_epoch_input_origin_ || !current_epoch_output_origin_) {
        if (last_output_time_ &&
            last_output_time_->count() >
                std::numeric_limits<std::int64_t>::max() -
                    timestamp_resolution.count()) {
            ++encoder_drops_;
            add_gap(frame.epoch, frame.timing.frame_index,
                    ProjectVideoGapKind::Discontinuity);
            mark_degraded("Presentation timestamp exceeded the MP4 time range.");
            return false;
        }
        current_epoch_ = frame.epoch;
        current_epoch_input_origin_ = frame.timing.presentation_time;
        current_epoch_output_origin_ = last_output_time_
            ? *last_output_time_ + timestamp_resolution
            : media::MonotonicTime::zero();
    }
    if (frame.timing.presentation_time < *current_epoch_input_origin_) {
        ++encoder_drops_;
        add_gap(frame.epoch, frame.timing.frame_index,
                ProjectVideoGapKind::Discontinuity);
        mark_degraded("Presentation time moved backwards at an epoch boundary.");
        return false;
    }
    const auto delta = frame.timing.presentation_time -
        *current_epoch_input_origin_;
    if (delta.count() > std::numeric_limits<std::int64_t>::max() -
                            current_epoch_output_origin_->count()) {
        ++encoder_drops_;
        add_gap(frame.epoch, frame.timing.frame_index,
                ProjectVideoGapKind::Discontinuity);
        mark_degraded("Presentation timestamp exceeded the MP4 time range.");
        return false;
    }
    const auto output_timestamp = *current_epoch_output_origin_ + delta;
    if (last_output_time_ && output_timestamp <= *last_output_time_) {
        ++encoder_drops_;
        add_gap(frame.epoch, frame.timing.frame_index,
                ProjectVideoGapKind::Discontinuity);
        mark_degraded("The encoded presentation timeline was not monotonic.");
        return false;
    }
    if (!encoder_->write_frame(frame, output_timestamp)) {
        ++encoder_drops_;
        add_gap(frame.epoch, frame.timing.frame_index,
                ProjectVideoGapKind::DroppedFrame);
        mark_degraded("The encoder rejected a captured frame.");
        return false;
    }
    last_output_time_ = output_timestamp;
    ++accepted_frames_;
    ++segment.encoded_frame_count;
    return true;
}

void VideoRecorder::add_gap(std::uint64_t epoch, std::uint64_t frame_index,
                            ProjectVideoGapKind kind) {
    const auto key = std::make_pair(epoch, frame_index);
    if (gap_keys_.contains(key)) return;
    if (gaps_.size() >= options_.maximum_gap_records) {
        ++unrecorded_gap_count_;
        mark_degraded("The video gap metadata limit was reached; additional losses are counted but not indexed.");
        return;
    }
    gap_keys_.insert(key);
    gaps_.push_back({epoch, frame_index, kind});
}

void VideoRecorder::append_error(std::string message) {
    if (message.empty()) return;
    constexpr std::size_t maximum_error_messages = 16;
    constexpr std::size_t maximum_error_length = 1024;
    if (message.size() > maximum_error_length) {
        message.resize(maximum_error_length);
    }
    if (error_message_count_ >= maximum_error_messages) {
        if (!errors_omitted_) {
            result_.error += "; additional recording errors omitted";
            errors_omitted_ = true;
        }
        return;
    }
    if (!result_.error.empty()) result_.error += "; ";
    result_.error += std::move(message);
    ++error_message_count_;
}

void VideoRecorder::stop_source() noexcept {
    std::lock_guard lock(source_stop_mutex_);
    if (source_ && !source_stopped_) {
        source_->stop();
        source_stopped_ = true;
    }
}

void VideoRecorder::mark_degraded(std::string message) {
    degraded_.store(true, std::memory_order_release);
    append_error(std::move(message));
}

void VideoRecorder::worker_loop() {
    bool fatal_encoder_error = false;
    try {
        for (;;) {
            process_events();
            if (terminal_event_.exchange(false, std::memory_order_acq_rel)) {
                stop_source();
                std::lock_guard lock(state_mutex_);
                stop_requested_ = true;
            }

            bool stop_requested = false;
            {
                std::lock_guard lock(state_mutex_);
                stop_requested = stop_requested_;
            }
            auto frame = source_->wait_take_recording(
                stop_requested ? std::chrono::milliseconds::zero()
                               : std::chrono::milliseconds(20));
            if (frame) {
                if (fatal_encoder_error) {
                    ++encoder_drops_;
                    add_gap(frame->epoch, frame->timing.frame_index,
                            ProjectVideoGapKind::DroppedFrame);
                } else {
                    try {
                    if (options_.frame_observed) {
                        try {
                            options_.frame_observed(*frame);
                        } catch (const std::exception& error) {
                            mark_degraded(
                                std::string("Video timing observer failed: ") +
                                error.what());
                        } catch (...) {
                            mark_degraded(
                                "Video timing observer failed with a non-standard exception.");
                        }
                    }
                    (void)process_frame(*frame);
                    } catch (const std::exception& error) {
                        fatal_encoder_error = true;
                        ++encoder_drops_;
                        add_gap(frame->epoch, frame->timing.frame_index,
                                ProjectVideoGapKind::DroppedFrame);
                        mark_degraded(std::string("Video encoder failed: ") +
                                      error.what());
                        stop_source();
                        std::lock_guard lock(state_mutex_);
                        stop_requested_ = true;
                    } catch (...) {
                        fatal_encoder_error = true;
                        ++encoder_drops_;
                        add_gap(frame->epoch, frame->timing.frame_index,
                                ProjectVideoGapKind::DroppedFrame);
                        mark_degraded("Video encoder failed with a non-standard exception.");
                        stop_source();
                        std::lock_guard lock(state_mutex_);
                        stop_requested_ = true;
                    }
                }
                continue;
            }
            if (stop_requested) break;
        }
    } catch (const std::exception& error) {
        fatal_encoder_error = true;
        mark_degraded(std::string("Video recorder worker failed: ") + error.what());
        stop_source();
        {
            std::lock_guard lock(state_mutex_);
            stop_requested_ = true;
        }
    } catch (...) {
        fatal_encoder_error = true;
        mark_degraded("Video recorder worker failed with a non-standard exception.");
        stop_source();
        {
            std::lock_guard lock(state_mutex_);
            stop_requested_ = true;
        }
    }

    if (fatal_encoder_error) {
        while (auto frame = source_->wait_take_recording(
                   std::chrono::milliseconds::zero())) {
            ++encoder_drops_;
            add_gap(frame->epoch, frame->timing.frame_index,
                    ProjectVideoGapKind::DroppedFrame);
        }
    }

    process_events();
    const auto source_stats = source_->handoff_stats();
    result_.recording_queue_high_watermark =
        source_stats.recording_high_watermark;
    result_.recording_queue_capacity = source_stats.recording_capacity;
    result_.recording_drops = source_stats.recording_drops +
        source_->source_drops() + encoder_drops_;
    if (source_stats.recording_drops > received_recording_drops_) {
        unrecorded_gap_count_ +=
            source_stats.recording_drops - received_recording_drops_;
        mark_degraded("One or more capture-handoff drops lacked a delivered status event.");
    }
    if (source_->source_drops() > received_source_drops_) {
        unrecorded_gap_count_ += source_->source_drops() - received_source_drops_;
        mark_degraded("One or more camera drop events were not delivered to the recorder.");
    }
    if (source_->status_event_drops() != 0) {
        unrecorded_gap_count_ += source_->status_event_drops();
        mark_degraded("The capture status queue dropped events; loss details are incomplete.");
    }
    if (!source_->last_callback_error().empty()) {
        mark_degraded("Capture callback failed: " + source_->last_callback_error());
    }
    for (const auto& gap : gaps_) {
        const auto segment = segments_.find(gap.epoch);
        if (segment == segments_.end() ||
            segment->second.encoded_frame_count == 0) {
            ++unrecorded_gap_count_;
            mark_degraded(
                "A dropped frame belonged to a segment with no encoded frame.");
        }
    }
    result_.unrecorded_gap_count = unrecorded_gap_count_;

    std::optional<VideoEncoderOutput> output;
    try {
        output = encoder_->finalize();
    } catch (const std::exception& error) {
        mark_degraded(std::string("Could not finalize the video encoder: ") +
                      error.what());
        output = encoder_->finalize_partial();
    } catch (...) {
        mark_degraded("Could not finalize the video encoder after a non-standard exception.");
        output = encoder_->finalize_partial();
    }
    if (!output) {
        mark_degraded("The encoder could not finalize a playable video file.");
    } else {
        if (output->frame_count != accepted_frames_) {
            const auto difference = output->frame_count > accepted_frames_
                ? output->frame_count - accepted_frames_
                : accepted_frames_ - output->frame_count;
            unrecorded_gap_count_ += difference;
            if (output->frame_count < accepted_frames_) {
                encoder_drops_ += difference;
                result_.recording_drops += difference;
            }
            mark_degraded("The finalized MP4 frame count differs from accepted encoder writes.");
        }
        if (output->frame_count == 0 ||
            !std::isfinite(output->duration_seconds) ||
            output->duration_seconds <= 0 ||
            output->duration_seconds > 604800 ||
            output->format.width == 0 || output->format.height == 0 ||
            output->format.width > 32768 || output->format.height > 32768 ||
            !std::isfinite(output->format.frames_per_second) ||
            output->format.frames_per_second <= 0 ||
            output->format.frames_per_second > 1000 ||
            output->codec.empty() || output->codec.size() > 128) {
            mark_degraded("The finalized video did not contain valid output metadata.");
            output.reset();
        }
    }

    std::error_code file_error;
    const auto file_size = std::filesystem::file_size(temporary_path_, file_error);
    if (!output || file_error || file_size == 0) {
        if (file_error) {
            mark_degraded("Could not inspect finalized video: " + file_error.message());
        }
        if (file_size == 0 && !file_error) {
            mark_degraded("The encoder produced an empty video file.");
        }
        std::string cleanup_error;
        remove_temporary_file(temporary_path_, cleanup_error);
        if (!cleanup_error.empty()) mark_degraded(std::move(cleanup_error));
        encoder_->abort();
        result_.completed = false;
        result_.degraded = true;
        result_.unrecorded_gap_count = unrecorded_gap_count_;
        return;
    }

    try {
        flush_file_to_disk(temporary_path_);
    } catch (const std::exception& error) {
        mark_degraded(std::string("Could not durably flush video before publishing: ") +
                      error.what());
    }
    try {
        const auto temporary_cleanup_error =
            publish_immutable_file(temporary_path_, final_path_);
        result_.output_path = final_path_;
        if (!temporary_cleanup_error.empty()) {
            mark_degraded("Video was published, but its temporary link could not be removed: " +
                          temporary_cleanup_error);
        }
        result_.project_video = make_project_video(*output, final_path_);
        if (!result_.project_video) {
            mark_degraded("The finalized recording could not be represented as project video metadata.");
        }
    } catch (const std::exception& error) {
        mark_degraded(std::string("Could not publish recorded video: ") + error.what());
        std::string cleanup_error;
        remove_temporary_file(temporary_path_, cleanup_error);
        if (!cleanup_error.empty()) mark_degraded(std::move(cleanup_error));
    }

    {
        std::lock_guard lock(state_mutex_);
        if (cancelled_) mark_degraded("Recording was cancelled.");
    }
    result_.completed = !degraded_.load(std::memory_order_acquire) &&
        result_.project_video.has_value() && !result_.output_path.empty();
    result_.degraded = degraded_.load(std::memory_order_acquire);
    result_.unrecorded_gap_count = unrecorded_gap_count_;
}

std::optional<ProjectVideo> VideoRecorder::make_project_video(
    const VideoEncoderOutput& output,
    const std::filesystem::path& published_path) const {
    ProjectVideo video;
    video.id = path_utf8(published_path.stem());
    if (video.id.empty()) return std::nullopt;
    if (video.id.size() > 200) video.id.resize(200);
    std::uint64_t identity_hash = 14695981039346656037ULL;
    for (const auto byte : path_utf8(published_path)) {
        identity_hash ^= static_cast<unsigned char>(byte);
        identity_hash *= 1099511628211ULL;
    }
    video.id += "-" + std::to_string(identity_hash);
    video.container = "mp4";
    video.codec = output.codec;
    video.width = output.format.width;
    video.height = output.format.height;
    video.nominal_fps = output.format.frames_per_second;
    video.frame_count = output.frame_count;
    video.duration_seconds = output.duration_seconds;
    video = identify_project_video(published_path, std::move(video));

    for (const auto& [epoch, summary] : segments_) {
        if (!summary.has_frame || summary.encoded_frame_count == 0) continue;
        auto first_frame = summary.first_frame;
        auto last_frame = summary.last_frame;
        for (const auto& gap : gaps_) {
            if (gap.epoch == epoch) {
                first_frame = std::min(first_frame, gap.frame_index);
                last_frame = std::max(last_frame, gap.frame_index);
            }
        }
        if (last_frame < first_frame ||
            last_frame - first_frame ==
                std::numeric_limits<std::uint64_t>::max()) {
            return std::nullopt;
        }
        ProjectVideoSegment segment;
        segment.stream_id = summary.stream_id;
        segment.epoch = epoch;
        segment.first_frame = first_frame;
        segment.frame_count = last_frame - first_frame + 1;
        segment.first_presentation_time = summary.first_time;
        segment.last_presentation_time = summary.last_time;
        segment.clock_mapping.stream_id = summary.stream_id;
        segment.clock_mapping.epoch = epoch;
        segment.clock_mapping.stream_origin = summary.first_time;
        segment.clock_mapping.valid_stream_start = summary.first_time;
        segment.clock_mapping.valid_stream_end = summary.last_time;
        video.segments.push_back(std::move(segment));
    }
    if (video.segments.empty()) return std::nullopt;
    for (const auto& gap : gaps_) {
        const auto segment = std::find_if(
            video.segments.begin(), video.segments.end(),
            [&gap](const auto& item) { return item.epoch == gap.epoch; });
        if (segment != video.segments.end()) video.gaps.push_back(gap);
    }
    if (video.gaps.size() > 1'000'000) return std::nullopt;
    return video;
}

VideoRecordingResult VideoRecorder::finish_impl(bool cancelled) {
    std::lock_guard lifecycle_lock(lifecycle_mutex_);
    if (finished_) return result_;
    if (!worker_.joinable() || source_ == nullptr) {
        throw std::logic_error("Cannot finish a video recording that has not started.");
    }
    if (cancelled) {
        std::lock_guard lock(state_mutex_);
        cancelled_ = true;
    }
    stop_source();
    {
        std::lock_guard lock(state_mutex_);
        stop_requested_ = true;
    }
    state_changed_.notify_all();
    worker_.join();
    finished_ = true;
    source_ = nullptr;
    return result_;
}

} // namespace transcribe::video
