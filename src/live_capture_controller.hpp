#pragma once

#include "gui_transcription.hpp"
#include "transcribe/live_fingering.hpp"
#include "transcribe/live_bridge.hpp"
#include "transcribe/video_recorder.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <stop_token>
#include <unordered_set>

namespace transcribe::gui {

enum class LiveEditKind { Add, Update, Delete, Fingering };

struct LiveEditCommand {
    LiveEditKind kind{LiveEditKind::Update};
    std::string note_id;
    int midi_pitch{-1};
    double onset_seconds{};
    double duration_seconds{};
    int string_number{};
    int fret{};
};

struct LiveBridgeState {
    explicit LiveBridgeState(std::uint32_t sample_rate)
        : document(sample_rate), sample_rate(sample_rate) {}

    std::mutex mutex;
    std::condition_variable drained;
    std::shared_ptr<transcribe::live::LiveTranscriptionSession> session;
    transcribe::live::TranscriptionDocument document;
    transcribe::live::bridge::Coalescer coalescer;
    LiveFingeringAssignments fingerings;
    std::unordered_set<std::string> manual_note_ids;
    std::vector<transcribe::live::LiveNote> manual_upserts;
    std::vector<std::pair<std::string, std::uint64_t>> manual_retractions;
    std::atomic<bool> notification_posted{false};
    std::atomic<std::int64_t> notification_posted_at_ns{0};
    std::atomic<bool> notification_failed{false};
    std::atomic<bool> cancel_requested{false};
    std::atomic<bool> shutdown_requested{false};
    std::deque<double> ui_dispatch_samples_ms;
    std::uint64_t ui_dispatch_sample_count{};
    bool final_batch_applied{};
    std::uint64_t job{};
    std::uint32_t sample_rate{};
    double driver_input_latency_ms{-1};
    double callback_period_ms{};
    transcribe::live::bridge::CaptureState capture_state{
        transcribe::live::bridge::CaptureState::Arming};
    std::string status{"Preparing ASIO input"};
    std::optional<transcribe::live::bridge::VideoHealth> video_health;
};

using LiveCaptureProducer = std::function<transcribe::LiveCaptureReport(
    double, transcribe::live::LiveTranscriptionSession&, std::stop_token,
    const std::function<void(double)>&, const transcribe::AsioCaptureOptions&,
    const std::function<void()>&)>;

struct LiveCaptureCallbacks {
    std::function<void()> events_available;
    std::function<void(transcribe::live::bridge::CaptureState, std::string)>
        capture_state;
    std::function<void(std::string)> status;
    std::function<bool()> analysis_paused;
    std::function<std::deque<std::vector<LiveEditCommand>>()> take_edits;
    std::function<void(double, const transcribe::AudioPreviewData&, bool)>
        audio_preview;
    LiveCaptureProducer capture;
    std::function<void(std::uint64_t)> analysis_hook;
    std::function<std::unique_ptr<transcribe::video::VideoCaptureSource>()>
        create_video_source;
    std::function<std::unique_ptr<transcribe::video::VideoEncoder>()>
        create_video_encoder;
};

struct LiveCaptureOutcome {
    bool cancelled{};
    bool degraded{};
    std::string degradation_reason;
    std::string backend_id;
    transcribe::AudioBuffer recording;
    std::optional<transcribe::live::TranscriptionDocument> document;
    std::optional<transcribe::video::VideoRecordingResult> video_recording;
    Result result;
};

class LiveCaptureController {
public:
    static void run(const Request& request, std::stop_token stop_token,
                    const ProgressCallback& progress_callback,
                    const LiveCaptureCallbacks& callbacks,
                    const std::shared_ptr<LiveBridgeState>& bridge,
                    LiveCaptureOutcome& outcome);
};

Result build_live_result(
    const Request& request,
    const transcribe::live::TranscriptionDocument& live_document,
    std::uint32_t sample_rate, std::uint64_t recording_frames,
    const LiveFingeringAssignments& fingerings);

} // namespace transcribe::gui
