// MonoSect — the window's state machine, driven by a scripted engine.
//
// These tests run the whole user flow - add a source, read it, set a limit, plan,
// start, pause, cancel, finish - without FFmpeg, and check what the window would
// say at every step.  That is the only way to test the GUI on the development
// machine, and it is the part of the GUI where a wrong sentence is a product
// defect rather than a cosmetic one.
#include "TestSupport.hpp"
#include "Fixtures.hpp"

#include "engine/JobStore.hpp"
#include "ui/UiController.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>

using namespace monosect::core;
using namespace monosect::test;

namespace {

/// One scripted engine for every test.  Behaviour is set by the fields.
class FakeEngine final : public UiEngine {
public:
    enum class PlanMode { Success, Failure, Refusal };

    PlanMode planMode = PlanMode::Success;
    bool probeFails = false;
    bool runSucceeds = true;
    bool runVerifiesEverything = true;
    bool runSleepsUntilCanceled = false;
    bool runSleepsUntilPaused = false;
    std::function<JobOutcome(const JobEvents&)> runScript;
    std::string runWarning;
    std::string failureMessage = "the limit cannot be met";
    SyntheticSource source;
    std::thread::id probeThread;
    std::thread::id planThread;
    int probeCalls = 0;
    int planCalls = 0;
    int runCalls = 0;

    FakeEngine() : source(makeSyntheticSource()) {}

    Result<MediaModel> probe(const std::string&, const CancelCheck&) override {
        probeThread = std::this_thread::get_id();
        ++probeCalls;
        if (probeFails) {
            return Error(ErrorCode::ProbeFailed, "the file is not a media file",
                         "ffprobe could not identify any stream");
        }
        return source.model;
    }

    Result<SplitPlan> plan(const JobRequest& request, const JobEvents& events) override {
        ++planCalls;
        planThread = std::this_thread::get_id();
        if (events.onLog) { events.onLog("planning the test split"); }
        if (planMode == PlanMode::Failure) {
            return Error(ErrorCode::ConstraintUnsatisfiable, failureMessage, "no boundary fits");
        }
        SizeModel sizeModel;
        sizeModel.seedFromSource(source.model.formatNames, source.model.fileSize, source.index.totalPayloadBytes());
        NamingPolicy naming = request.naming;
        UserConstraint constraint = request.constraint;
        SplitPlanner planner(source.model, source.index, constraint, naming, sizeModel);
        auto planned = planner.plan(request.outputDirectory);
        if (!planned.has_value()) {
            return planned.error();
        }
        SplitPlan plan = planned.value();
        if (planMode == PlanMode::Refusal) {
            plan.planned = false;
            plan.failureExplanation = failureMessage;
        }
        if (events.onPlanReady) { events.onPlanReady(plan); }
        return plan;
    }

    Result<JobOutcome> run(const JobRequest& request, const JobEvents& events) override {
        ++runCalls;
        if (runScript) { return runScript(events); }
        JobOutcome outcome;
        outcome.jobId = "test-job";
        if (!runWarning.empty()) { outcome.warnings.push_back(runWarning); }
        const auto say = [&events](JobState state, const std::string& text) {
            if (events.onState) {
                events.onState(state, text);
            }
        };
        if (events.onLog) {
            events.onLog("starting the test job");
        }
        auto planned = plan(request, events);
        if (!planned.has_value()) {
            say(JobState::Failed, planned.error().message);
            outcome.finalState = JobState::Failed;
            outcome.message = planned.error().message;
            outcome.succeeded = false;
            return outcome;
        }
        SplitPlan plan = planned.value();
        outcome.plan = plan;
        say(JobState::Planned, "plan ready");
        const int total = static_cast<int>(plan.segments.size());
        for (int index = 0; index < total; ++index) {
            if (runSleepsUntilPaused && index == 0) {
                // Sit here until the controller asks to pause, then report the
                // pause the way the real runner does: between two parts.
                while (events.shouldPause && !events.shouldPause()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                say(JobState::Paused, "Paused after part " + std::to_string(index));
                while (events.shouldPause && events.shouldPause()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                say(JobState::Executing, "Writing part " + std::to_string(index + 1));
            }
            if (runSleepsUntilCanceled) {
                say(JobState::Executing, "Writing the first part");
                if (events.onLog) { events.onLog("waiting for cancellation"); }
                while (!(events.shouldCancel && events.shouldCancel())) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                outcome.canceled = true;
                outcome.parts = publishedParts(plan, index);
                outcome.finalState = JobState::Cancelled;
                outcome.message = "Cancelled after part " + std::to_string(index);
                say(JobState::Cancelled, outcome.message);
                return outcome;
            }
            say(JobState::Executing, "Writing part " + std::to_string(index + 1));
            if (events.onProgress) {
                events.onProgress(index + 1, total, static_cast<double>(index + 1) / total, "part " +
                                                                                                  std::to_string(index + 1));
            }
        }
        outcome.parts = publishedParts(plan, total);
        outcome.succeeded = runSucceeds;
        outcome.finalState = runSucceeds ? JobState::Completed : JobState::Failed;
        outcome.message = runSucceeds ? "wrote and verified every part" : "a part could not be written";
        say(outcome.finalState, outcome.message);
        return outcome;
    }

    std::string ffmpegVersion() override { return "ffmpeg test"; }

private:
    std::vector<SegmentOutcome> publishedParts(const SplitPlan& plan, int count) {
        std::vector<SegmentOutcome> parts;
        for (int index = 0; index < count && index < static_cast<int>(plan.segments.size()); ++index) {
            const SegmentPlan& segment = plan.segments[static_cast<std::size_t>(index)];
            SegmentOutcome outcome;
            outcome.index = segment.index;
            outcome.wrote = true;
            outcome.committed = true;
            outcome.path = "part-" + std::to_string(segment.index) + ".mkv";
            outcome.fileSizeBytes = segment.predictedFileBytes;
            outcome.duration = subtractRational(segment.endSeconds, segment.startSeconds).value_or(Rational{0, 1});
            outcome.startSeconds = segment.startSeconds;
            outcome.endSeconds = segment.endSeconds;
            outcome.verified = runVerifiesEverything;
            outcome.verificationSummary = outcome.verified ? "size, duration and streams verified"
                                                           : "the size check did not run";
            if (!outcome.verified) {
                outcome.findings.push_back("the size check did not run");
            }
            parts.push_back(std::move(outcome));
        }
        return parts;
    }
};

void readSource(UiController& controller) {
    controller.probeSelectedAsync();
    controller.waitForJob();
}

bool waitForTerminal(UiController& controller) {
    for (int attempt = 0; attempt < 500; ++attempt) {
        controller.poll();
        const SessionPhase phase = controller.snapshot().phase;
        if (phase == SessionPhase::Completed || phase == SessionPhase::Failed) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

UserConstraint sizeLimit(ByteCount bytes, PreservationMode mode = PreservationMode::KeyframeAligned) {
    UserConstraint constraint;
    constraint.size = SizeLimit{.maxBytes = bytes, .minBytes = std::nullopt};
    constraint.preservation = mode;
    return constraint;
}

struct TempDirectory {
    std::filesystem::path path;
    TempDirectory() {
        path = std::filesystem::temp_directory_path() /
               ("monosect-ui-" + std::to_string(::getpid()) + "-" + std::to_string(rand()));
        std::filesystem::create_directories(path);
    }
    ~TempDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

} // namespace

MONOSECT_TEST(the_source_read_keeps_refined_metadata_and_releases_the_packet_index) {
    struct SingleFrameRunner final : IProcessRunner {
        ProcessResult run(const ProcessSpec& spec, const ProcessCallbacks&) override {
            ProcessResult result;
            result.launched = true;
            result.exitCode = 0;
            result.stdoutText = spec.onStdoutBytes
                ? R"({"packets":[{"stream_index":0,"pts":0,"size":1,"flags":"K__"}]})"
                : R"({"streams":[{"index":0,"codec_type":"video","codec_name":"png","time_base":"1/25"}]})";
            return result;
        }
        void terminateAll() override {}
    } runner;

    TempDirectory directory;
    const auto file = directory.path / "single.png";
    std::ofstream(file).put('x');
    FFprobeService prober(runner, "ffprobe");
    EngineUiEngine engine(prober, runner, "ffmpeg");
    const auto source = engine.probe(file.string(), {});
    CHECK(source && source.value().isStillImage);
    CHECK_EQ(1, prober.stats().packetProbes);
    CHECK(prober.probeAll(file).has_value());
    CHECK_EQ(2, prober.stats().packetProbes);
}

MONOSECT_TEST(the_queue_is_one_source_at_a_time) {
    FakeEngine engine;
    UiController controller(engine);

    const int first = controller.addSource("C:/media/first.mkv");
    const int second = controller.addSource("C:/media/second.mkv");
    CHECK_EQ(2u, controller.queue().size());
    CHECK_EQ(second, controller.selectedId());
    CHECK(controller.selected() != nullptr);
    CHECK_EQ(std::string("second.mkv"), controller.selected()->displayName);

    controller.select(first);
    CHECK_EQ(first, controller.selectedId());
    CHECK_EQ(std::string("first.mkv"), controller.selected()->displayName);

    controller.removeSource(first);
    CHECK_EQ(1u, controller.queue().size());
    CHECK_EQ(second, controller.selectedId());

    controller.clearSources();
    CHECK(controller.queue().empty());
    CHECK_EQ(0, controller.selectedId());
    CHECK(controller.selected() == nullptr);
}

MONOSECT_TEST(removing_rows_preserves_the_selected_source_or_resets_its_replacement) {
    FakeEngine engine;
    UiController controller(engine);
    const int first = controller.addSource("first.mkv");
    const int second = controller.addSource("second.mkv");
    readSource(controller);
    const int third = controller.addSource("third.mkv");
    readSource(controller);
    controller.removeSource(first);
    CHECK_EQ(third, controller.selectedId());
    CHECK(controller.selected()->probed);
    CHECK(controller.probedSource() != nullptr);
    controller.removeSource(third);
    CHECK_EQ(second, controller.selectedId());
    CHECK(!controller.selected()->probed);
    CHECK(controller.probedSource() == nullptr);
    CHECK(controller.selected()->summary.empty());
    controller.removeSource(second);
    CHECK(controller.selected() == nullptr);
}

MONOSECT_TEST(missing_queue_ids_cannot_select_or_delete_their_neighbours) {
    FakeEngine engine;
    UiController controller(engine);
    const int first = controller.addSource("first.mkv");
    int last = 0;
    for (int index = 0; index < 4096; ++index) {
        last = controller.addSource("part-" + std::to_string(index) + ".mkv", false);
    }
    CHECK_EQ(first, controller.selectedId());
    controller.select(last);
    controller.removeSource(last - 1);
    controller.select(last - 1);
    controller.removeSource(last - 1);
    controller.select(0);
    controller.removeSource(last + 1);
    CHECK_EQ(last, controller.selectedId());
    CHECK_EQ(4096u, controller.queue().size());
    controller.select(first);
    CHECK_EQ(first, controller.selectedId());
}

MONOSECT_TEST(source_reads_lock_the_selection_until_the_ui_consumes_the_result) {
    FakeEngine engine;
    UiController controller(engine);
    const int source = controller.addSource("first.mkv");
    controller.probeSelectedAsync();
    CHECK(controller.preparing());
    CHECK(controller.jobRunning());
    CHECK(controller.snapshot().phase == SessionPhase::Probing);
    CHECK(controller.probedSource() == nullptr);
    CHECK_EQ(0, controller.addSource("second.mkv"));
    controller.removeSource(source);
    controller.requestPause();
    CHECK(controller.snapshot().phase == SessionPhase::Probing);
    controller.waitForJob();
    CHECK(engine.probeThread != std::this_thread::get_id());
    CHECK(!controller.preparing());
    CHECK(!controller.jobRunning());
    CHECK(controller.selected()->probed);

    controller.probeSelectedAsync();
    CHECK(!controller.selected()->probed);
    CHECK(controller.probedSource() == nullptr);
    controller.requestCancel();
    controller.waitForJob();
    CHECK(controller.probedSource() == nullptr);
    CHECK(controller.selected()->problem.empty());
    CHECK(controller.snapshot().statusHeadline.find("cancelled") != std::string::npos);
}

MONOSECT_TEST(split_previews_publish_once_and_reject_concurrent_work) {
    FakeEngine engine;
    UiController controller(engine);
    controller.addSource("first.mkv");
    readSource(controller);
    controller.setSizeLimitBytes(200000);
    controller.previewPlanAsync("out");
    CHECK(controller.jobRunning());
    CHECK(controller.preparing());
    CHECK(controller.snapshot().phase == SessionPhase::Planning);
    CHECK(!controller.preview());
    controller.previewPlanAsync("other");
    controller.start("other");
    controller.probeSelectedAsync();
    controller.setSizeLimitBytes(120000);
    controller.waitForJob();
    CHECK(engine.planThread != std::this_thread::get_id());
    CHECK_EQ(1, engine.planCalls);
    CHECK_EQ(1, engine.probeCalls);
    CHECK_EQ(0, engine.runCalls);
    CHECK_EQ(std::string("out"), controller.outputDirectory());
    CHECK(controller.preview().has_value());
    CHECK(controller.previewIsStale());
    CHECK_EQ(std::string("planning the test split"), controller.snapshot().log.back());

    controller.previewPlanAsync("out");
    controller.requestCancel();
    controller.waitForJob();
    controller.poll();
    CHECK(!controller.preview());
    CHECK(!controller.previewIsStale());
    CHECK(controller.snapshot().phase == SessionPhase::Ready);
    CHECK(controller.validate().valid);
}

MONOSECT_TEST(source_changes_discard_old_plans_and_require_a_fresh_read) {
    FakeEngine engine;
    UiController controller(engine);
    const int first = controller.addSource("first.mkv");
    readSource(controller);
    controller.constraint() = sizeLimit(200000);
    controller.previewPlanAsync("out");
    controller.waitForJob();
    controller.select(first);
    CHECK(controller.validate().valid);
    CHECK(controller.preview().has_value());
    controller.addSource("second.mkv");
    CHECK(!controller.preview().has_value());
    CHECK(!controller.snapshot().plan.has_value());
    controller.select(first);
    CHECK(!controller.validate().valid);
    CHECK(controller.snapshot().statusHeadline.find("Read") != std::string::npos);
}

MONOSECT_TEST(finished_results_are_consumed_once_and_elapsed_time_stops) {
    FakeEngine engine;
    UiController controller(engine);
    controller.addSource("first.mkv");
    readSource(controller);
    controller.constraint() = sizeLimit(200000);
    controller.start("out");
    controller.waitForJob();
    CHECK(controller.snapshot().verified);
    const double elapsed = controller.snapshot().elapsedSeconds;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    controller.poll();
    CHECK_EQ(elapsed, controller.snapshot().elapsedSeconds);
    controller.addSource("second.mkv");
    controller.poll();
    CHECK(controller.snapshot().parts.empty());
    CHECK(!controller.snapshot().verified);
    CHECK(controller.snapshot().jobId.empty());
}

MONOSECT_TEST(watched_files_preserve_the_selected_source_preview_and_job_outcome) {
    FakeEngine engine;
    UiController controller(engine);
    const int source = controller.addSource("first.mkv", false);
    CHECK_EQ(source, controller.selectedId());
    readSource(controller);
    controller.setSizeLimitBytes(200000);
    controller.previewPlanAsync("out");
    controller.waitForJob();
    controller.addSource("second.mkv", false);
    CHECK_EQ(source, controller.selectedId());
    CHECK(controller.preview().has_value());

    controller.start("out");
    controller.waitForJob();
    controller.addSource("third.mkv", false);
    CHECK_EQ(source, controller.selectedId());
    CHECK(controller.snapshot().verified);
    CHECK(!controller.snapshot().parts.empty());

    engine.runSleepsUntilCanceled = true;
    controller.start("out");
    controller.requestCancel();
    controller.waitForJob();
    controller.addSource("fourth.mkv", false);
    CHECK_EQ(4u, controller.queue().size());
    CHECK_EQ(source, controller.selectedId());
    CHECK(controller.snapshot().canceled);
    CHECK_EQ(std::string("Cancelled"), controller.statusLine().headline);
}

MONOSECT_TEST(running_split_protects_its_source_and_merge_inputs) {
    FakeEngine engine;
    engine.runSleepsUntilCanceled = true;
    UiController controller(engine);
    const int source = controller.addSource("first.mkv");
    readSource(controller);
    controller.constraint() = sizeLimit(200000);
    controller.start("out");
    CHECK_EQ(0, controller.addSource("second.mkv"));
    controller.removeSource(source);
    controller.clearSources();
    controller.probeSelectedAsync();
    controller.addMergeInput("part.mkv");
    CHECK_EQ(source, controller.selectedId());
    CHECK_EQ(1, engine.probeCalls);
    CHECK_EQ(1u, controller.queue().size());
    CHECK(controller.merge().inputs.empty());
    controller.requestCancel();
    controller.waitForJob();
}

MONOSECT_TEST(output_folder_changes_invalidate_the_preview) {
    FakeEngine engine;
    UiController controller(engine);
    controller.addSource("first.mkv");
    readSource(controller);
    controller.constraint() = sizeLimit(200000);
    controller.previewPlanAsync("out");
    controller.waitForJob();
    controller.setOutputDirectory("another-folder");
    CHECK(controller.previewIsStale());
    controller.poll();
    CHECK(controller.snapshot().statusHeadline.find("out of date") != std::string::npos);
}

MONOSECT_TEST(reading_a_source_fills_the_list_and_the_status) {
    FakeEngine engine;
    UiController controller(engine);
    controller.addSource("C:/media/movie.mkv");
    readSource(controller);

    CHECK_EQ(1, engine.probeCalls);
    CHECK(controller.snapshot().phase == SessionPhase::Ready);
    CHECK(controller.probedSource() != nullptr);
    CHECK_EQ(2u, controller.probedSource()->streams.size());
    const QueueItem* item = controller.selected();
    CHECK(item != nullptr);
    if (item != nullptr) {
        CHECK(item->probed);
        CHECK(item->problem.empty());
        CHECK(item->streamCount == 2);
        CHECK(item->summary.find("h264") != std::string::npos);
        CHECK(item->duration.isPositive());
        CHECK(item->sizeBytes > 0);
    }
    controller.constraint() = sizeLimit(200000);
    CHECK(controller.validate().valid);

    // A probe failure is shown as a problem, not as an empty source.
    engine.probeFails = true;
    readSource(controller);
    item = controller.selected();
    CHECK(item != nullptr);
    CHECK(!item->probed);
    CHECK(controller.probedSource() == nullptr);
    CHECK(!item->problem.empty());
    CHECK(controller.snapshot().phase == SessionPhase::Failed);
    CHECK(!controller.validate().valid);
}

MONOSECT_TEST(the_constraint_is_validated_against_the_source_and_the_naming_pattern) {
    FakeEngine engine;
    UiController controller(engine);
    controller.addSource("C:/media/movie.mkv");

    // Without a source nothing can be validated, and the reason says so.
    ConstraintReport report = controller.validate();
    CHECK(!report.valid);
    CHECK(!report.issues.empty());
    CHECK(report.issues.front().message.find("No source") != std::string::npos);

    readSource(controller);
    controller.constraint() = sizeLimit(200000);
    CHECK(controller.validate().valid);

    // A pattern with an unknown placeholder is refused before any file is written.
    controller.setNamingPattern("{name} - {nonsense}");
    report = controller.validate();
    CHECK(!report.valid);
    bool mentionsPattern = false;
    for (const ConstraintIssue& issue : report.issues) {
        if (issue.message.find("pattern") != std::string::npos) {
            mentionsPattern = true;
        }
    }
    CHECK(mentionsPattern);

    controller.setNamingPattern("{name} - part {index:03}");
    CHECK(controller.validate().valid);
}

MONOSECT_TEST(an_invalid_enabled_limit_cannot_be_hidden_by_another_limit) {
    FakeEngine engine;
    UiController controller(engine);
    controller.addSource("movie.mkv");
    readSource(controller);
    controller.setSizeLimitBytes(200000);
    controller.setDurationLimit({0, 1});
    CHECK(!controller.validate().valid);
    controller.clearDurationLimit();
    CHECK(controller.validate().valid);
    controller.setDurationLimit({60, 1});
    controller.setSizeLimitBytes(0);
    CHECK(!controller.validate().valid);
    controller.clearSizeLimit();
    CHECK(controller.validate().valid);
}

MONOSECT_TEST(validation_tracks_probe_completion_and_reports_errors_ahead_of_warnings) {
    FakeEngine engine;
    UiController controller(engine);
    controller.addSource("movie.mkv");
    controller.setSizeLimitBytes(engine.source.model.fileSize + kMiB);
    controller.probeSelectedAsync();
    CHECK(!controller.validate().valid);
    controller.waitForJob();
    CHECK(controller.validate().valid);

    auto& constraint = controller.constraint();
    constraint.requiredStreamIndexes = {999};
    CHECK(!controller.validate().valid);
    controller.start("out");
    CHECK_EQ(0, engine.runCalls);
    CHECK(controller.statusLine().detail.find("No streams were selected") != std::string::npos);
    CHECK(controller.statusLine().detail.find("Select at least one stream") != std::string::npos);
    constraint.requiredStreamIndexes.clear();
    CHECK(controller.validate().valid);
    engine.probeFails = true;
    readSource(controller);
    CHECK(!controller.validate().valid);
}

MONOSECT_TEST(changing_a_limit_makes_the_preview_out_of_date) {
    FakeEngine engine;
    UiController controller(engine);
    const TempDirectory directory;
    controller.addSource("C:/media/movie.mkv");
    readSource(controller);
    controller.constraint() = sizeLimit(200000);
    controller.previewPlanAsync(directory.path.string());
    controller.waitForJob();

    CHECK(controller.preview().has_value());
    CHECK(!controller.previewIsStale());
    CHECK(controller.snapshot().phase == SessionPhase::Planned);
    CHECK(controller.snapshot().parts.empty());
    CHECK(controller.snapshot().partsTotal == static_cast<int>(controller.preview()->segments.size()));
    CHECK(controller.snapshot().partsTotal > 0);
    CHECK_EQ(controller.preview()->segments.front().index, UiModel::partLine(controller.preview()->segments.front()).index);
    CHECK_EQ(std::string("Preview only"), controller.verificationLine().headline);
    CHECK(controller.verificationLine().tone == StatusTone::Neutral);
    CHECK(controller.snapshot().statusDetail.find("limit") != std::string::npos);

    // The user then asks for something else: the old preview may not be started.
    controller.setSizeLimitBytes(120000);
    CHECK(controller.previewIsStale());
    controller.poll();
    CHECK(controller.previewIsStale());
    CHECK(controller.snapshot().phase == SessionPhase::Planned);
    CHECK(controller.snapshot().statusHeadline.find("out of date") != std::string::npos);

    controller.previewPlanAsync(directory.path.string());
    controller.waitForJob();
    CHECK(!controller.previewIsStale());
    CHECK(controller.snapshot().statusHeadline.find("out of date") == std::string::npos);
}

MONOSECT_TEST(a_refused_plan_is_explained_and_never_shown_as_ready) {
    FakeEngine engine;
    UiController controller(engine);
    const TempDirectory directory;
    controller.addSource("C:/media/movie.mkv");
    readSource(controller);
    controller.constraint() = sizeLimit(200000);

    engine.planMode = FakeEngine::PlanMode::Failure;
    engine.failureMessage = "The limits need 5 parts but at most 2 were allowed";
    controller.previewPlanAsync(directory.path.string());
    controller.waitForJob();
    CHECK(!controller.preview().has_value());
    CHECK(controller.snapshot().phase == SessionPhase::Failed);
    CHECK(controller.snapshot().statusDetail.find("5 parts") != std::string::npos);

    // A plan that exists but is not usable is also not "ready".
    engine.planMode = FakeEngine::PlanMode::Refusal;
    controller.previewPlanAsync(directory.path.string());
    controller.waitForJob();
    CHECK(controller.snapshot().phase == SessionPhase::Failed);
    CHECK(controller.snapshot().statusDetail.find("5 parts") != std::string::npos);
    engine.planMode = FakeEngine::PlanMode::Success;
}

MONOSECT_TEST(preview_status_reflects_the_current_settings_even_after_reverting_an_edit) {
    FakeEngine engine;
    UiController controller(engine);
    controller.addSource("movie.mkv");
    readSource(controller);
    controller.setSizeLimitBytes(200000);
    controller.previewPlanAsync("out");
    controller.waitForJob();
    const auto planned = controller.statusLine();
    CHECK(controller.snapshot().phase == SessionPhase::Planned);

    // The window reapplies all fields when the user changes an execution setting.
    controller.setNamingPattern(controller.naming().pattern);
    controller.setSizeLimitBytes(200000);
    controller.clearDurationLimit();
    controller.setPreservation(PreservationMode::KeyframeAligned);
    controller.setLowPriority(true);
    CHECK(!controller.previewIsStale());

    auto& settings = controller.plannerSettings();
    const auto previous = settings;
    settings.maximumParts = 1;
    CHECK(controller.previewIsStale());
    settings = previous;
    settings.subtractFrameDurationFromDurationLimit = !previous.subtractFrameDurationFromDurationLimit;
    CHECK(controller.previewIsStale());
    settings = previous;
    CHECK(!controller.previewIsStale());

    controller.constraint().maxParts = 1;
    controller.poll();
    CHECK(controller.previewIsStale());
    CHECK(controller.statusLine().tone == StatusTone::Warning);
    controller.constraint().maxParts.reset();
    controller.setNamingPattern("changed-{index}");
    controller.poll();
    CHECK(controller.previewIsStale());
    controller.setNamingPattern(NamingPolicy{}.pattern);
    controller.poll();
    CHECK(!controller.previewIsStale());
    CHECK(controller.statusLine().tone == planned.tone);
    CHECK_EQ(planned.headline, controller.statusLine().headline);
    CHECK_EQ(planned.detail, controller.statusLine().detail);

    controller.start("out");
    controller.waitForJob();
    controller.setOutputDirectory("other");
    controller.discardPreview();
    CHECK(!controller.previewIsStale());
    CHECK(controller.snapshot().verified);
    CHECK(!controller.snapshot().parts.empty());
}

MONOSECT_TEST(starting_requires_a_source_a_folder_and_a_valid_request) {
    FakeEngine engine;
    UiController controller(engine);
    controller.addSource("C:/media/movie.mkv");
    readSource(controller);
    controller.constraint() = sizeLimit(200000);

    controller.start("");
    CHECK_EQ(0, engine.runCalls);
    CHECK(controller.snapshot().statusHeadline.find("No output folder") != std::string::npos);

    // No source read: refused with the reason from validate().
    controller.setOutputDirectory("C:/out");
    controller.addSource("C:/media/unread.mkv");
    controller.start("C:/out");
    CHECK_EQ(0, engine.runCalls);
    CHECK(controller.snapshot().statusHeadline.find("cannot be started") != std::string::npos);
}

MONOSECT_TEST(a_refused_start_clears_the_previous_results_but_keeps_the_source_and_log) {
    FakeEngine engine;
    engine.runWarning = "Previous split warning";
    UiController controller(engine);
    controller.addSource("movie.mkv");
    readSource(controller);
    controller.setSizeLimitBytes(200000);

    const auto run = [&] {
        controller.start("out");
        controller.waitForJob();
        CHECK(controller.snapshot().verified);
        CHECK(!controller.snapshot().parts.empty());
    };
    const auto checkRefused = [&] {
        const auto& state = controller.snapshot();
        CHECK(state.phase == SessionPhase::Failed);
        CHECK(!state.verified);
        CHECK(state.jobId.empty());
        CHECK(state.parts.empty());
        CHECK_EQ(std::string("Nothing has been written yet"), controller.verificationLine().headline);
        CHECK(controller.verificationLine().detail.empty());
        CHECK(state.warnings.empty());
        CHECK_EQ(0, state.partsDone);
        CHECK_EQ(0, state.bytesWritten);
        CHECK(!controller.preview());
        CHECK(!controller.previewIsStale());
        CHECK(controller.probedSource() != nullptr);
        CHECK(!state.log.empty());
    };

    run();
    controller.start("");
    checkRefused();
    run();
    controller.setSizeLimitBytes(0);
    controller.start("out");
    checkRefused();
    CHECK_EQ(2, engine.runCalls);
}

MONOSECT_TEST(a_finished_job_reports_verified_only_when_every_part_verified) {
    FakeEngine engine;
    engine.runWarning = "A sequence warning";
    UiController controller(engine);
    const TempDirectory directory;
    controller.addSource("C:/media/movie.mkv");
    readSource(controller);
    controller.constraint() = sizeLimit(200000);

    controller.start(directory.path.string());
    CHECK(waitForTerminal(controller));
    controller.waitForJob();

    CHECK_EQ(1, engine.runCalls);
    CHECK(controller.snapshot().phase == SessionPhase::Completed);
    const JobStatusLine line = controller.statusLine();
    CHECK_EQ(std::string("Finished and verified"), line.headline);
    CHECK(line.tone == StatusTone::Good);
    CHECK(controller.snapshot().verified);
    CHECK_EQ(std::string("A sequence warning"), controller.snapshot().warnings.front());
    CHECK(controller.snapshot().partsDone == controller.snapshot().partsTotal);
    CHECK_EQ(std::string("Verified"), controller.verificationLine().headline);
    const auto count = std::to_string(controller.snapshot().parts.size());
    CHECK_EQ(count + " of " + count + " parts verified", controller.verificationLine().detail);
    CHECK(controller.progressView().partsDone == controller.snapshot().partsDone);

    controller.addMergeInput("pending.mkv");
    CHECK(!controller.queueVerifiedPartsForMerge());
    CHECK_EQ(std::string("pending.mkv"), controller.merge().inputs.front());
    controller.clearMergeInputs();
    CHECK(controller.queueVerifiedPartsForMerge());
    CHECK(controller.mergeVisible());
    CHECK(!controller.merge().planned);
    CHECK_EQ(controller.snapshot().parts.size(), controller.merge().inputs.size());
    for (std::size_t i = 0; i < controller.merge().inputs.size(); ++i) {
        CHECK_EQ(controller.snapshot().parts[i].path, controller.merge().inputs[i]);
    }
    CHECK(!controller.queueVerifiedPartsForMerge());

    // A part that was not verified must never be reported as verified.
    FakeEngine unverified;
    unverified.runVerifiesEverything = false;
    UiController second(unverified);
    second.addSource("C:/media/movie.mkv");
    readSource(second);
    second.constraint() = sizeLimit(200000);
    second.start(directory.path.string());
    CHECK(waitForTerminal(second));
    second.waitForJob();
    CHECK(!second.snapshot().verified);
    CHECK(!second.queueVerifiedPartsForMerge());
    CHECK_EQ(std::string("Finished (not verified)"), second.statusLine().headline);
    CHECK_EQ(std::string("Not verified"), second.verificationLine().headline);
    CHECK_EQ(std::string("the size check did not run"), second.verificationLine().detail);
    const auto& parts = second.snapshot().parts;
    CHECK(!parts.empty() && !parts.front().findings.empty() &&
          parts.front().findings.front() == second.verificationLine().detail);
}

MONOSECT_TEST(a_failed_job_keeps_the_parts_it_published_and_says_so) {
    FakeEngine engine;
    engine.runSucceeds = false;
    UiController controller(engine);
    const TempDirectory directory;
    controller.addSource("C:/media/movie.mkv");
    readSource(controller);
    controller.constraint() = sizeLimit(200000);
    controller.start(directory.path.string());
    CHECK(waitForTerminal(controller));
    controller.waitForJob();
    CHECK(controller.snapshot().phase == SessionPhase::Failed);
    CHECK_EQ(std::string("Failed"), controller.statusLine().headline);
    CHECK(controller.statusLine().tone == StatusTone::Bad);
    CHECK(!controller.snapshot().verified);
    CHECK(!controller.snapshot().parts.empty());
}

MONOSECT_TEST(cancelling_keeps_verified_parts_and_is_described_honestly) {
    FakeEngine engine;
    engine.runSleepsUntilCanceled = true;
    UiController controller(engine);
    const TempDirectory directory;
    controller.addSource("C:/media/movie.mkv");
    readSource(controller);
    controller.constraint() = sizeLimit(200000);
    controller.start(directory.path.string());
    CHECK(controller.jobRunning());

    controller.poll();
    controller.requestCancel();
    CHECK(controller.cancelling());
    CHECK(controller.snapshot().phase == SessionPhase::Cancelling);
    CHECK(controller.snapshot().statusDetail.find("discarding the unfinished part") != std::string::npos);

    for (int attempt = 0; attempt < 500 && controller.jobRunning(); ++attempt) {
        controller.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    controller.waitForJob();
    CHECK(controller.snapshot().canceled);
    CHECK(!controller.cancelling());
    CHECK_EQ(std::string("Cancelled"), controller.statusLine().headline);
    CHECK(controller.statusLine().tone == StatusTone::Warning);
}

MONOSECT_TEST(pausing_is_only_claimed_once_the_runner_has_paused) {
    FakeEngine engine;
    engine.runSleepsUntilPaused = true;
    UiController controller(engine);
    const TempDirectory directory;
    controller.addSource("C:/media/movie.mkv");
    readSource(controller);
    controller.constraint() = sizeLimit(200000);
    controller.start(directory.path.string());
    CHECK(controller.jobRunning());

    // Before the pause is requested the job is simply running.
    controller.poll();
    CHECK(controller.snapshot().phase == SessionPhase::Running);

    controller.requestPause();
    CHECK(controller.snapshot().phase == SessionPhase::Pausing);
    CHECK(controller.snapshot().statusHeadline == "Pausing");
    CHECK(controller.snapshot().statusDetail.find("next part boundary") != std::string::npos);

    bool sawPaused = false;
    for (int attempt = 0; attempt < 500; ++attempt) {
        controller.poll();
        if (controller.snapshot().phase == SessionPhase::Paused) {
            sawPaused = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(sawPaused);
    CHECK_EQ(std::string("Paused"), controller.snapshot().statusHeadline);

    controller.requestResume();
    CHECK(controller.snapshot().phase == SessionPhase::Running);
    for (int attempt = 0; attempt < 500 && controller.jobRunning(); ++attempt) {
        controller.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    controller.waitForJob();
    CHECK(controller.snapshot().phase == SessionPhase::Completed);
}

MONOSECT_TEST(a_pending_pause_survives_queued_worker_updates_and_can_be_cancelled) {
    FakeEngine engine;
    engine.runSleepsUntilCanceled = true;
    UiController controller(engine);
    controller.addSource("movie.mkv");
    readSource(controller);
    controller.setSizeLimitBytes(200000);
    controller.start("out");
    controller.requestPause();
    for (int attempt = 0; attempt < 500; ++attempt) {
        controller.poll();
        if (controller.snapshot().log.back() == "waiting for cancellation") { break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK_EQ(std::string("waiting for cancellation"), controller.snapshot().log.back());
    CHECK(controller.snapshot().phase == SessionPhase::Pausing);
    CHECK(controller.preview().has_value());
    controller.requestCancel();
    controller.start("other");
    CHECK(controller.snapshot().phase == SessionPhase::Cancelling);
    CHECK(controller.statusLine().detail.find("discarding the unfinished part") != std::string::npos);
    controller.waitForJob();
    CHECK(controller.snapshot().canceled);
    CHECK_EQ(1, engine.runCalls);
}

MONOSECT_TEST(the_resource_panel_reports_unavailable_metrics_as_unavailable) {
    FakeEngine engine;
    UiController controller(engine);
    const ResourceSample& sample = controller.sampleResources();
    CHECK(!sample.sourceDescription.empty());
    // Whatever the machine supports, an unavailable metric carries a reason.
    if (!sample.gpuPercent.known) {
        CHECK(!sample.gpuPercent.unavailableReason.empty());
        CHECK_EQ(std::string("n/a"), percentText(sample.gpuPercent));
    }
    if (!sample.diskReadBytesPerSecond.known) {
        CHECK_EQ(std::string("n/a"), bytesPerSecondText(sample.diskReadBytesPerSecond));
    }
    CHECK(!controller.resourceAvailabilityNote().empty());
    CHECK(controller.resourceInput().topology.logicalCores >= 1);
}

MONOSECT_TEST(the_job_history_is_read_from_the_database_file) {
    FakeEngine engine;
    UiController controller(engine);
    const TempDirectory directory;
    const std::string database = (directory.path / "jobs.jsonl").string();
    controller.setDatabasePath(database);
    CHECK(controller.history().empty());

    JobRecord record;
    record.jobId = "job-1";
    record.startedAt = "2026-01-01T00:00:00";
    record.finishedAt = "2026-01-01T00:01:00";
    record.finalState = "Completed";
    record.message = "wrote 3 part(s)";
    record.sourcePath = "C:/media/movie.mkv";
    record.largestPartBytes = 2048;
    JobStore store(database);
    CHECK(store.append(record).ok());

    controller.refreshHistory();
    CHECK(controller.history().size() == 1);
    CHECK_EQ(std::string("job-1"), controller.history().front().jobId);
    CHECK(controller.historyProblem().empty());

    // A history path that is not a file is a problem with a message, not an empty
    // list that hides the fact that nothing could be read.
    controller.setDatabasePath(directory.path.string());
    CHECK(controller.history().empty());
    CHECK(!controller.historyProblem().empty());
    CHECK(controller.historyProblem().find("not a file") != std::string::npos);
}

MONOSECT_TEST(help_opens_on_the_topic_for_the_control_that_asked) {
    FakeEngine engine;
    UiController controller(engine);
    CHECK(!controller.helpVisible());

    controller.showHelp(HelpTopicId::SizeLimit);
    CHECK(controller.helpVisible());
    CHECK(controller.helpTopic() != nullptr);
    CHECK_EQ(std::string("size-limit"), controller.helpTopic()->idText);
    CHECK_EQ(HelpContent::topics().size(), controller.helpResults().size());

    controller.setHelpQuery("keyframe");
    CHECK(!controller.helpResults().empty());
    CHECK(controller.helpTopic() != nullptr);
    bool foundKeyframeTopic = false;
    for (const HelpTopic* result : controller.helpResults()) {
        if (result != nullptr && result->idText == "keyframe-aligned") {
            foundKeyframeTopic = true;
        }
    }
    CHECK(foundKeyframeTopic);

    const auto matches = controller.helpResults();
    controller.selectHelpTopic(HelpTopicId::KeyframeAligned);
    CHECK_EQ(std::string("keyframe"), controller.helpQuery());
    CHECK(controller.helpResults() == matches);
    CHECK(controller.helpTopic() == HelpContent::find(HelpTopicId::KeyframeAligned));

    controller.setHelpQuery("no-such-help-topic");
    CHECK(controller.helpVisible());
    CHECK(controller.helpResults().empty());
    CHECK(controller.helpTopic() == nullptr);
    controller.showHelp(HelpTopicId::FirstRun);
    CHECK(controller.helpQuery().empty());
    CHECK_EQ(HelpContent::topics().size(), controller.helpResults().size());
    CHECK(controller.helpTopic() == HelpContent::find(HelpTopicId::FirstRun));
    controller.closeHelp();
    CHECK(!controller.helpVisible());
    CHECK(controller.helpTopic() == nullptr);

    // The help a control opens is chosen from the constraint, not hard-coded in
    // the window: a size limit opens the size-limit topic.
    UiController second(engine);
    second.setSizeLimitBytes(1024 * 1024);
    const HelpTopic* topic = UiModel::helpForConstraint(second.constraint());
    CHECK(topic != nullptr);
    if (topic != nullptr) {
        CHECK_EQ(std::string("size-limit"), topic->idText);
    }
    second.clearSizeLimit();
    second.setDurationLimit(Rational{60, 1});
    topic = UiModel::helpForConstraint(second.constraint());
    CHECK(topic != nullptr);
    if (topic != nullptr) {
        CHECK_EQ(std::string("duration-limit"), topic->idText);
    }
}

MONOSECT_TEST(progress_is_reported_by_parts_and_has_no_eta_before_the_first_one) {
    FakeEngine engine;
    UiController controller(engine);
    const TempDirectory directory;
    controller.addSource("C:/media/movie.mkv");
    readSource(controller);
    controller.constraint() = sizeLimit(200000);
    controller.previewPlanAsync(directory.path.string());
    controller.waitForJob();

    const ProgressView before = controller.progressView();
    CHECK_EQ(0, before.partsDone);
    CHECK(!before.secondsRemaining.has_value());
    CHECK(before.describe().find("no estimate") != std::string::npos);

    controller.start(directory.path.string());
    CHECK(controller.jobRunning());
    CHECK(waitForTerminal(controller));
    controller.waitForJob();
    const ProgressView after = controller.progressView();
    CHECK(after.partsTotal > 0);
    CHECK_EQ(after.partsTotal, after.partsDone);
    CHECK_NEAR(1.0, after.fraction, 1e-9);
}

MONOSECT_TEST(a_delayed_poll_keeps_recent_logs_and_progress_against_the_revised_plan) {
    std::atomic<bool> ready{false};
    FakeEngine engine;
    engine.runScript = [&](const JobEvents& events) {
        SplitPlan plan;
        plan.planned = true;
        plan.segments.resize(2);
        events.onPlanReady(plan);
        for (int index = 0; index < 6000; ++index) {
            events.onLog("line " + std::to_string(index));
        }
        events.onProgress(1, 2, 0.5, "published");
        plan.segments.resize(4);
        plan.segments.back().reencodedStreamIndexes = {0};
        events.onPlanReady(plan);
        events.onState(JobState::Executing, "writing the revised second part");
        ready = true;
        while (!events.shouldCancel()) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        JobOutcome result;
        result.finalState = JobState::Cancelled;
        result.canceled = true;
        result.parts.resize(1);
        result.parts.front().committed = true;
        result.parts.front().verified = true;
        result.parts.front().wrote = true;
        result.parts.front().fileSizeBytes = 300;
        return result;
    };
    UiController controller(engine);
    controller.addSource("movie.mkv");
    readSource(controller);
    controller.setSizeLimitBytes(200000);
    const auto generation = controller.logGeneration();
    controller.start("out");
    for (int attempt = 0; !ready && attempt < 500; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(ready.load());
    controller.poll();
    const auto& state = controller.snapshot();
    CHECK(controller.logGeneration() != generation);
    CHECK(state.log.size() <= 2000 && state.log.size() >= 1500);
    CHECK_EQ(std::string("line 5999"), state.log.back());
    CHECK_EQ(std::string("writing the revised second part"), state.statusDetail);
    CHECK(state.stage.empty());
    CHECK(controller.jobWillEncode());
    CHECK_EQ(1, state.partsDone);
    CHECK_EQ(4, state.partsTotal);
    CHECK_NEAR(0.25, state.fraction, 1e-9);
    CHECK_NEAR(state.fraction, controller.progressView().fraction, 1e-9);
    controller.requestCancel();
    controller.waitForJob();
    CHECK(state.canceled);
    CHECK(!state.verified);
    CHECK_EQ(300, state.bytesWritten);
    CHECK_NEAR(0.25, state.fraction, 1e-9);
    controller.clearSources();
    CHECK(!controller.jobWillEncode());
}

MONOSECT_TEST(an_unpublished_part_cannot_make_a_job_look_complete_or_verified) {
    FakeEngine engine;
    engine.runScript = [](const JobEvents& events) {
        events.onProgress(2, 2, 1.0, "published");
        JobOutcome result;
        result.succeeded = true;
        result.finalState = JobState::Completed;
        result.parts.resize(2);
        for (auto& part : result.parts) {
            part.wrote = true;
            part.verified = true;
            part.fileSizeBytes = 100;
        }
        result.parts.front().committed = true;
        return result;
    };
    UiController controller(engine);
    controller.addSource("movie.mkv");
    readSource(controller);
    controller.setSizeLimitBytes(200000);
    controller.start("out");
    controller.waitForJob();
    const auto& result = controller.snapshot();
    CHECK(!result.verified);
    CHECK(result.stage.empty());
    CHECK_EQ(1, result.partsDone);
    CHECK_EQ(2, result.partsTotal);
    CHECK_EQ(100, result.bytesWritten);
    CHECK_NEAR(0.5, result.fraction, 1e-9);
    CHECK_EQ(std::string("1 of 2 parts verified"), controller.verificationLine().detail);
}

MONOSECT_TEST(the_final_plan_counts_missing_parts_even_without_progress_events) {
    FakeEngine engine;
    engine.runScript = [](const JobEvents&) {
        JobOutcome result;
        result.succeeded = true;
        result.finalState = JobState::Completed;
        result.plan.planned = true;
        result.plan.segments.resize(3);
        auto& part = result.parts.emplace_back();
        part.wrote = true;
        part.committed = true;
        part.verified = true;
        return result;
    };
    UiController controller(engine);
    controller.addSource("movie.mkv");
    readSource(controller);
    controller.setSizeLimitBytes(200000);
    controller.start("out");
    controller.waitForJob();
    CHECK(!controller.snapshot().verified);
    CHECK_EQ(1, controller.progressView().partsDone);
    CHECK_EQ(3, controller.progressView().partsTotal);
    CHECK_EQ(std::string("1 of 3 parts verified"), controller.verificationLine().detail);
}

namespace {

/// A hardware capability source with a fixed answer, so the resource policy can be
/// tested for every machine MonoSect might run on without one of them.
struct FakeHardware final : HardwareCapabilitySource {
    explicit FakeHardware(HardwareCapabilities answer) : result(std::move(answer)) {}

    void startProbe() override { ++startCalls; }
    bool probeRunning() const override { return running; }
    HardwareCapabilities capabilities() const override { return result; }

    HardwareCapabilities result;
    bool running = false;
    int startCalls = 0;
};

HardwareCapabilities noHardwareAtAll() {
    HardwareCapabilities answer;
    answer.probed = true;
    return answer;
}

HardwareCapabilities workingNvidia() {
    HardwareCapabilities answer;
    answer.probed = true;
    EncoderProbe h264;
    h264.encoder = "h264_nvenc";
    h264.vendor = "NVIDIA";
    h264.codecName = "h264";
    h264.listed = true;
    h264.usable = true;
    answer.encoders.push_back(h264);
    EncoderProbe qsv;
    qsv.encoder = "h264_qsv";
    qsv.vendor = "Intel";
    qsv.codecName = "h264";
    qsv.listed = true;
    qsv.usable = false;      // listed by the build, refused by the machine
    qsv.detail = "no Intel device with an Quick Sync encoder";
    answer.encoders.push_back(qsv);
    answer.usableVendors.push_back("NVIDIA");
    return answer;
}

} // namespace

MONOSECT_TEST(an_unprobed_machine_is_not_reported_as_a_machine_without_hardware) {
    // The distinction the product depends on: "not asked yet" is not "no card".
    // Reporting the second when the machine has merely not been probed would
    // disable hardware encoding on a capable machine and tell the user their card
    // is not there.
    HardwareCapabilities pending;
    FakeHardware hardware(pending);
    FakeEngine engine;
    UiController controller(engine, &hardware);

    CHECK(!controller.hardwareProbed());
    const ResourcePolicyInput input = controller.resourceInput();
    CHECK(input.gpu.name == "not probed yet");
    CHECK(!input.gpu.encoderUsable);
    CHECK(!input.gpu.encoderPresent);
    CHECK(controller.hardwareSummary().find("not run yet") != std::string::npos);
}

MONOSECT_TEST(a_listed_encoder_that_does_not_work_is_not_offered) {
    // The defect the old detector had: a static FFmpeg build lists every vendor
    // encoder, so listing them as available offered an encode that fails - and
    // turned a requested stream copy into a re-encode without saying so.
    FakeHardware hardware(workingNvidia());
    FakeEngine engine;
    UiController controller(engine, &hardware);

    CHECK(controller.hardwareProbed());
    CHECK_EQ(std::size_t(2u), controller.hardwareEncoders().size());

    const ResourcePolicyInput input = controller.resourceInput();
    // encoderPresent means "listed by this FFmpeg build", which is true of both.
    CHECK(input.gpu.encoderPresent);
    CHECK(input.gpu.probeDetail.find("h264_qsv") != std::string::npos);
    // encoderUsable is deliberately false here: with no preview, jobWillEncode is
    // false, because a stream copy needs no encoder at all - so no encoder may be
    // selected.  That is the rule that stops a requested copy becoming an encode.
    CHECK(!input.gpu.encoderUsable);
    CHECK(input.gpu.usableEncoder.empty());
    CHECK(input.gpu.name.find("no hardware encoder is needed") != std::string::npos);
    CHECK(input.gpu.probeDetail.find("Quick Sync") != std::string::npos);
}

MONOSECT_TEST(no_gpu_encoder_is_selected_for_a_machine_without_one) {
    FakeHardware hardware(noHardwareAtAll());
    FakeEngine engine;
    UiController controller(engine, &hardware);

    const ResourcePolicyInput input = controller.resourceInput();
    CHECK(!input.gpu.encoderUsable);
    CHECK(input.gpu.usableEncoder.empty());

    // jobWillEncode is false while nothing is planned, so the policy has no reason
    // to reach for an encoder at all.
    CHECK(!controller.jobWillEncode());
    const ResourcePolicy policy = deriveResourcePolicy(input);
    CHECK(!policy.useGpuEncoder);
}

MONOSECT_TEST(the_users_choice_about_the_gpu_is_kept_apart_from_what_the_machine_can_do) {
    // "The card can encode" and "the user wants it to" are separate decisions.  A
    // controller that conflated them would either ignore the checkbox or refuse to
    // use a working card.
    FakeHardware hardware(workingNvidia());
    FakeEngine engine;
    UiController controller(engine, &hardware);

    CHECK(controller.gpuEnabled());
    CHECK(controller.hardwareDecodingEnabled());

    controller.setGpuEnabled(false);
    CHECK(!controller.gpuEnabled());
    CHECK(!controller.resourceInput().userEnabledGpu);

    controller.setHardwareDecodingEnabled(false);
    CHECK(!controller.resourceInput().userEnabledHardwareDecoding);
}

MONOSECT_TEST(a_controller_without_a_hardware_source_reports_it_rather_than_pretending) {
    FakeEngine engine;
    UiController controller(engine);

    CHECK(!controller.hardwareProbed());
    CHECK(controller.hardwareEncoders().empty());
    CHECK(controller.hardwareSummary().find("not available") != std::string::npos);
    // The rest of the resource policy still works: a missing probe must not stop
    // the thread and priority settings from being derived.
    const ResourcePolicyInput input = controller.resourceInput();
    CHECK(input.topology.logicalCores >= 1);
}
namespace {

/// A merge engine with scripted answers, so the merge session can be tested without
/// touching a disk or a video codec.
struct FakeMergeEngine final : UiEngine {
    Result<MediaModel> probe(const std::string&, const CancelCheck&) override { return Error{ErrorCode::UnsupportedOperation, "no", {}, {}}; }
    Result<SplitPlan> plan(const JobRequest&, const JobEvents&) override { return Error{ErrorCode::UnsupportedOperation, "no", {}, {}}; }
    Result<JobOutcome> run(const JobRequest&, const JobEvents&) override { return Error{ErrorCode::UnsupportedOperation, "no", {}, {}}; }

    Result<MergePlan> planMerge(const MergeJobRequest& request, const JobEvents& events) override {
        ++planCalls;
        planThread = std::this_thread::get_id();
        if (events.onLog) { events.onLog("checking the merge"); }
        lastInputs = request.inputs;
        if (planFails) {
            return Error{ErrorCode::UnsupportedOperation,
                         "stream 0 is hevc and stream 0 of the second file is h264", {}, {}};
        }
        MergePlan plan;
        plan.planned = true;
        plan.containerFormat = "mp4";
        plan.warnings.emplace_back("preview warning");
        return plan;
    }

    Result<MergeOutcome> runMerge(const MergeJobRequest& request, const JobEvents& events) override {
        ++runCalls;
        decodeRequested = request.verification.decodeCheck;
        while (waitForCancel && events.shouldCancel && !events.shouldCancel()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (events.onState) { events.onState(JobState::Completed, "merged"); }
        lastInputs = request.inputs;
        MergeOutcome outcome;
        outcome.succeeded = true;
        outcome.verified = true;
        outcome.path = request.outputDirectory + "/" + request.outputFileName;
        outcome.fileSizeBytes = 4096;
        outcome.duration = Rational{10, 1};
        outcome.durationMeasured = true;
        outcome.message = "joined 2 file(s)";
        outcome.jobId = "test-merge";
        outcome.warnings.emplace_back("output warning");
        outcome.findings.emplace_back("streams matched");
        return outcome;
    }

    std::thread::id planThread;
    bool planFails = false;
    bool decodeRequested = false;
    bool waitForCancel = false;
    int planCalls = 0;
    int runCalls = 0;
    std::vector<std::string> lastInputs;
};

void checkMergeInvalidated(const MergeSession& merge) {
    CHECK(!merge.planned);
    CHECK(merge.planSummary.empty());
    CHECK(merge.planProblem.empty());
    CHECK(!merge.succeeded);
    CHECK(!merge.canceled);
    CHECK(!merge.verified);
    CHECK(merge.message.empty());
    CHECK(merge.path.empty());
    CHECK(merge.jobId.empty());
    CHECK_EQ(0, merge.fileSizeBytes);
    CHECK(!merge.durationKnown);
    CHECK(merge.duration.isZero());
    CHECK(merge.findings.empty());
    CHECK(merge.warnings.empty());
}

} // namespace

MONOSECT_TEST(merge_previews_lock_input_order_and_publish_only_on_the_ui_thread) {
    FakeMergeEngine engine;
    UiController controller(engine);
    controller.addMergeInput("first.mp4");
    controller.addMergeInput("second.mp4");
    controller.previewMergeAsync("out", "joined.mp4");
    CHECK(controller.mergeRunning());
    CHECK(controller.preparing());
    CHECK(!controller.merge().planned);
    CHECK(controller.merge().running);
    CHECK(controller.snapshot().log.empty());
    controller.moveMergeInput(0, 1);
    controller.clearMergeInputs();
    controller.startMerge();
    controller.setMergeDestination("other", "other.mp4");
    controller.previewMergeAsync("other", "other.mp4");
    controller.waitForMerge();
    CHECK(engine.planThread != std::this_thread::get_id());
    CHECK_EQ(1, engine.planCalls);
    CHECK_EQ(0, engine.runCalls);
    CHECK_EQ(std::string("first.mp4"), engine.lastInputs.front());
    CHECK_EQ(std::string("joined.mp4"), controller.merge().outputName);
    CHECK(!controller.mergeRunning());
    CHECK(!controller.preparing());
    CHECK(controller.merge().planned);
    CHECK_EQ(1u, controller.snapshot().log.size());
    CHECK(controller.snapshot().phase == SessionPhase::Empty);

    controller.previewMergeAsync("out", "joined.mp4");
    controller.requestMergeCancel();
    CHECK(controller.cancelling());
    controller.waitForMerge();
    CHECK(!controller.cancelling());
    CHECK(!controller.merge().planned);
    CHECK(!controller.merge().running);
    CHECK(controller.merge().planProblem.find("cancelled") != std::string::npos);
}

MONOSECT_TEST(running_merge_blocks_split_actions_and_input_mutations) {
    FakeMergeEngine engine;
    engine.waitForCancel = true;
    UiController controller(engine);
    controller.addMergeInput("first.mp4");
    controller.addMergeInput("second.mp4");
    controller.previewMergeAsync("out", "joined.mp4");
    controller.waitForMerge();
    controller.startMerge();
    CHECK(controller.mergeRunning());
    controller.start("out");
    CHECK(controller.snapshot().statusDetail.find("already running") != std::string::npos);
    CHECK_EQ(0, controller.addSource("source.mp4"));
    controller.clearMergeInputs();
    controller.moveMergeInput(0, 1);
    controller.setMergeDestination("elsewhere", "changed.mp4");
    controller.previewMergeAsync("elsewhere", "changed.mp4");
    CHECK_EQ(2u, controller.merge().inputs.size());
    CHECK_EQ(std::string("first.mp4"), controller.merge().inputs.front());
    CHECK_EQ(std::string("joined.mp4"), controller.merge().outputName);
    controller.requestMergeCancel();
    controller.waitForMerge();
    controller.poll();
    CHECK(controller.snapshot().phase != SessionPhase::Completed);
}

MONOSECT_TEST(a_merge_needs_two_files_and_says_so_rather_than_asking_the_engine) {
    FakeMergeEngine engine;
    UiController controller(engine);
    controller.showMerge();
    CHECK(controller.mergeVisible());

    controller.previewMergeAsync("C:/out", "joined.mp4");
    controller.waitForMerge();
    CHECK(!controller.merge().planned);
    CHECK(controller.merge().planProblem.find("at least two") != std::string::npos);
    CHECK_EQ(0, engine.planCalls);   // the controller refused before asking

    controller.addMergeInput("C:/media/a.mp4");
    controller.previewMergeAsync("C:/out", "joined.mp4");
    controller.waitForMerge();
    CHECK(!controller.merge().planned);
    CHECK(controller.merge().planProblem.find("at least two") != std::string::npos);
    CHECK_EQ(0, engine.planCalls);
}

MONOSECT_TEST(the_order_of_the_inputs_is_the_join_order_and_editing_it_makes_the_plan_stale) {
    FakeMergeEngine engine;
    UiController controller(engine);
    controller.showMerge();
    controller.addMergeInput("C:/media/a.mp4");
    controller.addMergeInput("C:/media/b.mp4");
    controller.addMergeInput("C:/media/c.mp4");
    controller.previewMergeAsync("C:/out", "joined.mp4");
    controller.waitForMerge();
    CHECK(controller.merge().planned);

    // "down" on the first input must not wrap it round to the end.  Computed in
    // signed arithmetic, because index + delta with an unsigned index and a
    // negative delta wraps and would silently reverse the list.
    controller.moveMergeInput(0, -1);
    CHECK_EQ(std::string("C:/media/a.mp4"), controller.merge().inputs.front());
    CHECK(controller.merge().planned);

    controller.moveMergeInput(0, 1);
    CHECK_EQ(std::string("C:/media/b.mp4"), controller.merge().inputs.front());
    CHECK(!controller.merge().planned);   // the plan described the old order

    controller.previewMergeAsync("C:/out", "joined.mp4");
    controller.waitForMerge();
    CHECK(controller.merge().planned);
    CHECK_EQ(std::size_t(3u), engine.lastInputs.size());
    CHECK_EQ(std::string("C:/media/b.mp4"), engine.lastInputs.front());
}

MONOSECT_TEST(a_merge_that_cannot_be_planned_shows_the_actual_reason) {
    // "These two files have different codecs" is the answer the user needs; a bare
    // "planning failed" is not, and the difference is the whole reason the plan
    // exists.
    FakeMergeEngine engine;
    engine.planFails = true;
    UiController controller(engine);
    controller.showMerge();
    controller.addMergeInput("C:/media/a.mkv");
    controller.addMergeInput("C:/media/b.mp4");
    controller.previewMergeAsync("C:/out", "joined.mkv");
    controller.waitForMerge();

    CHECK(!controller.merge().planned);
    CHECK(controller.merge().planProblem.find("hevc") != std::string::npos);
    CHECK(controller.merge().planProblem.find("h264") != std::string::npos);

    controller.removeMergeInput(0);
    CHECK(controller.merge().planProblem.empty());
}

MONOSECT_TEST(editing_merge_inputs_clears_the_previous_preview_and_output) {
    FakeMergeEngine engine;
    UiController controller(engine);
    controller.showMerge();
    controller.addMergeInput("first.mp4");
    controller.addMergeInput("second.mp4");
    const auto runMerge = [&] {
        controller.previewMergeAsync("out", "joined.mp4");
        controller.waitForMerge();
        controller.startMerge();
        controller.waitForMerge();
        CHECK(controller.merge().verified);
        CHECK(!controller.merge().warnings.empty());
    };

    runMerge();
    controller.moveMergeInput(0, 0);
    controller.addMergeInput("");
    controller.removeMergeInput(2);
    CHECK(controller.merge().verified);
    controller.moveMergeInput(0, 1);
    checkMergeInvalidated(controller.merge());

    runMerge();
    controller.addMergeInput("third.mp4");
    checkMergeInvalidated(controller.merge());

    runMerge();
    controller.removeMergeInput(1);
    checkMergeInvalidated(controller.merge());

    runMerge();
    controller.clearMergeInputs();
    checkMergeInvalidated(controller.merge());
    CHECK(controller.mergeVisible());
    CHECK_EQ(std::string("out"), controller.merge().outputDirectory);
    CHECK_EQ(std::string("joined.mp4"), controller.merge().outputName);
}

MONOSECT_TEST(changing_the_merge_destination_requires_a_fresh_preview) {
    FakeMergeEngine engine;
    UiController controller(engine);
    controller.addMergeInput("first.mp4");
    controller.addMergeInput("second.mp4");
    controller.previewMergeAsync("out", "");
    CHECK(!controller.mergeRunning());
    CHECK(controller.merge().planProblem.find("name") != std::string::npos);
    CHECK_EQ(0, engine.planCalls);

    controller.setMergeDestination("out", "joined.mp4");
    CHECK(controller.merge().planProblem.empty());
    controller.previewMergeAsync("out", "joined.mp4");
    controller.waitForMerge();
    CHECK(!controller.merge().warnings.empty());
    controller.setMergeDestination("other", "joined.mp4");
    CHECK_EQ(std::string("other"), controller.merge().outputDirectory);
    checkMergeInvalidated(controller.merge());
    controller.startMerge();
    CHECK_EQ(0, engine.runCalls);

    controller.previewMergeAsync("other", "joined.mp4");
    controller.waitForMerge();
    controller.startMerge();
    controller.waitForMerge();
    controller.setMergeDestination("other", "joined.mp4");
    CHECK(controller.merge().verified);
    CHECK_EQ(std::string("other/joined.mp4"), controller.merge().path);

    controller.setMergeDestination("other", "renamed.mp4");
    CHECK_EQ(std::string("renamed.mp4"), controller.merge().outputName);
    checkMergeInvalidated(controller.merge());
}

MONOSECT_TEST(merge_honors_full_verification_and_blocks_an_accidental_second_write) {
    FakeMergeEngine engine;
    UiController controller(engine);
    controller.addMergeInput("one.mp4");
    controller.addMergeInput("two.mp4");
    controller.previewMergeAsync("out", "joined.mp4");
    controller.waitForMerge();
    auto policy = controller.verificationPolicy();
    policy.decodeCheck = true;
    controller.setVerificationPolicy(policy);
    controller.startMerge();
    controller.waitForMerge();
    CHECK(engine.decodeRequested);
    CHECK(controller.merge().verified);
    controller.startMerge();
    controller.waitForMerge();
    CHECK_EQ(1, engine.runCalls);
    CHECK_EQ(std::string("out/joined.mp4"), controller.merge().path);
    policy.decodeCheck = false;
    controller.setVerificationPolicy(policy);
    controller.previewMergeAsync("out", "other.mp4");
    controller.waitForMerge();
    controller.startMerge();
    controller.waitForMerge();
    CHECK(!engine.decodeRequested);
    CHECK_EQ(2, engine.runCalls);
}

MONOSECT_TEST(a_merge_cannot_be_started_before_it_has_been_planned) {
    FakeMergeEngine engine;
    UiController controller(engine);
    controller.showMerge();
    controller.addMergeInput("C:/media/a.mp4");
    controller.addMergeInput("C:/media/b.mp4");

    controller.startMerge();
    CHECK_EQ(0, engine.runCalls);
    CHECK(controller.merge().message.find("Preview") != std::string::npos);
    CHECK(!controller.merge().succeeded);
}

MONOSECT_TEST(the_merge_panel_cannot_be_closed_while_a_merge_is_running) {
    // Closing the panel while a worker is writing would leave a file being made that
    // the user cannot see or account for.
    FakeMergeEngine engine;
    UiController controller(engine);
    controller.showMerge();
    controller.addMergeInput("C:/media/a.mp4");
    controller.addMergeInput("C:/media/b.mp4");
    controller.previewMergeAsync("C:/out", "joined.mp4");
    controller.waitForMerge();
    controller.startMerge();
    controller.waitForMerge();

    CHECK(controller.merge().succeeded);
    CHECK_EQ(1, engine.runCalls);
    CHECK_EQ(std::string("joined 2 file(s)"), controller.merge().message);
    CHECK(controller.merge().verified);
    controller.hideMerge();
    CHECK(!controller.mergeVisible());
}
