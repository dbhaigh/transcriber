#pragma once

#include "transcribe/score.hpp"
#include "transcribe/audio.hpp"
#include "transcribe/media_sync.hpp"
#include "transcribe/visual_fingering.hpp"

#include <cstdint>
#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transcribe {

inline constexpr std::uint32_t project_schema_version = 6;
inline constexpr std::size_t maximum_project_bytes = 64U * 1024U * 1024U;
inline constexpr std::size_t maximum_project_videos = 64;

enum class ProjectAudioPolicy { ScoreOnly, ExternalReference, ProjectCopy };

struct ProjectAudio {
    ProjectAudioPolicy policy{ProjectAudioPolicy::ScoreOnly};
    std::string reference_path;
    bool relative_to_project{};
    std::uint32_t sample_rate{};
    std::uint32_t channels{1};
    std::uint64_t frame_count{};
    std::string original_reference;
};

enum class ProjectVideoPolicy { ExternalReference, ProjectCopy };

struct ProjectVideoCalibration {
    std::vector<media::CalibrationEvent> events;
    std::uint32_t audio_sample_rate{};
    bool drift_estimated{};
    double audio_onset_uncertainty_seconds{};
};

struct ProjectVideoSegment {
    media::MediaStreamId stream_id;
    std::uint64_t epoch{};
    std::uint64_t first_frame{};
    std::uint64_t frame_count{};
    media::MonotonicTime first_presentation_time{};
    media::MonotonicTime last_presentation_time{};
    media::ClockMapping clock_mapping;
    std::optional<ProjectVideoCalibration> calibration;
    std::optional<media::ClockMapping> manual_adjustment_prior;
};

enum class ProjectVideoGapKind { DroppedFrame, Discontinuity };

struct ProjectVideoGap {
    std::uint64_t epoch{};
    std::uint64_t frame_index{};
    ProjectVideoGapKind kind{ProjectVideoGapKind::DroppedFrame};
};

struct ProjectVideo {
    std::string id;
    ProjectVideoPolicy policy{ProjectVideoPolicy::ExternalReference};
    std::string reference_path;
    bool relative_to_project{};
    std::string container;
    std::string codec;
    std::uint32_t width{};
    std::uint32_t height{};
    double nominal_fps{};
    std::uint64_t frame_count{};
    double duration_seconds{};
    std::uint64_t file_size_bytes{};
    std::int64_t modified_time_milliseconds{};
    std::vector<ProjectVideoSegment> segments;
    std::vector<ProjectVideoGap> gaps;
    std::optional<std::string> camera_description;
    std::optional<ProjectFretboardCalibration> fretboard_calibration;
};

enum class ProjectVideoAvailability {
    Available,
    Missing,
    NotRegularFile,
    IdentityMismatch,
    Unavailable
};

struct ProjectVideoStatus {
    ProjectVideoAvailability availability{ProjectVideoAvailability::Unavailable};
    std::filesystem::path path;
    std::string message;
};

struct ProjectAnalysisSettings {
    std::string backend_identifier{"builtin:yin"};
    std::string model_identifier{"builtin:yin"};
    std::string model_reference;
    std::string instrument_prior{"auto"};
    std::string live_backend{"yin"};
    bool tempo_automatic{true};
    bool meter_automatic{true};
    bool key_automatic{true};
    bool polyphonic{};
    bool fast_preview{};
    bool preserve_expressive_timing{};
    double latency_ms{30.0};
    std::string quantization{"legacy"};
    double quantization_strength{1.0};
    double minimum_rhythm_evidence{0.65};
    bool retain_review_evidence{};
    bool bounded_inference{};
    std::size_t fingering_alternatives{5};
    int maximum_fret{24};
    int preferred_position{5};
    double visual_disagreement_cost{};
    std::string provider{"cpu"};
    std::string model_version;
};

struct ProjectAnnotation {
    std::string id;
    std::string note_id;
    std::string text;
};

struct ProjectFingeringPosition {
    std::string note_id;
    int string_number{};
    int fret{};
};

struct ProjectFingeringAlternative {
    double cost{};
    std::array<double, 10> cost_components{};
    std::vector<ProjectFingeringPosition> positions;
};

struct ProjectExportStatus {
    std::string format;
    std::string path;
    std::uint64_t score_revision{};
    bool success{};
    std::string error;
};

struct ProjectDocument {
    std::uint32_t schema_version{project_schema_version};
    std::string id;
    std::string title{"Untitled project"};
    std::string last_saved_path;
    ProjectAudio audio;
    std::vector<ProjectVideo> videos;
    ProjectAnalysisSettings analysis;
    ScoreDocument score;
    std::vector<ProjectExportStatus> exports;
    std::vector<ProjectAnnotation> annotations;
    std::vector<ProjectFingeringAlternative> fingering_alternatives;
    std::vector<VisualFingeringObservation> visual_fingering_observations;
    bool fingering_alternatives_truncated{};
};

void validate_project_document(const ProjectDocument& project);
std::string serialize_project_document(const ProjectDocument& project);
ProjectDocument deserialize_project_document(std::string_view json);
std::filesystem::path resolve_project_audio_path(
    const ProjectDocument& project, const std::filesystem::path& project_path);
std::filesystem::path resolve_project_video_path(
    const ProjectVideo& video, const std::filesystem::path& project_path);
ProjectVideoStatus inspect_project_video(
    const ProjectVideo& video, const std::filesystem::path& project_path);
ProjectVideo identify_project_video(const std::filesystem::path& path,
                                    ProjectVideo video);
void save_project_file_atomic(const std::filesystem::path& path,
                              const ProjectDocument& project);
ProjectDocument load_project_file(const std::filesystem::path& path);
ProjectDocument save_project_with_audio_copy(
    const std::filesystem::path& path, ProjectDocument project,
    const std::filesystem::path& source_audio);
ProjectDocument save_project_with_live_audio(
    const std::filesystem::path& path, ProjectDocument project, const AudioBuffer& audio);
void relink_project_audio(ProjectDocument& project,
                          const std::filesystem::path& project_path,
                          const std::filesystem::path& source_audio);
void relink_project_video(ProjectDocument& project, std::string_view video_id,
                          const std::filesystem::path& project_path,
                          const std::filesystem::path& source_video);
void apply_project_video_calibration(
    ProjectDocument& project, std::string_view video_id, std::uint64_t epoch,
    const media::CalibrationEstimate& estimate, std::uint32_t audio_sample_rate);
void nudge_project_video_clock(ProjectDocument& project,
                               std::string_view video_id, std::uint64_t epoch,
                               double offset_seconds);
void undo_project_video_clock_nudge(ProjectDocument& project,
                                    std::string_view video_id, std::uint64_t epoch);
void set_project_video_fretboard_calibration(
    ProjectDocument& project, std::string_view video_id,
    ProjectFretboardCalibration calibration);
void clear_project_video_fretboard_calibration(
    ProjectDocument& project, std::string_view video_id);
void set_project_visual_fingering_observation(
    ProjectDocument& project, VisualFingeringObservation observation);
void remove_project_visual_fingering_observation(
    ProjectDocument& project, std::string_view observation_id);
ProjectDocument save_project_with_video_copy(
    const std::filesystem::path& path, ProjectDocument project,
    ProjectVideo video, const std::filesystem::path& source_video);
void write_audio_wav_atomic(const std::filesystem::path& path,
                            const AudioBuffer& audio);

} // namespace transcribe
