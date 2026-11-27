#include "transcribe/visual_analysis.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <exception>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#if defined(TRANSCRIBE_ENABLE_VIDEO) && defined(TRANSCRIBE_ENABLE_ONNX)
#include "visual_analysis_onnx.hpp"
#endif

namespace transcribe::visual {
namespace {

InferenceError make_error(InferenceErrorCode code, std::string message) {
    return {code, std::move(message)};
}

bool valid_context(const VisualAnalysisContext& context) {
    const auto normalized_point = [](const ProjectFretboardPoint& point) {
        return std::isfinite(point.x) && std::isfinite(point.y) &&
            point.x >= 0 && point.x <= 1 &&
            point.y >= 0 && point.y <= 1;
    };
    return !context.video_id.empty() &&
        context.video_id.size() <= 256 &&
        !context.segment.frames.empty() &&
        context.audio_sample_rate >= 2000 &&
        context.calibration.string_count >= 2 &&
        context.calibration.string_count <= 12 &&
        context.calibration.reference_fret > 0 &&
        context.calibration.reference_fret <= 36 &&
        normalized_point(context.calibration.nut_treble_edge) &&
        normalized_point(context.calibration.nut_bass_edge) &&
        normalized_point(context.calibration.reference_treble_edge) &&
        normalized_point(context.calibration.reference_bass_edge) &&
        context.open_string_midi.size() ==
            context.calibration.string_count &&
        std::all_of(context.open_string_midi.begin(),
                    context.open_string_midi.end(),
                    [](int pitch) { return pitch >= 0 && pitch <= 127; }) &&
        context.capo_fret >= 0 && context.capo_fret <= 36 &&
        context.mapping.provenance !=
            media::ClockMappingProvenance::Unestimated &&
        context.mapping.stream_id == context.segment.stream_id &&
        context.mapping.epoch == context.segment.epoch &&
        context.mapping.epoch == context.calibration.reference_epoch;
}

bool valid_note_targets(const VisualAnalysisContext& context) {
    std::unordered_set<std::string> ids;
    for (const auto& note : context.notes) {
        if (note.id.empty() || note.id.size() > 256 ||
            note.midi_pitch < 0 || note.midi_pitch > 127 ||
            !ids.insert(note.id).second) {
            return false;
        }
    }
    return !context.notes.empty();
}

bool valid_options(const VisualAnalysisOptions& options) {
    return std::isfinite(options.minimum_raw_score) &&
        options.minimum_raw_score >= 0 && options.minimum_raw_score <= 1 &&
        options.maximum_frame_age.count() > 0 &&
        options.poll_interval.count() > 0;
}

struct VisualFrameAnalysis {
    ProjectFretboardCalibration calibration;
    std::vector<VisualFingeringCandidate> candidates;
};

InferenceResult<std::vector<VisualFingeringCandidate>> infer_positions(
    VisualAnalysisBackend& backend, const video::CapturedVideoFrame& frame,
    const VisualAnalysisContext& context,
    const ProjectFretboardCalibration& calibration,
    const VisualAnalysisOptions& options) {
    if (!frame.handle) {
        return make_error(InferenceErrorCode::InvalidArgument,
                          "Visual analysis frame has no pixel buffer.");
    }
    if (frame.stream_id != context.segment.stream_id ||
        frame.epoch != context.segment.epoch ||
        frame.epoch != context.mapping.epoch) {
        return make_error(InferenceErrorCode::InvalidArgument,
                          "Visual analysis frame does not match the calibrated video segment.");
    }
    auto inference = backend.infer(*frame.handle);
    if (const auto* failure = std::get_if<InferenceError>(&inference)) {
        return *failure;
    }
    std::vector<VisualFingeringCandidate> positions;
    for (const auto& landmark :
         std::get<VisualAnalysisOutput>(inference).fingertips) {
        if (!std::isfinite(landmark.raw_score) ||
            landmark.raw_score < 0 || landmark.raw_score > 1) {
            return make_error(InferenceErrorCode::Inference,
                              "Visual model returned an invalid raw landmark score.");
        }
        if (landmark.raw_score < options.minimum_raw_score) continue;
        auto candidate = map_fingertip_to_position(calibration, landmark);
        if (!candidate) continue;
        const auto duplicate = std::find_if(
            positions.begin(), positions.end(), [&](const auto& item) {
                return item.string_number == candidate->string_number &&
                    item.fret == candidate->fret;
            });
        if (duplicate == positions.end()) {
            positions.push_back(*candidate);
        } else if (candidate->raw_score.value_or(0) >
                   duplicate->raw_score.value_or(0)) {
            duplicate->raw_score = candidate->raw_score;
        }
    }
    if (positions.size() > 128) positions.resize(128);
    return positions;
}

std::optional<ProjectFretboardCalibration> calibration_for_frame(
    const VisualAnalysisContext& context,
    const video::CapturedVideoFrame& frame) {
    auto calibration = context.calibration_for_frame
        ? context.calibration_for_frame(frame)
        : std::optional<ProjectFretboardCalibration>(context.calibration);
    const auto normalized_point = [](const ProjectFretboardPoint& point) {
        return std::isfinite(point.x) && std::isfinite(point.y) &&
            point.x >= 0 && point.x <= 1 &&
            point.y >= 0 && point.y <= 1;
    };
    if (!calibration ||
        calibration->reference_epoch != frame.epoch ||
        calibration->reference_frame != frame.timing.frame_index ||
        calibration->string_count != context.open_string_midi.size() ||
        calibration->string_count < 2 || calibration->string_count > 12 ||
        calibration->reference_fret == 0 ||
        calibration->reference_fret > 36 ||
        !normalized_point(calibration->nut_treble_edge) ||
        !normalized_point(calibration->nut_bass_edge) ||
        !normalized_point(calibration->reference_treble_edge) ||
        !normalized_point(calibration->reference_bass_edge)) {
        return std::nullopt;
    }
    return calibration;
}

VisualFingeringObservation make_observation(
    const VisualAnalysisBackend& backend,
    const VisualAnalysisContext& context,
    const VisualAnalysisNote& note,
    const media::VideoFrameMatch& match,
    const ProjectFretboardCalibration& calibration,
    const std::vector<VisualFingeringCandidate>& candidates) {
    VisualFingeringObservation observation;
    std::uint64_t identity = 14695981039346656037ULL;
    const auto mix_identity = [&identity](std::string_view value) {
        for (const auto ch : value) {
            identity ^= static_cast<unsigned char>(ch);
            identity *= 1099511628211ULL;
        }
        identity ^= 0xffU;
        identity *= 1099511628211ULL;
    };
    mix_identity(backend.metadata().definition.id);
    mix_identity(note.id);
    observation.id = "visual:" +
        std::to_string(context.mapping.epoch) + ":" +
        std::to_string(match.frame_index) + ":" +
        std::to_string(identity);
    observation.note_id = note.id;
    observation.video_id = context.video_id;
    observation.epoch = context.mapping.epoch;
    observation.first_frame = match.first_possible_frame;
    observation.last_frame = match.last_possible_frame;
    observation.state = candidates.empty()
        ? VisualFingeringObservationState::Unknown
        : VisualFingeringObservationState::Visible;
    observation.source = "Model:" + backend.metadata().definition.id;
    observation.candidates = candidates;
    observation.calibration = calibration;
    return observation;
}

} // namespace

ModelOperation VisualModelRegistry::add(
    VisualModelDefinition definition, Factory factory) {
    if (definition.contract_version != visual_model_contract_version ||
        definition.id.empty() || definition.id.size() > 250 || !factory) {
        return make_error(InferenceErrorCode::InvalidArgument,
                          "Visual model registration requires contract version 1, an ID and factory.");
    }
    if (std::any_of(entries_.begin(), entries_.end(), [&](const auto& entry) {
            return entry.definition.id == definition.id;
        })) {
        return make_error(InferenceErrorCode::InvalidArgument,
                          "Duplicate visual model ID: " + definition.id);
    }
    entries_.push_back({std::move(definition), std::move(factory)});
    return std::monostate{};
}

ModelOperation VisualModelRegistry::add_onnx(
    VisualModelDefinition definition) {
    const bool valid_hash = definition.sha256.size() == 64 &&
        std::all_of(definition.sha256.begin(), definition.sha256.end(),
                    [](unsigned char ch) {
                        return std::isxdigit(ch) != 0;
                    });
    if (definition.id.empty() || definition.path.empty() ||
        definition.input_tensor.empty() || definition.output_tensor.empty() ||
        definition.input_width == 0 || definition.input_width > 4096 ||
        definition.input_height == 0 || definition.input_height > 4096 ||
        static_cast<std::uint64_t>(definition.input_width) *
                definition.input_height >
            4ULL * 1024U * 1024U ||
        !valid_hash || definition.provenance.empty() ||
        definition.license.empty()) {
        return make_error(InferenceErrorCode::InvalidArgument,
                          "ONNX visual registration requires tensor names, bounded dimensions, "
                          "a SHA-256, provenance and license.");
    }
#if defined(TRANSCRIBE_ENABLE_VIDEO) && defined(TRANSCRIBE_ENABLE_ONNX)
    return add(std::move(definition), [](const auto& item) {
        return detail::make_onnx_visual_backend(item);
    });
#else
    (void)definition;
    return make_error(InferenceErrorCode::Unsupported,
                      "ONNX visual analysis requires TRANSCRIBE_ENABLE_VIDEO=ON "
                      "and TRANSCRIBE_ENABLE_ONNX=ON.");
#endif
}

std::vector<VisualModelDefinition> VisualModelRegistry::discover() const {
    std::vector<VisualModelDefinition> result;
    result.reserve(entries_.size());
    for (const auto& entry : entries_) result.push_back(entry.definition);
    return result;
}

InferenceResult<std::unique_ptr<VisualAnalysisBackend>>
VisualModelRegistry::create(const std::string& id) const {
    for (const auto& entry : entries_) {
        if (entry.definition.id != id) continue;
        try {
            auto backend = entry.factory(entry.definition);
            if (!backend) {
                return make_error(InferenceErrorCode::ModelLoad,
                                  "Visual model factory returned null: " + id);
            }
            return backend;
        } catch (const std::exception& exception) {
            return make_error(InferenceErrorCode::ModelLoad,
                              "Visual model factory '" + id + "': " +
                                  exception.what());
        }
    }
    return make_error(InferenceErrorCode::InvalidArgument,
                      "Unknown visual model ID: " + id);
}

std::optional<VisualFingeringCandidate> map_fingertip_to_position(
    const ProjectFretboardCalibration& calibration,
    const VisualLandmark& landmark) {
    if (calibration.string_count < 2 || calibration.string_count > 12 ||
        calibration.reference_fret == 0 || calibration.reference_fret > 36 ||
        !std::isfinite(landmark.x) || !std::isfinite(landmark.y) ||
        !std::isfinite(landmark.raw_score) ||
        landmark.x < 0 || landmark.x > 1 ||
        landmark.y < 0 || landmark.y > 1 ||
        landmark.raw_score < 0 || landmark.raw_score > 1) {
        return std::nullopt;
    }

    struct Point {
        double x;
        double y;
    };
    const auto point = [](const ProjectFretboardPoint& value) {
        return Point{value.x, value.y};
    };
    const auto mix = [](Point a, Point b, double amount) {
        return Point{a.x + (b.x - a.x) * amount,
                     a.y + (b.y - a.y) * amount};
    };
    const Point nut_treble = point(calibration.nut_treble_edge);
    const Point nut_bass = point(calibration.nut_bass_edge);
    const Point fret_treble = point(calibration.reference_treble_edge);
    const Point fret_bass = point(calibration.reference_bass_edge);
    for (const auto corner : {nut_treble, nut_bass, fret_treble, fret_bass}) {
        if (!std::isfinite(corner.x) || !std::isfinite(corner.y)) {
            return std::nullopt;
        }
    }

    double along = 0.5;
    double across = 0.5;
    const Point target{landmark.x, landmark.y};
    for (int iteration = 0; iteration < 12; ++iteration) {
        const Point start = mix(nut_treble, nut_bass, across);
        const Point end = mix(fret_treble, fret_bass, across);
        const Point fitted = mix(start, end, along);
        const Point along_axis{end.x - start.x, end.y - start.y};
        const Point across_axis{
            (nut_bass.x - nut_treble.x) * (1 - along) +
                (fret_bass.x - fret_treble.x) * along,
            (nut_bass.y - nut_treble.y) * (1 - along) +
                (fret_bass.y - fret_treble.y) * along};
        const Point residual{target.x - fitted.x, target.y - fitted.y};
        const double determinant =
            along_axis.x * across_axis.y - along_axis.y * across_axis.x;
        if (!std::isfinite(determinant) || std::abs(determinant) < 1e-8) {
            return std::nullopt;
        }
        const double along_delta =
            (residual.x * across_axis.y - residual.y * across_axis.x) /
            determinant;
        const double across_delta =
            (along_axis.x * residual.y - along_axis.y * residual.x) /
            determinant;
        along += along_delta;
        across += across_delta;
        if (std::abs(along_delta) + std::abs(across_delta) < 1e-7) break;
    }

    const Point start = mix(nut_treble, nut_bass, across);
    const Point end = mix(fret_treble, fret_bass, across);
    const Point fitted = mix(start, end, along);
    if (!std::isfinite(along) || !std::isfinite(across) ||
        along < -0.02 || along > 1.02 ||
        across < -0.15 || across > 1.15 ||
        std::hypot(target.x - fitted.x, target.y - fitted.y) > 0.04) {
        return std::nullopt;
    }

    const double reference_distance =
        1.0 - std::exp2(-static_cast<double>(calibration.reference_fret) / 12.0);
    const double fret_fraction = std::clamp(along * reference_distance, 0.0,
                                            std::nextafter(1.0, 0.0));
    const double continuous_fret = -12.0 * std::log2(1.0 - fret_fraction);
    if (!std::isfinite(continuous_fret) ||
        continuous_fret > calibration.reference_fret + 0.5) {
        return std::nullopt;
    }
    const int fret = std::clamp(
        static_cast<int>(std::lround(continuous_fret)), 0,
        static_cast<int>(calibration.reference_fret));
    const int string_number = 1 + static_cast<int>(std::lround(
        std::clamp(across, 0.0, 1.0) *
        static_cast<double>(calibration.string_count - 1)));
    return VisualFingeringCandidate{string_number, fret, landmark.raw_score};
}

InferenceResult<VisualOfflineResult> analyze_offline(
    VisualAnalysisBackend& backend,
    const VisualAnalysisContext& context,
    const VisualFrameLookup& frame_lookup,
    const VisualAnalysisOptions& options) {
    if (!valid_options(options) || !valid_context(context) ||
        !valid_note_targets(context) || !frame_lookup) {
        return make_error(InferenceErrorCode::InvalidArgument,
                          "Offline visual analysis context or options are invalid.");
    }
    try {
        if (!backend.resources().loaded) {
            auto loaded = backend.load();
            if (const auto* failure = std::get_if<InferenceError>(&loaded)) {
                return *failure;
            }
        }
    } catch (const std::exception& exception) {
        return make_error(InferenceErrorCode::ModelLoad,
                          "Could not load visual model: " +
                              std::string(exception.what()));
    }

    VisualOfflineResult result;
    std::unordered_map<std::uint64_t, VisualFrameAnalysis> by_frame;
    for (const auto& note : context.notes) {
        const auto match = media::audio_frame_to_video_frame(
            context.segment, context.mapping, note.audio_onset_frame,
            context.audio_sample_rate);
        if (!match) {
            ++result.notes_without_frame;
            continue;
        }
        std::optional<video::CapturedVideoFrame> frame;
        try {
            frame = frame_lookup(*match);
        } catch (const std::exception& exception) {
            return make_error(InferenceErrorCode::Inference,
                              "Could not read the mapped video frame: " +
                                  std::string(exception.what()));
        }
        if (!frame || !frame->handle ||
            frame->stream_id != context.segment.stream_id ||
            frame->epoch != context.segment.epoch ||
            frame->timing.frame_index < match->first_possible_frame ||
            frame->timing.frame_index > match->last_possible_frame) {
            ++result.notes_without_frame;
            continue;
        }

        std::optional<ProjectFretboardCalibration> frame_calibration;
        try {
            frame_calibration = calibration_for_frame(context, *frame);
        } catch (const std::exception& exception) {
            return make_error(InferenceErrorCode::Inference,
                              "Could not resolve frame calibration: " +
                                  std::string(exception.what()));
        }
        if (!frame_calibration) {
            ++result.notes_without_calibration;
            continue;
        }
        auto candidates = by_frame.find(frame->timing.frame_index);
        if (candidates == by_frame.end()) {
            auto inferred = infer_positions(
                backend, *frame, context, *frame_calibration, options);
            if (const auto* failure = std::get_if<InferenceError>(&inferred)) {
                return *failure;
            }
            candidates = by_frame.emplace(
                frame->timing.frame_index,
                VisualFrameAnalysis{
                    *frame_calibration,
                    std::move(std::get<std::vector<VisualFingeringCandidate>>(
                        inferred))}).first;
        }
        result.observations.push_back(make_observation(
            backend, context, note, *match, candidates->second.calibration,
            candidates->second.candidates));
    }
    result.unique_frames_analyzed = by_frame.size();
    return result;
}

VisualAnalysisWorker::VisualAnalysisWorker(
    std::unique_ptr<VisualAnalysisBackend> backend,
    VisualAnalysisOptions options)
    : backend_(std::move(backend)), options_(std::move(options)) {
    if (!backend_) throw std::invalid_argument("Visual analysis requires a model backend.");
    if (!options_.monotonic_now) {
        options_.monotonic_now = [] {
            return std::chrono::duration_cast<media::MonotonicTime>(
                std::chrono::steady_clock::now().time_since_epoch());
        };
    }
    if (!valid_options(options_)) {
        throw std::invalid_argument("Visual analysis options are invalid.");
    }
}

VisualAnalysisWorker::~VisualAnalysisWorker() {
    stop();
}

ModelOperation VisualAnalysisWorker::start(
    video::VideoCaptureSource& source,
    VisualContextProvider context_provider,
    VisualObservationHandler observation_handler,
    VisualMetricsHandler metrics_handler) {
    if (worker_.joinable()) {
        return make_error(InferenceErrorCode::InvalidArgument,
                          "Visual analysis worker is already running.");
    }
    if (!context_provider || !observation_handler) {
        return make_error(InferenceErrorCode::InvalidArgument,
                          "Visual analysis requires context and observation callbacks.");
    }
    try {
        auto loaded = backend_->load();
        if (const auto* failure = std::get_if<InferenceError>(&loaded)) {
            return *failure;
        }
    } catch (const std::exception& exception) {
        backend_->release();
        return make_error(InferenceErrorCode::ModelLoad,
                          "Could not load visual model: " +
                              std::string(exception.what()));
    }
    {
        std::lock_guard lock(metrics_mutex_);
        metrics_ = {};
    }
    try {
        worker_ = std::jthread(
            [this, &source, context_provider = std::move(context_provider),
             observation_handler = std::move(observation_handler),
             metrics_handler = std::move(metrics_handler)](
                std::stop_token token) mutable {
                run(token, source, std::move(context_provider),
                    std::move(observation_handler), std::move(metrics_handler));
            });
    } catch (const std::exception& exception) {
        backend_->release();
        return make_error(InferenceErrorCode::ModelLoad,
                          "Could not start visual analysis worker: " +
                              std::string(exception.what()));
    }
    return std::monostate{};
}

void VisualAnalysisWorker::stop() noexcept {
    if (worker_.joinable()) {
        worker_.request_stop();
        if (worker_.get_id() == std::this_thread::get_id()) return;
        worker_.join();
    }
    if (backend_) backend_->release();
}

VisualAnalysisMetrics VisualAnalysisWorker::metrics() const {
    std::lock_guard lock(metrics_mutex_);
    return metrics_;
}

void VisualAnalysisWorker::publish_metrics(
    const VisualMetricsHandler& handler) {
    if (!handler) return;
    try {
        handler(metrics());
    } catch (const std::exception& exception) {
        std::lock_guard lock(metrics_mutex_);
        ++metrics_.callback_errors;
        metrics_.last_error =
            std::string("Visual metrics callback failed: ") + exception.what();
    } catch (...) {
        std::lock_guard lock(metrics_mutex_);
        ++metrics_.callback_errors;
        metrics_.last_error = "Visual metrics callback failed.";
    }
}

void VisualAnalysisWorker::run(
    std::stop_token stop_token, video::VideoCaptureSource& source,
    VisualContextProvider context_provider,
    VisualObservationHandler observation_handler,
    VisualMetricsHandler metrics_handler) {
    std::uint64_t last_skipped = 0;
    bool metrics_changed = false;
    try {
        while (!stop_token.stop_requested()) {
            const auto skipped =
                source.handoff_stats().analysis_skipped;
            if (skipped > last_skipped) {
                std::lock_guard lock(metrics_mutex_);
                metrics_.frames_superseded += skipped - last_skipped;
                last_skipped = skipped;
                metrics_changed = true;
            }
            auto captured = source.take_analysis_latest();
            if (!captured) {
                if (metrics_changed) {
                    publish_metrics(metrics_handler);
                    metrics_changed = false;
                }
                std::this_thread::sleep_for(options_.poll_interval);
                continue;
            }
            {
                std::lock_guard lock(metrics_mutex_);
                ++metrics_.frames_seen;
                metrics_changed = true;
            }
            const auto age = options_.monotonic_now() -
                captured->timing.arrival_time;
            if (age < media::MonotonicTime::zero() ||
                age > options_.maximum_frame_age) {
                {
                    std::lock_guard lock(metrics_mutex_);
                    ++metrics_.frames_stale;
                }
                publish_metrics(metrics_handler);
                metrics_changed = false;
                continue;
            }
            auto context = context_provider(*captured);
            if (!context || !valid_context(*context) ||
                !valid_note_targets(*context)) {
                {
                    std::lock_guard lock(metrics_mutex_);
                    ++metrics_.frames_without_context;
                }
                publish_metrics(metrics_handler);
                metrics_changed = false;
                continue;
            }
            const auto started = std::chrono::steady_clock::now();
            std::optional<ProjectFretboardCalibration> frame_calibration;
            try {
                frame_calibration = calibration_for_frame(*context, *captured);
            } catch (const std::exception& exception) {
                {
                    std::lock_guard lock(metrics_mutex_);
                    ++metrics_.worker_errors;
                    metrics_.last_error =
                        std::string("Could not resolve frame calibration: ") +
                        exception.what();
                }
                publish_metrics(metrics_handler);
                metrics_changed = false;
                return;
            }
            if (!frame_calibration) {
                {
                    std::lock_guard lock(metrics_mutex_);
                    ++metrics_.frames_without_calibration;
                }
                publish_metrics(metrics_handler);
                metrics_changed = false;
                continue;
            }
            auto inferred = infer_positions(
                *backend_, *captured, *context, *frame_calibration, options_);
            const auto elapsed = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - started).count();
            if (const auto* failure = std::get_if<InferenceError>(&inferred)) {
                {
                    std::lock_guard lock(metrics_mutex_);
                    ++metrics_.model_errors;
                    metrics_.last_error = failure->message;
                }
                publish_metrics(metrics_handler);
                return;
            }
            const auto positions = std::move(
                std::get<std::vector<VisualFingeringCandidate>>(inferred));
            std::vector<VisualFingeringObservation> observations;
            for (const auto& note : context->notes) {
                const auto match = media::audio_frame_to_video_frame(
                    context->segment, context->mapping,
                    note.audio_onset_frame, context->audio_sample_rate);
                if (!match ||
                    captured->timing.frame_index < match->first_possible_frame ||
                    captured->timing.frame_index > match->last_possible_frame) {
                    continue;
                }
                observations.push_back(make_observation(
                    *backend_, *context, note, *match, *frame_calibration,
                    positions));
            }
            for (auto& observation : observations) {
                observation_handler(std::move(observation));
            }
            {
                std::lock_guard lock(metrics_mutex_);
                ++metrics_.frames_inferred;
                metrics_.observations_emitted += observations.size();
                metrics_.last_inference_milliseconds = elapsed;
            }
            publish_metrics(metrics_handler);
            metrics_changed = false;
        }
    } catch (const std::exception& exception) {
        {
            std::lock_guard lock(metrics_mutex_);
            ++metrics_.worker_errors;
            metrics_.last_error =
                std::string("Visual analysis worker failed: ") +
                exception.what();
        }
        publish_metrics(metrics_handler);
    } catch (...) {
        {
            std::lock_guard lock(metrics_mutex_);
            ++metrics_.worker_errors;
            metrics_.last_error = "Unknown visual analysis worker failure.";
        }
        publish_metrics(metrics_handler);
    }
}

} // namespace transcribe::visual
