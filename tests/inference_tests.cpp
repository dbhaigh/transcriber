#include "transcribe/inference.hpp"
#include "transcribe/decoding.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <fstream>
#include <limits>
#include <numbers>
#include <chrono>
#include <algorithm>

namespace {
transcribe::AudioBuffer model_tone(std::uint32_t rate = 22050) {
    transcribe::AudioBuffer audio{rate, std::vector<float>(rate)};
    for (std::size_t i = 0; i < audio.samples.size(); ++i) {
        audio.samples[i] = static_cast<float>(.4 * std::sin(2 * std::numbers::pi * 440 * i / rate));
    }
    return audio;
}
void same_notes(const std::vector<transcribe::Note> &a, const std::vector<transcribe::Note> &b);

namespace {
struct StreamFixture {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("transcribe-stream-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".wav");
    StreamFixture(std::uint32_t rate, std::size_t frames, bool positions = true) {
        std::ofstream file(path, std::ios::binary);
        const auto integer = [&](std::uint32_t value, int bytes) {
            for (int i = 0; i < bytes; ++i)
                file.put(static_cast<char>((value >> (i * 8)) & 255));
        };
        file.write("RIFF", 4);
        integer(static_cast<std::uint32_t>(36 + frames * 4), 4);
        file.write("WAVEfmt ", 8);
        integer(16, 4);
        integer(3, 2);
        integer(1, 2);
        integer(rate, 4);
        integer(rate * 4, 4);
        integer(4, 2);
        integer(32, 2);
        file.write("data", 4);
        integer(static_cast<std::uint32_t>(frames * 4), 4);
        for (std::size_t i = 0; i < frames; ++i) {
            const float value =
                positions ? static_cast<float>(i) / 1000000
                          : static_cast<float>(.4 * std::sin(2 * std::numbers::pi * 440 * i / rate));
            const float encoded = positions ? value : std::round(value * 32768) / 32768;
            file.write(reinterpret_cast<const char *>(&encoded), sizeof(encoded));
        }
        REQUIRE(file.good());
    }
    ~StreamFixture() {
        std::error_code error;
        std::filesystem::remove(path, error);
    }
};

class WindowBackend final : public transcribe::ModelBackend {
  public:
    transcribe::ModelMetadata info;
    std::vector<transcribe::Note> truth;
    std::size_t calls{};
    std::size_t largest{};
    bool fail{};
    WindowBackend() { info.definition.contract = transcribe::ModelContract::Spectral; }
    const transcribe::ModelMetadata &metadata() const noexcept override { return info; }
    transcribe::ModelOperation load(const transcribe::ModelLoadOptions &) override { return {}; }
    void release() noexcept override {}
    transcribe::ModelOperation warm_up(const transcribe::InferenceRequest &) override { return {}; }
    transcribe::ModelResources resources() const noexcept override {
        transcribe::ModelResources value;
        value.loaded = true;
        return value;
    }
    transcribe::BackendDiagnostics diagnostics() const override { return {}; }
    transcribe::InferenceResult<transcribe::InferenceOutput>
    infer(const transcribe::AudioBuffer &audio, const transcribe::InferenceRequest &request) override {
        ++calls;
        largest = std::max(largest, audio.samples.size() * sizeof(float));
        if (fail)
            return transcribe::InferenceError{transcribe::InferenceErrorCode::Inference,
                                              "Injected model failure"};
        if (request.progress) {
            request.progress(0);
            request.progress(.5);
            request.progress(1);
        }
        transcribe::InferenceOutput output;
        const double origin =
            std::llround(audio.samples.front() * 1000000.0) / static_cast<double>(audio.sample_rate);
        const double end = origin + static_cast<double>(audio.samples.size()) / audio.sample_rate;
        for (auto note : truth) {
            const double start = std::max(note.start_seconds, origin);
            const double stop = std::min(note.start_seconds + note.duration_seconds, end);
            if (stop <= start)
                continue;
            note.start_seconds = start - origin;
            note.duration_seconds = stop - start;
            output.notes.push_back(note);
        }
        if (request.analysis.evidence_callback) {
            transcribe::FrameEvidenceTrack track;
            track.frames.push_back({69, 0, 1, 1, 1});
            request.analysis.evidence_callback(track);
        }
        return output;
    }
};
} // namespace

TEST_CASE("bounded file inference stitches sustained repeated overlapping and edge notes",
          "[inference][stream]") {
    for (auto rate : {8000u, 11025u, 22050u}) {
        for (double length : {2.0, 2.25, 5.0, 5.125}) {
            const auto frames = static_cast<std::size_t>(rate * length);
            length = static_cast<double>(frames) / rate;
            StreamFixture fixture(rate, frames);
            WindowBackend backend;
            backend.truth = {{60, 0, length}, {64, .3, .2},  {67, 1.4, .7},
                             {69, 2, .2},     {69, 2.3, .2}, {72, length - .05, .05}};
            std::erase_if(backend.truth, [&](const auto &n) { return n.start_seconds >= length; });
            for (auto &n : backend.truth)
                n.duration_seconds = std::min(n.duration_seconds, length - n.start_seconds);
            std::sort(backend.truth.begin(), backend.truth.end(),
                      [](const auto &a, const auto &b) { return a.start_seconds < b.start_seconds; });
            transcribe::FileInferenceOptions options;
            options.chunk_seconds = 2;
            options.overlap_seconds = .5;
            transcribe::InferenceRequest request;
            double progress = 0;
            request.progress = [&](double value) {
                REQUIRE(value >= progress);
                progress = value;
            };
            std::vector<double> evidence_times;
            request.analysis.evidence_callback = [&](const auto &track) {
                evidence_times.push_back(track.frames.front().time_seconds);
            };
            auto result = transcribe::infer_wav_file(backend, fixture.path, request, options);
            REQUIRE(std::holds_alternative<transcribe::FileInferenceResult>(result));
            const auto &output = std::get<transcribe::FileInferenceResult>(result);
            REQUIRE(output.notes.size() == backend.truth.size());
            for (std::size_t i = 0; i < output.notes.size(); ++i) {
                REQUIRE(output.notes[i].midi_pitch == backend.truth[i].midi_pitch);
                REQUIRE(std::abs(output.notes[i].start_seconds - backend.truth[i].start_seconds) < 1e-6);
                REQUIRE(std::abs(output.notes[i].duration_seconds - backend.truth[i].duration_seconds) <
                        1e-6);
            }
            REQUIRE(progress == 1);
            REQUIRE(output.source_frames == frames);
            REQUIRE(output.peak_buffered_audio_bytes <= rate * 2 * sizeof(float));
            REQUIRE(backend.largest == output.peak_buffered_audio_bytes);
            REQUIRE(evidence_times.front() == 0);
            if (length > 2)
                REQUIRE(evidence_times[1] ==
                        (rate * 2 - std::llround(rate * .5)) / static_cast<double>(rate));
            std::size_t emitted = 0;
            options.retain_notes = false;
            options.notes_callback = [&](auto notes) { emitted += notes.size(); };
            auto repeated = transcribe::infer_wav_file(backend, fixture.path, {}, options);
            REQUIRE(std::get<transcribe::FileInferenceResult>(repeated).notes.empty());
            REQUIRE(emitted == backend.truth.size());
        }
    }
}

TEST_CASE("bounded file inference cancellation failures and budgets permit safe reuse",
          "[inference][stream]") {
    StreamFixture fixture(8000, 40000);
    WindowBackend backend;
    backend.truth = {{60, .1, 4}, {64, .2, 4}};
    transcribe::FileInferenceOptions options;
    options.chunk_seconds = 2;
    options.overlap_seconds = .5;
    std::stop_source stop;
    transcribe::InferenceRequest request;
    request.cancellation = stop.get_token();
    stop.request_stop();
    auto result = transcribe::infer_wav_file(backend, fixture.path, request, options);
    REQUIRE(std::get<transcribe::InferenceError>(result).code == transcribe::InferenceErrorCode::Cancelled);
    REQUIRE(backend.calls == 0);
    stop = std::stop_source{};
    request.cancellation = stop.get_token();
    request.progress = [&](double value) {
        if (value > .1)
            stop.request_stop();
    };
    result = transcribe::infer_wav_file(backend, fixture.path, request, options);
    REQUIRE(std::get<transcribe::InferenceError>(result).code == transcribe::InferenceErrorCode::Cancelled);
    options.maximum_audio_bytes = 1;
    result = transcribe::infer_wav_file(backend, fixture.path, {}, options);
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(result));
    options.maximum_audio_bytes = 1024 * 1024;
    options.maximum_pending_notes = 1;
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(
        transcribe::infer_wav_file(backend, fixture.path, {}, options)));
    options.maximum_pending_notes = 4096;
    options.maximum_retained_notes = 1;
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(
        transcribe::infer_wav_file(backend, fixture.path, {}, options)));
    options.maximum_retained_notes = 100;
    options.audio_callback = [](const auto &) { throw std::runtime_error("Injected callback failure"); };
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(
        transcribe::infer_wav_file(backend, fixture.path, {}, options)));
    options.audio_callback = {};
    backend.fail = true;
    REQUIRE(
        std::get<transcribe::InferenceError>(transcribe::infer_wav_file(backend, fixture.path, {}, options))
            .message == "Injected model failure");
    backend.fail = false;
    REQUIRE(std::holds_alternative<transcribe::FileInferenceResult>(
        transcribe::infer_wav_file(backend, fixture.path, {}, options)));
    backend.info.definition.contract = transcribe::ModelContract::LegacyPitchV1;
    REQUIRE(
        std::get<transcribe::InferenceError>(transcribe::infer_wav_file(backend, fixture.path, {}, options))
            .code == transcribe::InferenceErrorCode::Unsupported);
}

TEST_CASE("owned inference result cache is opt-in bounded exact and configuration sensitive",
          "[inference][cache]") {
    transcribe::ModelRegistry registry;
    for (const auto &definition : registry.discover()) {
        auto backend =
            std::move(std::get<std::unique_ptr<transcribe::ModelBackend>>(registry.create(definition.id)));
        REQUIRE(std::holds_alternative<std::monostate>(backend->load({})));
        transcribe::InferenceRequest request;
        request.reuse_cached_result = true;
        auto audio = model_tone();
        REQUIRE(std::holds_alternative<transcribe::InferenceOutput>(backend->infer(audio, request)));
        REQUIRE(backend->resources().cached_bytes == 0);
        transcribe::ModelLoadOptions load;
        load.maximum_result_cache_bytes = 1024 * 1024;
        REQUIRE(std::holds_alternative<std::monostate>(backend->load(load)));
        const auto first = std::get<transcribe::InferenceOutput>(backend->infer(audio, request));
        REQUIRE_FALSE(backend->resources().result_cache_hit);
        REQUIRE(backend->resources().cached_bytes <= load.maximum_result_cache_bytes);
        const auto second = std::get<transcribe::InferenceOutput>(backend->infer(audio, request));
        REQUIRE(backend->resources().result_cache_hit);
        same_notes(first.notes, second.notes);
        request.analysis.minimum_confidence = .35;
        REQUIRE(std::holds_alternative<transcribe::InferenceOutput>(backend->infer(audio, request)));
        REQUIRE_FALSE(backend->resources().result_cache_hit);
        audio.samples[500] += .01f;
        REQUIRE(std::holds_alternative<transcribe::InferenceOutput>(backend->infer(audio, request)));
        REQUIRE_FALSE(backend->resources().result_cache_hit);
        std::stop_source stop;
        stop.request_stop();
        request.cancellation = stop.get_token();
        REQUIRE(std::get<transcribe::InferenceError>(backend->infer(audio, request)).code ==
                transcribe::InferenceErrorCode::Cancelled);
        request.cancellation = {};
        request.retain_evidence = true;
        REQUIRE(std::holds_alternative<transcribe::InferenceOutput>(backend->infer(audio, request)));
        REQUIRE_FALSE(backend->resources().result_cache_hit);
        request.retain_evidence = false;
        REQUIRE(std::holds_alternative<transcribe::InferenceOutput>(backend->infer(audio, request)));
        REQUIRE(backend->resources().result_cache_hit);
        backend->release();
        REQUIRE(backend->resources().cached_bytes == 0);
    }
}

TEST_CASE("bounded tracker inference retains a sustained tone across windows and reuses safely",
          "[inference][stream]") {
    StreamFixture fixture(11025, 55125, false);
    transcribe::ModelRegistry registry;
    for (const auto &definition : registry.discover()) {
        auto backend =
            std::move(std::get<std::unique_ptr<transcribe::ModelBackend>>(registry.create(definition.id)));
        REQUIRE(std::holds_alternative<std::monostate>(backend->load({})));
        transcribe::FileInferenceOptions options;
        options.chunk_seconds = 2;
        options.overlap_seconds = .5;
        const auto first = transcribe::infer_wav_file(*backend, fixture.path, {}, options);
        REQUIRE(std::holds_alternative<transcribe::FileInferenceResult>(first));
        const auto &notes = std::get<transcribe::FileInferenceResult>(first).notes;
        REQUIRE(std::count_if(notes.begin(), notes.end(), [](const auto &n) { return n.midi_pitch == 69; }) ==
                1);
        const auto tone =
            std::find_if(notes.begin(), notes.end(), [](const auto &n) { return n.midi_pitch == 69; });
        REQUIRE(tone->duration_seconds > 4.5);
        const auto second = transcribe::infer_wav_file(*backend, fixture.path, {}, options);
        same_notes(notes, std::get<transcribe::FileInferenceResult>(second).notes);
    }
}

TEST_CASE("bounded Basic Pitch windows keep one session and deterministic final padding",
          "[inference][stream][onnx]") {
#ifdef TRANSCRIBE_BASIC_PITCH_MODEL_PATH
    StreamFixture fixture(8000, 41000, false);
    transcribe::ModelRegistry registry(TRANSCRIBE_BASIC_PITCH_MODEL_PATH);
    auto backend = std::move(
        std::get<std::unique_ptr<transcribe::ModelBackend>>(registry.create("onnx:basic-pitch-v1")));
    REQUIRE(std::holds_alternative<std::monostate>(backend->load({})));
    transcribe::FileInferenceOptions options;
    options.chunk_seconds = 2;
    options.overlap_seconds = .5;
    auto first = transcribe::infer_wav_file(*backend, fixture.path, {}, options);
    REQUIRE(std::holds_alternative<transcribe::FileInferenceResult>(first));
    const auto &output = std::get<transcribe::FileInferenceResult>(first);
    REQUIRE_FALSE(output.notes.empty());
    REQUIRE(backend->resources().live_sessions == 1);
    REQUIRE(backend->resources().completed_inferences == output.processed_windows);
    auto second = transcribe::infer_wav_file(*backend, fixture.path, {}, options);
    REQUIRE(std::holds_alternative<transcribe::FileInferenceResult>(second));
    same_notes(output.notes, std::get<transcribe::FileInferenceResult>(second).notes);
    backend->release();
    REQUIRE(backend->resources().live_sessions == 0);
#else
    SKIP("ONNX is disabled");
#endif
}
void same_notes(const std::vector<transcribe::Note> &a, const std::vector<transcribe::Note> &b) {
    REQUIRE(a.size() == b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        REQUIRE(a[i].midi_pitch == b[i].midi_pitch);
        REQUIRE(a[i].start_seconds == b[i].start_seconds);
        REQUIRE(a[i].duration_seconds == b[i].duration_seconds);
        REQUIRE(a[i].confidence == b[i].confidence);
    }
}
}

TEST_CASE("truncated WAV is rejected before advertising its declared allocation", "[inference][stream]") {
        StreamFixture fixture(8000, 40000);
        {
            std::fstream file(fixture.path, std::ios::in | std::ios::out | std::ios::binary);
            file.seekp(40);
            file.write("\xfc\xff\xff\xff", 4);
            REQUIRE(file.good());
        }
        std::size_t blocks = 0;
        REQUIRE_THROWS(transcribe::read_wav_blocks(fixture.path, 4096, [&](const auto&) { ++blocks; }));
        REQUIRE(blocks == 0);
        REQUIRE_THROWS(transcribe::read_wav(fixture.path));
}

namespace {
class TestModelContract final : public transcribe::IModelContract {
public:
    std::string_view id() const noexcept override { return "test.polyphonic-midi"; }
    std::uint32_t version() const noexcept override { return 1; }
    transcribe::ModelOperation validate(const transcribe::ModelDefinition& definition) const override {
        if (definition.contract != transcribe::ModelContract::Custom ||
            definition.objective != transcribe::PitchObjective::IndependentMultiPitch ||
            definition.provenance.empty() || definition.license.empty()) {
            return transcribe::InferenceError{
                transcribe::InferenceErrorCode::InvalidArgument, "Invalid test model contract"};
        }
        return std::monostate{};
    }
};

class TestProviderSession final : public transcribe::IInferenceSession {
public:
    explicit TestProviderSession(transcribe::ModelDefinition definition) {
        metadata_.definition = std::move(definition);
        metadata_.polyphonic = true;
        metadata_.objective = transcribe::PitchObjective::IndependentMultiPitch;
        metadata_.minimum_midi = 28;
        metadata_.maximum_midi = 96;
    }
    const transcribe::ModelMetadata& metadata() const noexcept override { return metadata_; }
    transcribe::ModelOperation load(const transcribe::ModelLoadOptions& options) override {
        resources_.loaded = true;
        diagnostics_.requested_provider = options.provider;
        diagnostics_.active_provider = options.provider;
        diagnostics_.device_id = options.device_id;
        diagnostics_.active_device_id = options.device_id;
        return std::monostate{};
    }
    void release() noexcept override { resources_ = {}; diagnostics_ = {}; }
    transcribe::InferenceResult<transcribe::InferenceOutput> infer(
        const transcribe::AudioBuffer&, const transcribe::InferenceRequest&) override {
        if (!resources_.loaded) {
            return transcribe::InferenceError{
                transcribe::InferenceErrorCode::NotLoaded, "Test provider session is not loaded"};
        }
        return transcribe::InferenceOutput{};
    }
    transcribe::ModelOperation warm_up(const transcribe::InferenceRequest&) override {
        return resources_.loaded ? transcribe::ModelOperation{std::monostate{}} :
            transcribe::ModelOperation{transcribe::InferenceError{
                transcribe::InferenceErrorCode::NotLoaded, "Test provider session is not loaded"}};
    }
    transcribe::ModelResources resources() const noexcept override { return resources_; }
    transcribe::BackendDiagnostics diagnostics() const override { return diagnostics_; }

private:
    transcribe::ModelMetadata metadata_;
    transcribe::ModelResources resources_;
    transcribe::BackendDiagnostics diagnostics_;
};

class TestModelProvider final : public transcribe::IModelProvider {
public:
    explicit TestModelProvider(std::string provider_id)
        : provider_id_(std::move(provider_id)), contract_(std::make_shared<TestModelContract>()) {}
    std::string_view id() const noexcept override { return provider_id_; }
    transcribe::InferenceResult<std::vector<transcribe::ModelDefinition>> discover_models() const override {
        if (discovery_error_) {
            return transcribe::InferenceError{
                transcribe::InferenceErrorCode::ModelLoad, "Injected provider discovery error"};
        }
        return definitions_;
    }
    transcribe::InferenceResult<std::shared_ptr<const transcribe::IModelContract>> contract_for(
        const transcribe::ModelDefinition& definition) const override {
        if (definition.contract != transcribe::ModelContract::Custom) {
            return transcribe::InferenceError{
                transcribe::InferenceErrorCode::InvalidArgument, "Unsupported test model contract"};
        }
        return std::shared_ptr<const transcribe::IModelContract>(contract_);
    }
    transcribe::InferenceResult<std::unique_ptr<transcribe::IInferenceSession>> create_session(
        const transcribe::ModelDefinition& definition) const override {
        return std::unique_ptr<transcribe::IInferenceSession>(
            std::make_unique<TestProviderSession>(definition));
    }
    void add(transcribe::ModelDefinition definition) { definitions_.push_back(std::move(definition)); }
    void fail_discovery(bool value) { discovery_error_ = value; }

private:
    std::string provider_id_;
    std::vector<transcribe::ModelDefinition> definitions_;
    std::shared_ptr<const TestModelContract> contract_;
    bool discovery_error_{};
};

transcribe::ModelDefinition custom_test_model(
    std::string id, std::string provenance) {
    transcribe::ModelDefinition definition;
    definition.id = std::move(id);
    definition.contract = transcribe::ModelContract::Custom;
    definition.provenance = std::move(provenance);
    definition.license = "test-only";
    definition.objective = transcribe::PitchObjective::IndependentMultiPitch;
    return definition;
}
} // namespace

TEST_CASE("model providers discover validated models and switch sessions explicitly", "[inference][providers]") {
    transcribe::ModelRegistry registry;
    auto cpu_provider = std::make_shared<TestModelProvider>("test-cpu");
    auto accelerator_provider = std::make_shared<TestModelProvider>("test-accelerator");
    cpu_provider->add(custom_test_model("test:polyphonic", "CPU test provider"));
    accelerator_provider->add(custom_test_model("test:polyphonic", "accelerator test provider"));
    REQUIRE(std::holds_alternative<std::monostate>(registry.register_provider(cpu_provider)));
    REQUIRE(std::holds_alternative<std::monostate>(registry.register_provider(accelerator_provider)));

    auto discovered = registry.discover_models();
    REQUIRE(std::holds_alternative<std::vector<transcribe::ModelRegistration>>(discovered));
    const auto& models = std::get<std::vector<transcribe::ModelRegistration>>(discovered);
    REQUIRE(std::count_if(models.begin(), models.end(), [](const auto& model) {
        return model.definition.id == "test:polyphonic";
    }) == 2);
    for (const auto& model : models) {
        if (model.definition.id == "test:polyphonic") {
            REQUIRE(model.contract_id == "test.polyphonic-midi");
            REQUIRE(model.semantic_version == 1);
        }
    }

    const auto ambiguous = registry.create_session("test:polyphonic");
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(ambiguous));
    REQUIRE(std::get<transcribe::InferenceError>(ambiguous).message.find("specify provider_id") !=
        std::string::npos);
    auto cpu_session_result = registry.create_session("test:polyphonic", "test-cpu");
    REQUIRE(std::holds_alternative<std::unique_ptr<transcribe::IInferenceSession>>(cpu_session_result));
    auto cpu_session =
        std::move(std::get<std::unique_ptr<transcribe::IInferenceSession>>(cpu_session_result));
    REQUIRE(cpu_session->metadata().definition.provenance == "CPU test provider");
    REQUIRE(std::holds_alternative<std::monostate>(cpu_session->load()));
    REQUIRE(std::holds_alternative<transcribe::InferenceOutput>(cpu_session->infer(model_tone())));

    auto accelerator_session_result =
        registry.create_session("test:polyphonic", "test-accelerator");
    REQUIRE(std::holds_alternative<std::unique_ptr<transcribe::IInferenceSession>>(
        accelerator_session_result));
    auto accelerator_session = std::move(
        std::get<std::unique_ptr<transcribe::IInferenceSession>>(accelerator_session_result));
    REQUIRE(accelerator_session->metadata().definition.provenance == "accelerator test provider");

    cpu_provider->add(custom_test_model("test:discovered-later", "runtime catalog update"));
    discovered = registry.discover_models();
    REQUIRE(std::holds_alternative<std::vector<transcribe::ModelRegistration>>(discovered));
    REQUIRE(std::count_if(std::get<std::vector<transcribe::ModelRegistration>>(discovered).begin(),
        std::get<std::vector<transcribe::ModelRegistration>>(discovered).end(), [](const auto& model) {
            return model.definition.id == "test:discovered-later";
        }) == 1);

    cpu_provider->fail_discovery(true);
    discovered = registry.discover_models();
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(discovered));
    REQUIRE(std::get<transcribe::InferenceError>(discovered).message ==
        "Injected provider discovery error");
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(
        registry.register_provider(std::make_shared<TestModelProvider>("test-cpu"))));

    transcribe::ModelRegistry invalid_registry;
    auto invalid_provider = std::make_shared<TestModelProvider>("test-invalid-contract");
    auto invalid_definition = custom_test_model("test:invalid-contract", "invalid test model");
    invalid_definition.license.clear();
    invalid_provider->add(invalid_definition);
    REQUIRE(std::holds_alternative<std::monostate>(
        invalid_registry.register_provider(invalid_provider)));
    const auto invalid_discovery = invalid_registry.discover_models();
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(invalid_discovery));
    REQUIRE(std::get<transcribe::InferenceError>(invalid_discovery).message ==
        "Invalid test model contract");
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(invalid_registry.add(
        custom_test_model("test:custom-static", "custom contract"),
        [](const auto&) { return std::unique_ptr<transcribe::IInferenceSession>{}; })));
}

TEST_CASE("model registry versions discovery and custom factories are explicit", "[inference]") {
    transcribe::ModelRegistry registry;
    REQUIRE(registry.discover().size() == 2);
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(registry.create("missing")));
    auto definition = registry.discover().front();
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(registry.add(definition, {})));
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(
        registry.add(definition, [](const auto&) { return std::unique_ptr<transcribe::ModelBackend>{}; })));
    definition.id = "test:null";
    REQUIRE(std::holds_alternative<std::monostate>(
        registry.add(definition, [](const auto&) { return std::unique_ptr<transcribe::ModelBackend>{}; })));
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(registry.create(definition.id)));
    definition.id = "test:unsupported";
    definition.contract_version = 2;
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(
        registry.add(definition, [](const auto&) { return std::unique_ptr<transcribe::ModelBackend>{}; })));
    definition = {1, "bad-onnx", transcribe::ModelContract::LegacyPitchV1, "missing", "", ""};
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(registry.add_onnx(definition)));
}

TEST_CASE("built-in model adapters preserve notes own lifetimes and report cancellation", "[inference]") {
    transcribe::ModelRegistry registry;
    const auto audio = model_tone();
    for (const auto& definition : registry.discover()) {
        auto created = registry.create(definition.id);
        REQUIRE(std::holds_alternative<std::unique_ptr<transcribe::ModelBackend>>(created));
        auto backend = std::move(std::get<std::unique_ptr<transcribe::ModelBackend>>(created));
        REQUIRE(std::get<transcribe::InferenceError>(backend->infer(audio)).code ==
                transcribe::InferenceErrorCode::NotLoaded);
        REQUIRE(std::holds_alternative<std::monostate>(backend->load()));
        REQUIRE(backend->metadata().definition.contract_version == 1);
        REQUIRE(backend->metadata().minimum_midi ==
            (definition.contract == transcribe::ModelContract::Yin ? 36 : 28));
        REQUIRE(backend->metadata().maximum_midi ==
            (definition.contract == transcribe::ModelContract::Yin ? 83 : 96));
        REQUIRE_FALSE(backend->metadata().incremental);
        REQUIRE(backend->resources().loaded);
        REQUIRE_FALSE(backend->resources().resident_bytes);
        transcribe::InferenceRequest request;
        request.analysis.polyphonic = definition.contract == transcribe::ModelContract::Spectral;
        request.retain_evidence = true;
        double progress = 0;
        request.progress = [&](double value) {
            REQUIRE(value >= progress);
            REQUIRE(value <= 1);
            progress = value;
        };
        auto result = backend->infer(audio, request);
        REQUIRE(std::holds_alternative<transcribe::InferenceOutput>(result));
        const auto& output = std::get<transcribe::InferenceOutput>(result);
        same_notes(output.notes, transcribe::transcribe_monophonic(audio, request.analysis));
        REQUIRE_FALSE(output.evidence.empty());
        REQUIRE(progress == 1);
        REQUIRE(backend->resources().last_input_bytes == audio.samples.size() * sizeof(float));
        REQUIRE(backend->resources().last_evidence_frames > 0);
        REQUIRE(backend->resources().completed_inferences == 1);
        REQUIRE(std::get<transcribe::InferenceError>(
            backend->infer_incremental(audio, true)).code == transcribe::InferenceErrorCode::Unsupported);
        request.progress = {};
        REQUIRE(std::holds_alternative<std::monostate>(backend->warm_up(request)));
        std::stop_source stop;
        stop.request_stop();
        request.cancellation = stop.get_token();
        REQUIRE(std::get<transcribe::InferenceError>(backend->infer(audio, request)).code ==
                transcribe::InferenceErrorCode::Cancelled);
        stop = {};
        request.cancellation = stop.get_token();
        request.progress = [&](double) { stop.request_stop(); };
        REQUIRE(std::get<transcribe::InferenceError>(backend->infer(audio, request)).code ==
                transcribe::InferenceErrorCode::Cancelled);
        request = {};
        auto invalid = audio;
        invalid.sample_rate = 1999;
        REQUIRE(std::get<transcribe::InferenceError>(backend->infer(invalid)).code ==
                transcribe::InferenceErrorCode::InvalidArgument);
        invalid = audio;
        invalid.samples[0] = std::numeric_limits<float>::infinity();
        REQUIRE(std::get<transcribe::InferenceError>(backend->infer(invalid)).code ==
                transcribe::InferenceErrorCode::InvalidArgument);
        request.analysis.minimum_confidence = std::numeric_limits<double>::quiet_NaN();
        REQUIRE(std::get<transcribe::InferenceError>(backend->infer(audio, request)).code ==
                transcribe::InferenceErrorCode::InvalidArgument);
        backend->release();
        backend->release();
        REQUIRE_FALSE(backend->resources().loaded);
        REQUIRE(backend->resources().live_sessions == 0);
        REQUIRE_FALSE(backend->diagnostics().active_provider);
        transcribe::ModelLoadOptions preview;
        preview.fast_preview = true;
        REQUIRE(std::holds_alternative<std::monostate>(backend->load(preview)));
        REQUIRE(backend->metadata().window_samples ==
            (definition.contract == transcribe::ModelContract::Spectral ? 2048 : 1024));
        preview.provider = transcribe::OnnxExecutionProvider::Cuda;
        const auto failed = backend->load(preview);
        REQUIRE(std::holds_alternative<transcribe::InferenceError>(failed));
        REQUIRE_FALSE(backend->resources().loaded);
        REQUIRE(backend->diagnostics().requested_provider == transcribe::OnnxExecutionProvider::Cuda);
        REQUIRE_FALSE(backend->diagnostics().active_provider);
    }
}

TEST_CASE("CPU fallback is opt-in and reports requested versus active provider", "[inference][providers]") {
    transcribe::ModelRegistry registry;
    auto created = registry.create("builtin:yin");
    REQUIRE(std::holds_alternative<std::unique_ptr<transcribe::IInferenceSession>>(created));
    auto session = std::move(
        std::get<std::unique_ptr<transcribe::IInferenceSession>>(created));

    transcribe::ModelLoadOptions options;
    options.provider = transcribe::OnnxExecutionProvider::Cuda;
    auto result = session->load(options);
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(result));
    REQUIRE(session->diagnostics().requested_provider == transcribe::OnnxExecutionProvider::Cuda);
    REQUIRE_FALSE(session->diagnostics().active_provider);
    REQUIRE(session->diagnostics().cpu_fallback_disabled);
    REQUIRE_FALSE(session->diagnostics().cpu_fallback_used);

    options.allow_cpu_fallback = true;
    result = session->load(options);
    REQUIRE(std::holds_alternative<std::monostate>(result));
    const auto diagnostics = session->diagnostics();
    REQUIRE(diagnostics.requested_provider == transcribe::OnnxExecutionProvider::Cuda);
    REQUIRE(diagnostics.active_provider == transcribe::OnnxExecutionProvider::Cpu);
    REQUIRE(diagnostics.active_device_id == 0);
    REQUIRE(diagnostics.cpu_fallback_allowed);
    REQUIRE_FALSE(diagnostics.cpu_fallback_disabled);
    REQUIRE(diagnostics.cpu_fallback_used);
    REQUIRE(diagnostics.fallback_reason.find("only support CPU") != std::string::npos);
    REQUIRE(diagnostics.message.find("explicit CPU fallback") != std::string::npos);
}

TEST_CASE("ONNX model discovery and unavailable providers never claim a fallback", "[inference]") {
    transcribe::ModelRegistry registry;
    transcribe::ModelDefinition definition{1, "test:onnx", transcribe::ModelContract::BasicPitchV1,
#ifdef TRANSCRIBE_BASIC_PITCH_MODEL_PATH
        TRANSCRIBE_BASIC_PITCH_MODEL_PATH,
#else
        "missing.onnx",
#endif
        "Spotify Basic Pitch", "Apache-2.0"};
    REQUIRE(std::holds_alternative<std::monostate>(registry.add_onnx(definition)));
    auto created = registry.create(definition.id);
    auto backend = std::move(std::get<std::unique_ptr<transcribe::ModelBackend>>(created));
    const auto providers = transcribe::inference_providers();
    REQUIRE(providers.size() == 5);
    REQUIRE(transcribe::inference_provider_name(transcribe::OnnxExecutionProvider::TensorRT) == "tensorrt");
    REQUIRE(std::count_if(providers.begin(), providers.end(), [](const auto& provider) {
        return provider.provider == transcribe::OnnxExecutionProvider::TensorRT;
    }) == 1);
    for (const auto& provider : providers) {
        if (provider.compiled && provider.runtime_available) continue;
        transcribe::ModelLoadOptions options;
        options.provider = provider.provider;
        const auto result = backend->load(options);
        REQUIRE(std::holds_alternative<transcribe::InferenceError>(result));
        REQUIRE_FALSE(backend->resources().loaded);
        REQUIRE_FALSE(backend->diagnostics().active_provider);
        REQUIRE_FALSE(std::get<transcribe::InferenceError>(result).message.empty());
    }
#ifdef TRANSCRIBE_ENABLE_ONNX
    const auto cpu = std::find_if(providers.begin(), providers.end(), [](const auto& provider) {
        return provider.provider == transcribe::OnnxExecutionProvider::Cpu;
    });
    const auto unavailable_accelerator = std::find_if(providers.begin(), providers.end(), [](const auto& provider) {
        return provider.provider != transcribe::OnnxExecutionProvider::Cpu &&
            (!provider.compiled || !provider.runtime_available);
    });
    if (cpu != providers.end() && cpu->compiled && cpu->runtime_available &&
        unavailable_accelerator != providers.end()) {
        transcribe::ModelLoadOptions fallback;
        fallback.provider = unavailable_accelerator->provider;
        fallback.allow_cpu_fallback = true;
        REQUIRE(std::holds_alternative<std::monostate>(backend->load(fallback)));
        const auto diagnostics = backend->diagnostics();
        REQUIRE(diagnostics.requested_provider == unavailable_accelerator->provider);
        REQUIRE(diagnostics.active_provider == transcribe::OnnxExecutionProvider::Cpu);
        REQUIRE(diagnostics.cpu_fallback_used);
        REQUIRE_FALSE(diagnostics.cpu_fallback_disabled);
        REQUIRE_FALSE(diagnostics.fallback_reason.empty());
        backend->release();
    }
    REQUIRE(std::holds_alternative<std::monostate>(backend->load()));
    REQUIRE(backend->resources().live_sessions == 1);
    REQUIRE(backend->metadata().inputs.size() == 1);
    REQUIRE(backend->metadata().inputs.front().dimensions == std::vector<std::int64_t>{-1,43844,1});
    REQUIRE(backend->metadata().outputs.size() == 3);
    REQUIRE(backend->metadata().batch_size == 1);
    REQUIRE(backend->metadata().overlap_samples == 7680);
    REQUIRE(backend->metadata().output_frame_step_samples == 256);
    REQUIRE(backend->metadata().hop_samples == 36164);
    REQUIRE(backend->metadata().heads.size() == 3);
    for (const auto& head : backend->metadata().heads) {
        REQUIRE(head.available);
        REQUIRE(head.frame_step_samples == 256);
        REQUIRE(head.sample_rate == 22050);
    }
    transcribe::InferenceRequest request;
    request.onnx.polyphonic = true;
    request.onnx.independent_probabilities = true;
    request.retain_evidence = true;
    auto inferred = backend->infer(model_tone(), request);
    REQUIRE(std::holds_alternative<transcribe::InferenceOutput>(inferred));
    same_notes(std::get<transcribe::InferenceOutput>(inferred).notes,
               transcribe::transcribe_with_onnx(model_tone(), definition.path, request.onnx));
    REQUIRE(backend->resources().live_sessions == 1);
    REQUIRE(std::holds_alternative<std::monostate>(backend->warm_up(request)));
    auto invalid_request = request;
    invalid_request.onnx.polyphonic_threshold = 1.1;
    REQUIRE(std::get<transcribe::InferenceError>(backend->infer(model_tone(), invalid_request)).code ==
            transcribe::InferenceErrorCode::InvalidArgument);
    invalid_request = request;
    invalid_request.onnx.execution_provider = transcribe::OnnxExecutionProvider::Cuda;
    REQUIRE(std::get<transcribe::InferenceError>(backend->infer(model_tone(), invalid_request)).code ==
            transcribe::InferenceErrorCode::InvalidArgument);
    std::stop_source stop;
    request.cancellation = stop.get_token();
    request.progress = [&](double value) { if (value > .5) stop.request_stop(); };
    REQUIRE(std::get<transcribe::InferenceError>(backend->infer(model_tone(), request)).code ==
            transcribe::InferenceErrorCode::Cancelled);
    request.cancellation = {};
    request.progress = {};
    REQUIRE(std::holds_alternative<transcribe::InferenceOutput>(backend->infer(model_tone(), request)));
    request.onnx.note_decoder = transcribe::NeuralNoteDecoder::MultiHeadEvents;
    inferred = backend->infer(model_tone(), request);
    REQUIRE(std::holds_alternative<transcribe::InferenceOutput>(inferred));
    const auto& event_output = std::get<transcribe::InferenceOutput>(inferred);
    REQUIRE(event_output.activations);
    REQUIRE_FALSE(event_output.activations->onsets.empty());
    REQUIRE_FALSE(event_output.evidence.front().contour_midi.empty());
    transcribe::TemporalDecodingOptions decoding;
    const auto canonical = transcribe::decode_note_events(
        model_tone(), event_output.evidence, decoding, "reference", "basic-pitch-v1");
    REQUIRE(event_output.notes.size() == canonical.events.size());
    for (std::size_t i = 0; i < event_output.notes.size(); ++i) {
        REQUIRE(event_output.notes[i].start_seconds == canonical.events[i].onset_seconds);
        REQUIRE(event_output.notes[i].duration_seconds ==
            canonical.events[i].offset_seconds - canonical.events[i].onset_seconds);
    }
    same_notes(event_output.notes, std::get<transcribe::InferenceOutput>(
        backend->infer(model_tone(), request)).notes);
    REQUIRE(backend->resources().live_sessions == 1);
    request.onnx.polyphonic = false;
    REQUIRE(std::get<transcribe::InferenceError>(backend->infer(model_tone(), request)).code ==
        transcribe::InferenceErrorCode::InvalidArgument);
    backend->release();
    REQUIRE(backend->resources().live_sessions == 0);
    definition.id = "test:wrong-contract";
    definition.contract = transcribe::ModelContract::LegacyPitchV1;
    REQUIRE(std::holds_alternative<std::monostate>(registry.add_onnx(definition)));
    created = registry.create(definition.id);
    backend = std::move(std::get<std::unique_ptr<transcribe::ModelBackend>>(created));
    REQUIRE(std::holds_alternative<transcribe::InferenceError>(backend->load()));
#endif
}

TEST_CASE("adapter input limits reject work before inference and preserve initialized sessions", "[inference]") {
    transcribe::ModelRegistry registry;
    auto created = registry.create("builtin:yin");
    auto backend = std::move(std::get<std::unique_ptr<transcribe::ModelBackend>>(created));
    transcribe::ModelLoadOptions options;
    options.maximum_input_bytes = 4096;
    REQUIRE(std::holds_alternative<std::monostate>(backend->load(options)));
    REQUIRE(std::get<transcribe::InferenceError>(backend->infer(model_tone())).code ==
        transcribe::InferenceErrorCode::InvalidArgument);
    REQUIRE(backend->resources().completed_inferences == 0);
    REQUIRE(backend->resources().loaded);
    transcribe::AudioBuffer short_audio{22050, std::vector<float>(1024)};
    REQUIRE(std::holds_alternative<transcribe::InferenceOutput>(backend->infer(short_audio)));
    transcribe::InferenceRequest request;
    request.onnx.note_decoder = transcribe::NeuralNoteDecoder::MultiHeadEvents;
    REQUIRE(std::get<transcribe::InferenceError>(backend->infer(short_audio, request)).code ==
        transcribe::InferenceErrorCode::InvalidArgument);
}
