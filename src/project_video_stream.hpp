#pragma once

#include <cstdint>
#include <filesystem>

#include <objidl.h>

namespace transcribe::gui {

HRESULT open_project_video_range_stream(
    const std::filesystem::path& path, std::uint64_t first,
    std::uint64_t length, IStream** stream);

} // namespace transcribe::gui
