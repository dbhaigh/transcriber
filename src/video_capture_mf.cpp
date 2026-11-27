#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "transcribe/video_capture.hpp"

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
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
                                 std::to_string(static_cast<unsigned long>(result)) +
                                 ".");
    }
}

std::wstring wide_from_utf8(std::string_view value) {
    if (value.empty()) return {};
    const auto length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) throw std::invalid_argument("Invalid UTF-8 video device identifier.");
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), result.data(),
                            length) != length) {
        throw std::runtime_error("Could not convert video device identifier to UTF-16.");
    }
    return result;
}

std::string utf8_from_wide(std::wstring_view value) {
    if (value.empty()) return {};
    const auto length = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) throw std::runtime_error("Could not convert Media Foundation text.");
    std::string result(static_cast<std::size_t>(length), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                            static_cast<int>(value.size()), result.data(),
                            length, nullptr, nullptr) != length) {
        throw std::runtime_error("Could not convert Media Foundation text.");
    }
    return result;
}

std::string subtype_name(REFGUID subtype) {
    if (IsEqualGUID(subtype, MFVideoFormat_NV12)) return "NV12";
    if (IsEqualGUID(subtype, MFVideoFormat_YUY2)) return "YUY2";
    if (IsEqualGUID(subtype, MFVideoFormat_RGB32)) return "RGB32";
    if (IsEqualGUID(subtype, MFVideoFormat_RGB24)) return "RGB24";
    wchar_t text[64]{};
    if (StringFromGUID2(subtype, text, static_cast<int>(std::size(text))) == 0) {
        throw std::runtime_error("Could not format a Media Foundation subtype.");
    }
    return utf8_from_wide(text);
}

GUID subtype_guid(std::string_view name) {
    if (name == "NV12") return MFVideoFormat_NV12;
    if (name == "YUY2") return MFVideoFormat_YUY2;
    if (name == "RGB32") return MFVideoFormat_RGB32;
    if (name == "RGB24") return MFVideoFormat_RGB24;
    const auto text = wide_from_utf8(name);
    GUID result{};
    if (text.empty() || FAILED(CLSIDFromString(text.c_str(), &result))) {
        throw std::invalid_argument("Unsupported Media Foundation video subtype.");
    }
    return result;
}

VideoFormat format_from_type(IMFMediaType* type) {
    VideoFormat format;
    GUID subtype{};
    UINT32 numerator{};
    UINT32 denominator{};
    check_hresult(MFGetAttributeSize(type, MF_MT_FRAME_SIZE,
                                     &format.width, &format.height),
                  "Reading video frame size");
    check_hresult(type->GetGUID(MF_MT_SUBTYPE, &subtype),
                  "Reading video subtype");
    check_hresult(MFGetAttributeRatio(type, MF_MT_FRAME_RATE,
                                     &numerator, &denominator),
                  "Reading video frame rate");
    if (denominator == 0) throw std::runtime_error("Camera reported a zero frame-rate denominator.");
    format.frames_per_second = static_cast<double>(numerator) / denominator;
    format.subtype = subtype_name(subtype);
    if (format.width == 0 || format.width > 16384 ||
        format.height == 0 || format.height > 16384 ||
        !std::isfinite(format.frames_per_second) ||
        format.frames_per_second <= 0 ||
        format.frames_per_second > 1000) {
        throw std::runtime_error("Camera reported an unsupported video format.");
    }
    return format;
}

long double format_distance(const VideoFormat& candidate,
                            const VideoFormat& requested) {
    long double distance = 0;
    if (requested.width != 0) {
        distance += std::abs(static_cast<long double>(candidate.width) -
                             requested.width);
    }
    if (requested.height != 0) {
        distance += std::abs(static_cast<long double>(candidate.height) -
                             requested.height);
    }
    if (requested.frames_per_second > 0) {
        distance += 10.0L * std::abs(
            candidate.frames_per_second - requested.frames_per_second);
    }
    if (!requested.subtype.empty() && candidate.subtype != requested.subtype) {
        distance += 1'000'000.0L;
    }
    return distance;
}

ComPtr<IMFMediaSource> open_media_source(std::string_view symbolic_link) {
    ComPtr<IMFAttributes> attributes;
    check_hresult(MFCreateAttributes(&attributes, 2),
                  "Creating camera attributes");
    check_hresult(attributes->SetGUID(
                      MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                      MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID),
                  "Setting camera source type");
    const auto link = wide_from_utf8(symbolic_link);
    check_hresult(attributes->SetString(
                      MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                      link.c_str()),
                  "Setting camera device link");
    ComPtr<IMFMediaSource> source;
    check_hresult(MFCreateDeviceSource(attributes.Get(), &source),
                  "Opening camera source");
    return source;
}

std::vector<ComPtr<IMFMediaType>> native_video_types(IMFSourceReader* reader) {
    std::vector<ComPtr<IMFMediaType>> result;
    for (DWORD index = 0;; ++index) {
        ComPtr<IMFMediaType> type;
        const auto status = reader->GetNativeMediaType(
            video_stream, index, &type);
        if (status == MF_E_NO_MORE_TYPES) break;
        check_hresult(status, "Enumerating camera formats");
        result.push_back(std::move(type));
    }
    return result;
}

std::vector<VideoFormat> read_formats(IMFMediaSource* source) {
    ComPtr<IMFSourceReader> reader;
    check_hresult(MFCreateSourceReaderFromMediaSource(source, nullptr, &reader),
                  "Creating camera format reader");
    std::vector<VideoFormat> result;
    for (const auto& type : native_video_types(reader.Get())) {
        auto format = format_from_type(type.Get());
        if (format.width != 0 && format.height != 0 &&
            format.frames_per_second > 0) {
            result.push_back(std::move(format));
        }
    }
    return result;
}

bool nanoseconds_from_100ns(std::int64_t value,
                            media::MonotonicTime& result) {
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max() / 100;
    constexpr auto minimum = std::numeric_limits<std::int64_t>::min() / 100;
    if (value > maximum || value < minimum) return false;
    result = media::MonotonicTime(value * 100);
    return true;
}

class MediaFoundationVideoSource;

class SourceReaderCallback final : public IMFSourceReaderCallback {
public:
    explicit SourceReaderCallback(MediaFoundationVideoSource* owner)
        : owner_(owner) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID interface_id,
                                             void** object) override;
    ULONG STDMETHODCALLTYPE AddRef() override {
        return references_.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining =
            references_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining == 0) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE OnReadSample(HRESULT status, DWORD stream_index,
        DWORD flags, LONGLONG timestamp, IMFSample* sample) override;
    HRESULT STDMETHODCALLTYPE OnFlush(DWORD stream_index) override;
    HRESULT STDMETHODCALLTYPE OnEvent(DWORD stream_index,
                                       IMFMediaEvent* event) override;

private:
    std::atomic<ULONG> references_{1};
    MediaFoundationVideoSource* owner_{};
};

class MediaFoundationVideoSource final : public VideoCaptureSource {
public:
    explicit MediaFoundationVideoSource(std::size_t capacity)
        : VideoCaptureSource(capacity) {}

    ~MediaFoundationVideoSource() override {
        stop();
        reader_.Reset();
        reader_callback_.Reset();
        if (media_source_) media_source_->Shutdown();
        media_source_.Reset();
        if (mf_started_) MFShutdown();
        if (com_initialized_) CoUninitialize();
    }

    std::vector<VideoDeviceInfo> enumerate_devices() override {
        ensure_runtime();
        ComPtr<IMFAttributes> attributes;
        check_hresult(MFCreateAttributes(&attributes, 1),
                      "Creating camera enumeration attributes");
        check_hresult(attributes->SetGUID(
                          MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                          MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID),
                      "Setting camera enumeration type");
        IMFActivate** activations{};
        UINT32 count{};
        check_hresult(MFEnumDeviceSources(attributes.Get(), &activations, &count),
                      "Enumerating cameras");
        std::vector<VideoDeviceInfo> devices;
        try {
            for (UINT32 index = 0; index < count; ++index) {
                ComPtr<IMFActivate> activation;
                activation.Attach(activations[index]);
                activations[index] = nullptr;
                auto name = allocated_string(
                    activation.Get(),
                    MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
                auto link = allocated_string(
                    activation.Get(),
                    MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK);
                auto source = open_media_source(link);
                devices.push_back(
                    {std::move(link), std::move(name), read_formats(source.Get())});
                source->Shutdown();
            }
        } catch (...) {
            for (UINT32 index = 0; index < count; ++index) {
                if (activations[index]) activations[index]->Release();
            }
            CoTaskMemFree(activations);
            throw;
        }
        CoTaskMemFree(activations);
        return devices;
    }

    VideoFormat open(std::string_view device_id,
                     const VideoFormat& requested_format) override {
        if (running()) throw std::logic_error("Stop camera capture before opening a device.");
        if (requested_format.width > 16384 ||
            requested_format.height > 16384 ||
            !std::isfinite(requested_format.frames_per_second) ||
            requested_format.frames_per_second < 0 ||
            requested_format.frames_per_second > 1000 ||
            requested_format.subtype.size() > 128) {
            throw std::invalid_argument("Requested camera format is invalid.");
        }
        ensure_runtime();
        close_reader();
        device_id_ = std::string(device_id);
        auto devices = enumerate_devices();
        const auto device = std::find_if(
            devices.begin(), devices.end(),
            [device_id](const auto& item) { return item.id == device_id; });
        if (device == devices.end() || device->supported_formats.empty()) {
            throw std::invalid_argument("The requested Media Foundation camera is unavailable.");
        }
        const auto selected_format = std::min_element(
            device->supported_formats.begin(), device->supported_formats.end(),
            [&requested_format](const auto& first, const auto& second) {
                return format_distance(first, requested_format) <
                    format_distance(second, requested_format);
            });
        media_source_ = open_media_source(device_id);
        reader_callback_.Attach(new SourceReaderCallback(this));
        ComPtr<IMFAttributes> reader_attributes;
        check_hresult(MFCreateAttributes(&reader_attributes, 2),
                      "Creating asynchronous source-reader attributes");
        check_hresult(reader_attributes->SetUnknown(
                          MF_SOURCE_READER_ASYNC_CALLBACK,
                          reader_callback_.Get()),
                      "Registering source-reader callback");
        check_hresult(MFCreateSourceReaderFromMediaSource(
                          media_source_.Get(), reader_attributes.Get(), &reader_),
                      "Creating asynchronous camera reader");
        auto native_types = native_video_types(reader_.Get());
        const auto selected_type = std::find_if(
            native_types.begin(), native_types.end(),
            [&selected_format](const auto& type) {
                return format_from_type(type.Get()) == *selected_format;
            });
        if (selected_type == native_types.end()) {
            close_reader();
            throw std::runtime_error("Selected camera format disappeared during open.");
        }
        check_hresult(reader_->SetCurrentMediaType(
                          video_stream, nullptr, selected_type->Get()),
                      "Negotiating camera format");
        ComPtr<IMFMediaType> current_type;
        check_hresult(reader_->GetCurrentMediaType(video_stream, &current_type),
                      "Reading negotiated camera format");
        {
            std::lock_guard lock(format_mutex_);
            format_ = format_from_type(current_type.Get());
        }
        return negotiated_format();
    }

    VideoFormat negotiated_format() const override {
        std::lock_guard lock(format_mutex_);
        if (!format_) {
            throw std::logic_error("Open a camera before querying its negotiated format.");
        }
        return *format_;
    }

protected:
    void start_capture() override {
        if (!reader_) throw std::logic_error("Open a camera before starting capture.");
        frame_index_ = 0;
        last_presentation_time_.reset();
        epoch_ = ++epoch_counter_;
        active_.store(true, std::memory_order_release);
        publish_event({VideoCaptureEventKind::SegmentStarted, epoch_, 0,
                       negotiated_format(), "Media Foundation camera capture started.",
                       device_id_});
        HRESULT status{};
        {
            std::lock_guard lock(reader_mutex_);
            status = reader_->ReadSample(
                video_stream, 0, nullptr, nullptr, nullptr, nullptr);
        }
        if (FAILED(status)) {
            active_.store(false, std::memory_order_release);
            throw_hresult(status, "Starting asynchronous camera reads");
        }
        capture_started_ = true;
    }

    void stop_capture() noexcept override {
        active_.store(false, std::memory_order_release);
        ComPtr<IMFSourceReader> reader;
        {
            std::lock_guard lock(reader_mutex_);
            reader = reader_;
        }
        if (reader && capture_started_) {
            {
                std::lock_guard lock(flush_mutex_);
                flush_complete_ = false;
            }
            const auto flush_status = reader->Flush(video_stream);
            if (SUCCEEDED(flush_status)) {
                std::unique_lock lock(flush_mutex_);
                flush_condition_.wait(lock, [this] { return flush_complete_; });
            } else {
                report_callback_error(
                    "Could not flush pending camera samples while stopping (HRESULT " +
                    std::to_string(static_cast<unsigned long>(flush_status)) + ").");
            }
        }
        capture_started_ = false;
        close_reader();
    }

private:
    static std::string allocated_string(IMFAttributes* attributes,
                                        REFGUID key) {
        LPWSTR value{};
        UINT32 length{};
        check_hresult(attributes->GetAllocatedString(key, &value, &length),
                      "Reading camera device name");
        if (value == nullptr) return {};
        const auto free_value = [](wchar_t* text) { CoTaskMemFree(text); };
        const std::unique_ptr<wchar_t, decltype(free_value)> owned(
            value, free_value);
        std::wstring text(value, value + length);
        return utf8_from_wide(text);
    }

    void ensure_runtime() {
        if (mf_started_) return;
        const auto com_status = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(com_status)) {
            com_initialized_ = true;
        } else if (com_status != RPC_E_CHANGED_MODE) {
            check_hresult(com_status, "Initializing COM for Media Foundation");
        }
        const auto status = MFStartup(MF_VERSION, MFSTARTUP_FULL);
        if (FAILED(status)) {
            if (com_initialized_) {
                CoUninitialize();
                com_initialized_ = false;
            }
            throw_hresult(status, "Starting Media Foundation");
        }
        mf_started_ = true;
    }

    static void throw_hresult(HRESULT result, const char* operation) {
        check_hresult(result, operation);
    }

    void close_reader() noexcept {
        {
            std::lock_guard lock(reader_mutex_);
            reader_.Reset();
        }
        {
            std::lock_guard lock(reader_callback_mutex_);
        }
        reader_callback_.Reset();
        if (media_source_) media_source_->Shutdown();
        media_source_.Reset();
    }

    void callback_flushed() noexcept {
        {
            std::lock_guard lock(flush_mutex_);
            flush_complete_ = true;
        }
        flush_condition_.notify_all();
    }

    void callback_read(HRESULT status, DWORD flags, LONGLONG timestamp,
                       IMFSample* sample) {
        if (!active_.load(std::memory_order_acquire)) return;
        if (FAILED(status) || (flags & MF_SOURCE_READERF_ERROR) != 0) {
            active_.store(false, std::memory_order_release);
            const auto message = FAILED(status)
                ? "Media Foundation reported camera loss (HRESULT " +
                      std::to_string(static_cast<unsigned long>(status)) + ")."
                : "Media Foundation reported camera loss (source reader error flag).";
            publish_event({VideoCaptureEventKind::DeviceLost, epoch_,
                           frame_index_, negotiated_format(), message, device_id_});
            epoch_ = ++epoch_counter_;
            frame_index_ = 0;
            publish_event({VideoCaptureEventKind::CaptureError, epoch_, 0,
                           negotiated_format(),
                           "The camera stopped delivering samples.", device_id_});
            return;
        }
        if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0) {
            ComPtr<IMFMediaType> current;
            HRESULT get_status{};
            {
                std::lock_guard lock(reader_mutex_);
                get_status = reader_
                    ? reader_->GetCurrentMediaType(video_stream, &current)
                    : MF_E_SHUTDOWN;
            }
            if (FAILED(get_status)) {
                publish_event({VideoCaptureEventKind::CaptureError, epoch_,
                               frame_index_, negotiated_format(),
                               "Could not read the changed camera format.",
                               device_id_});
                active_.store(false, std::memory_order_release);
                return;
            }
            const auto changed = format_from_type(current.Get());
            {
                std::lock_guard lock(format_mutex_);
                format_ = changed;
            }
            epoch_ = ++epoch_counter_;
            frame_index_ = 0;
            last_presentation_time_.reset();
            publish_event({VideoCaptureEventKind::FormatChanged, epoch_, 0,
                           changed, "Camera format changed.", device_id_});
            publish_event({VideoCaptureEventKind::SegmentStarted, epoch_, 0,
                           changed, "Format change started a new media segment.",
                           device_id_});
        }
        if ((flags & MF_SOURCE_READERF_STREAMTICK) != 0) {
            publish_event({VideoCaptureEventKind::SourceDrop, epoch_,
                           frame_index_++, negotiated_format(),
                           "Media Foundation reported a video stream gap.",
                           device_id_});
        }
        if (sample != nullptr) {
            media::MonotonicTime presentation;
            if (!nanoseconds_from_100ns(timestamp, presentation) ||
                presentation.count() < 0) {
                publish_event({VideoCaptureEventKind::CaptureError, epoch_,
                               frame_index_, negotiated_format(),
                               "Camera presentation timestamp is out of range.",
                               device_id_});
                active_.store(false, std::memory_order_release);
                return;
            }
            if (last_presentation_time_ &&
                presentation <= *last_presentation_time_) {
                epoch_ = ++epoch_counter_;
                frame_index_ = 0;
                publish_event({VideoCaptureEventKind::SegmentStarted, epoch_, 0,
                               negotiated_format(),
                               "Timestamp discontinuity started a new segment.",
                               device_id_});
            }
            last_presentation_time_ = presentation;
            auto buffer = make_frame_buffer(sample);
            media::VideoFrameTiming timing;
            timing.frame_index = frame_index_++;
            timing.presentation_time = presentation;
            timing.device_timestamp = device_timestamp(sample);
            timing.arrival_time = std::chrono::duration_cast<
                std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch());
            publish_frame({timing, std::move(buffer), device_id_, epoch_});
        }
        if (!active_.load(std::memory_order_acquire)) return;
        HRESULT next_status{};
        {
            std::lock_guard lock(reader_mutex_);
            if (!active_.load(std::memory_order_acquire) || !reader_) return;
            next_status = reader_->ReadSample(
                video_stream, 0, nullptr, nullptr, nullptr, nullptr);
        }
        if (FAILED(next_status)) {
            active_.store(false, std::memory_order_release);
            publish_event({VideoCaptureEventKind::CaptureError, epoch_,
                           frame_index_, negotiated_format(),
                           "Could not request the next camera frame.", device_id_});
        }
    }

    VideoFrameHandle make_frame_buffer(IMFSample* sample) {
        ComPtr<IMFMediaBuffer> media_buffer;
        check_hresult(sample->ConvertToContiguousBuffer(&media_buffer),
                      "Combining camera sample buffers");
        BYTE* data{};
        DWORD maximum_length{};
        DWORD current_length{};
        check_hresult(media_buffer->Lock(
                          &data, &maximum_length, &current_length),
                      "Locking camera sample buffer");
        struct BufferUnlock {
            IMFMediaBuffer* buffer;
            ~BufferUnlock() { buffer->Unlock(); }
        } unlock{media_buffer.Get()};
        if (current_length == 0 || current_length > maximum_length ||
            current_length > 128U * 1024U * 1024U) {
            throw std::runtime_error("Camera sample buffer size is invalid.");
        }
        auto result = std::make_shared<VideoFrameBuffer>();
        result->format = negotiated_format();
        result->stride = static_cast<std::int32_t>(result->format.width);
        if (result->format.subtype == "RGB32") result->stride *= 4;
        if (result->format.subtype == "RGB24") result->stride *= 3;
        if (result->format.subtype == "YUY2") result->stride *= 2;
        ComPtr<IMFMediaType> media_type;
        {
            std::lock_guard lock(reader_mutex_);
            if (reader_) {
                (void)reader_->GetCurrentMediaType(video_stream, &media_type);
            }
        }
        if (media_type) {
            UINT32 default_stride{};
            if (SUCCEEDED(media_type->GetUINT32(
                    MF_MT_DEFAULT_STRIDE, &default_stride))) {
                result->stride = std::bit_cast<std::int32_t>(default_stride);
            }
        }
        result->bytes.resize(current_length);
        std::memcpy(result->bytes.data(), data, current_length);
        (void)maximum_length;
        return result;
    }

    static std::optional<media::MonotonicTime> device_timestamp(
        IMFSample* sample) {
        UINT64 value{};
        if (FAILED(sample->GetUINT64(MFSampleExtension_DeviceTimestamp, &value)) ||
            value > static_cast<UINT64>(
                std::numeric_limits<std::int64_t>::max() / 100)) {
            return std::nullopt;
        }
        return media::MonotonicTime(static_cast<std::int64_t>(value * 100));
    }

    std::atomic<bool> active_{};
    bool capture_started_{};
    bool com_initialized_{};
    bool mf_started_{};
    mutable std::mutex format_mutex_;
    std::optional<VideoFormat> format_;
    std::string device_id_;
    ComPtr<IMFMediaSource> media_source_;
    ComPtr<IMFSourceReader> reader_;
    ComPtr<SourceReaderCallback> reader_callback_;
    std::mutex reader_mutex_;
    std::mutex reader_callback_mutex_;
    std::mutex flush_mutex_;
    std::condition_variable flush_condition_;
    bool flush_complete_{};
    std::uint64_t epoch_counter_{};
    std::uint64_t epoch_{};
    std::uint64_t frame_index_{};
    std::optional<media::MonotonicTime> last_presentation_time_;

    friend class SourceReaderCallback;
};

HRESULT STDMETHODCALLTYPE SourceReaderCallback::QueryInterface(
    REFIID interface_id, void** object) {
    if (object == nullptr) return E_POINTER;
    if (IsEqualIID(interface_id, IID_IUnknown) ||
        IsEqualIID(interface_id, __uuidof(IMFSourceReaderCallback))) {
        *object = static_cast<IMFSourceReaderCallback*>(this);
        AddRef();
        return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SourceReaderCallback::OnReadSample(
    HRESULT status, DWORD, DWORD flags, LONGLONG timestamp, IMFSample* sample) {
    if (owner_ != nullptr) {
        std::lock_guard lock(owner_->reader_callback_mutex_);
        try {
            owner_->callback_read(status, flags, timestamp, sample);
        } catch (const std::exception& error) {
            owner_->active_.store(false, std::memory_order_release);
            owner_->publish_event({VideoCaptureEventKind::CaptureError,
                                   owner_->epoch_, owner_->frame_index_,
                                   {}, error.what(), owner_->device_id_});
        }
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE SourceReaderCallback::OnFlush(DWORD) {
    if (owner_ != nullptr) {
        std::lock_guard lock(owner_->reader_callback_mutex_);
        owner_->callback_flushed();
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE SourceReaderCallback::OnEvent(DWORD, IMFMediaEvent*) {
    return S_OK;
}

} // namespace

std::unique_ptr<VideoCaptureSource> make_media_foundation_video_source(
    std::size_t recording_capacity) {
    return std::make_unique<MediaFoundationVideoSource>(recording_capacity);
}

} // namespace transcribe::video
