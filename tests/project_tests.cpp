#include "transcribe/project.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace {

transcribe::ProjectDocument sample_project() {
    transcribe::ProjectDocument project;
    project.id = "project-fixture";
    project.title = "Fixture project";
    project.score = transcribe::make_empty_score_document("score-fixture");
    project.audio.policy = transcribe::ProjectAudioPolicy::ExternalReference;
    project.audio.reference_path = "audio/source.wav";
    project.audio.relative_to_project = true;
    project.audio.sample_rate = 48000;
    project.audio.channels = 1;
    project.audio.frame_count = 48000 * 3;
    project.analysis.backend_identifier = "builtin:yin";
    project.analysis.model_identifier = "builtin:yin";
    project.analysis.instrument_prior = "guitar";
    project.analysis.live_backend = "spectral";
    project.analysis.tempo_automatic = false;
    project.analysis.meter_automatic = false;
    project.analysis.key_automatic = false;
    project.analysis.preserve_expressive_timing = true;
    project.exports.push_back({
        "musicxml", "fixture.musicxml", project.score.revision, true, {}});
    return project;
}

transcribe::ProjectVideo sample_video() {
    transcribe::ProjectVideo video;
    video.id = "camera-main";
    video.reference_path = "video/performance.mp4";
    video.relative_to_project = true;
    video.container = "mp4";
    video.codec = "h264";
    video.width = 1920;
    video.height = 1080;
    video.nominal_fps = 30;
    video.frame_count = 60;
    video.duration_seconds = 2;
    video.file_size_bytes = 1024;
    video.modified_time_milliseconds = 123456789;
    transcribe::ProjectVideoSegment segment;
    segment.stream_id = "camera-stream";
    segment.epoch = 7;
    segment.first_frame = 0;
    segment.frame_count = 60;
    segment.first_presentation_time =
        std::chrono::nanoseconds(9'007'199'254'740'993LL);
    segment.last_presentation_time =
        segment.first_presentation_time + std::chrono::seconds(2);
    segment.clock_mapping.stream_id = segment.stream_id;
    segment.clock_mapping.epoch = segment.epoch;
    segment.clock_mapping.provenance =
        transcribe::media::ClockMappingProvenance::ArrivalTimeEstimate;
    segment.clock_mapping.stream_origin = segment.first_presentation_time;
    segment.clock_mapping.valid_stream_start = segment.first_presentation_time;
    segment.clock_mapping.valid_stream_end = segment.last_presentation_time;
    segment.clock_mapping.audio_time_at_stream_origin_seconds = 0;
    segment.clock_mapping.valid_audio_start_seconds = 0;
    segment.clock_mapping.valid_audio_end_seconds = 2;
    segment.clock_mapping.drift_ppm = 12.5;
    segment.clock_mapping.residual_error_seconds = .002;
    video.segments.push_back(segment);
    video.gaps.push_back({7, 15, transcribe::ProjectVideoGapKind::DroppedFrame});
    video.camera_description = "Overhead camera";
    return video;
}

transcribe::ProjectFretboardCalibration sample_fretboard_calibration() {
    transcribe::ProjectFretboardCalibration calibration;
    calibration.reference_epoch = 7;
    calibration.reference_frame = 30;
    calibration.reference_fret = 12;
    calibration.string_count = 6;
    calibration.nut_bass_edge = {.2, .75};
    calibration.nut_treble_edge = {.2, .25};
    calibration.reference_treble_edge = {.8, .2};
    calibration.reference_bass_edge = {.8, .8};
    return calibration;
}

std::string as_version_three_project(const transcribe::ProjectDocument& project) {
    auto json = transcribe::serialize_project_document(project);
    const auto integrity = json.find(",\"integrity\":");
    REQUIRE(integrity != std::string::npos);
    json.erase(integrity);
    json += '}';
    const std::string current_version = "\"project_schema_version\":6";
    const auto version = json.find(current_version);
    REQUIRE(version != std::string::npos);
    json.replace(version, current_version.size(), "\"project_schema_version\":3");
    const std::string visual_cost = ",\"visual_disagreement_cost\":0";
    const auto cost = json.find(visual_cost);
    if (cost != std::string::npos) json.erase(cost, visual_cost.size());
    const std::string visual_observations =
        ",\"visual_fingering_observations\":[]";
    const auto observations = json.find(visual_observations);
    if (observations != std::string::npos)
        json.erase(observations, visual_observations.size());
    const std::string fretboard_field = ",\"fretboard_calibration\":null";
    auto fretboard = json.find(fretboard_field);
    while (fretboard != std::string::npos) {
        json.erase(fretboard, fretboard_field.size());
        fretboard = json.find(fretboard_field, fretboard);
    }
    const std::string new_fields =
        ",\"calibration\":null,\"manual_adjustment_prior\":null";
    auto field = json.find(new_fields);
    while (field != std::string::npos) {
        json.erase(field, new_fields.size());
        field = json.find(new_fields, field);
    }
    std::uint32_t crc = 0xffffffffU;
    for (const unsigned char character : json) {
        crc ^= character;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
    }
    std::ostringstream checksum;
    checksum << std::hex << std::setfill('0') << std::setw(8) << (crc ^ 0xffffffffU);
    json.pop_back();
    json += ",\"integrity\":{\"algorithm\":\"crc32-canonical-v3\",\"value\":\"" +
            checksum.str() + "\"}}";
    return json;
}

std::string as_version_four_project(const transcribe::ProjectDocument& project) {
    auto json = transcribe::serialize_project_document(project);
    const auto integrity = json.find(",\"integrity\":");
    REQUIRE(integrity != std::string::npos);
    json.erase(integrity);
    json += '}';
    const std::string current_version = "\"project_schema_version\":6";
    const auto version = json.find(current_version);
    REQUIRE(version != std::string::npos);
    json.replace(version, current_version.size(), "\"project_schema_version\":4");
    const std::string visual_cost = ",\"visual_disagreement_cost\":0";
    const auto cost = json.find(visual_cost);
    if (cost != std::string::npos) json.erase(cost, visual_cost.size());
    const std::string visual_observations =
        ",\"visual_fingering_observations\":[]";
    const auto observations = json.find(visual_observations);
    if (observations != std::string::npos)
        json.erase(observations, visual_observations.size());
    const std::string fretboard_field = ",\"fretboard_calibration\":null";
    auto fretboard = json.find(fretboard_field);
    while (fretboard != std::string::npos) {
        json.erase(fretboard, fretboard_field.size());
        fretboard = json.find(fretboard_field, fretboard);
    }
    std::uint32_t crc = 0xffffffffU;
    for (const unsigned char character : json) {
        crc ^= character;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
    }
    std::ostringstream checksum;
    checksum << std::hex << std::setfill('0') << std::setw(8) << (crc ^ 0xffffffffU);
    json.pop_back();
    json += ",\"integrity\":{\"algorithm\":\"crc32-canonical-v4\",\"value\":\"" +
            checksum.str() + "\"}}";
    return json;
}

std::string as_version_five_project(const transcribe::ProjectDocument& project) {
    auto json = transcribe::serialize_project_document(project);
    const auto integrity = json.find(",\"integrity\":");
    REQUIRE(integrity != std::string::npos);
    json.erase(integrity);
    json += '}';
    const std::string current_version = "\"project_schema_version\":6";
    const auto version = json.find(current_version);
    REQUIRE(version != std::string::npos);
    json.replace(version, current_version.size(), "\"project_schema_version\":5");
    const std::string visual_cost = ",\"visual_disagreement_cost\":0";
    const auto cost = json.find(visual_cost);
    if (cost != std::string::npos) json.erase(cost, visual_cost.size());
    const std::string visual_observations =
        ",\"visual_fingering_observations\":[]";
    const auto observations = json.find(visual_observations);
    if (observations != std::string::npos)
        json.erase(observations, visual_observations.size());
    std::uint32_t crc = 0xffffffffU;
    for (const unsigned char character : json) {
        crc ^= character;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
    }
    std::ostringstream checksum;
    checksum << std::hex << std::setfill('0') << std::setw(8) << (crc ^ 0xffffffffU);
    json.pop_back();
    json += ",\"integrity\":{\"algorithm\":\"crc32-canonical-v5\",\"value\":\"" +
            checksum.str() + "\"}}";
    return json;
}

std::filesystem::path temporary_base(std::string_view label) {
    const auto suffix = std::chrono::steady_clock::now()
        .time_since_epoch().count();
    return std::filesystem::temp_directory_path() /
        ("transcriber-" + std::string(label) + "-" + std::to_string(suffix));
}

} // namespace

TEST_CASE("current project schema preserves edited musical and tablature state",
          "[project][serialization][video][corrections]") {
    auto project = sample_project();
    transcribe::InterpretationOptions interpretation_options;
    interpretation_options.tempo_bpm = 100.;
    interpretation_options.meter = transcribe::MeterConstraint{3, 4, {1, 1, 1}};
    interpretation_options.key_fifths = 2;
    interpretation_options.instrument = "guitar";
    transcribe::GuitarTabOptions tab_options;
    tab_options.string_tuning = {64, 59, 55, 50, 45, 38};
    tab_options.capo_fret = 2;
    const std::vector<transcribe::Note> notes{
        {64, .125, .75, "E4", .8, .3}, {59, 1.25, .5, "B3", .7, .2}};
    const auto interpretation = transcribe::interpret_notes(notes, interpretation_options);
    project.score = transcribe::make_score_document(interpretation, 0, "source.wav",
        transcribe::metadata_for_hypothesis(interpretation.hypotheses.front()), tab_options);
    project.score.source_sample_rate = 48000;
    const auto id = project.score.notes.front().id;
    transcribe::ScoreEditor editor(project.score);
    transcribe::ScoreTransaction transaction;
    transaction.base_revision = project.score.revision;
    transaction.reason = "Hand-corrected phrase";
    transaction.commands = {
        transcribe::ChangeScorePitch{id, 67},
        transcribe::ChangeScoreDuration{id, 1.25},
        transcribe::ChangeScoreFingering{id, 1, 1}};
    editor.apply(transaction);
    project.score = editor.document();
    project.exports = {{
        "json", "fixture.score.json", project.score.revision, true, {}}};
    project.videos.push_back(sample_video());
    transcribe::set_project_video_fretboard_calibration(
        project, "camera-main", sample_fretboard_calibration());
    transcribe::VisualFingeringObservation observation;
    observation.id = "visual-note-1";
    observation.note_id = id;
    observation.video_id = "camera-main";
    observation.epoch = 7;
    observation.first_frame = 20;
    observation.last_frame = 25;
    observation.state = transcribe::VisualFingeringObservationState::Visible;
    observation.source = "Manual";
    observation.candidates = {{1, 1, .75}};
    transcribe::set_project_visual_fingering_observation(project, observation);
    project.annotations = {{"phrase", id, "Keep this expressive onset."},
                           {"project-notes", {}, "Original take; no embedded audio."}};
    transcribe::ProjectFingeringAlternative alternative;
    alternative.cost = 2.5;
    alternative.cost_components[2] = 2.5;
    alternative.positions = {{id, 2, 6}};
    project.fingering_alternatives = {alternative};
    project.fingering_alternatives_truncated = true;
    project.analysis.quantization = "evidence";
    project.analysis.quantization_strength = .25;
    project.analysis.minimum_rhythm_evidence = .8;
    project.analysis.retain_review_evidence = true;
    project.analysis.bounded_inference = true;
    project.analysis.model_identifier = "local-model";
    project.analysis.model_reference = "models/model.onnx";
    project.analysis.model_version = "hand-verified-v1";
    project.analysis.provider = "cpu";
    const auto serialized = transcribe::serialize_project_document(project);
    const auto restored = transcribe::deserialize_project_document(serialized);
    REQUIRE(transcribe::serialize_score_document(restored.score) ==
            transcribe::serialize_score_document(project.score));
    REQUIRE(transcribe::serialize_project_document(restored) == serialized);
    REQUIRE(restored.score.notes.front().measured_onset_seconds == .125);
    REQUIRE(restored.score.notes.front().duration_quarters == 1.25);
    REQUIRE(restored.score.notes.front().sounding_midi_pitch == 67);
    REQUIRE(restored.score.tab_notes.front().string_number == 1);
    REQUIRE(restored.score.tab_notes.front().fret == 1);
    REQUIRE(restored.score.instrument.capo_fret == 2);
    REQUIRE(restored.score.instrument.tuning.back() == 38);
    REQUIRE(restored.score.metadata.time_numerator == 3);
    REQUIRE(restored.score.metadata.key_fifths == 2);
    REQUIRE_FALSE(restored.score.corrections.empty());
    REQUIRE(restored.score.corrections.front().reason == "Hand-corrected phrase");
    REQUIRE(restored.exports.size() == 1);
    REQUIRE(restored.exports.front().format == "json");
    REQUIRE(restored.exports.front().score_revision == restored.score.revision);
    REQUIRE(restored.videos.size() == 1);
    REQUIRE(restored.videos.front().fretboard_calibration);
    REQUIRE(restored.videos.front().fretboard_calibration->reference_frame == 30);
    REQUIRE(restored.visual_fingering_observations.size() == 1);
    REQUIRE(restored.visual_fingering_observations.front().note_id == id);
    REQUIRE(restored.visual_fingering_observations.front().candidates.size() == 1);
    REQUIRE(restored.visual_fingering_observations.front().candidates.front().fret == 1);
    REQUIRE(restored.annotations.front().note_id == id);
    REQUIRE(restored.fingering_alternatives.front().positions.front().fret == 6);
    REQUIRE(restored.fingering_alternatives.front().cost_components[2] == 2.5);
    REQUIRE(restored.fingering_alternatives_truncated);
    REQUIRE(restored.analysis.quantization_strength == .25);
    REQUIRE(restored.analysis.minimum_rhythm_evidence == .8);
    REQUIRE(restored.analysis.retain_review_evidence);
    REQUIRE(restored.analysis.bounded_inference);
    REQUIRE(restored.analysis.model_version == "hand-verified-v1");
    transcribe::ScoreEditor reopened(restored.score);
    REQUIRE_THROWS(reopened.undo(restored.score.revision));
}

TEST_CASE("version one project wrappers explicitly migrate to current settings",
          "[project][migration]") {
    const auto legacy =
        "{\"format\":\"transcriber-project\",\"project_schema_version\":1,"
        "\"id\":\"v1-project\",\"title\":\"Version one\",\"last_saved_path\":\"\","
        "\"audio\":{\"policy\":\"external-reference\",\"reference_path\":\"original.wav\","
        "\"relative_to_project\":true,\"sample_rate\":48000,\"channels\":1,\"frame_count\":96000},"
        "\"analysis\":{\"backend_identifier\":\"builtin:yin\",\"model_identifier\":\"builtin:yin\","
        "\"model_reference\":\"\",\"instrument_prior\":\"guitar\",\"live_backend\":\"yin\","
        "\"polyphonic\":false,\"fast_preview\":false,\"preserve_expressive_timing\":true,"
        "\"latency_ms\":30},\"exports\":[],\"score\":" +
        transcribe::serialize_score_document(sample_project().score) + "}";
    const auto project = transcribe::deserialize_project_document(legacy);
    REQUIRE(project.schema_version == transcribe::project_schema_version);
    REQUIRE(project.audio.original_reference == "original.wav");
    REQUIRE(project.audio.relative_to_project);
    REQUIRE(project.analysis.quantization == "legacy");
    REQUIRE(project.analysis.preserve_expressive_timing);
    REQUIRE(project.annotations.empty());
    REQUIRE(project.fingering_alternatives.empty());
    REQUIRE_NOTHROW(transcribe::deserialize_project_document(
        transcribe::serialize_project_document(project)));
}

TEST_CASE("version two project integrity preserves nested score schema one",
          "[project][migration][serialization]") {
    auto project = sample_project();
    project.score.schema_version = transcribe::legacy_score_schema_version;
    const auto serialized = transcribe::serialize_project_document(project);
    REQUIRE(serialized.find("\"score\":{\"schema_version\":1") !=
            std::string::npos);
    const auto restored = transcribe::deserialize_project_document(serialized);
    REQUIRE(restored.score.schema_version ==
            transcribe::legacy_score_schema_version);
    REQUIRE(transcribe::serialize_project_document(restored) == serialized);
}

TEST_CASE("project integrity rejects valid JSON with corrupted musical metadata",
          "[project][validation]") {
    auto json = transcribe::serialize_project_document(sample_project());
    const auto title = json.find("Fixture project");
    REQUIRE(title != std::string::npos);
    json[title] = 'X';
    REQUIRE_THROWS_WITH(transcribe::deserialize_project_document(json),
        "Project integrity check failed. Open a recovery copy or restore a known-good project.");
    json = transcribe::serialize_project_document(sample_project());
    const auto checksum = json.rfind("\"value\":\"");
    REQUIRE(checksum != std::string::npos);
    json[checksum + 9] = json[checksum + 9] == '0' ? '1' : '0';
    REQUIRE_THROWS(transcribe::deserialize_project_document(json));
    json = transcribe::serialize_project_document(sample_project());
    json.resize(json.size() / 2);
    REQUIRE_THROWS(transcribe::deserialize_project_document(json));
}

TEST_CASE("projects reject embedded paths invalid settings and oversized content",
          "[project][validation]") {
    for (const auto& path : std::vector<std::string>{"../outside.wav", "..\\outside.wav", "/absolute.wav",
                                   "C:\\absolute.wav", "data:audio/wav,AA", std::string("audio\0.wav", 10)}) {
        auto project = sample_project();
        project.audio.reference_path = path;
        REQUIRE_THROWS(transcribe::serialize_project_document(project));
    }
    auto project = sample_project();
    project.audio.policy = transcribe::ProjectAudioPolicy::ProjectCopy;
    project.audio.relative_to_project = false;
    REQUIRE_THROWS(transcribe::serialize_project_document(project));
    project = sample_project();
    project.analysis.quantization_strength = std::numeric_limits<double>::quiet_NaN();
    REQUIRE_THROWS(transcribe::serialize_project_document(project));
    project = sample_project();
    project.analysis.live_backend = "arbitrary-plugin";
    REQUIRE_THROWS(transcribe::serialize_project_document(project));
    project = sample_project();
    project.annotations = {{"annotation", "missing-note", "Unanchored?"}};
    REQUIRE_THROWS(transcribe::serialize_project_document(project));
    project.annotations = {{"annotation", {}, std::string(16385, 'x')}};
    REQUIRE_THROWS(transcribe::serialize_project_document(project));
    project.annotations = {{"same", {}, "one"}, {"same", {}, "two"}};
    REQUIRE_THROWS(transcribe::serialize_project_document(project));
    REQUIRE_THROWS(transcribe::deserialize_project_document(std::string(
        transcribe::maximum_project_bytes + 1, ' ')));
}

TEST_CASE("explicit audio copies are portable and failed saves preserve older assets",
          "[project][audio][persistence]") {
    const auto root = temporary_base("portable");
    const auto moved = temporary_base("relocated");
    std::filesystem::create_directories(root);
    const auto source = root / std::filesystem::path(u8"original \u00e9.wav");
    const auto path = root / std::filesystem::path(u8"project \u00e9.transcriber");
    transcribe::AudioBuffer audio;
    audio.sample_rate = 48000;
    audio.samples = {.1f, .2f, -.3f};
    transcribe::write_audio_wav_atomic(source, audio);
    auto project = sample_project();
    project.audio.frame_count = audio.samples.size();
    transcribe::relink_project_audio(project, path, source);
    const auto saved = transcribe::save_project_with_audio_copy(path, project, source);
    REQUIRE(saved.audio.policy == transcribe::ProjectAudioPolicy::ProjectCopy);
    REQUIRE(saved.audio.relative_to_project);
    REQUIRE_FALSE(saved.audio.original_reference.empty());
    const auto asset = transcribe::resolve_project_audio_path(saved, path);
    REQUIRE(asset != source);
    REQUIRE(transcribe::read_wav(asset).samples == audio.samples);
    const auto again = transcribe::save_project_with_audio_copy(path, saved, source);
    REQUIRE(again.audio.reference_path != saved.audio.reference_path);
    REQUIRE(std::filesystem::is_regular_file(asset));
    REQUIRE_THROWS(transcribe::save_project_with_audio_copy(source, project, source));
    REQUIRE(transcribe::read_wav(source).samples == audio.samples);
    REQUIRE_THROWS(transcribe::save_project_with_audio_copy(path, saved, root / "missing.wav"));
    REQUIRE(transcribe::load_project_file(path).audio.reference_path == again.audio.reference_path);
    const auto files_before = std::distance(std::filesystem::directory_iterator(root),
                                          std::filesystem::directory_iterator());
    REQUIRE_THROWS(transcribe::save_project_with_audio_copy(root, saved, source));
    REQUIRE(std::distance(std::filesystem::directory_iterator(root),
                          std::filesystem::directory_iterator()) == files_before);
    std::filesystem::remove(source);
    std::filesystem::rename(root, moved);
    const auto relocated_path = moved / path.filename();
    const auto relocated = transcribe::load_project_file(relocated_path);
    REQUIRE(std::filesystem::is_regular_file(
        transcribe::resolve_project_audio_path(relocated, relocated_path)));
    REQUIRE(transcribe::read_wav(transcribe::resolve_project_audio_path(
        relocated, relocated_path)).samples == audio.samples);
    for (const auto& file : std::filesystem::directory_iterator(moved))
        std::filesystem::remove(file.path());
    std::filesystem::remove(moved);
}

TEST_CASE("audio relocation validates WAV identity without changing edited scores",
          "[project][audio]") {
    const auto source = std::filesystem::path(temporary_base("relink").string() + ".wav");
    transcribe::AudioBuffer audio;
    audio.sample_rate = 48000;
    audio.samples = {0, .5f};
    transcribe::write_audio_wav_atomic(source, audio);
    auto project = sample_project();
    project.audio.frame_count = 2;
    const auto score = transcribe::serialize_score_document(project.score);
    transcribe::relink_project_audio(project, source.parent_path() / "take.transcriber", source);
    REQUIRE(transcribe::serialize_score_document(project.score) == score);
    REQUIRE(project.audio.relative_to_project);
    project.audio.frame_count = 3;
    REQUIRE_THROWS(transcribe::relink_project_audio(project, {}, source));
    REQUIRE(project.audio.frame_count == 3);
    project.audio.frame_count = 2;
    project.audio.sample_rate = 44100;
    REQUIRE_THROWS(transcribe::relink_project_audio(project, {}, source));
    std::filesystem::remove(source);
}

TEST_CASE("live saves use immutable assets and do not replace older recovery audio",
          "[project][audio][persistence]") {
    const auto root = temporary_base("live-project");
    std::filesystem::create_directory(root);
    const auto path = root / "live.transcriber";
    transcribe::AudioBuffer audio;
    audio.sample_rate = 48000;
    audio.samples = {.1f, -.2f};
    auto project = sample_project();
    const auto first = transcribe::save_project_with_live_audio(path, project, audio);
    const auto first_audio = transcribe::resolve_project_audio_path(first, path);
    audio.samples = {.8f};
    const auto next = transcribe::save_project_with_live_audio(path, first, audio);
    REQUIRE(first.audio.policy == transcribe::ProjectAudioPolicy::ProjectCopy);
    REQUIRE(next.audio.reference_path != first.audio.reference_path);
    REQUIRE(transcribe::read_wav(first_audio).samples == std::vector<float>{.1f, -.2f});
    project.title.clear();
    REQUIRE_THROWS(transcribe::save_project_with_live_audio(path, project, audio));
    REQUIRE(transcribe::load_project_file(path).audio.reference_path == next.audio.reference_path);
    REQUIRE(transcribe::load_project_file(path).audio.frame_count == 1);
    const auto empty_path = root / "empty.transcriber";
    { std::ofstream empty(empty_path); }
    REQUIRE_THROWS(transcribe::load_project_file(empty_path));
    for (const auto& file : std::filesystem::directory_iterator(root))
        std::filesystem::remove(file.path());
    std::filesystem::remove(root);
}

TEST_CASE("documented guitar project fixture opens and survives canonical round trips",
          "[project][fixture]") {
    const auto path = std::filesystem::path(__FILE__).parent_path() /
        "fixtures" / "projects" / "guitar-phrase.transcriber";
    const auto project = transcribe::load_project_file(path);
    REQUIRE(project.schema_version == transcribe::project_schema_version);
    REQUIRE(project.videos.empty());
    REQUIRE(project.audio.policy == transcribe::ProjectAudioPolicy::ScoreOnly);
    REQUIRE(project.score.notes.size() == 1);
    REQUIRE(project.score.notes.front().sounding_midi_pitch == 64);
    REQUIRE(project.annotations.front().id == "project-notes");
    const auto serialized = transcribe::serialize_project_document(project);
    REQUIRE(transcribe::serialize_project_document(
        transcribe::deserialize_project_document(serialized)) == serialized);
}

TEST_CASE("project save and import enforce the same byte limit",
          "[project][limits]") {
    auto project = sample_project();
    for (std::size_t index = 0; index < 4096; ++index)
        project.annotations.push_back({std::to_string(index), {}, std::string(16384, 'x')});
    REQUIRE_THROWS_AS(transcribe::serialize_project_document(project), std::length_error);
}

TEST_CASE("versioned projects round trip score, audio, configuration and exports",
          "[project][serialization]") {
    const auto original = sample_project();
    const auto restored =
        transcribe::deserialize_project_document(
            transcribe::serialize_project_document(original));
    REQUIRE(restored.schema_version == transcribe::project_schema_version);
    REQUIRE(restored.id == original.id);
    REQUIRE(restored.title == original.title);
    REQUIRE(restored.audio.policy ==
            transcribe::ProjectAudioPolicy::ExternalReference);
    REQUIRE(restored.audio.reference_path == "audio/source.wav");
    REQUIRE(restored.audio.relative_to_project);
    REQUIRE(restored.audio.sample_rate == 48000);
    REQUIRE(restored.audio.frame_count == 144000);
    REQUIRE(restored.analysis.live_backend == "spectral");
    REQUIRE_FALSE(restored.analysis.tempo_automatic);
    REQUIRE_FALSE(restored.analysis.meter_automatic);
    REQUIRE_FALSE(restored.analysis.key_automatic);
    REQUIRE(restored.analysis.preserve_expressive_timing);
    REQUIRE(restored.exports.size() == 1);
    REQUIRE(restored.exports.front().score_revision == original.score.revision);
    REQUIRE(restored.score.id == original.score.id);
    REQUIRE(restored.score.history.size() == original.score.history.size());
    REQUIRE(restored.score.history.back().reason ==
            original.score.history.back().reason);
}

TEST_CASE("project JSON export status round trips and retains validation",
          "[project][serialization][validation]") {
    auto project = sample_project();
    project.exports.push_back(
        {"json", "output/accepted.score.json", project.score.revision, true, {}});
    const auto restored = transcribe::deserialize_project_document(
        transcribe::serialize_project_document(project));
    REQUIRE(restored.exports.size() == 2);
    const auto& json_export = restored.exports.back();
    REQUIRE(json_export.format == "json");
    REQUIRE(json_export.path == "output/accepted.score.json");
    REQUIRE(json_export.score_revision == project.score.revision);
    REQUIRE(json_export.success);
    REQUIRE(json_export.error.empty());

    project.exports.back().success = false;
    project.exports.back().error = "Could not write \"accepted.score.json\"";
    const auto failed = transcribe::deserialize_project_document(
        transcribe::serialize_project_document(project));
    REQUIRE_FALSE(failed.exports.back().success);
    REQUIRE(failed.exports.back().error == project.exports.back().error);

    SECTION("duplicate formats remain invalid") {
        project.exports.push_back(project.exports.back());
        REQUIRE_THROWS_AS(transcribe::serialize_project_document(project),
                          std::invalid_argument);
    }
    SECTION("unknown formats remain invalid") {
        project.exports.back().format = "unknown";
        REQUIRE_THROWS_AS(transcribe::serialize_project_document(project),
                          std::invalid_argument);
    }
    SECTION("empty paths remain invalid") {
        project.exports.back().path.clear();
        REQUIRE_THROWS_AS(transcribe::serialize_project_document(project),
                          std::invalid_argument);
    }
    SECTION("invalid revisions remain invalid") {
        project.exports.back().score_revision = 0;
        REQUIRE_THROWS_AS(transcribe::serialize_project_document(project),
                          std::invalid_argument);
        project.exports.back().score_revision = project.score.revision + 1;
        REQUIRE_THROWS_AS(transcribe::serialize_project_document(project),
                          std::invalid_argument);
    }
    SECTION("oversized errors remain invalid") {
        project.exports.back().error.assign(4097, 'x');
        REQUIRE_THROWS_AS(transcribe::serialize_project_document(project),
                          std::invalid_argument);
    }
}

TEST_CASE("current schema persists video metadata and synchronization provenance",
          "[project][video][serialization]") {
    auto original = sample_project();
    original.videos.push_back(sample_video());
    const auto json = transcribe::serialize_project_document(original);
    REQUIRE(json.find("\"crc32-canonical-v6\"") != std::string::npos);
    const auto restored = transcribe::deserialize_project_document(json);
    REQUIRE(restored.videos.size() == 1);
    const auto& video = restored.videos.front();
    REQUIRE(video.id == "camera-main");
    REQUIRE(video.reference_path == "video/performance.mp4");
    REQUIRE(video.policy == transcribe::ProjectVideoPolicy::ExternalReference);
    REQUIRE(video.width == 1920);
    REQUIRE(video.frame_count == 60);
    REQUIRE(video.segments.size() == 1);
    REQUIRE(video.segments.front().first_presentation_time.count() ==
            9'007'199'254'740'993LL);
    REQUIRE(video.segments.front().clock_mapping.provenance ==
            transcribe::media::ClockMappingProvenance::ArrivalTimeEstimate);
    REQUIRE(video.segments.front().clock_mapping.drift_ppm == 12.5);
    REQUIRE(video.segments.front().clock_mapping.residual_error_seconds == .002);
    REQUIRE(video.gaps.front().frame_index == 15);
    REQUIRE(video.camera_description == "Overhead camera");
    REQUIRE(transcribe::serialize_project_document(restored) == json);
}

TEST_CASE("version three video projects retain their original canonical checksum",
          "[project][video][serialization]") {
    auto original = sample_project();
    original.videos.push_back(sample_video());
    const auto legacy = as_version_three_project(original);
    const auto restored = transcribe::deserialize_project_document(legacy);
    REQUIRE(restored.schema_version == transcribe::project_schema_version);
    REQUIRE(restored.videos.size() == 1);
    REQUIRE_FALSE(restored.videos.front().segments.front().calibration);
    REQUIRE_FALSE(restored.videos.front().segments.front().manual_adjustment_prior);
    REQUIRE(restored.videos.front().segments.front().clock_mapping.drift_ppm == 12.5);
    auto corrupted = legacy;
    const auto title = corrupted.find("Fixture project");
    REQUIRE(title != std::string::npos);
    corrupted.replace(title, 15, "Changed project");
    REQUIRE_THROWS(transcribe::deserialize_project_document(corrupted));
}

TEST_CASE("version four video projects migrate without inventing fretboard geometry",
          "[project][video][serialization][migration]") {
    auto original = sample_project();
    original.videos.push_back(sample_video());
    const auto legacy = as_version_four_project(original);
    const auto restored = transcribe::deserialize_project_document(legacy);
    REQUIRE(restored.schema_version == transcribe::project_schema_version);
    REQUIRE(restored.videos.size() == 1);
    REQUIRE_FALSE(restored.videos.front().fretboard_calibration);
    REQUIRE_FALSE(restored.videos.front().segments.front().calibration);
    REQUIRE_FALSE(restored.videos.front().segments.front().manual_adjustment_prior);
    REQUIRE(restored.videos.front().segments.front().clock_mapping.drift_ppm == 12.5);
}

TEST_CASE("version five canonical project checksums remain stable after schema six",
          "[project][video][serialization][migration]") {
    auto original = sample_project();
    original.videos.push_back(sample_video());
    transcribe::set_project_video_fretboard_calibration(
        original, "camera-main", sample_fretboard_calibration());
    const auto legacy = as_version_five_project(original);
    const auto restored = transcribe::deserialize_project_document(legacy);
    REQUIRE(restored.schema_version == transcribe::project_schema_version);
    REQUIRE(restored.videos.front().fretboard_calibration);
    REQUIRE(restored.visual_fingering_observations.empty());
    REQUIRE(restored.analysis.visual_disagreement_cost == 0);
    auto corrupted = legacy;
    const auto title = corrupted.find("Fixture project");
    REQUIRE(title != std::string::npos);
    corrupted.replace(title, 15, "Changed project");
    REQUIRE_THROWS(transcribe::deserialize_project_document(corrupted));
}

TEST_CASE("fretboard geometry calibration persists and validates without editing the score",
          "[project][video][fretboard-calibration]") {
    auto project = sample_project();
    project.videos.push_back(sample_video());
    const auto score_before = transcribe::serialize_score_document(project.score);
    const auto calibration = sample_fretboard_calibration();
    transcribe::set_project_video_fretboard_calibration(
        project, "camera-main", calibration);
    REQUIRE(project.videos.front().fretboard_calibration);
    REQUIRE(transcribe::serialize_score_document(project.score) == score_before);

    auto restored = transcribe::deserialize_project_document(
        transcribe::serialize_project_document(project));
    const auto& saved = restored.videos.front().fretboard_calibration;
    REQUIRE(saved);
    REQUIRE(saved->reference_epoch == 7);
    REQUIRE(saved->reference_frame == 30);
    REQUIRE(saved->reference_fret == 12);
    REQUIRE(saved->string_count == 6);
    REQUIRE(saved->nut_bass_edge.x == .2);
    REQUIRE(saved->nut_bass_edge.y == .75);
    REQUIRE(saved->reference_treble_edge.x == .8);
    REQUIRE(saved->reference_treble_edge.y == .2);
    REQUIRE(transcribe::serialize_score_document(restored.score) == score_before);

    SECTION("failed updates preserve the prior calibration") {
        auto invalid = calibration;
        invalid.reference_frame = 15;
        REQUIRE_THROWS_AS(transcribe::set_project_video_fretboard_calibration(
            restored, "camera-main", invalid), std::invalid_argument);
        REQUIRE(restored.videos.front().fretboard_calibration->reference_frame == 30);
        invalid = calibration;
        invalid.string_count = 1;
        REQUIRE_THROWS_AS(transcribe::set_project_video_fretboard_calibration(
            restored, "camera-main", invalid), std::invalid_argument);
        invalid = calibration;
        invalid.reference_bass_edge = invalid.nut_treble_edge;
        REQUIRE_THROWS_AS(transcribe::set_project_video_fretboard_calibration(
            restored, "camera-main", invalid), std::invalid_argument);
        invalid = calibration;
        invalid.reference_treble_edge.x = 1.1;
        REQUIRE_THROWS_AS(transcribe::set_project_video_fretboard_calibration(
            restored, "camera-main", invalid), std::invalid_argument);
        REQUIRE(restored.videos.front().fretboard_calibration->reference_frame == 30);
    }

    transcribe::clear_project_video_fretboard_calibration(restored, "camera-main");
    REQUIRE_FALSE(restored.videos.front().fretboard_calibration);
    REQUIRE(transcribe::serialize_score_document(restored.score) == score_before);
}

TEST_CASE("visual fingering observations persist as separate frame-linked evidence",
          "[project][video][fingering][visual-evidence]") {
    auto project = sample_project();
    project.videos.push_back(sample_video());
    transcribe::InterpretationOptions interpretation_options;
    interpretation_options.instrument = "guitar";
    transcribe::GuitarTabOptions tab_options;
    const std::vector<transcribe::Note> notes{{64, .25, .5, "E4", .9}};
    const auto interpretation =
        transcribe::interpret_notes(notes, interpretation_options);
    project.score = transcribe::make_score_document(
        interpretation, 0, "source.wav",
        transcribe::metadata_for_hypothesis(interpretation.hypotheses.front()),
        tab_options);
    project.analysis.visual_disagreement_cost = 4.25;
    const auto note_id = project.score.notes.front().id;
    transcribe::set_project_video_fretboard_calibration(
        project, "camera-main", sample_fretboard_calibration());

    transcribe::VisualFingeringObservation observation;
    observation.id = "visual-note-1";
    observation.note_id = note_id;
    observation.video_id = "camera-main";
    observation.epoch = 7;
    observation.first_frame = 20;
    observation.last_frame = 25;
    observation.state = transcribe::VisualFingeringObservationState::Visible;
    observation.source = "Manual";
    observation.candidates = {{1, 0, .37}};
    transcribe::set_project_visual_fingering_observation(
        project, observation);
    REQUIRE(project.visual_fingering_observations.size() == 1);
    REQUIRE(project.visual_fingering_observations.front().calibration);
    REQUIRE(project.visual_fingering_observations.front()
                .calibration->reference_frame == 30);

    const auto serialized = transcribe::serialize_project_document(project);
    REQUIRE(serialized.find("\"project_schema_version\":6") != std::string::npos);
    REQUIRE(serialized.find("\"visual_fingering_observations\"") !=
            std::string::npos);
    const auto restored = transcribe::deserialize_project_document(serialized);
    REQUIRE(restored.visual_fingering_observations.size() == 1);
    const auto& saved = restored.visual_fingering_observations.front();
    REQUIRE(saved.id == "visual-note-1");
    REQUIRE(saved.note_id == note_id);
    REQUIRE(saved.first_frame == 20);
    REQUIRE(saved.last_frame == 25);
    REQUIRE(saved.state ==
            transcribe::VisualFingeringObservationState::Visible);
    REQUIRE(saved.candidates.front().string_number == 1);
    REQUIRE(saved.candidates.front().fret == 0);
    REQUIRE(saved.candidates.front().raw_score == .37);
    REQUIRE(saved.calibration->reference_frame == 30);
    REQUIRE(restored.analysis.visual_disagreement_cost == 4.25);
    REQUIRE(transcribe::serialize_project_document(restored) == serialized);

    SECTION("failed updates retain existing evidence") {
        observation.first_frame = 60;
        observation.last_frame = 61;
        REQUIRE_THROWS_AS(transcribe::set_project_visual_fingering_observation(
            project, observation), std::invalid_argument);
        REQUIRE(project.visual_fingering_observations.size() == 1);
        REQUIRE(project.visual_fingering_observations.front().first_frame == 20);
    }

    transcribe::remove_project_visual_fingering_observation(
        project, "visual-note-1");
    REQUIRE(project.visual_fingering_observations.empty());
    REQUIRE_THROWS_AS(transcribe::remove_project_visual_fingering_observation(
        project, "visual-note-1"), std::invalid_argument);
}

TEST_CASE("calibration events and manual clock undo survive project round trips",
          "[project][video][media-sync][calibration]") {
    auto project = sample_project();
    project.videos.push_back(sample_video());
    const auto original_score = transcribe::serialize_score_document(project.score);
    const auto& segment = project.videos.front().segments.front();
    std::vector<transcribe::media::CalibrationEvent> events;
    for (const std::uint64_t frame : {5U, 25U, 45U}) {
        events.push_back({
            frame * 1600, frame,
            segment.first_presentation_time +
                transcribe::media::MonotonicTime{
                    static_cast<std::int64_t>(frame * 1'000'000'000ULL / 30)},
            0.0});
    }
    const auto result = transcribe::media::estimate_calibration_mapping(
        segment.clock_mapping, segment.first_presentation_time,
        segment.last_presentation_time, events, project.audio.sample_rate,
        project.audio.frame_count, .02);
    const auto* estimate = std::get_if<transcribe::media::CalibrationEstimate>(&result);
    REQUIRE(estimate);
    transcribe::apply_project_video_calibration(
        project, "camera-main", 7, *estimate, project.audio.sample_rate);
    const auto calibrated_mapping = project.videos.front().segments.front().clock_mapping;
    transcribe::nudge_project_video_clock(project, "camera-main", 7, .025);
    auto restored = transcribe::deserialize_project_document(
        transcribe::serialize_project_document(project));
    const auto& saved_segment = restored.videos.front().segments.front();
    REQUIRE(saved_segment.calibration);
    REQUIRE(saved_segment.calibration->events.size() == 3);
    REQUIRE(saved_segment.calibration->events[1].video_frame == 25);
    REQUIRE(saved_segment.calibration->events[1].audio_frame == 40000);
    REQUIRE(saved_segment.calibration->audio_sample_rate == 48000);
    REQUIRE(saved_segment.calibration->audio_onset_uncertainty_seconds == .02);
    REQUIRE(saved_segment.clock_mapping.provenance ==
            transcribe::media::ClockMappingProvenance::ManualAdjustment);
    REQUIRE(saved_segment.manual_adjustment_prior);
    REQUIRE(saved_segment.manual_adjustment_prior->provenance ==
            transcribe::media::ClockMappingProvenance::CalibrationEvent);
    REQUIRE(saved_segment.clock_mapping.audio_time_at_stream_origin_seconds ==
            Catch::Approx(calibrated_mapping.audio_time_at_stream_origin_seconds + .025));
    REQUIRE(transcribe::serialize_score_document(restored.score) == original_score);
    transcribe::undo_project_video_clock_nudge(restored, "camera-main", 7);
    const auto& undone = restored.videos.front().segments.front();
    REQUIRE_FALSE(undone.manual_adjustment_prior);
    REQUIRE(undone.clock_mapping.provenance ==
            transcribe::media::ClockMappingProvenance::CalibrationEvent);
    REQUIRE(undone.clock_mapping.audio_time_at_stream_origin_seconds ==
            calibrated_mapping.audio_time_at_stream_origin_seconds);
    REQUIRE(transcribe::serialize_score_document(restored.score) == original_score);
    REQUIRE_THROWS(transcribe::undo_project_video_clock_nudge(restored, "camera-main", 7));
    REQUIRE_THROWS(transcribe::nudge_project_video_clock(restored, "camera-main", 7, 5.0));
}

TEST_CASE("video project references reject escaping paths and invalid mappings",
          "[project][video][validation]") {
    for (const auto& reference : {"../outside.mp4", "C:\\outside.mp4", "data:video/mp4,AA"}) {
        auto project = sample_project();
        auto video = sample_video();
        video.reference_path = reference;
        project.videos.push_back(video);
        REQUIRE_THROWS(transcribe::serialize_project_document(project));
    }
    auto project = sample_project();
    auto video = sample_video();
    video.segments.front().clock_mapping.epoch++;
    project.videos.push_back(video);
    REQUIRE_THROWS(transcribe::serialize_project_document(project));
    project = sample_project();
    video = sample_video();
    video.gaps.front().frame_index = video.frame_count;
    project.videos.push_back(video);
    REQUIRE_THROWS(transcribe::serialize_project_document(project));
}

TEST_CASE("video sidecars save immutably and missing media preserves score and audio",
          "[project][video][persistence]") {
    const auto root = temporary_base("video-project");
    std::filesystem::create_directory(root);
    const auto project_path = root / "take.transcriber";
    const auto source = root / "camera.mp4";
    {
        std::ofstream output(source, std::ios::binary);
        output << "video bytes";
    }
    auto original = sample_project();
    const auto saved = transcribe::save_project_with_video_copy(
        project_path, original, sample_video(), source);
    REQUIRE(saved.videos.size() == 1);
    REQUIRE(saved.videos.front().policy == transcribe::ProjectVideoPolicy::ProjectCopy);
    REQUIRE(saved.videos.front().relative_to_project);
    REQUIRE(saved.videos.front().reference_path != "pending-video-sidecar");
    REQUIRE(transcribe::inspect_project_video(saved.videos.front(), project_path).availability ==
            transcribe::ProjectVideoAvailability::Available);
    const auto copied_video =
        transcribe::resolve_project_video_path(saved.videos.front(), project_path);
    REQUIRE(std::filesystem::file_size(copied_video) == std::filesystem::file_size(source));
    REQUIRE(transcribe::load_project_file(project_path).videos.size() == 1);

    auto invalid = saved;
    invalid.title.clear();
    const auto sidecars_before = std::distance(
        std::filesystem::directory_iterator(root), std::filesystem::directory_iterator());
    REQUIRE_THROWS(transcribe::save_project_with_video_copy(
        project_path, invalid, sample_video(), source));
    REQUIRE(std::distance(std::filesystem::directory_iterator(root),
                          std::filesystem::directory_iterator()) == sidecars_before);
    const auto rejected_output = root / "not-a-project-file";
    std::filesystem::create_directory(rejected_output);
    const auto before_failed_commit = std::distance(
        std::filesystem::directory_iterator(root), std::filesystem::directory_iterator());
    REQUIRE_THROWS(transcribe::save_project_with_video_copy(
        rejected_output, saved, sample_video(), source));
    REQUIRE(std::distance(std::filesystem::directory_iterator(root),
                          std::filesystem::directory_iterator()) == before_failed_commit);
    std::filesystem::remove(rejected_output);

    const auto score_before = transcribe::serialize_score_document(saved.score);
    const auto audio_reference_before = saved.audio.reference_path;
    std::filesystem::remove(copied_video);
    REQUIRE(transcribe::inspect_project_video(saved.videos.front(), project_path).availability ==
            transcribe::ProjectVideoAvailability::Missing);
    const auto reopened = transcribe::load_project_file(project_path);
    REQUIRE(transcribe::serialize_score_document(reopened.score) == score_before);
    REQUIRE(reopened.audio.reference_path == audio_reference_before);

    for (const auto& file : std::filesystem::directory_iterator(root))
        std::filesystem::remove(file.path());
    std::filesystem::remove(root);
}

TEST_CASE("video relinking checks identity and commits only valid replacements",
          "[project][video][persistence]") {
    const auto root = temporary_base("video-relink");
    std::filesystem::create_directory(root);
    const auto source = root / "original.mp4";
    const auto wrong = root / "wrong.mp4";
    {
        std::ofstream output(source, std::ios::binary);
        output << "original video";
    }
    {
        std::ofstream output(wrong, std::ios::binary);
        output << "different";
    }
    auto video = transcribe::identify_project_video(source, sample_video());
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    REQUIRE(GetFileAttributesExW(
        source.c_str(), GetFileExInfoStandard, &attributes));
    ULARGE_INTEGER file_time{};
    file_time.LowPart = attributes.ftLastWriteTime.dwLowDateTime;
    file_time.HighPart = attributes.ftLastWriteTime.dwHighDateTime;
    REQUIRE(video.modified_time_milliseconds ==
            static_cast<std::int64_t>(file_time.QuadPart / 10'000) -
                11'644'473'600'000LL);
#else
    const auto system_time = std::filesystem::file_time_type::clock::to_sys(
        std::filesystem::last_write_time(source));
    REQUIRE(video.modified_time_milliseconds ==
            std::chrono::duration_cast<std::chrono::milliseconds>(
                system_time.time_since_epoch()).count());
#endif
    auto project = sample_project();
    project.videos.push_back(video);
    const auto original_reference = project.videos.front().reference_path;
    REQUIRE_THROWS(transcribe::relink_project_video(
        project, video.id, root / "take.transcriber", wrong));
    REQUIRE(project.videos.front().reference_path == original_reference);
    transcribe::relink_project_video(
        project, video.id, root / "take.transcriber", source);
    REQUIRE(project.videos.front().relative_to_project);
    REQUIRE(transcribe::inspect_project_video(
        project.videos.front(), root / "take.transcriber").availability ==
            transcribe::ProjectVideoAvailability::Available);
    project.videos.front().modified_time_milliseconds =
        video.modified_time_milliseconds + 11'644'473'600'000LL;
    REQUIRE(transcribe::inspect_project_video(
        project.videos.front(), root / "take.transcriber").availability ==
            transcribe::ProjectVideoAvailability::Available);
    transcribe::relink_project_video(
        project, video.id, root / "take.transcriber", source);
    REQUIRE(project.videos.front().modified_time_milliseconds ==
            video.modified_time_milliseconds);
    project.videos.front().modified_time_milliseconds += 1;
    REQUIRE(transcribe::inspect_project_video(
        project.videos.front(), root / "take.transcriber").availability ==
            transcribe::ProjectVideoAvailability::IdentityMismatch);
    transcribe::relink_project_video(
        project, video.id, root / "take.transcriber", source);
    REQUIRE(project.videos.front().modified_time_milliseconds ==
            video.modified_time_milliseconds);
    project.videos.front().modified_time_milliseconds =
        video.modified_time_milliseconds - 1;
    transcribe::relink_project_video(
        project, video.id, root / "take.transcriber", source);
    REQUIRE(project.videos.front().modified_time_milliseconds ==
            video.modified_time_milliseconds);
    project.videos.front().modified_time_milliseconds =
        video.modified_time_milliseconds + 2;
    REQUIRE_THROWS(transcribe::relink_project_video(
        project, video.id, root / "take.transcriber", source));
    std::filesystem::remove(source);
    std::filesystem::remove(wrong);
    std::filesystem::remove(root);
}

TEST_CASE("video identity rejects symbolic links",
          "[project][video][persistence]") {
    const auto root = temporary_base("video-link");
    std::filesystem::create_directory(root);
    const auto source = root / "original.mp4";
    const auto link = root / "link.mp4";
    {
        std::ofstream output(source, std::ios::binary);
        output << "original video";
    }
    std::error_code error;
    std::filesystem::create_symlink(source, link, error);
    if (error) {
        std::filesystem::remove(source);
        std::filesystem::remove(root);
#ifdef _WIN32
        if (error.value() == ERROR_PRIVILEGE_NOT_HELD ||
            error == std::errc::permission_denied ||
            error == std::errc::operation_not_permitted) {
            SKIP("Creating Windows symbolic links requires Developer Mode or elevated privileges.");
        }
#endif
        REQUIRE_FALSE(error);
    }
    REQUIRE(std::filesystem::is_symlink(std::filesystem::symlink_status(link)));
    REQUIRE_THROWS_AS(transcribe::identify_project_video(link, sample_video()),
                      std::invalid_argument);
    auto project = sample_project();
    project.videos.push_back(transcribe::identify_project_video(source, sample_video()));
    REQUIRE_THROWS_AS(transcribe::relink_project_video(
        project, project.videos.front().id, root / "take.transcriber", link),
        std::invalid_argument);
    project.videos.front().reference_path = "link.mp4";
    project.videos.front().relative_to_project = true;
    REQUIRE(transcribe::inspect_project_video(
        project.videos.front(), root / "take.transcriber").availability ==
            transcribe::ProjectVideoAvailability::NotRegularFile);
    std::filesystem::remove(link);
    std::filesystem::remove(source);
    std::filesystem::remove(root);
}

TEST_CASE("project export records preserve canonical score JSON output",
          "[project][validation][serialization]") {
    auto project = sample_project();
    project.exports = {{
        "json", "fixture.score.json", project.score.revision, true, {}}};

    const auto restored = transcribe::deserialize_project_document(
        transcribe::serialize_project_document(project));
    REQUIRE(restored.exports.size() == 1);
    REQUIRE(restored.exports.front().format == "json");
    REQUIRE(restored.exports.front().path == "fixture.score.json");
    project.exports.front().format = "unknown";
    REQUIRE_THROWS(transcribe::validate_project_document(project));
}

TEST_CASE("legacy score-only documents migrate to an explicit linked project",
          "[project][migration]") {
    auto score = transcribe::make_empty_score_document("legacy-score");
    score.source_id = "old-take.wav";
    const auto project =
        transcribe::deserialize_project_document(
            transcribe::serialize_score_document(score));
    REQUIRE(project.id == "legacy-score-project");
    REQUIRE(project.audio.policy ==
            transcribe::ProjectAudioPolicy::ExternalReference);
    REQUIRE(project.audio.reference_path == "old-take.wav");
    REQUIRE(project.audio.relative_to_project);
    REQUIRE(project.score.id == "legacy-score");
    REQUIRE(project.exports.empty());
}

TEST_CASE("project schema version zero migrates without losing the score",
          "[project][migration]") {
    const auto score = transcribe::serialize_score_document(
        transcribe::make_empty_score_document("v0-score"));
    const auto legacy =
        "{\"format\":\"transcriber-project\","
        "\"project_schema_version\":0,\"id\":\"v0-project\","
        "\"title\":\"Old project\",\"score\":" + score + "}";
    const auto migrated = transcribe::deserialize_project_document(legacy);
    REQUIRE(migrated.id == "v0-project");
    REQUIRE(migrated.title == "Old project");
    REQUIRE(migrated.schema_version == transcribe::project_schema_version);
    REQUIRE(migrated.score.id == "v0-score");
}

TEST_CASE("project loading rejects malformed and unsupported project data",
          "[project][validation]") {
    REQUIRE_THROWS(transcribe::deserialize_project_document("{"));
    REQUIRE_THROWS(transcribe::deserialize_project_document(
        "{\"format\":\"transcriber-project\","
        "\"project_schema_version\":99}"));
    REQUIRE_THROWS(transcribe::deserialize_project_document(
        "{\"format\":\"not-a-transcriber-project\"}"));

    auto invalid = sample_project();
    invalid.audio.reference_path.clear();
    REQUIRE_THROWS(transcribe::serialize_project_document(invalid));
    invalid = sample_project();
    invalid.exports.front().score_revision = invalid.score.revision + 1;
    REQUIRE_THROWS(transcribe::serialize_project_document(invalid));
}

TEST_CASE("atomic project saves preserve the previous file and ignore stale temps",
          "[project][persistence]") {
    const auto path = temporary_base("project").string() + ".transcriber";
    const auto stale_path = path + ".tmp-stale";
    const auto cleanup = [&] {
        std::error_code error;
        std::filesystem::remove(path, error);
        std::filesystem::remove(stale_path, error);
    };
    cleanup();
    transcribe::save_project_file_atomic(path, sample_project());
    const auto first = transcribe::load_project_file(path);
    REQUIRE(first.id == "project-fixture");

    {
        std::ofstream stale(stale_path, std::ios::binary);
        stale << "interrupted write";
    }
    auto invalid = sample_project();
    invalid.title.clear();
    REQUIRE_THROWS(transcribe::save_project_file_atomic(path, invalid));
    REQUIRE(transcribe::load_project_file(path).title == "Fixture project");

    auto updated = sample_project();
    updated.title = "Saved revision";
    transcribe::save_project_file_atomic(path, updated);
    REQUIRE(transcribe::load_project_file(path).title == "Saved revision");
    cleanup();
}

TEST_CASE("live audio assets are saved as readable IEEE-float WAV files",
          "[project][audio]") {
    const auto path = temporary_base("audio").string() + ".wav";
    transcribe::AudioBuffer original;
    original.sample_rate = 44100;
    original.samples = {-1.0f, -0.25f, 0.0f, 0.5f, 1.0f};
    transcribe::write_audio_wav_atomic(path, original);
    const auto restored = transcribe::read_wav(path);
    REQUIRE(restored.sample_rate == original.sample_rate);
    REQUIRE(restored.samples.size() == original.samples.size());
    for (std::size_t index = 0; index < original.samples.size(); ++index) {
        REQUIRE(restored.samples[index] == Catch::Approx(original.samples[index]));
    }
    std::error_code error;
    std::filesystem::remove(path, error);
}
