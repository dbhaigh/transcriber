#pragma once

#include "transcribe/guitar_tab.hpp"
#include "transcribe/live.hpp"

#include <string>
#include <unordered_map>
#include <utility>

namespace transcribe {

using LiveFingeringAssignments =
    std::unordered_map<std::string, std::pair<int, int>>;

void validate_live_fingering_position(const live::LiveNote& note,
                                     int string_number, int fret,
                                     const GuitarTabOptions& options);

void validate_live_fingering_assignments(
    const live::TranscriptionDocument& document,
    const LiveFingeringAssignments& assignments,
    const GuitarTabOptions& options);

} // namespace transcribe
