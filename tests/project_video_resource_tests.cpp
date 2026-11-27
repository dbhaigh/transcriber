#include "project_video_resource.hpp"

#include <catch2/catch_test_macros.hpp>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <wrl/client.h>

#include "project_video_stream.hpp"

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#endif

TEST_CASE("project video resource paths resolve only registered asset indexes",
          "[project][video][resource]") {
    REQUIRE(transcribe::gui::project_video_asset_index(
                L"/project-video/0", 1) == 0);
    REQUIRE(transcribe::gui::project_video_asset_index(
                L"/project-video/1", 2) == 1);
    REQUIRE_FALSE(transcribe::gui::project_video_asset_index(
        L"/project-video/2", 2));
    REQUIRE_FALSE(transcribe::gui::project_video_asset_index(
        L"/project-video/unregistered", 2));
    REQUIRE_FALSE(transcribe::gui::project_video_asset_index(
        L"/project-video/0/extra", 2));
    REQUIRE_FALSE(transcribe::gui::project_video_asset_index(
        L"/project-video/0/", 2));
    REQUIRE_FALSE(transcribe::gui::project_video_asset_index(
        L"/project-video/../secret.mp4", 2));
    REQUIRE_FALSE(transcribe::gui::project_video_asset_index(
        L"/project-video/%2e%2e", 2));
    REQUIRE_FALSE(transcribe::gui::project_video_asset_index(
        L"/project-video/0?path=../../secret.mp4", 2));
    REQUIRE_FALSE(transcribe::gui::project_video_asset_index(
        L"/other/0", 2));
}

TEST_CASE("project video resources parse single byte ranges",
          "[project][video][resource]") {
    using transcribe::gui::ProjectVideoRangeKind;
    const auto closed = transcribe::gui::parse_project_video_range(
        L"bytes=10-19", 100);
    REQUIRE(closed.kind == ProjectVideoRangeKind::Valid);
    REQUIRE(closed.range.first == 10);
    REQUIRE(closed.range.last == 19);

    const auto open_ended = transcribe::gui::parse_project_video_range(
        L"bytes=90-", 100);
    REQUIRE(open_ended.kind == ProjectVideoRangeKind::Valid);
    REQUIRE(open_ended.range.first == 90);
    REQUIRE(open_ended.range.last == 99);

    const auto suffix = transcribe::gui::parse_project_video_range(
        L"bytes=-8", 100);
    REQUIRE(suffix.kind == ProjectVideoRangeKind::Valid);
    REQUIRE(suffix.range.first == 92);
    REQUIRE(suffix.range.last == 99);

    const auto oversized_suffix = transcribe::gui::parse_project_video_range(
        L"bytes=-120", 100);
    REQUIRE(oversized_suffix.kind == ProjectVideoRangeKind::Valid);
    REQUIRE(oversized_suffix.range.first == 0);
    REQUIRE(oversized_suffix.range.last == 99);

    REQUIRE(transcribe::gui::parse_project_video_range(
                L"", 100).kind == ProjectVideoRangeKind::None);
    for (const auto invalid : {
             L"bytes=100-", L"bytes=8-4", L"bytes=-0",
             L"bytes=1-2,4-5", L"bytes=1x-2", L"items=1-2"}) {
        const auto parsed =
            transcribe::gui::parse_project_video_range(invalid, 10);
        REQUIRE(parsed.kind == ProjectVideoRangeKind::Invalid);
    }
    REQUIRE(transcribe::gui::parse_project_video_range(
                L"bytes=0-", 0).kind == ProjectVideoRangeKind::Invalid);
}

#if defined(_WIN32)
TEST_CASE("project video streams expose only the requested byte range",
          "[project][video][resource]") {
    struct TemporaryFile {
        std::filesystem::path path;
        ~TemporaryFile() {
            std::error_code error;
            std::filesystem::remove(path, error);
        }
    } file{std::filesystem::temp_directory_path() /
           ("transcriber-range-" + std::to_string(
               std::chrono::steady_clock::now().time_since_epoch().count()))};
    {
        std::ofstream output(file.path, std::ios::binary);
        REQUIRE(output.is_open());
        output << "0123456789";
        REQUIRE(output.good());
    }

    Microsoft::WRL::ComPtr<IStream> stream;
    REQUIRE(SUCCEEDED(transcribe::gui::open_project_video_range_stream(
        file.path, 3, 5, &stream)));
    STATSTG statistics{};
    REQUIRE(SUCCEEDED(stream->Stat(&statistics, STATFLAG_NONAME)));
    REQUIRE(statistics.cbSize.QuadPart == 5);
    std::array<char, 8> buffer{};
    ULONG read = 0;
    REQUIRE(stream->Read(buffer.data(), static_cast<ULONG>(buffer.size()), &read) == S_FALSE);
    REQUIRE(read == 5);
    REQUIRE(std::string(buffer.data(), read) == "34567");
    REQUIRE(stream->Read(buffer.data(), 1, &read) == S_FALSE);
    REQUIRE(read == 0);

    LARGE_INTEGER distance{};
    distance.QuadPart = -2;
    REQUIRE(SUCCEEDED(stream->Seek(distance, STREAM_SEEK_END, nullptr)));
    REQUIRE(stream->Read(buffer.data(), 2, &read) == S_OK);
    REQUIRE(std::string(buffer.data(), read) == "67");
    distance.QuadPart = -1;
    REQUIRE(FAILED(stream->Seek(distance, STREAM_SEEK_SET, nullptr)));
    distance.QuadPart = 1;
    REQUIRE(FAILED(stream->Seek(distance, STREAM_SEEK_END, nullptr)));
    distance.QuadPart = 0;
    REQUIRE(SUCCEEDED(stream->Seek(distance, STREAM_SEEK_SET, nullptr)));
    REQUIRE(stream->Read(buffer.data(), 2, &read) == S_OK);
    Microsoft::WRL::ComPtr<IStream> clone;
    REQUIRE(SUCCEEDED(stream->Clone(&clone)));
    REQUIRE(clone->Read(buffer.data(), 3, &read) == S_OK);
    REQUIRE(std::string(buffer.data(), read) == "567");
    REQUIRE(stream->Read(buffer.data(), 3, &read) == S_OK);
    REQUIRE(std::string(buffer.data(), read) == "567");
    REQUIRE(stream->Write("x", 1, nullptr) == STG_E_ACCESSDENIED);

    Microsoft::WRL::ComPtr<IStream> invalid;
    REQUIRE(FAILED(transcribe::gui::open_project_video_range_stream(
        file.path, 8, 3, &invalid)));
}
#endif
