#pragma once

#include "transcribe/inference.hpp"
#include "transcribe/media_sync.hpp"
#include "transcribe/project.hpp"
#include "transcribe/video_capture.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>

namespace transcribe::visual {

inline constexpr std::uint32_t visual_model_contract_version = 1;

struct VisualModelDefinition {
    std::uint32_t contract_version{visual_model_contract_version};
    std::string id;
    std::filesystem::path path;
    std::string input_tensor{"input"};
    std::string output_tensor{"landmarks"};
    std::uint32_t input_width{256};
    std::uint32_t input_height{256};
    std::string sha256;
    std::string provenance;
    std::string license;
};

struct VisualModelMetadata {
    VisualModelDefinition definition;
    std::string input_contract{"float32 NHWC RGB in [0,1]"};
    std::string output_contract{"float32 [1,landmarks,3] normalized x,y,raw score"};
    std::vector<TensorContract> inputs;
    std::vector<TensorContract> outputs;
};

struct VisualModelResources {
    bool loaded{};
    std::uintmax_t model_file_bytes{};
    std::size_t completed_inferences{};
    double last_inference_seconds{};
};

struct VisualLandmark {
    double x{};
    double y{};
    double raw_score{};
};

struct VisualAnalysisOutput {
    std::vector<VisualLandmark> fingertips;
};

class VisualAnalysisBackend {
public:
    virtual ~VisualAnalysisBackend() = default;
    virtual const VisualModelMetadata& metadata() const noexcept = 0;
    virtual ModelOperation load() = 0;
    virtual void release() noexcept = 0;
    virtual InferenceResult<VisualAnalysisOutput> infer(
        const video::VideoFrameBuffer& frame) = 0;
    virtual VisualModelResources resources() const noexcept = 0;
};

class VisualModelRegistry {
public:
    using Factory = std::function<std::unique_ptr<VisualAnalysisBackend>(
        const VisualModelDefinition&)>;

    ModelOperation add(VisualModelDefinition definition, Factory factory);
    ModelOperation add_onnx(VisualModelDefinition definition);
    std::vector<VisualModelDefinition> discover() const;
    InferenceResult<std::unique_ptr<VisualAnalysisBackend>> create(
        const std::string& id) const;

private:
    struct Entry {
        VisualModelDefinition definition;
        Factory factory;
    };
    std::vector<Entry> entries_;
};

struct VisualAnalysisNote {
    std::string id;
    int midi_pitch{};
    std::uint64_t audio_onset_frame{};
};

using VisualCalibrationProvider = std::function<
    std::optional<ProjectFretboardCalibration>(const video::CapturedVideoFrame&)>;

struct VisualAnalysisContext {
    std::string video_id;
    ProjectFretboardCalibration calibration;
    VisualCalibrationProvider calibration_for_frame;
    media::MediaSegment segment;
    media::ClockMapping mapping;
    std::uint32_t audio_sample_rate{};
    std::vector<int> open_string_midi;
    int capo_fret{};
    std::vector<VisualAnalysisNote> notes;
};

struct VisualAnalysisOptions {
    double minimum_raw_score{0.2};
    std::chrono::milliseconds maximum_frame_age{250};
    std::chrono::milliseconds poll_interval{2};
    std::function<media::MonotonicTime()> monotonic_now;
};

struct VisualAnalysisMetrics {
    std::uint64_t frames_seen{};
    std::uint64_t frames_inferred{};
    std::uint64_t frames_stale{};
    std::uint64_t frames_without_context{};
    std::uint64_t frames_without_calibration{};
    std::uint64_t frames_superseded{};
    std::uint64_t model_errors{};
    std::uint64_t worker_errors{};
    std::uint64_t callback_errors{};
    std::uint64_t observations_emitted{};
    double last_inference_milliseconds{};
    std::string last_error;
};

using VisualContextProvider = std::function<
    std::optional<VisualAnalysisContext>(const video::CapturedVideoFrame&)>;
using VisualObservationHandler =
    std::function<void(VisualFingeringObservation)>;
using VisualMetricsHandler = std::function<void(const VisualAnalysisMetrics&)>;

struct VisualOfflineResult {
    std::vector<VisualFingeringObservation> observations;
    std::size_t notes_without_frame{};
    std::size_t notes_without_calibration{};
    std::size_t unique_frames_analyzed{};
};

using VisualFrameLookup = std::function<
    std::optional<video::CapturedVideoFrame>(const media::VideoFrameMatch&)>;

std::optional<VisualFingeringCandidate> map_fingertip_to_position(
    const ProjectFretboardCalibration& calibration,
    const VisualLandmark& landmark);

InferenceResult<VisualOfflineResult> analyze_offline(
    VisualAnalysisBackend& backend,
    const VisualAnalysisContext& context,
    const VisualFrameLookup& frame_lookup,
    const VisualAnalysisOptions& options = {});

class VisualAnalysisWorker {
public:
    explicit VisualAnalysisWorker(
        std::unique_ptr<VisualAnalysisBackend> backend,
        VisualAnalysisOptions options = {});
    ~VisualAnalysisWorker();

    VisualAnalysisWorker(const VisualAnalysisWorker&) = delete;
    VisualAnalysisWorker& operator=(const VisualAnalysisWorker&) = delete;

    // The source must outlive this worker and be stopped after stop() returns.
    ModelOperation start(video::VideoCaptureSource& source,
                         VisualContextProvider context_provider,
                         VisualObservationHandler observation_handler,
                         VisualMetricsHandler metrics_handler = {});
    void stop() noexcept;
    VisualAnalysisMetrics metrics() const;

private:
    void run(std::stop_token stop_token,
             video::VideoCaptureSource& source,
             VisualContextProvider context_provider,
             VisualObservationHandler observation_handler,
             VisualMetricsHandler metrics_handler);
    void publish_metrics(const VisualMetricsHandler& handler);

    std::unique_ptr<VisualAnalysisBackend> backend_;
    VisualAnalysisOptions options_;
    mutable std::mutex metrics_mutex_;
    VisualAnalysisMetrics metrics_;
    std::jthread worker_;
};

} // namespace transcribe::visual
