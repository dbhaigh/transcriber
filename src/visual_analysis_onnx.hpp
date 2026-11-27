#pragma once

#include "transcribe/visual_analysis.hpp"

namespace transcribe::visual::detail {

std::unique_ptr<VisualAnalysisBackend> make_onnx_visual_backend(
    const VisualModelDefinition& definition);

} // namespace transcribe::visual::detail
