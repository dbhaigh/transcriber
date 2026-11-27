#include "transcribe/video_capture.hpp"

#include <stdexcept>
#include <utility>

namespace transcribe::video {
namespace {

template<typename T>
#if defined(__cpp_lib_atomic_shared_ptr)
std::shared_ptr<T> exchange_latest(std::atomic<std::shared_ptr<T>>& slot,
                                   std::shared_ptr<T> value) {
    return slot.exchange(std::move(value), std::memory_order_acq_rel);
}
#else
std::shared_ptr<T> exchange_latest(std::shared_ptr<T>& slot,
                                   std::shared_ptr<T> value) {
    return std::atomic_exchange_explicit(
        &slot, std::move(value), std::memory_order_acq_rel);
}
#endif

} // namespace

BoundedFrameHandoff::BoundedFrameHandoff(std::size_t recording_capacity)
    : recording_frames_(recording_capacity) {
    if (recording_capacity == 0) {
        throw std::invalid_argument("Video recording capacity must be positive.");
    }
}

bool BoundedFrameHandoff::publish(CapturedVideoFrame frame) {
    if (!frame.handle) {
        throw std::invalid_argument("A captured video frame requires a frame handle.");
    }
    const auto latest = std::make_shared<const CapturedVideoFrame>(frame);
    if (exchange_latest(preview_latest_, latest)) {
        preview_skipped_.fetch_add(1, std::memory_order_relaxed);
    }
    if (exchange_latest(analysis_latest_, latest)) {
        analysis_skipped_.fetch_add(1, std::memory_order_relaxed);
    }

    const auto write = recording_write_.load(std::memory_order_relaxed);
    const auto read = recording_read_.load(std::memory_order_acquire);
    if (write - read >= recording_frames_.size()) {
        record_drop(frame.timing.frame_index);
        return false;
    }
    recording_frames_[static_cast<std::size_t>(write % recording_frames_.size())] =
        std::move(frame);
    recording_write_.store(write + 1, std::memory_order_release);
    const auto pending = write + 1 - read;
    auto high_watermark = recording_high_watermark_.load(std::memory_order_relaxed);
    while (pending > high_watermark &&
           !recording_high_watermark_.compare_exchange_weak(
               high_watermark, pending, std::memory_order_relaxed)) {
    }
    return true;
}

std::optional<CapturedVideoFrame> BoundedFrameHandoff::take_recording() {
    const auto read = recording_read_.load(std::memory_order_relaxed);
    const auto write = recording_write_.load(std::memory_order_acquire);
    if (read == write) return std::nullopt;
    auto frame = std::move(
        recording_frames_[static_cast<std::size_t>(read % recording_frames_.size())]);
    recording_read_.store(read + 1, std::memory_order_release);
    return frame;
}

std::optional<CapturedVideoFrame> BoundedFrameHandoff::take_preview_latest() {
    const auto frame = exchange_latest(
        preview_latest_, std::shared_ptr<const CapturedVideoFrame>{});
    return frame ? std::optional<CapturedVideoFrame>(*frame) : std::nullopt;
}

std::optional<CapturedVideoFrame> BoundedFrameHandoff::take_analysis_latest() {
    const auto frame = exchange_latest(
        analysis_latest_, std::shared_ptr<const CapturedVideoFrame>{});
    return frame ? std::optional<CapturedVideoFrame>(*frame) : std::nullopt;
}

FrameHandoffStats BoundedFrameHandoff::stats() const noexcept {
    return {recording_drops_.load(std::memory_order_relaxed),
            preview_skipped_.load(std::memory_order_relaxed),
            analysis_skipped_.load(std::memory_order_relaxed),
            last_recording_drop_frame_.load(std::memory_order_relaxed),
            recording_high_watermark_.load(std::memory_order_relaxed),
            recording_frames_.size()};
}

bool BoundedFrameHandoff::recording_pending() const noexcept {
    return recording_read_.load(std::memory_order_acquire) !=
        recording_write_.load(std::memory_order_acquire);
}

void BoundedFrameHandoff::record_drop(std::uint64_t frame_index) noexcept {
    last_recording_drop_frame_.store(frame_index, std::memory_order_relaxed);
    recording_drops_.fetch_add(1, std::memory_order_relaxed);
}

VideoCaptureSource::VideoCaptureSource(std::size_t recording_capacity)
    : handoff_(recording_capacity) {}

void VideoCaptureSource::start(FrameCallback frame_callback,
                               EventCallback event_callback) {
    if (!frame_callback) {
        throw std::invalid_argument("Video capture requires a frame callback.");
    }
    start_impl(std::move(frame_callback), std::move(event_callback));
}

void VideoCaptureSource::start_recording(EventCallback event_callback) {
    start_impl({}, std::move(event_callback));
}

void VideoCaptureSource::start_impl(FrameCallback frame_callback,
                                    EventCallback event_callback) {
    if (dispatcher_.joinable()) {
        throw std::logic_error("Stop video capture from an external thread before restarting.");
    }
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true,
                                           std::memory_order_acq_rel)) {
        throw std::logic_error("Video capture is already running.");
    }
    stopping_.store(false, std::memory_order_release);
    frame_callback_ = std::move(frame_callback);
    event_callback_ = std::move(event_callback);
    direct_recording_consumer_.store(!frame_callback_,
                                     std::memory_order_release);
    {
        std::lock_guard lock(callback_error_mutex_);
        callback_error_.clear();
    }
    dispatcher_ = std::thread([this] { dispatch_loop(); });
    try {
        start_capture();
    } catch (...) {
        stop_capture();
        running_.store(false, std::memory_order_release);
        stopping_.store(true, std::memory_order_release);
        notify_dispatch();
        if (direct_recording_consumer_.load(std::memory_order_acquire)) {
            recording_ready_.release();
        }
        if (dispatcher_.joinable()) dispatcher_.join();
        throw;
    }
}

void VideoCaptureSource::stop() noexcept {
    const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
    if (was_running) stop_capture();
    if (was_running || dispatcher_.joinable()) {
        stopping_.store(true, std::memory_order_release);
        notify_dispatch();
        if (direct_recording_consumer_.load(std::memory_order_acquire)) {
            recording_ready_.release();
        }
    }
    if (dispatcher_.joinable() &&
        dispatcher_.get_id() != std::this_thread::get_id()) {
        dispatcher_.join();
    }
}

bool VideoCaptureSource::running() const noexcept {
    return running_.load(std::memory_order_acquire);
}

FrameHandoffStats VideoCaptureSource::handoff_stats() const noexcept {
    return handoff_.stats();
}

std::optional<CapturedVideoFrame> VideoCaptureSource::wait_take_recording(
    std::chrono::milliseconds timeout) {
    if (!direct_recording_consumer_.load(std::memory_order_acquire)) {
        throw std::logic_error(
            "Direct recording reads require capture started without a frame callback.");
    }
    if (timeout.count() < 0) {
        throw std::invalid_argument("Video recording wait timeout cannot be negative.");
    }
    if (!recording_ready_.try_acquire_for(timeout)) return std::nullopt;
    return handoff_.take_recording();
}

std::optional<CapturedVideoFrame> VideoCaptureSource::take_preview_latest() {
    return handoff_.take_preview_latest();
}

std::optional<CapturedVideoFrame> VideoCaptureSource::take_analysis_latest() {
    return handoff_.take_analysis_latest();
}

std::uint64_t VideoCaptureSource::status_event_drops() const noexcept {
    return status_event_drops_.load(std::memory_order_relaxed);
}

std::uint64_t VideoCaptureSource::source_drops() const noexcept {
    return source_drops_.load(std::memory_order_relaxed);
}

std::string VideoCaptureSource::last_callback_error() const {
    std::lock_guard lock(callback_error_mutex_);
    return callback_error_;
}

void VideoCaptureSource::publish_frame(CapturedVideoFrame frame) {
    const auto timing = frame.timing;
    const auto stream_id = frame.stream_id;
    const auto epoch = frame.epoch;
    const auto format = frame.handle ? frame.handle->format : VideoFormat{};
    if (!handoff_.publish(std::move(frame))) {
        publish_event({VideoCaptureEventKind::RecordingDrop, epoch,
                       timing.frame_index, format, "Recording frame queue is full.",
                       stream_id});
    } else if (direct_recording_consumer_.load(std::memory_order_acquire)) {
        recording_ready_.release();
    }
    notify_dispatch();
}

void VideoCaptureSource::publish_event(VideoCaptureEvent event) {
    if (event.kind == VideoCaptureEventKind::SourceDrop) {
        source_drops_.fetch_add(1, std::memory_order_relaxed);
    }
    if (!enqueue_event(std::move(event))) {
        status_event_drops_.fetch_add(1, std::memory_order_relaxed);
    }
    notify_dispatch();
}

void VideoCaptureSource::report_callback_error(std::string message) {
    set_callback_error(std::move(message));
}

bool VideoCaptureSource::enqueue_event(VideoCaptureEvent event) noexcept {
    const auto write = event_write_.load(std::memory_order_relaxed);
    const auto read = event_read_.load(std::memory_order_acquire);
    if (write - read >= event_capacity) return false;
    events_[static_cast<std::size_t>(write % event_capacity)] = std::move(event);
    event_write_.store(write + 1, std::memory_order_release);
    return true;
}

std::optional<VideoCaptureEvent> VideoCaptureSource::take_event() noexcept {
    const auto read = event_read_.load(std::memory_order_relaxed);
    const auto write = event_write_.load(std::memory_order_acquire);
    if (read == write) return std::nullopt;
    auto event = std::move(events_[static_cast<std::size_t>(read % event_capacity)]);
    event_read_.store(read + 1, std::memory_order_release);
    return event;
}

bool VideoCaptureSource::dispatch_pending() const noexcept {
    return (frame_callback_ && handoff_.recording_pending()) ||
        event_read_.load(std::memory_order_acquire) !=
            event_write_.load(std::memory_order_acquire);
}

void VideoCaptureSource::notify_dispatch() noexcept {
    if (!wake_pending_.exchange(true, std::memory_order_acq_rel)) {
        wake_.release();
    }
}

void VideoCaptureSource::dispatch_loop() {
    for (;;) {
        wake_.acquire();
        wake_pending_.store(false, std::memory_order_release);
        while (frame_callback_) {
            auto frame = handoff_.take_recording();
            if (!frame) break;
            const auto timing = frame->timing;
            const auto stream_id = frame->stream_id;
            const auto epoch = frame->epoch;
            const auto format = frame->handle->format;
            try {
                frame_callback_(std::move(*frame));
            } catch (const std::exception& error) {
                handoff_.record_drop(timing.frame_index);
                set_callback_error(error.what());
                if (event_callback_) {
                    try {
                        event_callback_({
                            VideoCaptureEventKind::RecordingDrop, epoch,
                            timing.frame_index, format,
                            std::string("Recording callback failed: ") + error.what(),
                            stream_id});
                    } catch (const std::exception& event_error) {
                        set_callback_error(event_error.what());
                    }
                }
            }
        }
        while (auto event = take_event()) {
            if (!event_callback_) continue;
            try {
                event_callback_(*event);
            } catch (const std::exception& error) {
                set_callback_error(error.what());
                event_callback_ = {};
            }
        }
        if (stopping_.load(std::memory_order_acquire) && !dispatch_pending()) {
            return;
        }
        if (dispatch_pending()) notify_dispatch();
    }
}

void VideoCaptureSource::set_callback_error(std::string message) {
    std::lock_guard lock(callback_error_mutex_);
    callback_error_ = std::move(message);
}

} // namespace transcribe::video
