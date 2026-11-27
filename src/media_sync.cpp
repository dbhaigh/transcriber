#include "transcribe/media_sync.hpp"
#include "transcribe/transcriber.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <utility>

namespace transcribe::media {
namespace {

constexpr double nanoseconds_per_second = 1'000'000'000.0;

struct Point {
    double stream_seconds{};
    double audio_seconds{};
};

double seconds(MonotonicTime value) {
    return static_cast<double>(value.count()) / nanoseconds_per_second;
}

std::optional<MonotonicTime> nanoseconds(double value) {
    if (!std::isfinite(value)) return std::nullopt;
    const long double rounded = std::round(
        static_cast<long double>(value) * nanoseconds_per_second);
    if (rounded > std::numeric_limits<std::int64_t>::max() ||
        rounded < std::numeric_limits<std::int64_t>::min()) {
        return std::nullopt;
    }
    return MonotonicTime{static_cast<std::int64_t>(rounded)};
}

double median(std::vector<double> values) {
    const auto middle = values.begin() +
        static_cast<std::ptrdiff_t>(values.size() / 2);
    std::nth_element(values.begin(), middle, values.end());
    const double upper = *middle;
    if (values.size() % 2 != 0) return upper;
    const auto lower = std::max_element(values.begin(), middle);
    return (*lower + upper) * 0.5;
}

bool valid_segment(const MediaSegment& segment) {
    if (segment.stream_id.empty() || segment.frames.empty()) return false;
    for (const auto& frame : segment.frames) {
        if (frame.presentation_time.count() < 0 ||
            frame.arrival_time.count() < 0 ||
            (frame.device_timestamp && frame.device_timestamp->count() < 0)) {
            return false;
        }
    }
    for (std::size_t i = 1; i < segment.frames.size(); ++i) {
        const auto& previous = segment.frames[i - 1];
        const auto& current = segment.frames[i];
        if (current.frame_index <= previous.frame_index ||
            current.presentation_time <= previous.presentation_time) {
            return false;
        }
    }
    return true;
}

const VideoFrameTiming* find_frame(const MediaSegment& segment,
                                   std::uint64_t frame_index) {
    const auto found = std::lower_bound(
        segment.frames.begin(), segment.frames.end(), frame_index,
        [](const VideoFrameTiming& frame, std::uint64_t index) {
            return frame.frame_index < index;
        });
    return found != segment.frames.end() && found->frame_index == frame_index
        ? &*found : nullptr;
}

bool crosses_discontinuity(const MediaSegment& segment, MonotonicTime from,
                           MonotonicTime to);

bool mapping_matches(const MediaSegment& segment, const ClockMapping& mapping,
                     std::uint32_t audio_sample_rate) {
    return valid_segment(segment) && audio_sample_rate > 0 &&
        mapping.provenance != ClockMappingProvenance::Unestimated &&
        mapping.stream_id == segment.stream_id &&
        mapping.epoch == segment.epoch &&
        mapping.valid_stream_start <= mapping.valid_stream_end &&
        mapping.valid_stream_start >= segment.frames.front().presentation_time &&
        mapping.valid_stream_end <= segment.frames.back().presentation_time &&
        mapping.stream_origin >= mapping.valid_stream_start &&
        mapping.stream_origin <= mapping.valid_stream_end &&
        !crosses_discontinuity(segment, mapping.valid_stream_start,
                               mapping.valid_stream_end) &&
        mapping.valid_audio_start_seconds <= mapping.valid_audio_end_seconds &&
        std::isfinite(mapping.valid_audio_start_seconds) &&
        std::isfinite(mapping.valid_audio_end_seconds) &&
        mapping.valid_audio_start_seconds >= 0.0 &&
        std::isfinite(mapping.audio_time_at_stream_origin_seconds) &&
        std::isfinite(mapping.drift_ppm) &&
        mapping.drift_ppm > -1'000'000.0 &&
        (!mapping.residual_error_seconds ||
         (std::isfinite(*mapping.residual_error_seconds) &&
          *mapping.residual_error_seconds >= 0.0 &&
          *mapping.residual_error_seconds <=
              static_cast<double>(std::numeric_limits<std::int64_t>::max()) /
                  nanoseconds_per_second));
}

double map_stream_to_audio_seconds(const ClockMapping& mapping,
                                   MonotonicTime stream_time) {
    const double elapsed = seconds(stream_time - mapping.stream_origin);
    const double rate = 1.0 + mapping.drift_ppm / 1'000'000.0;
    return mapping.audio_time_at_stream_origin_seconds + elapsed * rate;
}

std::optional<double> map_audio_to_stream_seconds(
    const ClockMapping& mapping, double audio_seconds) {
    if (!std::isfinite(audio_seconds)) return std::nullopt;
    const double rate = 1.0 + mapping.drift_ppm / 1'000'000.0;
    if (rate <= 0.0) return std::nullopt;
    const double elapsed =
        (audio_seconds - mapping.audio_time_at_stream_origin_seconds) / rate;
    const double result = seconds(mapping.stream_origin) + elapsed;
    if (!std::isfinite(result)) return std::nullopt;
    return result;
}

bool crosses_gap(const MediaSegment& segment, MonotonicTime from,
                 MonotonicTime to) {
    const auto low = std::min(from, to);
    const auto high = std::max(from, to);
    for (std::size_t i = 0; i < segment.frames.size(); ++i) {
        const auto& frame = segment.frames[i];
        if (frame.presentation_time >= low && frame.presentation_time <= high &&
            (frame.dropped || frame.discontinuity)) {
            return true;
        }
        if (i + 1 < segment.frames.size()) {
            const auto& next = segment.frames[i + 1];
            const bool gap = next.discontinuity || next.dropped || frame.dropped ||
                frame.frame_index == std::numeric_limits<std::uint64_t>::max() ||
                next.frame_index != frame.frame_index + 1;
            if (gap && high > frame.presentation_time &&
                low < next.presentation_time) {
                return true;
            }
        }
    }
    return false;
}

bool crosses_discontinuity(const MediaSegment& segment, MonotonicTime from,
                           MonotonicTime to) {
    const auto low = std::min(from, to);
    const auto high = std::max(from, to);
    return std::any_of(
        segment.frames.begin(), segment.frames.end(),
        [low, high](const VideoFrameTiming& frame) {
            return frame.discontinuity &&
                frame.presentation_time > low &&
                frame.presentation_time <= high;
        });
}

std::optional<std::uint64_t> audio_frame_from_seconds(
    double audio_seconds, std::uint32_t sample_rate) {
    if (!std::isfinite(audio_seconds) || audio_seconds < 0.0 ||
        sample_rate == 0) {
        return std::nullopt;
    }
    const double frame = audio_seconds * sample_rate;
    if (!std::isfinite(frame) ||
        frame > static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(std::llround(frame));
}

ClockEstimateError failure(ClockEstimateErrorCode code, std::string message) {
    return {code, std::move(message)};
}

} // namespace

ClockEstimateResult estimate_clock_mapping(
    const MediaSegment& segment,
    std::span<const PairedClockObservation> observations,
    std::uint32_t audio_sample_rate,
    const ClockEstimateOptions& options) {
    if (!valid_segment(segment) || audio_sample_rate == 0 ||
        options.minimum_observations < 3 ||
        options.maximum_observations < options.minimum_observations ||
        !std::isfinite(options.minimum_inlier_tolerance_seconds) ||
        options.minimum_inlier_tolerance_seconds <= 0.0 ||
        !std::isfinite(options.maximum_drift_ppm) ||
        options.maximum_drift_ppm <= 0.0) {
        return failure(ClockEstimateErrorCode::InvalidInput,
                       "Invalid media segment, sample rate, or clock estimator options.");
    }
    if (observations.size() > options.maximum_observations) {
        return failure(ClockEstimateErrorCode::TooManyObservations,
                       "Clock estimation exceeds its configured observation limit.");
    }

    std::vector<Point> points;
    points.reserve(observations.size());
    for (const auto& observation : observations) {
        const auto* frame = find_frame(segment, observation.video.frame_index);
        if (!frame || frame->dropped || frame->discontinuity ||
            observation.video.dropped || observation.video.discontinuity ||
            frame->presentation_time != observation.video.presentation_time ||
            observation.audio_capture_time.count() < 0 ||
            observation.video.arrival_time.count() < 0) {
            continue;
        }
        const double audio_at_video_arrival =
            static_cast<double>(observation.audio_frame) / audio_sample_rate +
            seconds(observation.video.arrival_time -
                    observation.audio_capture_time);
        if (!std::isfinite(audio_at_video_arrival)) continue;
        points.push_back({seconds(frame->presentation_time),
                          audio_at_video_arrival});
    }
    if (points.size() < options.minimum_observations) {
        return failure(ClockEstimateErrorCode::InsufficientObservations,
                       "Too few valid paired audio/video clock observations.");
    }
    std::sort(points.begin(), points.end(),
              [](const Point& left, const Point& right) {
                  return left.stream_seconds < right.stream_seconds;
              });
    for (std::size_t i = 1; i < points.size(); ++i) {
        if (points[i].stream_seconds <= points[i - 1].stream_seconds) {
            return failure(ClockEstimateErrorCode::InvalidInput,
                           "Clock observations must have distinct video presentation times.");
        }
    }
    const auto observation_start = nanoseconds(points.front().stream_seconds);
    const auto observation_end = nanoseconds(points.back().stream_seconds);
    if (!observation_start || !observation_end) {
        return failure(ClockEstimateErrorCode::InvalidInput,
                       "Clock observation timestamps exceed the supported range.");
    }
    if (crosses_discontinuity(segment, *observation_start, *observation_end)) {
        return failure(ClockEstimateErrorCode::InvalidInput,
                       "Clock observations span a discontinuity; estimate each segment separately.");
    }

    std::vector<double> slopes;
    slopes.reserve(points.size() * (points.size() - 1) / 2);
    const double stream_origin = points.front().stream_seconds;
    for (std::size_t i = 0; i < points.size(); ++i) {
        const double x_i = points[i].stream_seconds - stream_origin;
        for (std::size_t j = i + 1; j < points.size(); ++j) {
            const double x_j = points[j].stream_seconds - stream_origin;
            slopes.push_back((points[j].audio_seconds - points[i].audio_seconds) /
                             (x_j - x_i));
        }
    }
    const double robust_slope = median(slopes);
    std::vector<double> robust_intercepts;
    robust_intercepts.reserve(points.size());
    for (const auto& point : points) {
        robust_intercepts.push_back(
            point.audio_seconds -
            robust_slope * (point.stream_seconds - stream_origin));
    }
    const double robust_intercept = median(robust_intercepts);

    std::vector<double> residuals;
    residuals.reserve(points.size());
    for (const auto& point : points) {
        residuals.push_back(
            point.audio_seconds -
            (robust_intercept +
             robust_slope * (point.stream_seconds - stream_origin)));
    }
    const double residual_median = median(residuals);
    std::vector<double> deviations;
    deviations.reserve(residuals.size());
    for (const double residual : residuals) {
        deviations.push_back(std::abs(residual - residual_median));
    }
    const double threshold = std::max(
        options.minimum_inlier_tolerance_seconds,
        3.0 * 1.4826 * median(deviations));

    std::vector<Point> inliers;
    inliers.reserve(points.size());
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (std::abs(residuals[i] - residual_median) <= threshold) {
            inliers.push_back(points[i]);
        }
    }
    if (inliers.size() < options.minimum_observations) {
        return failure(ClockEstimateErrorCode::InsufficientObservations,
                       "Outlier rejection left too few clock observations.");
    }

    const double x_origin = inliers.front().stream_seconds;
    double x_mean = 0.0;
    double y_mean = 0.0;
    for (const auto& point : inliers) {
        x_mean += point.stream_seconds - x_origin;
        y_mean += point.audio_seconds;
    }
    x_mean /= static_cast<double>(inliers.size());
    y_mean /= static_cast<double>(inliers.size());

    double covariance = 0.0;
    double variance = 0.0;
    for (const auto& point : inliers) {
        const double dx = point.stream_seconds - x_origin - x_mean;
        covariance += dx * (point.audio_seconds - y_mean);
        variance += dx * dx;
    }
    if (variance <= 0.0) {
        return failure(ClockEstimateErrorCode::InsufficientObservations,
                       "Clock observations do not span a measurable time interval.");
    }
    const double slope = covariance / variance;
    const double drift_ppm = (slope - 1.0) * 1'000'000.0;
    if (!std::isfinite(slope) || slope <= 0.0 ||
        std::abs(drift_ppm) > options.maximum_drift_ppm) {
        return failure(ClockEstimateErrorCode::UnstableClock,
                       "Estimated clock drift is outside the configured bounds.");
    }

    const double audio_at_origin =
        y_mean - slope * x_mean;
    const auto origin_time = nanoseconds(x_origin);
    const auto start_time = nanoseconds(inliers.front().stream_seconds);
    const auto end_time = nanoseconds(inliers.back().stream_seconds);
    if (!origin_time || !start_time || !end_time) {
        return failure(ClockEstimateErrorCode::InvalidInput,
                       "Clock origin cannot be represented in nanoseconds.");
    }
    double squared_error = 0.0;
    for (const auto& point : inliers) {
        const double predicted =
            audio_at_origin +
            (point.stream_seconds - x_origin) * slope;
        const double error = point.audio_seconds - predicted;
        squared_error += error * error;
    }

    ClockMapping mapping;
    mapping.stream_id = segment.stream_id;
    mapping.epoch = segment.epoch;
    mapping.provenance = ClockMappingProvenance::ArrivalTimeEstimate;
    mapping.stream_origin = *origin_time;
    mapping.valid_stream_start = *start_time;
    mapping.valid_stream_end = *end_time;
    mapping.audio_time_at_stream_origin_seconds = audio_at_origin;
    mapping.drift_ppm = drift_ppm;
    mapping.residual_error_seconds =
        std::sqrt(squared_error / static_cast<double>(inliers.size()));
    const double start_audio =
        audio_at_origin + (inliers.front().stream_seconds - x_origin) * slope;
    const double end_audio =
        audio_at_origin + (inliers.back().stream_seconds - x_origin) * slope;
    mapping.valid_audio_start_seconds =
        std::max(0.0, std::min(start_audio, end_audio) -
                          *mapping.residual_error_seconds);
    mapping.valid_audio_end_seconds =
        std::max(start_audio, end_audio) + *mapping.residual_error_seconds;
    if (mapping.valid_audio_end_seconds < mapping.valid_audio_start_seconds) {
        return failure(ClockEstimateErrorCode::InvalidInput,
                       "Estimated clock range does not overlap the audio recording.");
    }
    return ClockEstimate{std::move(mapping), inliers.size(),
                         points.size() - inliers.size()};
}

std::vector<AudioCalibrationOnset> detect_calibration_audio_onsets(
    const transcribe::AudioBuffer& audio) {
    constexpr std::size_t onset_window_frames = 1024;
    constexpr std::size_t maximum_onsets = 256;
    constexpr std::uint32_t edge_seconds = 12;
    if (audio.sample_rate == 0 || audio.sample_rate > 768000 ||
        audio.samples.size() < onset_window_frames) {
        throw std::invalid_argument(
            "Calibration requires a recording with a valid sample rate and audio samples.");
    }

    const auto edge_frames = static_cast<std::size_t>(audio.sample_rate) *
                             edge_seconds;
    std::vector<std::pair<std::size_t, std::size_t>> windows;
    if (audio.samples.size() <= edge_frames * 2) {
        windows.emplace_back(0, audio.samples.size());
    } else {
        windows.emplace_back(0, edge_frames);
        windows.emplace_back(audio.samples.size() - edge_frames,
                             audio.samples.size());
    }

    std::vector<AudioCalibrationOnset> result;
    for (const auto& [begin, end] : windows) {
        transcribe::AudioBuffer window;
        window.sample_rate = audio.sample_rate;
        window.samples.assign(
            audio.samples.begin() + static_cast<std::ptrdiff_t>(begin),
            audio.samples.begin() + static_cast<std::ptrdiff_t>(end));
        if (std::any_of(window.samples.begin(), window.samples.end(),
                        [](float sample) { return !std::isfinite(sample); })) {
            throw std::invalid_argument(
                "Calibration audio contains non-finite samples.");
        }
        for (const auto& onset : transcribe::detect_onset_evidence(window)) {
            const auto first = static_cast<std::size_t>(
                std::llround(onset.time_seconds * audio.sample_rate));
            const auto limit = std::min(first + onset_window_frames,
                                        window.samples.size());
            if (first >= limit) continue;
            auto peak_frame = first;
            double largest_rise = -1.0;
            for (auto index = first; index < limit; ++index) {
                const double previous = index == 0
                    ? 0.0 : std::abs(window.samples[index - 1]);
                const double rise = std::abs(window.samples[index]) - previous;
                if (rise > largest_rise) {
                    largest_rise = rise;
                    peak_frame = index;
                }
            }
            result.push_back({static_cast<std::uint64_t>(begin + peak_frame),
                              onset.strength,
                              static_cast<double>(onset_window_frames) /
                                  audio.sample_rate});
            if (result.size() > maximum_onsets) {
                throw std::length_error(
                    "Too many audio onset candidates; record isolated calibration taps at the start and end.");
            }
        }
    }
    return result;
}

CalibrationEstimateResult estimate_calibration_mapping(
    const ClockMapping& prior_mapping,
    MonotonicTime segment_start, MonotonicTime segment_end,
    std::span<const CalibrationEvent> events,
    std::uint32_t audio_sample_rate, std::uint64_t audio_frame_count,
    double audio_onset_uncertainty_seconds,
    const CalibrationOptions& options) {
    if (prior_mapping.stream_id.empty() || segment_start.count() < 0 ||
        segment_end <= segment_start || audio_sample_rate == 0 ||
        audio_frame_count == 0 || options.minimum_events < 3 ||
        options.maximum_events < options.minimum_events ||
        !std::isfinite(audio_onset_uncertainty_seconds) ||
        audio_onset_uncertainty_seconds < 0.0 ||
        !std::isfinite(options.minimum_drift_span_seconds) ||
        options.minimum_drift_span_seconds <= 0.0 ||
        !std::isfinite(options.maximum_drift_ppm) ||
        options.maximum_drift_ppm <= 0.0 ||
        !std::isfinite(options.maximum_rms_residual_seconds) ||
        options.maximum_rms_residual_seconds <= 0.0 ||
        !std::isfinite(options.maximum_event_residual_seconds) ||
        options.maximum_event_residual_seconds <= 0.0) {
        return failure(ClockEstimateErrorCode::InvalidInput,
                       "Invalid calibration segment, audio, or fitting options.");
    }
    if (events.size() < options.minimum_events) {
        return failure(ClockEstimateErrorCode::InsufficientObservations,
                       "Mark at least three matching audio and video events.");
    }
    if (events.size() > options.maximum_events) {
        return failure(ClockEstimateErrorCode::TooManyObservations,
                       "Calibration exceeds the event limit.");
    }

    std::vector<CalibrationEvent> ordered(events.begin(), events.end());
    std::sort(ordered.begin(), ordered.end(), [](const auto& left, const auto& right) {
        return left.video_presentation_time < right.video_presentation_time;
    });
    std::vector<Point> points;
    points.reserve(ordered.size());
    for (std::size_t index = 0; index < ordered.size(); ++index) {
        const auto& event = ordered[index];
        if (event.video_presentation_time < segment_start ||
            event.video_presentation_time > segment_end ||
            event.audio_frame >= audio_frame_count ||
            (index > 0 &&
             (event.video_presentation_time <=
                  ordered[index - 1].video_presentation_time ||
              event.video_frame <= ordered[index - 1].video_frame ||
              event.audio_frame <= ordered[index - 1].audio_frame))) {
            return failure(ClockEstimateErrorCode::InvalidInput,
                           "Calibration pairs must be distinct, ordered, and inside the recording segment.");
        }
        points.push_back({
            seconds(event.video_presentation_time - segment_start),
            static_cast<double>(event.audio_frame) / audio_sample_rate});
    }

    double x_mean = 0.0;
    double y_mean = 0.0;
    for (const auto& point : points) {
        x_mean += point.stream_seconds;
        y_mean += point.audio_seconds;
    }
    x_mean /= static_cast<double>(points.size());
    y_mean /= static_cast<double>(points.size());

    const bool drift_estimated =
        points.back().stream_seconds - points.front().stream_seconds >=
        options.minimum_drift_span_seconds;
    double slope = 1.0;
    if (drift_estimated) {
        double covariance = 0.0;
        double variance = 0.0;
        for (const auto& point : points) {
            const double dx = point.stream_seconds - x_mean;
            covariance += dx * (point.audio_seconds - y_mean);
            variance += dx * dx;
        }
        if (variance <= 0.0) {
            return failure(ClockEstimateErrorCode::InsufficientObservations,
                           "Calibration events do not span a measurable time interval.");
        }
        slope = covariance / variance;
    } else if (prior_mapping.provenance != ClockMappingProvenance::Unestimated) {
        slope += prior_mapping.drift_ppm / 1'000'000.0;
    }
    const double drift_ppm = (slope - 1.0) * 1'000'000.0;
    if (!std::isfinite(slope) || slope <= 0.0 ||
        std::abs(drift_ppm) > options.maximum_drift_ppm) {
        return failure(ClockEstimateErrorCode::UnstableClock,
                       "Calibration drift is outside the supported bounds.");
    }
    const double audio_at_origin = y_mean - slope * x_mean;
    double squared_error = 0.0;
    double largest_error = 0.0;
    for (std::size_t index = 0; index < ordered.size(); ++index) {
        const double residual =
            points[index].audio_seconds -
            (audio_at_origin + slope * points[index].stream_seconds);
        ordered[index].residual_seconds = residual;
        squared_error += residual * residual;
        largest_error = std::max(largest_error, std::abs(residual));
    }
    const double rms =
        std::sqrt(squared_error / static_cast<double>(ordered.size()));
    if (!std::isfinite(rms) ||
        rms > options.maximum_rms_residual_seconds ||
        largest_error > options.maximum_event_residual_seconds) {
        return failure(ClockEstimateErrorCode::UnstableClock,
                       "Calibration residual is too high; check the marked event pairs.");
    }

    ClockMapping mapping;
    mapping.stream_id = prior_mapping.stream_id;
    mapping.epoch = prior_mapping.epoch;
    mapping.provenance = ClockMappingProvenance::CalibrationEvent;
    mapping.stream_origin = segment_start;
    mapping.valid_stream_start = segment_start;
    mapping.valid_stream_end = segment_end;
    mapping.audio_time_at_stream_origin_seconds = audio_at_origin;
    mapping.valid_audio_start_seconds = std::max(0.0, audio_at_origin);
    mapping.valid_audio_end_seconds = std::min(
        static_cast<double>(audio_frame_count) / audio_sample_rate,
        audio_at_origin + slope * seconds(segment_end - segment_start));
    mapping.drift_ppm = drift_ppm;
    mapping.residual_error_seconds = rms;
    if (mapping.valid_audio_end_seconds <= mapping.valid_audio_start_seconds) {
        return failure(ClockEstimateErrorCode::InvalidInput,
                       "The calibrated video segment does not overlap the audio recording.");
    }
    return CalibrationEstimate{std::move(mapping), std::move(ordered),
                               drift_estimated, audio_onset_uncertainty_seconds};
}

std::optional<VideoFrameMatch> audio_frame_to_video_frame(
    const MediaSegment& segment, const ClockMapping& mapping,
    std::uint64_t audio_frame, std::uint32_t audio_sample_rate) {
    if (!mapping_matches(segment, mapping, audio_sample_rate)) return std::nullopt;
    const double audio_time =
        static_cast<double>(audio_frame) / audio_sample_rate;
    if (audio_time < mapping.valid_audio_start_seconds ||
        audio_time > mapping.valid_audio_end_seconds) {
        return std::nullopt;
    }
    const auto stream_seconds =
        map_audio_to_stream_seconds(mapping, audio_time);
    if (!stream_seconds ||
        *stream_seconds < seconds(mapping.valid_stream_start) ||
        *stream_seconds > seconds(mapping.valid_stream_end)) {
        return std::nullopt;
    }
    const auto target_time = nanoseconds(*stream_seconds);
    if (!target_time || crosses_gap(segment, *target_time, *target_time)) {
        return std::nullopt;
    }

    const VideoFrameTiming* nearest = nullptr;
    std::int64_t nearest_distance = std::numeric_limits<std::int64_t>::max();
    for (const auto& frame : segment.frames) {
        if (frame.presentation_time < mapping.valid_stream_start ||
            frame.presentation_time > mapping.valid_stream_end ||
            frame.dropped || frame.discontinuity ||
            crosses_gap(segment, *target_time, frame.presentation_time)) {
            continue;
        }
        const auto distance = std::llabs(
            (frame.presentation_time - *target_time).count());
        if (!nearest || distance < nearest_distance) {
            nearest = &frame;
            nearest_distance = distance;
        }
    }
    if (!nearest) return std::nullopt;

    MonotonicTime half_frame{};
    const auto nearest_position = static_cast<std::size_t>(
        nearest - segment.frames.data());
    if (nearest_position > 0 &&
        !crosses_gap(segment,
                     segment.frames[nearest_position - 1].presentation_time,
                     nearest->presentation_time)) {
        const auto delta = nearest->presentation_time -
            segment.frames[nearest_position - 1].presentation_time;
        if (delta.count() > 0) half_frame = delta / 2;
    }
    if (nearest_position + 1 < segment.frames.size() &&
        !crosses_gap(segment, nearest->presentation_time,
                     segment.frames[nearest_position + 1].presentation_time)) {
        const auto delta = segment.frames[nearest_position + 1].presentation_time -
            nearest->presentation_time;
        if (delta.count() > 0 && (half_frame.count() == 0 || delta / 2 < half_frame)) {
            half_frame = delta / 2;
        }
    }
    const auto residual = mapping.residual_error_seconds
        ? nanoseconds(*mapping.residual_error_seconds)
        : std::optional<MonotonicTime>{MonotonicTime{}};
    if (!residual ||
        residual->count() >
            std::numeric_limits<std::int64_t>::max() - half_frame.count()) {
        return std::nullopt;
    }
    const auto uncertainty = half_frame + *residual;
    std::uint64_t first_possible = nearest->frame_index;
    std::uint64_t last_possible = nearest->frame_index;
    for (const auto& frame : segment.frames) {
        if (frame.dropped || frame.discontinuity ||
            frame.presentation_time < mapping.valid_stream_start ||
            frame.presentation_time > mapping.valid_stream_end ||
            std::llabs((frame.presentation_time - *target_time).count()) >
                uncertainty.count() ||
            crosses_gap(segment, *target_time, frame.presentation_time)) {
            continue;
        }
        first_possible = std::min(first_possible, frame.frame_index);
        last_possible = std::max(last_possible, frame.frame_index);
    }
    return VideoFrameMatch{nearest->frame_index, first_possible,
                           last_possible, uncertainty};
}

std::optional<std::uint64_t> video_frame_to_audio_frame(
    const MediaSegment& segment, const ClockMapping& mapping,
    std::uint64_t video_frame, std::uint32_t audio_sample_rate) {
    if (!mapping_matches(segment, mapping, audio_sample_rate)) return std::nullopt;
    const auto* frame = find_frame(segment, video_frame);
    if (!frame || frame->dropped || frame->discontinuity ||
        frame->presentation_time < mapping.valid_stream_start ||
        frame->presentation_time > mapping.valid_stream_end) {
        return std::nullopt;
    }
    const double audio_time =
        map_stream_to_audio_seconds(mapping, frame->presentation_time);
    if (audio_time < mapping.valid_audio_start_seconds ||
        audio_time > mapping.valid_audio_end_seconds) {
        return std::nullopt;
    }
    return audio_frame_from_seconds(audio_time, audio_sample_rate);
}

} // namespace transcribe::media
