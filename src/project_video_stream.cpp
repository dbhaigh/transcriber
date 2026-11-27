#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlwapi.h>
#include <wrl/client.h>

#include "project_video_stream.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

namespace transcribe::gui {
namespace {

struct SharedVideoStream {
    explicit SharedVideoStream(Microsoft::WRL::ComPtr<IStream> input)
        : source(std::move(input)) {}

    Microsoft::WRL::ComPtr<IStream> source;
    std::mutex mutex;
};

class ProjectVideoRangeStream final : public IStream {
public:
    ProjectVideoRangeStream(std::shared_ptr<SharedVideoStream> source,
                            std::uint64_t first, std::uint64_t length,
                            std::uint64_t position)
        : source_(std::move(source)), first_(first),
          length_(length), position_(position) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_ISequentialStream) ||
            IsEqualIID(iid, IID_IStream)) {
            *object = static_cast<IStream*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }

    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = --references_;
        if (remaining == 0) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE Read(void* buffer, ULONG requested, ULONG* read) override {
        if (read) *read = 0;
        if (requested == 0) return S_OK;
        if (!buffer) return STG_E_INVALIDPOINTER;
        std::lock_guard lock(source_->mutex);
        const auto available = length_ - position_;
        const auto count = static_cast<ULONG>(
            std::min<std::uint64_t>(requested, available));
        if (count == 0) return S_FALSE;
        LARGE_INTEGER absolute{};
        absolute.QuadPart = static_cast<LONGLONG>(first_ + position_);
        HRESULT result = source_->source->Seek(absolute, STREAM_SEEK_SET, nullptr);
        if (FAILED(result)) return result;
        ULONG actual = 0;
        result = source_->source->Read(buffer, count, &actual);
        position_ += actual;
        if (read) *read = actual;
        if (FAILED(result)) return result;
        if (actual != count) return STG_E_READFAULT;
        return actual == requested ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG* written) override {
        if (written) *written = 0;
        return STG_E_ACCESSDENIED;
    }

    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER distance, DWORD origin,
                                   ULARGE_INTEGER* new_position) override {
        std::lock_guard lock(source_->mutex);
        std::uint64_t base = 0;
        if (origin == STREAM_SEEK_CUR) base = position_;
        else if (origin == STREAM_SEEK_END) base = length_;
        else if (origin != STREAM_SEEK_SET) return STG_E_INVALIDFUNCTION;

        std::uint64_t target = 0;
        if (distance.QuadPart < 0) {
            const auto magnitude = static_cast<std::uint64_t>(
                -(distance.QuadPart + 1)) + 1;
            if (magnitude > base) return STG_E_INVALIDFUNCTION;
            target = base - magnitude;
        } else {
            const auto magnitude = static_cast<std::uint64_t>(distance.QuadPart);
            if (magnitude > length_ - base) return STG_E_INVALIDFUNCTION;
            target = base + magnitude;
        }
        LARGE_INTEGER absolute{};
        absolute.QuadPart = static_cast<LONGLONG>(first_ + target);
        const HRESULT result = source_->source->Seek(absolute, STREAM_SEEK_SET, nullptr);
        if (FAILED(result)) return result;
        position_ = target;
        if (new_position) new_position->QuadPart = target;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override {
        return STG_E_ACCESSDENIED;
    }

    HRESULT STDMETHODCALLTYPE CopyTo(IStream* destination, ULARGE_INTEGER requested,
                                     ULARGE_INTEGER* read,
                                     ULARGE_INTEGER* written) override {
        if (read) read->QuadPart = 0;
        if (written) written->QuadPart = 0;
        if (!destination) return STG_E_INVALIDPOINTER;
        std::array<char, 64 * 1024> buffer{};
        std::uint64_t total_read = 0;
        std::uint64_t total_written = 0;
        while (total_read < requested.QuadPart) {
            const auto count = static_cast<ULONG>(std::min<std::uint64_t>(
                buffer.size(), requested.QuadPart - total_read));
            ULONG actual_read = 0;
            const HRESULT result = Read(buffer.data(), count, &actual_read);
            total_read += actual_read;
            ULONG actual_written = 0;
            if (actual_read != 0) {
                const HRESULT write_result =
                    destination->Write(buffer.data(), actual_read, &actual_written);
                total_written += actual_written;
                if (read) read->QuadPart = total_read;
                if (written) written->QuadPart = total_written;
                if (FAILED(write_result)) return write_result;
                if (actual_written != actual_read) return STG_E_MEDIUMFULL;
            }
            if (read) read->QuadPart = total_read;
            if (written) written->QuadPart = total_written;
            if (FAILED(result)) return result;
            if (result == S_FALSE) return S_FALSE;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Revert() override { return STG_E_REVERTED; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
        return STG_E_INVALIDFUNCTION;
    }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
        return STG_E_INVALIDFUNCTION;
    }

    HRESULT STDMETHODCALLTYPE Stat(STATSTG* statistics, DWORD) override {
        if (!statistics) return STG_E_INVALIDPOINTER;
        *statistics = STATSTG{};
        statistics->type = STGTY_STREAM;
        statistics->cbSize.QuadPart = length_;
        statistics->grfMode = STGM_READ;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Clone(IStream** stream) override {
        if (!stream) return E_POINTER;
        *stream = nullptr;
        std::lock_guard lock(source_->mutex);
        auto* clone = new (std::nothrow) ProjectVideoRangeStream(
            source_, first_, length_, position_);
        if (!clone) return E_OUTOFMEMORY;
        *stream = clone;
        return S_OK;
    }

private:
    ~ProjectVideoRangeStream() = default;

    std::atomic<ULONG> references_{1};
    std::shared_ptr<SharedVideoStream> source_;
    const std::uint64_t first_;
    const std::uint64_t length_;
    std::uint64_t position_;
};

} // namespace

HRESULT open_project_video_range_stream(
    const std::filesystem::path& path, std::uint64_t first,
    std::uint64_t length, IStream** stream) {
    if (!stream) return E_POINTER;
    *stream = nullptr;
    constexpr auto maximum = static_cast<std::uint64_t>(
        std::numeric_limits<LONGLONG>::max());
    if (length == 0 || first > maximum || length > maximum - first) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<IStream> source;
    HRESULT result = SHCreateStreamOnFileEx(
        path.c_str(), STGM_READ | STGM_SHARE_DENY_NONE, FILE_ATTRIBUTE_NORMAL,
        FALSE, nullptr, &source);
    if (FAILED(result)) return result;
    STATSTG statistics{};
    result = source->Stat(&statistics, STATFLAG_NONAME);
    if (FAILED(result)) return result;
    if (first + length > statistics.cbSize.QuadPart) return E_INVALIDARG;
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(first);
    result = source->Seek(position, STREAM_SEEK_SET, nullptr);
    if (FAILED(result)) return result;
    std::shared_ptr<SharedVideoStream> shared;
    try {
        shared = std::make_shared<SharedVideoStream>(std::move(source));
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    auto* range = new (std::nothrow) ProjectVideoRangeStream(
        std::move(shared), first, length, 0);
    if (!range) return E_OUTOFMEMORY;
    *stream = range;
    return S_OK;
}

} // namespace transcribe::gui
