#include "transcribe/media_sync.hpp"
#include "transcribe/audio.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace {

using namespace transcribe::media;

constexpr std::uint32_t audio_rate = 48'000;
constexpr std::uint32_t video_rate = 30;
constexpr std::int64_t ns_per_second = 1'000'000'000;

MediaSegment make_segment(std::uint64_t last_frame,
                          std::uint32_t frames_per_second = video_rate,
                          std::uint64_t epoch = 1) {
    MediaSegment segment{"camera-1", epoch, {}};
    segment.frames.reserve(static_cast<std::size_t>(last_frame + 1));
    for (std::uint64_t index = 0; index <= last_frame; ++index) {
        const auto pts = static_cast<std::int64_t>(
            index * static_cast<std::uint64_t>(ns_per_second) /
            frames_per_second);
        segment.frames.push_back(VideoFrameTiming{
            .frame_index = index,
            .presentation_time = MonotonicTime{pts},
            .device_timestamp = std::nullopt,
            .arrival_time = MonotonicTime{5 * ns_per_second + pts},
            .dropped = false,
            .discontinuity = false});
    }
    return segment;
}

PairedClockObservation observation(const MediaSegment& segment,
                                   std::uint64_t frame_index,
                                   double audio_seconds,
                                   double arrival_jitter_seconds = 0.0) {
    const auto found = std::find_if(
        segment.frames.begin(), segment.frames.end(),
        [frame_index](const auto& frame) {
            return frame.frame_index == frame_index;
        });
    REQUIRE(found != segment.frames.end());
    const auto audio_frame = static_cast<std::uint64_t>(
        std::llround(audio_seconds * audio_rate));
    const auto audio_time = MonotonicTime{
        60 * ns_per_second +
        static_cast<std::int64_t>(std::llround(
            static_cast<double>(audio_frame) / audio_rate * ns_per_second))};
    auto video = *found;
    video.arrival_time = audio_time + MonotonicTime{
        static_cast<std::int64_t>(
            std::llround(arrival_jitter_seconds * ns_per_second))};
    return {audio_time, audio_frame, video};
}

std::vector<PairedClockObservation> observations_for(
    const MediaSegment& segment, double offset_seconds,
    double drift_ppm = 0.0, std::uint64_t step = 30) {
    std::vector<PairedClockObservation> observations;
    const double scale = 1.0 + drift_ppm / 1'000'000.0;
    for (std::uint64_t index = 0; index < segment.frames.size(); index += step) {
        const auto& frame = segment.frames[static_cast<std::size_t>(index)];
        if (frame.dropped || frame.discontinuity) continue;
        const double stream_seconds =
            static_cast<double>(frame.presentation_time.count()) /
            ns_per_second;
        observations.push_back(observation(
            segment, frame.frame_index,
            offset_seconds + stream_seconds * scale));
    }
    return observations;
}

const ClockEstimate& require_estimate(const ClockEstimateResult& result) {
    const auto* estimate = std::get_if<ClockEstimate>(&result);
    REQUIRE(estimate != nullptr);
    return *estimate;
}

} // namespace

TEST_CASE("media clock estimate maps a constant offset and round trips frames",
          "[media-sync]") {
    const auto segment = make_segment(600);
    const auto samples = observations_for(segment, 1.25);
    const auto estimate = estimate_clock_mapping(segment, samples, audio_rate);
    const auto& fitted = require_estimate(estimate);

    REQUIRE(fitted.mapping.provenance ==
            ClockMappingProvenance::ArrivalTimeEstimate);
    REQUIRE(fitted.mapping.drift_ppm == Catch::Approx(0.0).margin(0.2));
    REQUIRE(fitted.mapping.audio_time_at_stream_origin_seconds ==
            Catch::Approx(1.25).margin(0.0001));
    REQUIRE(fitted.outliers_rejected == 0);

    constexpr std::uint64_t expected_video_frame = 240;
    const auto audio_frame = video_frame_to_audio_frame(
        segment, fitted.mapping, expected_video_frame, audio_rate);
    REQUIRE(audio_frame);
    const auto match = audio_frame_to_video_frame(
        segment, fitted.mapping, *audio_frame, audio_rate);
    REQUIRE(match);
    REQUIRE(match->frame_index == expected_video_frame);
    REQUIRE(match->first_possible_frame <= match->frame_index);
    REQUIRE(match->last_possible_frame >= match->frame_index);
}

TEST_CASE("media clock estimator tracks 100 ppm drift over thirty minutes",
          "[media-sync]") {
    constexpr std::uint64_t duration_seconds = 30 * 60;
    const auto segment = make_segment(duration_seconds * video_rate);
    const auto samples = observations_for(segment, 3.0, 100.0,
                                          10 * video_rate);
    const auto estimate = estimate_clock_mapping(segment, samples, audio_rate);
    const auto& fitted = require_estimate(estimate);

    REQUIRE(fitted.observations_used > 100);
    REQUIRE(fitted.mapping.drift_ppm == Catch::Approx(100.0).margin(0.5));
    REQUIRE(fitted.mapping.residual_error_seconds);
    REQUIRE(*fitted.mapping.residual_error_seconds < 0.00005);
}

TEST_CASE("media clock estimator rejects arrival jitter outliers",
          "[media-sync]") {
    const auto segment = make_segment(400, 10);
    std::vector<PairedClockObservation> samples;
    for (std::uint64_t index = 0; index <= 300; index += 50) {
        double jitter = index == 150 ? 0.5 :
            (index % 100 == 0 ? 0.002 : -0.001);
        samples.push_back(observation(
            segment, index, 2.0 + static_cast<double>(index) / 10.0, jitter));
    }
    const auto estimate = estimate_clock_mapping(segment, samples, audio_rate);
    const auto& fitted = require_estimate(estimate);

    REQUIRE(fitted.outliers_rejected == 1);
    REQUIRE(fitted.observations_used == samples.size() - 1);
    REQUIRE(fitted.mapping.drift_ppm == Catch::Approx(0.0).margin(1.0));
    REQUIRE(fitted.mapping.residual_error_seconds);
    REQUIRE(*fitted.mapping.residual_error_seconds < 0.005);
}

TEST_CASE("media timeline refuses conversions in dropped-frame gaps",
          "[media-sync]") {
    auto segment = make_segment(300);
    for (const auto index : {149U, 150U, 151U}) {
        segment.frames[index].dropped = true;
    }
    const auto samples = observations_for(segment, 2.0, 0.0, 10);
    const auto estimate = estimate_clock_mapping(segment, samples, audio_rate);
    const auto& fitted = require_estimate(estimate);

    REQUIRE_FALSE(video_frame_to_audio_frame(
        segment, fitted.mapping, 150, audio_rate));
    const auto in_gap = static_cast<std::uint64_t>(
        std::llround(7.0 * audio_rate));
    REQUIRE_FALSE(audio_frame_to_video_frame(
        segment, fitted.mapping, in_gap, audio_rate));
    REQUIRE(video_frame_to_audio_frame(
        segment, fitted.mapping, 210, audio_rate));
}

TEST_CASE("media clock estimation does not span a discontinuity",
          "[media-sync]") {
    auto segment = make_segment(300);
    segment.frames[200].discontinuity = true;
    const auto samples = observations_for(segment, 2.0, 0.0, 10);
    const auto result = estimate_clock_mapping(segment, samples, audio_rate);
    const auto* error = std::get_if<ClockEstimateError>(&result);

    REQUIRE(error);
    REQUIRE(error->code == ClockEstimateErrorCode::InvalidInput);

    MediaSegment after_reconnect{"camera-1", 2, {}};
    after_reconnect.frames.assign(segment.frames.begin() + 201,
                                  segment.frames.end());
    const auto after_samples = observations_for(after_reconnect, 2.0, 0.0, 10);
    const auto after_estimate =
        estimate_clock_mapping(after_reconnect, after_samples, audio_rate);
    const auto& fitted = require_estimate(after_estimate);
    REQUIRE(video_frame_to_audio_frame(
        after_reconnect, fitted.mapping, 210, audio_rate));
}

TEST_CASE("media clock mappings cannot cross stream epochs",
          "[media-sync]") {
    const auto first_segment = make_segment(300, video_rate, 4);
    const auto second_segment = make_segment(300, video_rate, 5);
    const auto samples = observations_for(first_segment, 1.0);
    const auto estimate =
        estimate_clock_mapping(first_segment, samples, audio_rate);
    const auto& fitted = require_estimate(estimate);

    REQUIRE(video_frame_to_audio_frame(
        first_segment, fitted.mapping, 150, audio_rate));
    REQUIRE_FALSE(video_frame_to_audio_frame(
        second_segment, fitted.mapping, 150, audio_rate));
    REQUIRE_FALSE(audio_frame_to_video_frame(
        second_segment, fitted.mapping, audio_rate, audio_rate));
}

TEST_CASE("unestimated and out-of-range media mappings refuse conversion",
          "[media-sync]") {
    const auto segment = make_segment(300);
    ClockMapping unestimated;
    REQUIRE_FALSE(video_frame_to_audio_frame(
        segment, unestimated, 10, audio_rate));
    REQUIRE_FALSE(audio_frame_to_video_frame(
        segment, unestimated, 10, audio_rate));

    const auto samples = observations_for(segment, 1.0);
    const auto estimate = estimate_clock_mapping(segment, samples, audio_rate);
    const auto& fitted = require_estimate(estimate);
    REQUIRE_FALSE(audio_frame_to_video_frame(
        segment, fitted.mapping, 0, audio_rate));
    REQUIRE_FALSE(video_frame_to_audio_frame(
        segment, fitted.mapping, 301, audio_rate));
}

TEST_CASE("media clock estimation enforces minimum valid observations",
          "[media-sync]") {
    const auto segment = make_segment(30);
    const std::vector<PairedClockObservation> samples{
        observation(segment, 0, 1.0),
        observation(segment, 10, 1.0 + 1.0 / video_rate)};
    const auto result = estimate_clock_mapping(segment, samples, audio_rate);
    const auto* error = std::get_if<ClockEstimateError>(&result);

    REQUIRE(error);
    REQUIRE(error->code == ClockEstimateErrorCode::InsufficientObservations);
}

TEST_CASE("calibration detects audio transients and fits their marked video events",
          "[media-sync][calibration]") {
    transcribe::AudioBuffer audio;
    audio.sample_rate = audio_rate;
    audio.samples.resize(audio_rate * 5, 0.0f);
    for (const auto second : {1U, 2U, 3U}) {
        const auto frame = static_cast<std::size_t>(second * audio_rate);
        for (std::size_t index = 0; index < 128; ++index) {
            audio.samples[frame + index] =
                static_cast<float>((index % 2 == 0 ? 1.0 : -1.0) *
                    std::exp(-static_cast<double>(index) / 25.0));
        }
    }
    const auto onsets = detect_calibration_audio_onsets(audio);
    REQUIRE(onsets.size() == 3);
    ClockMapping prior;
    prior.stream_id = "camera-calibration";
    prior.epoch = 4;
    std::vector<CalibrationEvent> events;
    for (std::size_t index = 0; index < onsets.size(); ++index) {
        REQUIRE(onsets[index].audio_frame ==
                static_cast<std::uint64_t>((index + 1) * audio_rate));
        const auto video_time = MonotonicTime{
            static_cast<std::int64_t>((index + 1) * ns_per_second) -
                125'000'000};
        events.push_back({onsets[index].audio_frame,
                          static_cast<std::uint64_t>(index + 1) * 30,
                          video_time, 0.0});
    }
    const auto result = estimate_calibration_mapping(
        prior, MonotonicTime{0}, MonotonicTime{4 * ns_per_second}, events,
        audio_rate, audio.samples.size(), onsets.front().uncertainty_seconds);
    const auto* estimate = std::get_if<CalibrationEstimate>(&result);
    REQUIRE(estimate);
    REQUIRE(estimate->mapping.provenance == ClockMappingProvenance::CalibrationEvent);
    REQUIRE(estimate->mapping.audio_time_at_stream_origin_seconds ==
            Catch::Approx(.125).margin(.00001));
    REQUIRE(estimate->mapping.drift_ppm == Catch::Approx(0.0).margin(.001));
    REQUIRE_FALSE(estimate->drift_estimated);
    REQUIRE(*estimate->mapping.residual_error_seconds < .00001);
    REQUIRE(estimate->events.size() == 3);
}

TEST_CASE("calibration estimates drift only with a long event baseline",
          "[media-sync][calibration]") {
    ClockMapping prior;
    prior.stream_id = "camera-calibration";
    prior.epoch = 8;
    constexpr std::int64_t origin = 9'007'199'254'740'993LL;
    std::vector<CalibrationEvent> events;
    for (const auto second : {1U, 2U, 3U, 100U, 101U, 102U}) {
        const double audio_time = .25 + static_cast<double>(second) * 1.0002;
        events.push_back({
            static_cast<std::uint64_t>(std::llround(audio_time * audio_rate)),
            static_cast<std::uint64_t>(second) * video_rate,
            MonotonicTime{origin + static_cast<std::int64_t>(second) * ns_per_second},
            0.0});
    }
    const auto result = estimate_calibration_mapping(
        prior, MonotonicTime{origin}, MonotonicTime{origin + 110 * ns_per_second},
        events, audio_rate, 120 * audio_rate, .001);
    const auto* estimate = std::get_if<CalibrationEstimate>(&result);
    REQUIRE(estimate);
    REQUIRE(estimate->drift_estimated);
    REQUIRE(estimate->mapping.audio_time_at_stream_origin_seconds ==
            Catch::Approx(.25).margin(.00002));
    REQUIRE(estimate->mapping.drift_ppm == Catch::Approx(200.0).margin(.5));
    REQUIRE(*estimate->mapping.residual_error_seconds < .00002);

    prior.provenance = ClockMappingProvenance::ArrivalTimeEstimate;
    prior.drift_ppm = 180.0;
    const auto short_result = estimate_calibration_mapping(
        prior, MonotonicTime{origin}, MonotonicTime{origin + 110 * ns_per_second},
        std::span(events).first(3), audio_rate, 120 * audio_rate, .001);
    const auto* short_estimate = std::get_if<CalibrationEstimate>(&short_result);
    REQUIRE(short_estimate);
    REQUIRE_FALSE(short_estimate->drift_estimated);
    REQUIRE(short_estimate->mapping.drift_ppm == Catch::Approx(180.0).margin(.001));
}

TEST_CASE("calibration rejects insufficient, mismatched and high-residual pairs",
          "[media-sync][calibration]") {
    ClockMapping prior;
    prior.stream_id = "camera-calibration";
    const std::vector<CalibrationEvent> events{
        {audio_rate, 30, MonotonicTime{ns_per_second}, 0.0},
        {audio_rate * 21 / 10, 60, MonotonicTime{2 * ns_per_second}, 0.0},
        {audio_rate * 3, 90, MonotonicTime{3 * ns_per_second}, 0.0}};
    const auto fit = [&](std::span<const CalibrationEvent> observations) {
        return estimate_calibration_mapping(
            prior, MonotonicTime{0}, MonotonicTime{4 * ns_per_second},
            observations, audio_rate, audio_rate * 5, .001);
    };
    const auto too_few = fit(std::span(events).first(2));
    REQUIRE(std::get<ClockEstimateError>(too_few).code ==
            ClockEstimateErrorCode::InsufficientObservations);
    const auto high_residual = fit(events);
    REQUIRE(std::get<ClockEstimateError>(high_residual).code ==
            ClockEstimateErrorCode::UnstableClock);
    auto unordered_audio = events;
    unordered_audio[1].audio_frame = unordered_audio[0].audio_frame;
    const auto invalid = fit(unordered_audio);
    REQUIRE(std::get<ClockEstimateError>(invalid).code ==
            ClockEstimateErrorCode::InvalidInput);
}
