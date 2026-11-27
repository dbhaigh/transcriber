#include "transcribe/audio.hpp"
#include "transcribe/project.hpp"
#include "transcribe/score.hpp"
#include "transcribe/video_capture.hpp"
#include "transcribe/video_recorder.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {

void make_fixture(const std::filesystem::path& directory) {
    using namespace std::chrono_literals;
    constexpr std::uint32_t sample_rate = 48'000;
    const auto audio_path = directory / "taps.wav";
    const auto video_path = directory / "camera.mp4";
    const auto project_path = directory / "calibration.transcribe";

    transcribe::AudioBuffer audio;
    audio.sample_rate = sample_rate;
    audio.samples.resize(sample_rate * 5U, 0.0f);
    for (const auto second : {1U, 2U, 3U}) {
        const auto frame = second * sample_rate;
        for (std::uint32_t index = 0; index < 200; ++index) {
            audio.samples[frame + index] = static_cast<float>(
                (index % 2 == 0 ? 1.0 : -1.0) *
                std::exp(-static_cast<double>(index) / 25.0));
        }
    }
    transcribe::write_audio_wav_atomic(audio_path, audio);

    transcribe::video::FakeVideoScenario scenario;
    scenario.frame_count = 150;
    scenario.frame_interval = 33'333'333ns;
    scenario.dropped_frames = {20};
    scenario.supported_formats = {{320, 240, 30, "RGB32"}};
    transcribe::video::FakeVideoSource source(scenario, 256);
    const auto device = source.enumerate_devices().front();
    (void)source.open(device.id, device.supported_formats.front());
    transcribe::video::VideoRecorder recorder(
        transcribe::video::make_media_foundation_video_encoder());
    recorder.start(source, video_path);
    source.wait_for_completion();
    auto result = recorder.finish();
    if (!result.project_video) {
        throw std::runtime_error("Could not encode the fixture MP4: " + result.error);
    }
    auto video = *result.project_video;
    if (video.segments.size() != 1 || video.frame_count < 148 ||
        video.gaps.size() != 1 || video.gaps.front().frame_index != 20) {
        throw std::runtime_error(
            "Unexpected fixture metadata: " + std::to_string(video.frame_count) +
            " output frames, " + std::to_string(video.segments.size()) +
            " segments and " + std::to_string(video.gaps.size()) +
            " gaps. " + result.error);
    }
    auto& segment = video.segments.front();
    auto& mapping = segment.clock_mapping;
    mapping.provenance = transcribe::media::ClockMappingProvenance::ArrivalTimeEstimate;
    mapping.audio_time_at_stream_origin_seconds = 0;
    mapping.valid_audio_start_seconds = 0;
    mapping.valid_audio_end_seconds =
        std::chrono::duration<double>(segment.last_presentation_time).count();

    transcribe::ProjectDocument project;
    project.id = "calibration-host-fixture";
    project.title = "Calibration host fixture";
    transcribe::InterpretationOptions interpretation_options;
    interpretation_options.tempo_bpm = 120;
    interpretation_options.instrument = "guitar";
    const std::vector<transcribe::Note> notes{{64, .25, .5, "E4", .9, .2}};
    const auto interpretation =
        transcribe::interpret_notes(notes, interpretation_options);
    project.score = transcribe::make_score_document(
        interpretation, 0, "taps.wav",
        transcribe::metadata_for_hypothesis(interpretation.hypotheses.front()),
        transcribe::GuitarTabOptions{});
    project.score.source_sample_rate = sample_rate;
    project.audio.policy = transcribe::ProjectAudioPolicy::ExternalReference;
    project.audio.reference_path = "taps.wav";
    project.audio.relative_to_project = true;
    project.audio.sample_rate = sample_rate;
    project.audio.frame_count = audio.samples.size();
    video.reference_path = "camera.mp4";
    video.relative_to_project = true;
    project.videos.push_back(std::move(video));
    transcribe::save_project_file_atomic(project_path, project);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "Usage: transcriber-calibration-fixture DIRECTORY\n";
        return 2;
    }
    try {
        make_fixture(std::filesystem::path(argv[1]));
    } catch (const std::exception& error) {
        std::cerr << "Calibration fixture failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
