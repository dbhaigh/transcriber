#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "visual_analysis_onnx.hpp"

#include <windows.h>
#include <bcrypt.h>
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cmath>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace transcribe::visual::detail {
namespace {

using Clock = std::chrono::steady_clock;

struct CngHashHandles {
    BCRYPT_ALG_HANDLE algorithm{};
    BCRYPT_HASH_HANDLE hash{};

    ~CngHashHandles() {
        if (hash) BCryptDestroyHash(hash);
        if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    }
};

std::string sha256_file(const std::filesystem::path& path) {
    CngHashHandles handles;
    std::vector<UCHAR> hash_object;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
            &handles.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        throw std::runtime_error("Windows CNG could not open SHA-256.");
    }
    DWORD object_length{};
    DWORD result_length{};
    if (!BCRYPT_SUCCESS(BCryptGetProperty(
            handles.algorithm, BCRYPT_OBJECT_LENGTH,
            reinterpret_cast<PUCHAR>(&object_length), sizeof(object_length),
            &result_length, 0))) {
        throw std::runtime_error("Windows CNG could not read SHA-256 requirements.");
    }
    hash_object.resize(object_length);
    if (!BCRYPT_SUCCESS(BCryptCreateHash(
            handles.algorithm, &handles.hash, hash_object.data(), object_length,
            nullptr, 0, 0))) {
        throw std::runtime_error("Windows CNG could not create SHA-256.");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("Could not open the declared visual model file.");
    }
    std::array<char, 64 * 1024> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0 && !BCRYPT_SUCCESS(BCryptHashData(
                handles.hash, reinterpret_cast<PUCHAR>(buffer.data()),
                static_cast<ULONG>(count), 0))) {
            throw std::runtime_error("Windows CNG could not hash the visual model.");
        }
    }
    if (!input.eof()) {
        throw std::runtime_error("Could not read the declared visual model file.");
    }
    std::array<UCHAR, 32> digest{};
    if (!BCRYPT_SUCCESS(BCryptFinishHash(handles.hash, digest.data(),
                                         static_cast<ULONG>(digest.size()), 0))) {
        throw std::runtime_error("Windows CNG could not finish SHA-256.");
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(digest.size() * 2);
    for (const auto byte : digest) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 0x0f]);
    }
    return result;
}

Ort::Env& environment() {
    static Ort::Env value(ORT_LOGGING_LEVEL_WARNING, "transcriber-visual-analysis");
    return value;
}

double clamp_channel(double value) {
    return std::clamp(value, 0.0, 255.0);
}

void write_pixel(std::vector<float>& rgb, std::uint32_t width,
                 std::uint32_t x, std::uint32_t y,
                 double red, double green, double blue) {
    const auto index =
        (static_cast<std::size_t>(y) * width + x) * 3;
    rgb[index] = static_cast<float>(clamp_channel(red) / 255.0);
    rgb[index + 1] = static_cast<float>(clamp_channel(green) / 255.0);
    rgb[index + 2] = static_cast<float>(clamp_channel(blue) / 255.0);
}

std::vector<float> convert_to_rgb(const video::VideoFrameBuffer& frame) {
    const auto width = frame.format.width;
    const auto height = frame.format.height;
    if (width == 0 || height == 0 || width > 16384 || height > 16384 ||
        frame.stride == 0 || frame.stride == std::numeric_limits<std::int32_t>::min()) {
        throw std::invalid_argument("Visual model received invalid frame dimensions or stride.");
    }
    const auto stride = static_cast<std::size_t>(std::abs(frame.stride));
    const auto packed_bytes = frame.format.subtype == "RGB32" ? 4U :
        frame.format.subtype == "RGB24" ? 3U :
        frame.format.subtype == "YUY2" ? 2U :
        frame.format.subtype == "NV12" ? 1U : 0U;
    if (packed_bytes == 0 || stride < static_cast<std::size_t>(width) * packed_bytes) {
        throw std::invalid_argument(
            "Visual ONNX contract supports RGB32, RGB24, YUY2 and NV12 frames.");
    }
    if ((frame.format.subtype == "NV12" &&
         ((width & 1U) != 0 || (height & 1U) != 0)) ||
        (frame.format.subtype == "YUY2" && (width & 1U) != 0)) {
        throw std::invalid_argument(
            "NV12 frames must have even width and height; YUY2 width must be even.");
    }
    const auto y_plane_bytes = stride * height;
    const auto chroma_rows = (static_cast<std::size_t>(height) + 1) / 2;
    if (frame.bytes.size() < y_plane_bytes ||
        (frame.format.subtype == "NV12" &&
         frame.bytes.size() < y_plane_bytes + stride * chroma_rows)) {
        throw std::invalid_argument("Visual model received a truncated camera frame.");
    }
    const auto pixel_count = static_cast<std::size_t>(width) * height;
    if (pixel_count > 16U * 1024U * 1024U) {
        throw std::length_error("Camera frame exceeds the visual analysis pixel limit.");
    }
    std::vector<float> rgb(pixel_count * 3);
    const auto* bytes = reinterpret_cast<const unsigned char*>(frame.bytes.data());
    const auto row_index = [height, &frame](std::uint32_t y) {
        return frame.stride < 0 ? height - 1 - y : y;
    };
    for (std::uint32_t y = 0; y < height; ++y) {
        const auto row = static_cast<std::size_t>(row_index(y)) * stride;
        if (frame.format.subtype == "RGB32" ||
            frame.format.subtype == "RGB24") {
            const auto bytes_per_pixel = frame.format.subtype == "RGB32" ? 4U : 3U;
            for (std::uint32_t x = 0; x < width; ++x) {
                const auto offset = row + static_cast<std::size_t>(x) *
                    bytes_per_pixel;
                write_pixel(rgb, width, x, y, bytes[offset + 2],
                            bytes[offset + 1], bytes[offset]);
            }
        } else if (frame.format.subtype == "YUY2") {
            const auto* source = bytes + row;
            for (std::uint32_t x = 0; x < width; x += 2) {
                const auto offset = static_cast<std::size_t>(x) * 2;
                const double u = source[offset + 1] - 128.0;
                const double v = source[offset + 3] - 128.0;
                const auto convert = [&](std::uint32_t px, double luma) {
                    const double c = luma - 16.0;
                    write_pixel(rgb, width, px, y,
                        1.164 * c + 1.596 * v,
                        1.164 * c - 0.392 * u - 0.813 * v,
                        1.164 * c + 2.017 * u);
                };
                convert(x, source[offset]);
                if (x + 1 < width) convert(x + 1, source[offset + 2]);
            }
        } else {
            const auto* y_plane = bytes + row;
            const auto uv_row_index = frame.stride < 0
                ? chroma_rows - 1 - static_cast<std::size_t>(y / 2)
                : static_cast<std::size_t>(y / 2);
            const auto* uv_plane = bytes + y_plane_bytes + uv_row_index * stride;
            for (std::uint32_t x = 0; x < width; ++x) {
                const auto uv = static_cast<std::size_t>(x & ~1U);
                const double u = uv_plane[uv] - 128.0;
                const double v = uv_plane[uv + 1] - 128.0;
                const double c = static_cast<double>(y_plane[x]) - 16.0;
                write_pixel(rgb, width, x, y,
                    1.164 * c + 1.596 * v,
                    1.164 * c - 0.392 * u - 0.813 * v,
                    1.164 * c + 2.017 * u);
            }
        }
    }
    return rgb;
}

std::vector<float> resize_rgb(const std::vector<float>& source,
                              std::uint32_t source_width,
                              std::uint32_t source_height,
                              std::uint32_t target_width,
                              std::uint32_t target_height) {
    std::vector<float> resized(
        static_cast<std::size_t>(target_width) * target_height * 3);
    for (std::uint32_t y = 0; y < target_height; ++y) {
        const auto source_y = std::min(source_height - 1,
            static_cast<std::uint32_t>(
                static_cast<std::uint64_t>(y) * source_height / target_height));
        for (std::uint32_t x = 0; x < target_width; ++x) {
            const auto source_x = std::min(source_width - 1,
                static_cast<std::uint32_t>(
                    static_cast<std::uint64_t>(x) * source_width / target_width));
            const auto source_index =
                (static_cast<std::size_t>(source_y) * source_width + source_x) * 3;
            const auto target_index =
                (static_cast<std::size_t>(y) * target_width + x) * 3;
            std::copy_n(source.begin() + static_cast<std::ptrdiff_t>(source_index),
                        3, resized.begin() +
                            static_cast<std::ptrdiff_t>(target_index));
        }
    }
    return resized;
}

class OnnxVisualBackend final : public VisualAnalysisBackend {
public:
    explicit OnnxVisualBackend(VisualModelDefinition definition) {
        metadata_.definition = std::move(definition);
        metadata_.inputs.push_back({
            metadata_.definition.input_tensor, "float32",
            {1, metadata_.definition.input_height,
             metadata_.definition.input_width, 3}});
        metadata_.outputs.push_back({
            metadata_.definition.output_tensor, "float32", {1, -1, 3}});
    }

    const VisualModelMetadata& metadata() const noexcept override {
        return metadata_;
    }

    ModelOperation load() override {
        release();
        try {
            const auto size = std::filesystem::file_size(metadata_.definition.path);
            if (size == 0 || size > 2ULL * 1024 * 1024 * 1024) {
                throw std::invalid_argument(
                    "Visual model size must be from 1 byte to 2 GiB.");
            }
            auto actual_hash = sha256_file(metadata_.definition.path);
            auto expected_hash = metadata_.definition.sha256;
            std::transform(expected_hash.begin(), expected_hash.end(),
                           expected_hash.begin(), [](unsigned char ch) {
                               return static_cast<char>(std::tolower(ch));
                           });
            if (actual_hash != expected_hash) {
                throw std::invalid_argument(
                    "Visual model SHA-256 does not match the declared hash.");
            }
            Ort::SessionOptions options;
            options.SetIntraOpNumThreads(1);
            options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_EXTENDED);
            session_ = std::make_unique<Ort::Session>(
                environment(), metadata_.definition.path.c_str(), options);
            if (session_->GetInputCount() != 1 || session_->GetOutputCount() != 1) {
                throw std::invalid_argument(
                    "Visual ONNX contract requires exactly one input and one output tensor.");
            }
            Ort::AllocatorWithDefaultOptions allocator;
            const auto input_name =
                session_->GetInputNameAllocated(0, allocator);
            const auto output_name =
                session_->GetOutputNameAllocated(0, allocator);
            if (metadata_.definition.input_tensor != input_name.get() ||
                metadata_.definition.output_tensor != output_name.get()) {
                throw std::invalid_argument(
                    "Visual model tensor names do not match the declared contract.");
            }
            validate_tensor(session_->GetInputTypeInfo(0),
                            ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
                            {1, static_cast<std::int64_t>(
                                    metadata_.definition.input_height),
                             static_cast<std::int64_t>(
                                    metadata_.definition.input_width), 3},
                            "input");
            validate_tensor(session_->GetOutputTypeInfo(0),
                            ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
                            {1, -1, 3}, "output");
            resources_.loaded = true;
            resources_.model_file_bytes = size;
            return std::monostate{};
        } catch (const std::exception& exception) {
            release();
            return InferenceError{
                InferenceErrorCode::ModelLoad,
                "Could not load visual ONNX model '" +
                    metadata_.definition.id + "': " + exception.what()};
        }
    }

    void release() noexcept override {
        session_.reset();
        resources_ = {};
    }

    InferenceResult<VisualAnalysisOutput> infer(
        const video::VideoFrameBuffer& frame) override {
        if (!session_ || !resources_.loaded) {
            return InferenceError{InferenceErrorCode::NotLoaded,
                                  "Load the visual ONNX model before inference."};
        }
        const auto start = Clock::now();
        try {
            auto rgb = convert_to_rgb(frame);
            auto input = resize_rgb(
                rgb, frame.format.width, frame.format.height,
                metadata_.definition.input_width,
                metadata_.definition.input_height);
            const std::array<std::int64_t, 4> shape{
                1, static_cast<std::int64_t>(metadata_.definition.input_height),
                static_cast<std::int64_t>(metadata_.definition.input_width), 3};
            auto memory = Ort::MemoryInfo::CreateCpu(
                OrtArenaAllocator, OrtMemTypeDefault);
            auto tensor = Ort::Value::CreateTensor<float>(
                memory, input.data(), input.size(), shape.data(), shape.size());
            const char* input_names[]{metadata_.definition.input_tensor.c_str()};
            const char* output_names[]{metadata_.definition.output_tensor.c_str()};
            auto outputs = session_->Run(
                Ort::RunOptions{nullptr}, input_names, &tensor, 1,
                output_names, 1);
            if (outputs.size() != 1 || !outputs.front().IsTensor()) {
                throw std::runtime_error(
                    "Visual model did not return one float tensor.");
            }
            const auto info = outputs.front().GetTensorTypeAndShapeInfo();
            if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                throw std::runtime_error(
                    "Visual landmark output must use float32.");
            }
            const auto dimensions = info.GetShape();
            if (dimensions.size() != 3 || dimensions[0] != 1 ||
                dimensions[1] < 0 || dimensions[1] > 1024 ||
                dimensions[2] != 3) {
                throw std::runtime_error(
                    "Visual landmark output must have shape [1,landmarks,3] "
                    "with at most 1024 landmarks.");
            }
            const auto count = static_cast<std::size_t>(dimensions[1]);
            const auto* values = outputs.front().GetTensorData<float>();
            VisualAnalysisOutput result;
            result.fingertips.reserve(count);
            for (std::size_t index = 0; index < count; ++index) {
                const auto offset = index * 3;
                const VisualLandmark landmark{
                    values[offset], values[offset + 1], values[offset + 2]};
                if (!std::isfinite(landmark.x) ||
                    !std::isfinite(landmark.y) ||
                    !std::isfinite(landmark.raw_score) ||
                    landmark.x < 0 || landmark.x > 1 ||
                    landmark.y < 0 || landmark.y > 1 ||
                    landmark.raw_score < 0 || landmark.raw_score > 1) {
                    throw std::runtime_error(
                        "Visual model landmark values must be finite and normalized to [0,1].");
                }
                result.fingertips.push_back(landmark);
            }
            ++resources_.completed_inferences;
            resources_.last_inference_seconds =
                std::chrono::duration<double>(Clock::now() - start).count();
            return result;
        } catch (const std::exception& exception) {
            return InferenceError{
                InferenceErrorCode::Inference,
                "Visual ONNX inference failed: " +
                    std::string(exception.what())};
        }
    }

    VisualModelResources resources() const noexcept override {
        return resources_;
    }

private:
    static void validate_tensor(
        const Ort::TypeInfo& type,
        ONNXTensorElementDataType expected_type,
        const std::vector<std::int64_t>& expected_dimensions,
        const char* label) {
        if (type.GetONNXType() != ONNX_TYPE_TENSOR) {
            throw std::invalid_argument(
                std::string("Visual model ") + label + " must be a tensor.");
        }
        const auto info = type.GetTensorTypeAndShapeInfo();
        if (info.GetElementType() != expected_type) {
            throw std::invalid_argument(
                std::string("Visual model ") + label + " must be float32.");
        }
        const auto actual = info.GetShape();
        if (actual.size() != expected_dimensions.size()) {
            throw std::invalid_argument(
                std::string("Visual model ") + label + " tensor rank is invalid.");
        }
        for (std::size_t index = 0; index < actual.size(); ++index) {
            if (expected_dimensions[index] >= 0 &&
                actual[index] >= 0 &&
                actual[index] != expected_dimensions[index]) {
                throw std::invalid_argument(
                    std::string("Visual model ") + label +
                    " dimensions do not match the declared contract.");
            }
        }
    }

    VisualModelMetadata metadata_;
    VisualModelResources resources_;
    std::unique_ptr<Ort::Session> session_;
};

} // namespace

std::unique_ptr<VisualAnalysisBackend> make_onnx_visual_backend(
    const VisualModelDefinition& definition) {
    return std::make_unique<OnnxVisualBackend>(definition);
}

} // namespace transcribe::visual::detail
