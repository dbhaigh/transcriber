#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace transcribe::gui {

struct ProjectVideoByteRange {
    std::uint64_t first{};
    std::uint64_t last{};
};

enum class ProjectVideoRangeKind { None, Valid, Invalid };

struct ProjectVideoRangeResult {
    ProjectVideoRangeKind kind{ProjectVideoRangeKind::None};
    ProjectVideoByteRange range;
};

std::optional<std::size_t> project_video_asset_index(
    std::wstring_view request_path, std::size_t registered_video_count);

ProjectVideoRangeResult parse_project_video_range(
    std::wstring_view header_value, std::uint64_t asset_size);

} // namespace transcribe::gui
