#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "transcribe/video_recorder.hpp"

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string>
#include <utility>

namespace transcribe::video {
namespace {

using Microsoft::WRL::ComPtr;

constexpr DWORD video_stream =
    static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

void check_hresult(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        throw std::runtime_error(std::string(operation) + " failed with HRESULT " +
            std::to_string(static_cast<unsigned long>(result)) + ".");
    }
}

std::wstring wide_from_utf8(std::string_view value) {
    if (value.empty()) return {};
    const auto length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) {
        throw std::invalid_argument("Invalid UTF-8 video subtype.");
    }
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), result.data(),
                            length) != length) {
        throw std::runtime_error("Could not convert video subtype to UTF-16.");
    }
    return result;
}

std::string utf8_from_wide(std::wstring_view value) {
    if (value.empty()) return {};
    const auto length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) {
        throw std::runtime_error("Could not convert encoder identity to UTF-8.");
    }
    std::string result(static_cast<std::size_t>(length), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), result.data(),
                            length, nullptr, nullptr) != length) {
        throw std::runtime_error("Could not convert encoder identity to UTF-8.");
    }
    return result;
}

GUID subtype_guid(std::string_view name) {
    if (name == "NV12") return MFVideoFormat_NV12;
    if (name == "YUY2") return MFVideoFormat_YUY2;
    if (name == "RGB32") return MFVideoFormat_RGB32;
    if (name == "RGB24") return MFVideoFormat_RGB24;
    if (name == "H264" || name == "H.264") return MFVideoFormat_H264;
    const auto text = wide_from_utf8(name);
    GUID result{};
    if (text.empty() || FAILED(CLSIDFromString(text.c_str(), &result))) {
        throw std::invalid_argument("Unsupported Media Foundation video subtype.");
    }
    return result;
}

std::string allocated_attribute(IMFAttributes* attributes, REFGUID key) {
    LPWSTR value{};
    UINT32 length{};
    const auto status = attributes->GetAllocatedString(key, &value, &length);
    if (FAILED(status)) return {};
    const auto free_value = [](wchar_t* text) { CoTaskMemFree(text); };
    const std::unique_ptr<wchar_t, decltype(free_value)> owned(value, free_value);
    if (!value) return {};
    return utf8_from_wide(std::wstring_view(value, length));
}

void set_video_dimensions(IMFMediaType* type, const VideoFormat& format) {
    check_hresult(MFSetAttributeSize(type, MF_MT_FRAME_SIZE,
                                     format.width, format.height),
                  "Setting H.264 frame size");
    const auto numerator = static_cast<UINT32>(
        std::llround(format.frames_per_second * 1000.0));
    if (numerator == 0) {
        throw std::invalid_argument("The H.264 frame rate is too low.");
    }
    UINT32 denominator = 1000;
    const auto divisor = std::gcd(numerator, denominator);
    check_hresult(MFSetAttributeRatio(type, MF_MT_FRAME_RATE,
                                     numerator / divisor, denominator / divisor),
                  "Setting H.264 frame rate");
    check_hresult(MFSetAttributeRatio(type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1),
                  "Setting H.264 pixel aspect ratio");
    check_hresult(type->SetUINT32(MF_MT_INTERLACE_MODE,
                                  MFVideoInterlace_Progressive),
                  "Setting progressive video");
}

std::int64_t sample_duration_100ns(const VideoFormat& format) {
    return std::max<std::int64_t>(1, static_cast<std::int64_t>(
        std::llround(10'000'000.0 / format.frames_per_second)));
}

class MediaFoundationVideoEncoder final : public VideoEncoder {
public:
    ~MediaFoundationVideoEncoder() override {
        close_runtime();
    }

    VideoEncoderInfo begin(const std::filesystem::path& output_path,
                           const VideoFormat& input_format) override {
        if (writer_) throw std::logic_error("The Media Foundation encoder is already open.");
        if (input_format.width == 0 || input_format.height == 0 ||
            (input_format.width % 2) != 0 || (input_format.height % 2) != 0 ||
            !std::isfinite(input_format.frames_per_second) ||
            input_format.frames_per_second <= 0 ||
            input_format.frames_per_second > 1000) {
            throw std::invalid_argument("The H.264 input format is invalid.");
        }
        output_path_ = output_path;
        input_format_ = input_format;
        initialize_runtime();

        try {
            configure_writer(true);
        } catch (const std::exception& hardware_error) {
            writer_.Reset();
            std::error_code cleanup_error;
            std::filesystem::remove(output_path_, cleanup_error);
            try {
                configure_writer(false);
            } catch (const std::exception& software_error) {
                writer_.Reset();
                close_runtime();
                throw std::runtime_error(
                    std::string("Hardware-preferred and software H.264 setup both failed. Hardware: ") +
                    hardware_error.what() + " Software: " + software_error.what());
            }
        }
        return encoder_info_;
    }

    bool write_frame(const CapturedVideoFrame& frame,
                     media::MonotonicTime output_timestamp) override {
        if (!writer_ || finalized_) {
            throw std::logic_error("The Media Foundation video encoder is not writable.");
        }
        if (!frame.handle || frame.handle->bytes.empty() ||
            frame.handle->bytes.size() > std::numeric_limits<DWORD>::max() ||
            output_timestamp.count() < 0) {
            throw std::invalid_argument("The captured frame cannot be submitted to H.264.");
        }
        if (frame.handle->format.width != input_format_.width ||
            frame.handle->format.height != input_format_.height ||
            frame.handle->format.subtype != input_format_.subtype) {
            throw std::invalid_argument(
                "Camera format changed without reopening the video encoder.");
        }

        ComPtr<IMFMediaBuffer> buffer;
        const auto length = static_cast<DWORD>(frame.handle->bytes.size());
        check_hresult(MFCreateMemoryBuffer(length, &buffer),
                      "Creating an H.264 input buffer");
        BYTE* destination{};
        DWORD maximum_length{};
        DWORD current_length{};
        check_hresult(buffer->Lock(&destination, &maximum_length, &current_length),
                      "Locking an H.264 input buffer");
        std::memcpy(destination, frame.handle->bytes.data(), length);
        const auto unlock_status = buffer->Unlock();
        check_hresult(unlock_status, "Unlocking an H.264 input buffer");
        check_hresult(buffer->SetCurrentLength(length),
                      "Setting H.264 input length");

        ComPtr<IMFSample> sample;
        check_hresult(MFCreateSample(&sample), "Creating an H.264 input sample");
        check_hresult(sample->AddBuffer(buffer.Get()), "Attaching an H.264 input buffer");
        check_hresult(sample->SetSampleTime(output_timestamp.count() / 100),
                      "Setting captured video timestamp");
        check_hresult(sample->SetSampleDuration(sample_duration_100ns(input_format_)),
                      "Setting captured video duration");
        check_hresult(writer_->WriteSample(stream_index_, sample.Get()),
                      "Writing captured video frame");
        ++submitted_frames_;
        return true;
    }

    VideoEncoderOutput finalize() override {
        if (!writer_ || finalized_) {
            throw std::logic_error("The Media Foundation encoder cannot be finalized.");
        }
        check_hresult(writer_->Finalize(), "Finalizing the MP4 sink writer");
        finalized_ = true;
        writer_.Reset();
        auto output = inspect_output();
        close_runtime();
        return output;
    }

    std::optional<VideoEncoderOutput> finalize_partial() noexcept override {
        try {
            if (writer_ && !finalized_) {
                const auto status = writer_->Finalize();
                if (FAILED(status)) return std::nullopt;
                finalized_ = true;
                writer_.Reset();
            }
            if (!finalized_) return std::nullopt;
            auto output = inspect_output();
            close_runtime();
            return output;
        } catch (...) {
            writer_.Reset();
            close_runtime();
            return std::nullopt;
        }
    }

    void abort() noexcept override {
        writer_.Reset();
        close_runtime();
    }

private:
    void initialize_runtime() {
        const auto com_status = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(com_status)) {
            com_initialized_ = true;
        } else if (com_status != RPC_E_CHANGED_MODE) {
            check_hresult(com_status, "Initializing COM for video recording");
        }
        const auto status = MFStartup(MF_VERSION, MFSTARTUP_FULL);
        if (FAILED(status)) {
            if (com_initialized_) {
                CoUninitialize();
                com_initialized_ = false;
            }
            check_hresult(status, "Starting Media Foundation for video recording");
        }
        mf_started_ = true;
    }

    void close_runtime() noexcept {
        writer_.Reset();
        if (mf_started_) {
            MFShutdown();
            mf_started_ = false;
        }
        if (com_initialized_) {
            CoUninitialize();
            com_initialized_ = false;
        }
    }

    void configure_writer(bool enable_hardware) {
        ComPtr<IMFAttributes> attributes;
        check_hresult(MFCreateAttributes(&attributes, 2),
                      "Creating H.264 writer attributes");
        check_hresult(attributes->SetUINT32(
                          MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS,
                          enable_hardware ? TRUE : FALSE),
                      "Selecting hardware H.264 transforms");

        check_hresult(MFCreateSinkWriterFromURL(
                          output_path_.c_str(), nullptr, attributes.Get(), &writer_),
                      "Creating MP4 sink writer");

        ComPtr<IMFMediaType> output_type;
        check_hresult(MFCreateMediaType(&output_type),
                      "Creating H.264 output type");
        check_hresult(output_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video),
                      "Setting H.264 output media type");
        check_hresult(output_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264),
                      "Selecting H.264 output codec");
        const auto bitrate = static_cast<UINT32>(std::clamp(
            static_cast<double>(input_format_.width) * input_format_.height *
                input_format_.frames_per_second * 0.08,
            2'000'000.0, 25'000'000.0));
        check_hresult(output_type->SetUINT32(MF_MT_AVG_BITRATE, bitrate),
                      "Setting H.264 output bitrate");
        set_video_dimensions(output_type.Get(), input_format_);
        check_hresult(writer_->AddStream(output_type.Get(), &stream_index_),
                      "Adding the MP4 H.264 stream");

        ComPtr<IMFMediaType> input_type;
        check_hresult(MFCreateMediaType(&input_type),
                      "Creating camera input type");
        check_hresult(input_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video),
                      "Setting camera input media type");
        check_hresult(input_type->SetGUID(
                          MF_MT_SUBTYPE, subtype_guid(input_format_.subtype)),
                      "Setting camera pixel format");
        set_video_dimensions(input_type.Get(), input_format_);
        const auto stride = frame_stride(input_format_);
        if (stride != 0) {
            check_hresult(input_type->SetUINT32(
                              MF_MT_DEFAULT_STRIDE,
                              static_cast<UINT32>(stride)),
                          "Setting camera frame stride");
        }
        check_hresult(writer_->SetInputMediaType(
                          stream_index_, input_type.Get(), nullptr),
                      "Connecting camera input to H.264 encoder");
        check_hresult(writer_->BeginWriting(),
                      "Starting MP4 sink writer");

        query_encoder_identity(enable_hardware);
    }

    UINT32 frame_stride(const VideoFormat& format) const {
        if (format.subtype == "NV12") return format.width;
        if (format.subtype == "YUY2") return format.width * 2;
        if (format.subtype == "RGB32") return format.width * 4;
        if (format.subtype == "RGB24") return format.width * 3;
        return 0;
    }

    void query_encoder_identity(bool hardware_allowed) {
        ComPtr<IMFTransform> transform;
        const auto status = writer_->GetServiceForStream(
            stream_index_, GUID_NULL, IID_PPV_ARGS(&transform));
        if (FAILED(status)) {
            if (subtype_guid(input_format_.subtype) == MFVideoFormat_H264) {
                encoder_info_ = {
                    "Media Foundation H.264 pass-through", "H.264",
                    {input_format_.width, input_format_.height,
                     input_format_.frames_per_second, "H264"},
                    false, true};
                return;
            }
            check_hresult(status, "Identifying the selected H.264 encoder");
        }
        ComPtr<IMFAttributes> transform_attributes;
        check_hresult(transform->GetAttributes(&transform_attributes),
                      "Reading selected H.264 encoder identity");
        auto name = allocated_attribute(
            transform_attributes.Get(), MFT_FRIENDLY_NAME_Attribute);
        if (name.empty()) {
            GUID clsid{};
            if (SUCCEEDED(transform_attributes->GetGUID(
                    MFT_TRANSFORM_CLSID_Attribute, &clsid))) {
                wchar_t text[64]{};
                if (StringFromGUID2(clsid, text,
                                    static_cast<int>(std::size(text))) != 0) {
                    name = utf8_from_wide(text);
                }
            }
        }
        if (name.empty()) {
            throw std::runtime_error(
                "Media Foundation selected an encoder but did not expose its identity.");
        }
        const auto hardware_url = allocated_attribute(
            transform_attributes.Get(), MFT_ENUM_HARDWARE_URL_Attribute);
        encoder_info_ = {std::move(name), "H.264",
            {input_format_.width, input_format_.height,
             input_format_.frames_per_second, "H264"},
            !hardware_url.empty(), false};
        if (!encoder_info_.hardware_accelerated && hardware_allowed) {
            encoder_info_.name += " (software encoder selected)";
        }
    }

    VideoEncoderOutput inspect_output() {
        ComPtr<IMFSourceReader> reader;
        check_hresult(MFCreateSourceReaderFromURL(
                          output_path_.c_str(), nullptr, &reader),
                      "Opening finalized MP4 for verification");
        std::uint64_t frame_count = 0;
        LONGLONG first_timestamp{};
        LONGLONG last_timestamp{};
        LONGLONG last_duration{};
        for (;;) {
            DWORD flags{};
            LONGLONG timestamp{};
            ComPtr<IMFSample> sample;
            check_hresult(reader->ReadSample(
                              video_stream, 0, nullptr, &flags,
                              &timestamp, &sample),
                          "Reading finalized MP4 sample");
            if ((flags & MF_SOURCE_READERF_ERROR) != 0) {
                throw std::runtime_error(
                    "Media Foundation reported an error while verifying the MP4.");
            }
            if (sample) {
                if (frame_count == 0) first_timestamp = timestamp;
                last_timestamp = timestamp;
                last_duration = 0;
                (void)sample->GetSampleDuration(&last_duration);
                ++frame_count;
            }
            if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) break;
        }
        if (frame_count == 0) {
            throw std::runtime_error("The finalized MP4 contains no video frames.");
        }
        ComPtr<IMFMediaType> output_type;
        check_hresult(reader->GetCurrentMediaType(video_stream, &output_type),
                      "Reading finalized MP4 format");
        UINT32 width{};
        UINT32 height{};
        UINT32 fps_numerator{};
        UINT32 fps_denominator{};
        check_hresult(MFGetAttributeSize(output_type.Get(), MF_MT_FRAME_SIZE,
                                         &width, &height),
                      "Reading finalized MP4 dimensions");
        check_hresult(MFGetAttributeRatio(output_type.Get(), MF_MT_FRAME_RATE,
                                          &fps_numerator, &fps_denominator),
                      "Reading finalized MP4 frame rate");
        if (fps_denominator == 0 || last_duration <= 0) {
            throw std::runtime_error("The finalized MP4 timing metadata is invalid.");
        }
        const auto duration_100ns =
            last_timestamp + last_duration - first_timestamp;
        if (duration_100ns <= 0) {
            throw std::runtime_error("The finalized MP4 duration is invalid.");
        }
        return {frame_count,
                static_cast<double>(duration_100ns) / 10'000'000.0,
                {width, height,
                 static_cast<double>(fps_numerator) / fps_denominator,
                 "H264"},
                "H.264"};
    }

    std::filesystem::path output_path_;
    VideoFormat input_format_;
    ComPtr<IMFSinkWriter> writer_;
    DWORD stream_index_{};
    std::uint64_t submitted_frames_{};
    VideoEncoderInfo encoder_info_;
    bool finalized_{};
    bool mf_started_{};
    bool com_initialized_{};
};

} // namespace

std::unique_ptr<VideoEncoder> make_media_foundation_video_encoder() {
    return std::make_unique<MediaFoundationVideoEncoder>();
}

} // namespace transcribe::video
