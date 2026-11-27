#include "transcribe/live_fingering.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <vector>

namespace transcribe {

void validate_live_fingering_position(const live::LiveNote& note,
                                     int string_number, int fret,
                                     const GuitarTabOptions& options) {
    const auto tuning = configured_tuning(options);
    if (tuning.empty() || tuning.size() > maximum_guitar_strings ||
        string_number < 1 ||
        static_cast<std::size_t>(string_number) > tuning.size() ||
        fret < 0 || fret > options.maximum_fret ||
        (options.search.physical_fret_count &&
         fret + options.capo_fret > *options.search.physical_fret_count) ||
        tuning[static_cast<std::size_t>(string_number - 1)] +
                options.capo_fret + fret != note.midi_pitch) {
        throw std::invalid_argument(
            "The selected string and fret do not match the note pitch.");
    }
}

void validate_live_fingering_assignments(
    const live::TranscriptionDocument& document,
    const LiveFingeringAssignments& assignments,
    const GuitarTabOptions& options) {
    const auto tuning = configured_tuning(options);
    if (tuning.empty() || tuning.size() > maximum_guitar_strings) {
        throw std::invalid_argument("Live fingering tuning must contain 1-12 strings.");
    }

    using Interval = std::pair<std::uint64_t, std::uint64_t>;
    std::vector<std::vector<Interval>> occupied(tuning.size());
    for (const auto& [id, position] : assignments) {
        const auto note = document.note(id);
        if (!note || note->state == EventLifecycle::Rejected) continue;

        const auto [string_number, fret] = position;
        validate_live_fingering_position(*note, string_number, fret, options);
        occupied[static_cast<std::size_t>(string_number - 1)].push_back(
            {note->onset_frame,
             note->offset_frame.value_or(std::numeric_limits<std::uint64_t>::max())});
    }

    for (auto& string_intervals : occupied) {
        std::sort(string_intervals.begin(), string_intervals.end());
        for (std::size_t i = 1; i < string_intervals.size(); ++i) {
            if (string_intervals[i].first < string_intervals[i - 1].second) {
                throw std::invalid_argument(
                    "Live edit assigns overlapping notes to the same string.");
            }
        }
    }
}

} // namespace transcribe
