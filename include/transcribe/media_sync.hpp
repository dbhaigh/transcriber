#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace transcribe {
struct AudioBuffer;
}

namespace transcribe::media {

using MediaStreamId = std::string;
using MonotonicTime = std::chrono::nanoseconds;

struct VideoFrameTiming {
    std::uint64_t frame_index{};
    MonotonicTime presentation_time{};
    std::optional<MonotonicTime> device_timestamp;
    // Same steady-clock nanoseconds domain as live::AudioFrameBlock::capture_time.
    MonotonicTime arrival_time{};
    bool dropped{};
    bool discontinuity{};
};

struct MediaSegment {
    MediaStreamId stream_id;
    std::uint64_t epoch{};
    std::vector<VideoFrameTiming> frames;
};

enum class ClockMappingProvenance {
    Unestimated,
    ArrivalTimeEstimate,
    CalibrationEvent,
    ManualAdjustment
};

struct ClockMapping {
    MediaStreamId stream_id;
    std::uint64_t epoch{};
    ClockMappingProvenance provenance{ClockMappingProvenance::Unestimated};
    MonotonicTime stream_origin{};
    MonotonicTime valid_stream_start{};
    MonotonicTime valid_stream_end{};
    double audio_time_at_stream_origin_seconds{};
    double valid_audio_start_seconds{};
    double valid_audio_end_seconds{};
    double drift_ppm{};
    std::optional<double> residual_error_seconds;
};

struct PairedClockObservation {
    MonotonicTime audio_capture_time{};
    std::uint64_t audio_frame{};
    VideoFrameTiming video;
};

struct ClockEstimateOptions {
    std::size_t minimum_observations{3};
    std::size_t maximum_observations{256};
    double minimum_inlier_tolerance_seconds{0.01};
    double maximum_drift_ppm{10000.0};
};

enum class ClockEstimateErrorCode {
    InvalidInput,
    InsufficientObservations,
    TooManyObservations,
    UnstableClock
};

struct ClockEstimateError {
    ClockEstimateErrorCode code{};
    std::string message;
};

struct ClockEstimate {
    ClockMapping mapping;
    std::size_t observations_used{};
    std::size_t outliers_rejected{};
};

using ClockEstimateResult = std::variant<ClockEstimate, ClockEstimateError>;

struct AudioCalibrationOnset {
    std::uint64_t audio_frame{};
    double strength{};
    double uncertainty_seconds{};
};

struct CalibrationEvent {
    std::uint64_t audio_frame{};
    std::uint64_t video_frame{};
    MonotonicTime video_presentation_time{};
    double residual_seconds{};
};

struct CalibrationOptions {
    std::size_t minimum_events{3};
    std::size_t maximum_events{256};
    double minimum_drift_span_seconds{30.0};
    double maximum_drift_ppm{10000.0};
    double maximum_rms_residual_seconds{0.025};
    double maximum_event_residual_seconds{0.05};
};

struct CalibrationEstimate {
    ClockMapping mapping;
    std::vector<CalibrationEvent> events;
    bool drift_estimated{};
    double audio_onset_uncertainty_seconds{};
};

using CalibrationEstimateResult =
    std::variant<CalibrationEstimate, ClockEstimateError>;

struct VideoFrameMatch {
    std::uint64_t frame_index{};
    std::uint64_t first_possible_frame{};
    std::uint64_t last_possible_frame{};
    MonotonicTime uncertainty{};
};

ClockEstimateResult estimate_clock_mapping(
    const MediaSegment& segment,
    std::span<const PairedClockObservation> observations,
    std::uint32_t audio_sample_rate,
    const ClockEstimateOptions& options = {});

std::vector<AudioCalibrationOnset> detect_calibration_audio_onsets(
    const transcribe::AudioBuffer& audio);

CalibrationEstimateResult estimate_calibration_mapping(
    const ClockMapping& prior_mapping,
    MonotonicTime segment_start, MonotonicTime segment_end,
    std::span<const CalibrationEvent> events,
    std::uint32_t audio_sample_rate, std::uint64_t audio_frame_count,
    double audio_onset_uncertainty_seconds,
    const CalibrationOptions& options = {});

std::optional<VideoFrameMatch> audio_frame_to_video_frame(
    const MediaSegment& segment, const ClockMapping& mapping,
    std::uint64_t audio_frame, std::uint32_t audio_sample_rate);

std::optional<std::uint64_t> video_frame_to_audio_frame(
    const MediaSegment& segment, const ClockMapping& mapping,
    std::uint64_t video_frame, std::uint32_t audio_sample_rate);

} // namespace transcribe::media
