#include "project_video_resource.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <string>

namespace transcribe::gui {
namespace {

bool parse_unsigned(std::wstring_view text, std::uint64_t& value) {
    if (text.empty()) return false;
    std::string ascii;
    ascii.reserve(text.size());
    for (const wchar_t character : text) {
        if (character < L'0' || character > L'9') return false;
        ascii.push_back(static_cast<char>(character));
    }
    const auto [end, error] = std::from_chars(
        ascii.data(), ascii.data() + ascii.size(), value);
    return error == std::errc{} && end == ascii.data() + ascii.size();
}

} // namespace

std::optional<std::size_t> project_video_asset_index(
    std::wstring_view request_path, std::size_t registered_video_count) {
    constexpr std::wstring_view route = L"/project-video/";
    if (!request_path.starts_with(route)) return std::nullopt;
    const auto index_text = request_path.substr(route.size());
    if (index_text.empty() ||
        index_text.find_first_of(L"/\\?#%:") != std::wstring_view::npos) {
        return std::nullopt;
    }
    std::uint64_t index = 0;
    if (!parse_unsigned(index_text, index) ||
        index >= registered_video_count ||
        index > std::numeric_limits<std::size_t>::max()) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(index);
}

ProjectVideoRangeResult parse_project_video_range(
    std::wstring_view header_value, std::uint64_t asset_size) {
    if (header_value.empty()) return {};
    constexpr std::wstring_view prefix = L"bytes=";
    if (!header_value.starts_with(prefix) || asset_size == 0) {
        return {ProjectVideoRangeKind::Invalid, {}};
    }
    const auto value = header_value.substr(prefix.size());
    if (value.empty() || value.find_first_of(L", \t\r\n") !=
                             std::wstring_view::npos) {
        return {ProjectVideoRangeKind::Invalid, {}};
    }
    const auto dash = value.find(L'-');
    if (dash == std::wstring_view::npos ||
        value.find(L'-', dash + 1) != std::wstring_view::npos) {
        return {ProjectVideoRangeKind::Invalid, {}};
    }
    const auto first_text = value.substr(0, dash);
    const auto last_text = value.substr(dash + 1);
    std::uint64_t first = 0;
    std::uint64_t last = 0;
    if (first_text.empty()) {
        std::uint64_t suffix_length = 0;
        if (!parse_unsigned(last_text, suffix_length) || suffix_length == 0) {
            return {ProjectVideoRangeKind::Invalid, {}};
        }
        const auto length = std::min(suffix_length, asset_size);
        first = asset_size - length;
        last = asset_size - 1;
    } else {
        if (!parse_unsigned(first_text, first) || first >= asset_size) {
            return {ProjectVideoRangeKind::Invalid, {}};
        }
        if (last_text.empty()) {
            last = asset_size - 1;
        } else if (!parse_unsigned(last_text, last) || last < first) {
            return {ProjectVideoRangeKind::Invalid, {}};
        } else {
            last = std::min(last, asset_size - 1);
        }
    }
    return {ProjectVideoRangeKind::Valid, {first, last}};
}

} // namespace transcribe::gui
