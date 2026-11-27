#include "transcribe/project.hpp"

#include "transcribe/audio.hpp"
#include "transcribe/output.hpp"
#include "transcribe/path.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cmath>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <system_error>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace transcribe {
namespace {

std::atomic<std::uint64_t> temporary_file_sequence{0};

std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string utf8;
    utf8.reserve(value.size());
    for (const unsigned char character : value) {
        utf8.push_back(static_cast<char8_t>(character));
    }
    return std::filesystem::path(utf8);
}

std::filesystem::path temporary_path_for(const std::filesystem::path& path) {
    const auto sequence = temporary_file_sequence.fetch_add(1);
#ifdef _WIN32
    const auto process = static_cast<std::uint64_t>(GetCurrentProcessId());
#else
    const auto process = static_cast<std::uint64_t>(getpid());
#endif
    return path.parent_path() /
        (path.filename().native() + std::filesystem::path(
            ".tmp-" + std::to_string(process) + "-" +
            std::to_string(sequence)).native());
}

std::int64_t checked_milliseconds(long double milliseconds) {
    if (milliseconds > std::numeric_limits<std::int64_t>::max() ||
        milliseconds < std::numeric_limits<std::int64_t>::min()) {
        throw std::overflow_error("Video modification time cannot be represented in the project.");
    }
    return static_cast<std::int64_t>(milliseconds);
}

struct VideoFileTime {
    std::int64_t unix_milliseconds{};
    std::int64_t native_milliseconds{};
};

VideoFileTime video_file_time(const std::filesystem::path& path) {
    const auto modified = std::filesystem::last_write_time(path);
#ifdef _WIN32
    // Callers reject symbolic links; FILETIME is stable across Windows toolchains.
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) {
        throw std::filesystem::filesystem_error(
            "Could not read video modification time", path,
            std::error_code(static_cast<int>(GetLastError()), std::system_category()));
    }
    const auto ticks =
        (static_cast<std::uint64_t>(attributes.ftLastWriteTime.dwHighDateTime) << 32) |
        attributes.ftLastWriteTime.dwLowDateTime;
    constexpr std::uint64_t unix_epoch_ticks = 116'444'736'000'000'000ULL;
    const auto unix_milliseconds = ticks >= unix_epoch_ticks
        ? static_cast<std::int64_t>((ticks - unix_epoch_ticks) / 10'000)
        : -static_cast<std::int64_t>((unix_epoch_ticks - ticks) / 10'000);
#else
    const auto system_time = std::filesystem::file_time_type::clock::to_sys(modified);
    const auto unix_milliseconds =
        checked_milliseconds(std::chrono::duration<long double, std::milli>(
            system_time.time_since_epoch()).count());
#endif
    return {
        unix_milliseconds,
        checked_milliseconds(std::chrono::duration<long double, std::milli>(
            modified.time_since_epoch()).count()),
    };
}

std::int64_t file_time_milliseconds(const std::filesystem::path& path) {
    return video_file_time(path).unix_milliseconds;
}

bool video_file_time_matches(const VideoFileTime& actual,
                             std::int64_t recorded,
                             bool explicit_relink = false) {
    constexpr std::int64_t windows_epoch_milliseconds = 11'644'473'600'000LL;
    const auto matches = [recorded, explicit_relink](std::int64_t candidate) {
        if (recorded == candidate) return true;
        if (!explicit_relink) return false;
        return (recorded < std::numeric_limits<std::int64_t>::max() &&
                recorded + 1 == candidate) ||
            (candidate < std::numeric_limits<std::int64_t>::max() &&
             candidate + 1 == recorded);
    };
    return matches(actual.unix_milliseconds) ||
        matches(actual.native_milliseconds) ||
        (actual.unix_milliseconds <=
             std::numeric_limits<std::int64_t>::max() - windows_epoch_milliseconds &&
         matches(actual.unix_milliseconds + windows_epoch_milliseconds));
}

bool same_path_or_file(const std::filesystem::path& first,
                       const std::filesystem::path& second) {
    if (std::filesystem::absolute(first).lexically_normal() ==
        std::filesystem::absolute(second).lexically_normal()) {
        return true;
    }
    std::error_code error;
    return std::filesystem::equivalent(first, second, error) && !error;
}

void flush_file_to_disk(const std::filesystem::path& path) {
#ifdef _WIN32
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throw std::system_error(static_cast<int>(GetLastError()),
                                std::system_category(),
                                "Could not open copied video for flushing");
    }
    const bool flushed = FlushFileBuffers(file) != 0;
    const auto error = GetLastError();
    CloseHandle(file);
    if (!flushed) {
        throw std::system_error(static_cast<int>(error), std::system_category(),
                                "Could not flush copied video");
    }
#else
    const int file = ::open(path.c_str(), O_RDONLY);
    if (file < 0) {
        throw std::system_error(errno, std::generic_category(),
                                "Could not open copied video");
    }
    const int flushed = ::fsync(file);
    const int error = errno;
    ::close(file);
    if (flushed != 0) {
        throw std::system_error(error, std::generic_category(),
                                "Could not flush copied video");
    }
#endif
}

void replace_file_atomically(const std::filesystem::path& path,
                             std::string_view bytes) {
    if (path.empty()) throw std::invalid_argument("Project output path must not be empty.");
    const auto parent = path.has_parent_path()
        ? path.parent_path() : std::filesystem::current_path();
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error && filesystem_error != std::errc::no_such_file_or_directory) {
        throw std::filesystem::filesystem_error("Could not inspect output.", path, filesystem_error);
    }
    if (std::filesystem::exists(status) && !std::filesystem::is_regular_file(status)) {
        throw std::invalid_argument("Output must be a regular file, not a directory, link or device.");
    }
    filesystem_error.clear();
    if (!std::filesystem::is_directory(parent, filesystem_error) ||
        filesystem_error) {
        throw std::filesystem::filesystem_error(
            "Project output folder does not exist.", parent,
            filesystem_error ? filesystem_error :
                std::make_error_code(std::errc::not_a_directory));
    }

    const auto temporary = temporary_path_for(path);
#ifdef _WIN32
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        throw std::system_error(static_cast<int>(GetLastError()),
                                std::system_category(),
                                "Could not create a temporary project file");
    }
    bool file_open = true;
    try {
        std::size_t written = 0;
        while (written < bytes.size()) {
            const auto request = static_cast<DWORD>(std::min<std::size_t>(
                bytes.size() - written, std::numeric_limits<DWORD>::max()));
            DWORD count = 0;
            if (!WriteFile(file, bytes.data() + written, request, &count, nullptr) ||
                count == 0) {
                throw std::system_error(static_cast<int>(GetLastError()),
                                        std::system_category(),
                                        "Could not write the project file");
            }
            written += count;
        }
        if (!FlushFileBuffers(file)) {
            throw std::system_error(static_cast<int>(GetLastError()),
                                    std::system_category(),
                                    "Could not flush the project file");
        }
        if (!CloseHandle(file)) {
            file_open = false;
            throw std::system_error(static_cast<int>(GetLastError()),
                                    std::system_category(),
                                    "Could not close the project file");
        }
        file_open = false;
        if (!MoveFileExW(temporary.c_str(), path.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            throw std::system_error(static_cast<int>(GetLastError()),
                                    std::system_category(),
                                    "Could not atomically replace the project file");
        }
    } catch (...) {
        if (file_open) CloseHandle(file);
        std::filesystem::remove(temporary, filesystem_error);
        throw;
    }
#else
    const int descriptor = ::open(temporary.c_str(), O_CREAT | O_EXCL | O_WRONLY,
                                  S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        throw std::system_error(errno, std::generic_category(),
                                "Could not create a temporary project file");
    }
    bool file_open = true;
    try {
        std::size_t written = 0;
        while (written < bytes.size()) {
            const auto count = ::write(descriptor, bytes.data() + written,
                                       bytes.size() - written);
            if (count < 0) {
                if (errno == EINTR) continue;
                throw std::system_error(errno, std::generic_category(),
                                        "Could not write the project file");
            }
            if (count == 0) {
                throw std::runtime_error("Could not complete the project file write.");
            }
            written += static_cast<std::size_t>(count);
        }
        if (::fsync(descriptor) != 0) {
            throw std::system_error(errno, std::generic_category(),
                                    "Could not flush the project file");
        }
        if (::close(descriptor) != 0) {
            file_open = false;
            throw std::system_error(errno, std::generic_category(),
                                    "Could not close the project file");
        }
        file_open = false;
        if (::rename(temporary.c_str(), path.c_str()) != 0) {
            throw std::system_error(errno, std::generic_category(),
                                    "Could not atomically replace the project file");
        }
        const int directory = ::open(parent.c_str(), O_RDONLY);
        if (directory >= 0) {
            (void)::fsync(directory);
            (void)::close(directory);
        }
    } catch (...) {
        if (file_open) ::close(descriptor);
        std::filesystem::remove(temporary, filesystem_error);
        throw;
    }
#endif
}

void append_u16(std::string& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>(value & 0xff));
    bytes.push_back(static_cast<char>((value >> 8) & 0xff));
}

void append_u32(std::string& bytes, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        bytes.push_back(static_cast<char>((value >> shift) & 0xff));
    }
}

} // namespace

std::filesystem::path resolve_project_audio_path(
    const ProjectDocument& project, const std::filesystem::path& project_path) {
    if (project.audio.policy == ProjectAudioPolicy::ScoreOnly ||
        project.audio.reference_path.empty()) {
        return {};
    }
    auto audio_path = path_from_utf8(project.audio.reference_path);
    if (project.audio.relative_to_project) {
        audio_path = project_path.parent_path() / audio_path;
    }
    return std::filesystem::absolute(audio_path).lexically_normal();
}

std::filesystem::path resolve_project_video_path(
    const ProjectVideo& video, const std::filesystem::path& project_path) {
    if (video.reference_path.empty()) return {};
    auto video_path = path_from_utf8(video.reference_path);
    if (video.relative_to_project) {
        video_path = project_path.parent_path() / video_path;
    }
    return std::filesystem::absolute(video_path).lexically_normal();
}

ProjectVideoStatus inspect_project_video(
    const ProjectVideo& video, const std::filesystem::path& project_path) {
    const auto path = resolve_project_video_path(video, project_path);
    if (path.empty()) {
        return {ProjectVideoAvailability::Missing, {},
                "Project video has no linked path."};
    }
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error == std::errc::no_such_file_or_directory ||
        status.type() == std::filesystem::file_type::not_found) {
        return {ProjectVideoAvailability::Missing, path,
                "Project video is missing; the score and audio remain available."};
    }
    if (error) {
        return {ProjectVideoAvailability::Unavailable, path,
                "Could not inspect project video: " + error.message()};
    }
    if (!std::filesystem::is_regular_file(status)) {
        return {ProjectVideoAvailability::NotRegularFile, path,
                "Project video path is not a regular file."};
    }
    const auto size = std::filesystem::file_size(path, error);
    if (error) {
        return {ProjectVideoAvailability::Unavailable, path,
                "Could not read project video size: " + error.message()};
    }
    VideoFileTime modified_time;
    try {
        modified_time = video_file_time(path);
    } catch (const std::filesystem::filesystem_error& failure) {
        return {ProjectVideoAvailability::Unavailable, path,
                "Could not read project video identity: " +
                    std::string(failure.what())};
    } catch (const std::overflow_error& failure) {
        return {ProjectVideoAvailability::Unavailable, path, failure.what()};
    }
    if (size != video.file_size_bytes ||
        !video_file_time_matches(modified_time, video.modified_time_milliseconds)) {
        return {ProjectVideoAvailability::IdentityMismatch, path,
                "Project video identity differs; relink only the original take."};
    }
    return {ProjectVideoAvailability::Available, path, {}};
}

ProjectVideo identify_project_video(const std::filesystem::path& path,
                                    ProjectVideo video) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || !std::filesystem::is_regular_file(status)) {
        throw std::invalid_argument(
            "The selected project video is missing or is not a regular file.");
    }
    video.file_size_bytes = std::filesystem::file_size(path);
    if (video.file_size_bytes == 0) {
        throw std::invalid_argument("The selected project video is empty.");
    }
    video.modified_time_milliseconds = file_time_milliseconds(path);
    video.policy = ProjectVideoPolicy::ExternalReference;
    video.reference_path =
        path_utf8(std::filesystem::absolute(path).lexically_normal());
    video.relative_to_project = false;
    return video;
}

void save_project_file_atomic(const std::filesystem::path& path,
                              const ProjectDocument& project) {
    if (project.audio.policy != ProjectAudioPolicy::ScoreOnly) {
        std::error_code error;
        const auto audio = resolve_project_audio_path(project, path);
        if (std::filesystem::equivalent(path, audio, error) && !error) {
            throw std::invalid_argument("Project output must not overwrite its recording.");
        }
    }
    for (const auto& video : project.videos) {
        if (same_path_or_file(path, resolve_project_video_path(video, path))) {
            throw std::invalid_argument("Project output must not overwrite its video asset.");
        }
    }
    const auto serialized = serialize_project_document(project);
    replace_file_atomically(path, serialized);
}

void relink_project_audio(ProjectDocument& project,
                          const std::filesystem::path& project_path,
                          const std::filesystem::path& source_audio) {
    if (!std::filesystem::is_regular_file(source_audio)) {
        throw std::invalid_argument("The replacement recording is missing or is not a regular file.");
    }
    auto replacement = project;
    auto extension = source_audio.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (extension == ".wav") {
        const auto info = inspect_wav(source_audio);
        if ((project.audio.sample_rate && info.sample_rate != project.audio.sample_rate) ||
            (project.audio.frame_count && info.frames != project.audio.frame_count) ||
            ((project.audio.sample_rate || project.audio.frame_count) &&
             info.channels != project.audio.channels)) {
            throw std::invalid_argument(
                "Replacement WAV rate/frame count/channel layout differs from the project. Relink the original recording, not a trimmed or resampled copy.");
        }
        replacement.audio.sample_rate = info.sample_rate;
        replacement.audio.frame_count = info.frames;
        replacement.audio.channels = info.channels;
    }
    const auto absolute = std::filesystem::absolute(source_audio).lexically_normal();
    replacement.audio.policy = ProjectAudioPolicy::ExternalReference;
    replacement.audio.reference_path = path_utf8(absolute);
    replacement.audio.relative_to_project = false;
    if (!project_path.empty()) {
        const auto relative = absolute.lexically_relative(
            std::filesystem::absolute(project_path).parent_path());
        if (!relative.empty() && *relative.begin() != "..") {
            replacement.audio.reference_path = path_utf8(relative);
            replacement.audio.relative_to_project = true;
        }
    }
    if (replacement.audio.original_reference.empty())
        replacement.audio.original_reference = path_utf8(absolute);
    validate_project_document(replacement);
    project = std::move(replacement);
}

void relink_project_video(ProjectDocument& project, std::string_view video_id,
                          const std::filesystem::path& project_path,
                          const std::filesystem::path& source_video) {
    auto replacement = project;
    const auto found = std::find_if(
        replacement.videos.begin(), replacement.videos.end(),
        [video_id](const ProjectVideo& video) { return video.id == video_id; });
    if (found == replacement.videos.end()) {
        throw std::invalid_argument("The selected project video does not exist.");
    }
    std::error_code error;
    const auto status = std::filesystem::symlink_status(source_video, error);
    if (error || !std::filesystem::is_regular_file(status)) {
        throw std::invalid_argument(
            "The replacement video is missing or is not a regular file.");
    }
    const auto size = std::filesystem::file_size(source_video);
    const auto modified_time = video_file_time(source_video);
    if (size != found->file_size_bytes ||
        !video_file_time_matches(
            modified_time, found->modified_time_milliseconds, true)) {
        throw std::invalid_argument(
            "Replacement video identity differs from the original take.");
    }

    const auto absolute =
        std::filesystem::absolute(source_video).lexically_normal();
    found->policy = ProjectVideoPolicy::ExternalReference;
    found->reference_path = path_utf8(absolute);
    found->relative_to_project = false;
    found->modified_time_milliseconds = modified_time.unix_milliseconds;
    if (!project_path.empty()) {
        const auto relative = absolute.lexically_relative(
            std::filesystem::absolute(project_path).parent_path());
        if (!relative.empty() && *relative.begin() != "..") {
            found->reference_path = path_utf8(relative);
            found->relative_to_project = true;
        }
    }
    validate_project_document(replacement);
    project = std::move(replacement);
}

ProjectDocument save_project_with_audio_copy(
    const std::filesystem::path& path, ProjectDocument project,
    const std::filesystem::path& source_audio) {
    validate_project_document(project);
    if (!std::filesystem::is_regular_file(source_audio)) {
        throw std::invalid_argument("Cannot copy missing source audio. Relink it first, or save a score-only copy.");
    }
    const auto bytes = std::filesystem::file_size(source_audio);
    std::error_code equivalent_error;
    if (std::filesystem::equivalent(path, source_audio, equivalent_error) && !equivalent_error)
        throw std::invalid_argument("Project output must not overwrite its original recording.");
    const auto modified = std::filesystem::last_write_time(source_audio);
    if (bytes == 0 || bytes > 32ULL * 1024 * 1024 * 1024)
        throw std::length_error("Project audio copy must be nonempty and no larger than 32 GiB.");
    const auto directory = std::filesystem::absolute(path).parent_path();
    const auto destination = temporary_path_for(directory / "recording").filename().native() +
        source_audio.extension().native();
    const auto asset = directory / destination;
    // Exclusive, uniquely named sidecars keep older project revisions recoverable.
    bool copied = false;
    try {
        if (!std::filesystem::copy_file(source_audio, asset, std::filesystem::copy_options::none))
            throw std::runtime_error("Could not create an exclusive project audio copy.");
        copied = true;
        if (std::filesystem::file_size(source_audio) != bytes ||
            std::filesystem::last_write_time(source_audio) != modified ||
            std::filesystem::file_size(asset) != bytes) {
            throw std::runtime_error("Source audio changed while copying; the project was not replaced.");
        }
#ifdef _WIN32
        HANDLE file = CreateFileW(asset.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Could not open copied audio for flushing");
        const bool flushed = FlushFileBuffers(file) != 0;
        const auto error = GetLastError();
        CloseHandle(file);
        if (!flushed) throw std::system_error(static_cast<int>(error), std::system_category(), "Could not flush copied audio");
#else
        const int file = ::open(asset.c_str(), O_RDONLY);
        if (file < 0) throw std::system_error(errno, std::generic_category(), "Could not open copied audio");
        const int flushed = ::fsync(file);
        const int error = errno;
        ::close(file);
        if (flushed != 0) throw std::system_error(error, std::generic_category(), "Could not flush copied audio");
#endif
        if (project.audio.original_reference.empty())
            project.audio.original_reference = path_utf8(std::filesystem::absolute(source_audio));
        project.audio.policy = ProjectAudioPolicy::ProjectCopy;
        project.audio.reference_path = path_utf8(std::filesystem::path(destination));
        project.audio.relative_to_project = true;
        save_project_file_atomic(path, project);
    } catch (...) {
        std::error_code cleanup_error;
        if (copied) std::filesystem::remove(asset, cleanup_error);
        throw;
    }
    return project;
}

namespace {

ProjectVideo& project_video(ProjectDocument& project, std::string_view video_id) {
    const auto video = std::find_if(
        project.videos.begin(), project.videos.end(),
        [video_id](const ProjectVideo& item) { return item.id == video_id; });
    if (video == project.videos.end()) {
        throw std::invalid_argument("The selected project video does not exist.");
    }
    return *video;
}

ProjectVideoSegment& project_video_segment(ProjectDocument& project,
                                           std::string_view video_id,
                                           std::uint64_t epoch) {
    auto& video = project_video(project, video_id);
    const auto segment = std::find_if(
        video.segments.begin(), video.segments.end(),
        [epoch](const ProjectVideoSegment& item) { return item.epoch == epoch; });
    if (segment == video.segments.end()) {
        throw std::invalid_argument("The selected video segment does not exist.");
    }
    return *segment;
}

} // namespace

void apply_project_video_calibration(
    ProjectDocument& project, std::string_view video_id, std::uint64_t epoch,
    const media::CalibrationEstimate& estimate, std::uint32_t audio_sample_rate) {
    auto replacement = project;
    auto& segment = project_video_segment(replacement, video_id, epoch);
    if (estimate.mapping.stream_id != segment.stream_id ||
        estimate.mapping.epoch != segment.epoch ||
        estimate.mapping.provenance != media::ClockMappingProvenance::CalibrationEvent) {
        throw std::invalid_argument("Calibration belongs to a different video segment.");
    }
    segment.clock_mapping = estimate.mapping;
    segment.calibration = ProjectVideoCalibration{
        estimate.events, audio_sample_rate, estimate.drift_estimated,
        estimate.audio_onset_uncertainty_seconds};
    segment.manual_adjustment_prior.reset();
    validate_project_document(replacement);
    project = std::move(replacement);
}

void nudge_project_video_clock(ProjectDocument& project,
                               std::string_view video_id, std::uint64_t epoch,
                               double offset_seconds) {
    if (!std::isfinite(offset_seconds) || offset_seconds == 0.0 ||
        std::abs(offset_seconds) > 10.0) {
        throw std::invalid_argument("Choose a nonzero clock adjustment of at most 10 seconds.");
    }
    auto replacement = project;
    auto& segment = project_video_segment(replacement, video_id, epoch);
    auto mapping = segment.clock_mapping;
    if (mapping.provenance == media::ClockMappingProvenance::Unestimated ||
        mapping.stream_origin < mapping.valid_stream_start ||
        mapping.stream_origin > mapping.valid_stream_end) {
        throw std::invalid_argument(
            "Estimate or calibrate this segment before applying a manual adjustment.");
    }
    mapping.audio_time_at_stream_origin_seconds += offset_seconds;
    const double scale = 1.0 + mapping.drift_ppm / 1'000'000.0;
    const auto audio_at = [&](media::MonotonicTime time) {
        return mapping.audio_time_at_stream_origin_seconds +
            std::chrono::duration<double>(time - mapping.stream_origin).count() * scale;
    };
    mapping.valid_audio_start_seconds =
        std::max(0.0, audio_at(mapping.valid_stream_start));
    mapping.valid_audio_end_seconds = audio_at(mapping.valid_stream_end);
    if (replacement.audio.sample_rate > 0 && replacement.audio.frame_count > 0) {
        mapping.valid_audio_end_seconds = std::min(
            mapping.valid_audio_end_seconds,
            static_cast<double>(replacement.audio.frame_count) /
                replacement.audio.sample_rate);
    }
    if (mapping.valid_audio_end_seconds <= mapping.valid_audio_start_seconds) {
        throw std::invalid_argument(
            "The adjustment would move this video segment outside the audio recording.");
    }
    mapping.provenance = media::ClockMappingProvenance::ManualAdjustment;
    segment.manual_adjustment_prior = segment.clock_mapping;
    segment.clock_mapping = std::move(mapping);
    validate_project_document(replacement);
    project = std::move(replacement);
}

void undo_project_video_clock_nudge(ProjectDocument& project,
                                    std::string_view video_id, std::uint64_t epoch) {
    auto replacement = project;
    auto& segment = project_video_segment(replacement, video_id, epoch);
    if (!segment.manual_adjustment_prior) {
        throw std::invalid_argument("There is no manual clock adjustment to undo.");
    }
    segment.clock_mapping = *segment.manual_adjustment_prior;
    segment.manual_adjustment_prior.reset();
    validate_project_document(replacement);
    project = std::move(replacement);
}

void set_project_video_fretboard_calibration(
    ProjectDocument& project, std::string_view video_id,
    ProjectFretboardCalibration calibration) {
    auto replacement = project;
    project_video(replacement, video_id).fretboard_calibration =
        std::move(calibration);
    validate_project_document(replacement);
    project = std::move(replacement);
}

void clear_project_video_fretboard_calibration(
    ProjectDocument& project, std::string_view video_id) {
    auto replacement = project;
    project_video(replacement, video_id).fretboard_calibration.reset();
    validate_project_document(replacement);
    project = std::move(replacement);
}

void set_project_visual_fingering_observation(
    ProjectDocument& project, VisualFingeringObservation observation) {
    auto replacement = project;
    const auto video = std::find_if(
        replacement.videos.begin(), replacement.videos.end(),
        [&observation](const auto& item) { return item.id == observation.video_id; });
    if (video == replacement.videos.end()) {
        throw std::invalid_argument(
            "Visual fingering observation refers to a missing video.");
    }
    observation.calibration = video->fretboard_calibration;
    const auto existing = std::find_if(
        replacement.visual_fingering_observations.begin(),
        replacement.visual_fingering_observations.end(),
        [&observation](const auto& item) { return item.id == observation.id; });
    if (existing == replacement.visual_fingering_observations.end()) {
        replacement.visual_fingering_observations.push_back(std::move(observation));
    } else {
        *existing = std::move(observation);
    }
    validate_project_document(replacement);
    project = std::move(replacement);
}

void remove_project_visual_fingering_observation(
    ProjectDocument& project, std::string_view observation_id) {
    auto replacement = project;
    const auto existing = std::find_if(
        replacement.visual_fingering_observations.begin(),
        replacement.visual_fingering_observations.end(),
        [observation_id](const auto& item) { return item.id == observation_id; });
    if (existing == replacement.visual_fingering_observations.end()) {
        throw std::invalid_argument(
            "Visual fingering observation does not exist.");
    }
    replacement.visual_fingering_observations.erase(existing);
    validate_project_document(replacement);
    project = std::move(replacement);
}

ProjectDocument save_project_with_video_copy(
    const std::filesystem::path& path, ProjectDocument project,
    ProjectVideo video, const std::filesystem::path& source_video) {
    validate_project_document(project);
    std::error_code error;
    const auto status = std::filesystem::symlink_status(source_video, error);
    if (error || !std::filesystem::is_regular_file(status)) {
        throw std::invalid_argument(
            "Cannot copy a missing source video. Relink it first.");
    }
    const auto source_size = std::filesystem::file_size(source_video);
    const auto source_modified = std::filesystem::last_write_time(source_video);
    if (source_size == 0) {
        throw std::invalid_argument("Cannot copy an empty source video.");
    }
    if (same_path_or_file(path, source_video)) {
        throw std::invalid_argument(
            "Project output must not overwrite its original video.");
    }
    video.policy = ProjectVideoPolicy::ProjectCopy;
    video.reference_path = "pending-video-sidecar";
    video.relative_to_project = true;
    video.file_size_bytes = source_size;
    video.modified_time_milliseconds = file_time_milliseconds(source_video);
    project.videos.push_back(video);
    validate_project_document(project);

    const auto directory = std::filesystem::absolute(path).parent_path();
    const auto destination =
        temporary_path_for(directory / "video").filename().native() +
        source_video.extension().native();
    const auto asset = directory / destination;
    bool copied = false;
    try {
        if (!std::filesystem::copy_file(
                source_video, asset, std::filesystem::copy_options::none)) {
            throw std::runtime_error(
                "Could not create an exclusive project video copy.");
        }
        copied = true;
        if (std::filesystem::file_size(source_video) != source_size ||
            std::filesystem::last_write_time(source_video) != source_modified ||
            std::filesystem::file_size(asset) != source_size) {
            throw std::runtime_error(
                "Source video changed while copying; the project was not replaced.");
        }
        flush_file_to_disk(asset);
        auto& saved_video = project.videos.back();
        saved_video.reference_path = path_utf8(std::filesystem::path(destination));
        saved_video.file_size_bytes = std::filesystem::file_size(asset);
        saved_video.modified_time_milliseconds = file_time_milliseconds(asset);
        save_project_file_atomic(path, project);
    } catch (...) {
        std::error_code cleanup_error;
        if (copied) std::filesystem::remove(asset, cleanup_error);
        throw;
    }
    return project;
}

ProjectDocument save_project_with_live_audio(
    const std::filesystem::path& path, ProjectDocument project, const AudioBuffer& audio) {
    const auto asset = std::filesystem::path(temporary_path_for(
        std::filesystem::absolute(path).parent_path() / "recording").native() +
        std::filesystem::path(".wav").native());
    if (std::filesystem::exists(asset))
        throw std::runtime_error("A live recording asset already exists; retry the save.");
    write_audio_wav_atomic(asset, audio);
    try {
        project.audio.policy = ProjectAudioPolicy::ProjectCopy;
        project.audio.reference_path = path_utf8(asset.filename());
        project.audio.relative_to_project = true;
        project.audio.sample_rate = audio.sample_rate;
        project.audio.channels = 1;
        project.audio.frame_count = audio.samples.size();
        save_project_file_atomic(path, project);
    } catch (...) {
        std::error_code error;
        std::filesystem::remove(asset, error);
        throw;
    }
    return project;
}

void write_output_atomic(const std::filesystem::path& path, std::string_view bytes) {
    try {
        replace_file_atomically(path, bytes);
    } catch (const std::exception& error) {
        throw std::runtime_error("Could not safely write output '" +
            path_utf8(path) + "': " + error.what() +
            ". Check the output directory, permissions and available disk space.");
    }
}

ProjectDocument load_project_file(const std::filesystem::path& path) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error) {
        throw std::filesystem::filesystem_error(
            "Could not read project file size.", path, error);
    }
    if (size == 0 || size > maximum_project_bytes) {
        throw std::length_error("Project file is empty or exceeds the 64 MiB limit.");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Could not open project file.");
    std::string content(static_cast<std::size_t>(size), '\0');
    input.read(content.data(), static_cast<std::streamsize>(content.size()));
    if (!input || input.peek() != std::char_traits<char>::eof()) {
        throw std::runtime_error("Could not read the complete project file.");
    }
    return deserialize_project_document(content);
}

void write_audio_wav_atomic(const std::filesystem::path& path,
                            const AudioBuffer& audio) {
    if (audio.sample_rate == 0 ||
        audio.samples.size() >
            (std::numeric_limits<std::uint32_t>::max() - 36U) / sizeof(float)) {
        throw std::invalid_argument("Live audio cannot be represented as a WAV file.");
    }
    std::string bytes;
    bytes.reserve(44 + audio.samples.size() * sizeof(float));
    bytes.append("RIFF", 4);
    append_u32(bytes, static_cast<std::uint32_t>(36 + audio.samples.size() * 4));
    bytes.append("WAVEfmt ", 8);
    append_u32(bytes, 16);
    append_u16(bytes, 3);
    append_u16(bytes, 1);
    append_u32(bytes, audio.sample_rate);
    append_u32(bytes, audio.sample_rate * 4);
    append_u16(bytes, 4);
    append_u16(bytes, 32);
    bytes.append("data", 4);
    append_u32(bytes, static_cast<std::uint32_t>(audio.samples.size() * 4));
    for (const float sample : audio.samples) {
        append_u32(bytes, std::bit_cast<std::uint32_t>(
                              std::clamp(sample, -1.0f, 1.0f)));
    }
    replace_file_atomically(path, bytes);
}

} // namespace transcribe
