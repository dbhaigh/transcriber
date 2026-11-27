#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace transcribe {

struct ProjectFretboardPoint {
    double x{};
    double y{};
};

struct ProjectFretboardCalibration {
    std::uint64_t reference_epoch{};
    std::uint64_t reference_frame{};
    std::uint32_t reference_fret{12};
    std::uint32_t string_count{6};
    ProjectFretboardPoint nut_bass_edge;
    ProjectFretboardPoint nut_treble_edge;
    ProjectFretboardPoint reference_treble_edge;
    ProjectFretboardPoint reference_bass_edge;
};

enum class VisualFingeringObservationState { Visible, Occluded, Unknown };

struct VisualFingeringCandidate {
    int string_number{};
    int fret{};
    std::optional<double> raw_score;
};

struct VisualFingeringObservation {
    std::string id;
    std::string note_id;
    std::string video_id;
    std::uint64_t epoch{};
    std::uint64_t first_frame{};
    std::uint64_t last_frame{};
    VisualFingeringObservationState state{VisualFingeringObservationState::Unknown};
    std::string source{"Manual"};
    std::vector<VisualFingeringCandidate> candidates;
    std::optional<ProjectFretboardCalibration> calibration;
};

struct IndexedVisualFingeringObservation {
    std::size_t note_index{};
    VisualFingeringObservation observation;
};

struct RejectedVisualFingeringCandidate {
    std::string observation_id;
    VisualFingeringCandidate candidate;
};

} // namespace transcribe
