// MonoSect — the window's state machine (TODO 272 - TODO 299).
//
// The window is split in two on purpose:
//
//   * `UiController` (this file) owns every decision: what is queued, whether the
//     constraint is valid, when a plan is previewed, when a job starts, what the
//     status says, how a cancel or a pause is requested, what the results are.
//     It contains no ImGui, no GLFW and no Windows headers, so it is unit-tested
//     on the development machine (tests/core/UiControllerTests.cpp) against a
//     scripted engine.
//   * `src/ui/MainWindow.cpp` only draws what the controller exposes.  A drawing
//     bug can look wrong; it cannot report a job as verified when it was not.
//
// The engine is an interface so tests can run the whole flow without FFmpeg.  The
// application binds it to FFprobeService + SplitPlanner + JobRunner
// (`EngineUiEngine` below).
#pragma once

#include "core/Constraints.hpp"
#include "core/MediaModel.hpp"
#include "core/MergePlanner.hpp"
#include "core/SplitPlan.hpp"
#include "core/Verification.hpp"
#include "engine/JobRunner.hpp"
#include "engine/JobStore.hpp"
#include "engine/MergeRunner.hpp"
#include "monitor/HardwareCapabilities.hpp"
#include "monitor/SystemMonitor.hpp"
#include "ui/HelpContent.hpp"
#include "ui/UiModel.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace monosect::core {

/// A merge: two or more inputs joined into one file without re-encoding.
///
/// Kept apart from the split session rather than folded into it, because the two
/// answer different questions.  A split is constrained by a hard limit and is
/// verified part by part; a merge has no limit at all - the inputs either match or
/// they do not - and is verified as one output.  Sharing one state machine between
/// them produced a session where a merge could leave a stale split plan on screen.
struct MergeSession {
    bool active = false;
    std::vector<std::string> inputs;      // in the order they will be joined
    std::string outputDirectory;
    std::string outputName;
    bool planned = false;
    std::string planSummary;             // what the plan says, in a sentence
    std::string planProblem;             // why it cannot be planned, when it cannot
    bool running = false;
    bool succeeded = false;
    bool canceled = false;
    std::string headline;                // what the status line says
    std::string message;                 // the outcome, in full
    std::string path;                    // where the merged file is
    ByteCount fileSizeBytes = 0;
    Rational duration;
    bool durationKnown = false;
    bool verified = false;
    std::vector<std::string> findings;
    std::vector<std::string> warnings;
    std::string jobId;
};

/// What the window needs from the engine.  Implemented by `EngineUiEngine` in the
/// application and by a scripted fake in the tests.
class UiEngine {
public:
    virtual ~UiEngine();
    /// The engine owns the packet index. Only the refined model is needed for display.
    virtual Result<MediaModel> probe(const std::string& path, const CancelCheck& shouldCancel) = 0;
    /// Plan without writing. Called on the controller worker.
    virtual Result<SplitPlan> plan(const JobRequest& request, const JobEvents& events) = 0;
    /// Execute.  Runs on the worker thread the controller starts.
    virtual Result<JobOutcome> run(const JobRequest& request, const JobEvents& events) = 0;
    /// Merges.  `run` runs on a worker thread; these do too, so the window stays
    /// responsive.  A window with no merge panel never calls them.
    virtual Result<MergePlan> planMerge(const MergeJobRequest&, const JobEvents&) {
        return Error{ErrorCode::UnsupportedOperation, "This build cannot merge files.", {}, {}};
    }
    virtual Result<MergeOutcome> runMerge(const MergeJobRequest&, const JobEvents&) {
        return Error{ErrorCode::UnsupportedOperation, "This build cannot merge files.", {}, {}};
    }
    /// Version strings recorded in the job history.  May be empty.
    virtual std::string ffmpegVersion() { return {}; }
    virtual std::string ffprobeVersion() { return {}; }
};

/// Binds the interface to the real engine.
class EngineUiEngine final : public UiEngine {
public:
    EngineUiEngine(FFprobeService& prober, IProcessRunner& runner, std::string ffmpegPath);
    Result<MediaModel> probe(const std::string& path, const CancelCheck& shouldCancel) override;
    Result<SplitPlan> plan(const JobRequest& request, const JobEvents& events) override;
    Result<JobOutcome> run(const JobRequest& request, const JobEvents& events) override;
    Result<MergePlan> planMerge(const MergeJobRequest& request, const JobEvents& events) override;
    Result<MergeOutcome> runMerge(const MergeJobRequest& request, const JobEvents& events) override;
    std::string ffmpegVersion() override;
    std::string ffprobeVersion() override;

private:
    FFprobeService& prober_;
    IProcessRunner& runner_;
    std::string ffmpegPath_;
};

/// How the controller obtains the machine's hardware encoder capabilities.
///
/// This is an interface for the same reason the engine is: the controller is
/// unit-tested on a machine with no GPU, so a probe that actually launched FFmpeg
/// would make every resource-policy test depend on a video card.  The application
/// binds it to HardwareCapabilityProbe; the tests bind it to a scripted answer.
class HardwareCapabilitySource {
public:
    virtual ~HardwareCapabilitySource();
    /// Runs the probe.  Returns immediately; the answer is delivered by polling.
    /// Never throws and never blocks.
    virtual void startProbe() = 0;
    /// True while a probe is in flight.
    virtual bool probeRunning() const = 0;
    /// The most recent result.  `probed` is false until a probe has completed.
    [[nodiscard]] virtual HardwareCapabilities capabilities() const = 0;
};

/// One source in the queue.
struct QueueItem {
    int id = 0;
    std::string path;
    std::string displayName;
    std::string status;          // what the list shows under the name
    bool probed = false;
    ByteCount sizeBytes = 0;
    Rational duration;
    std::string summary;         // parameterSummary() of the first video stream
    int streamCount = 0;
    std::string problem;         // probe failure, if any
};

enum class SessionPhase {
    Empty,        // no source selected
    Probing,
    Ready,        // a source is probed and a constraint can be edited
    Planning,
    Planned,      // a preview is on screen and the job can start
    Running,
    Pausing,      // the user asked to pause; it takes effect at a part boundary
    Paused,
    Cancelling,
    Completed,
    Failed,
};

[[nodiscard]] const char* sessionPhaseName(SessionPhase phase) noexcept;

/// Everything the results panel shows.  Kept as one struct so the panel never
/// reads a field the controller has not filled in yet.
struct SessionSnapshot {
    SessionPhase phase = SessionPhase::Empty;
    std::string statusHeadline;
    std::string statusDetail;
    StatusTone tone = StatusTone::Neutral;
    JobState jobState = JobState::Idle;
    int partsDone = 0;
    int partsTotal = 0;
    double fraction = 0.0;
    ByteCount bytesWritten = 0;
    std::string stage;
    std::optional<SplitPlan> plan;
    std::string planSummary;
    std::vector<std::string> planNotes;
    void setPlan(SplitPlan value);
    std::vector<SegmentOutcome> parts;
    JobStatusLine verificationSummary;
    std::vector<std::string> log;
    std::vector<std::string> warnings;
    std::string jobId;
    bool verified = false;
    bool canceled = false;
    double elapsedSeconds = 0.0;
};

class UiController {
public:
    /// `hardware` may be null, in which case the controller reports "not probed"
    /// rather than "no hardware" - the two are different answers and a machine
    /// MonoSect has not asked yet is not a machine without a GPU.
    explicit UiController(UiEngine& engine, HardwareCapabilitySource* hardware = nullptr);

    /// Cancels and joins any pending work before releasing callbacks.
    ~UiController();

    // ---- the queue -------------------------------------------------------------------
    /// Returns the new queue id. Watched files keep any existing selection.
    int addSource(const std::string& path, bool selectNew = true);
    void removeSource(int id);
    void clearSources();
    [[nodiscard]] const std::vector<QueueItem>& queue() const noexcept { return queue_; }
    [[nodiscard]] int selectedId() const noexcept { return queue_.empty() ? 0 : queue_[selectedIndex_].id; }
    void select(int id);
    [[nodiscard]] const QueueItem* selected() const noexcept {
        return queue_.empty() ? nullptr : &queue_[selectedIndex_];
    }

    // ---- probing ---------------------------------------------------------------------
    /// Starts a background read. poll() publishes metadata or the probe error.
    void probeSelectedAsync();
    [[nodiscard]] const MediaModel* probedSource() const noexcept {
        return probed_ ? &*probed_ : nullptr;
    }

    // ---- the constraint --------------------------------------------------------------
    [[nodiscard]] UserConstraint& constraint() noexcept { return constraint_; }
    [[nodiscard]] const UserConstraint& constraint() const noexcept { return constraint_; }
    void setSizeLimitBytes(ByteCount bytes);
    void clearSizeLimit();
    void setDurationLimit(Rational seconds);
    void clearDurationLimit();
    void setPreservation(PreservationMode mode);
    void setNamingPattern(const std::string& pattern);
    [[nodiscard]] const NamingPolicy& naming() const noexcept { return naming_; }
    void setVerificationPolicy(const VerificationPolicy& policy) { verification_ = policy; }
    [[nodiscard]] const VerificationPolicy& verificationPolicy() const noexcept { return verification_; }
    /// Validates the constraint against the selected source.  Rechecked before
    /// every plan and every start, so an impossible request cannot be started.
    [[nodiscard]] ConstraintReport validate() const;
    /// True when the user changed the constraint after a plan was previewed: the
    /// preview is then stale and is labelled as such rather than reused.
    [[nodiscard]] bool previewIsStale() const noexcept;

    // ---- planning --------------------------------------------------------------------
    /// Plans and stores the preview.  Requires a probed source and a valid
    /// constraint; on refusal the reason is kept in the snapshot.
    void previewPlanAsync(const std::string& outputDirectory);
    void discardPreview();
    [[nodiscard]] const std::optional<SplitPlan>& preview() const noexcept { return snapshot_.plan; }

    // ---- running ---------------------------------------------------------------------
    /// Starts the job on a worker thread.  Refuses (and says why) when the source
    /// is not probed, the constraint is not valid, or a job is already running.
    void start(const std::string& outputDirectory);
    void requestCancel();
    void requestPause();
    void requestResume();
    [[nodiscard]] bool cancelling() const noexcept {
        return (jobRunning() || mergeRunning()) && cancelRequested_.load();
    }
    /// Applies the events the worker pushed.  Call once per frame; it never blocks.
    void poll();
    /// Keep input locked until the UI consumes the final result.
    [[nodiscard]] bool jobRunning() const noexcept {
        return operation_ == Operation::Probe || operation_ == Operation::SplitPreview || operation_ == Operation::Split;
    }
    [[nodiscard]] bool preparing() const noexcept {
        return operation_ == Operation::Probe || operation_ == Operation::SplitPreview ||
               operation_ == Operation::MergePreview;
    }
    /// Waits for the worker to finish.  Used when the window closes and by tests.
    void waitForJob();

    // ---- resources -------------------------------------------------------------------
    /// Samples the machine and returns the result.  Costs a real measurement, so it
    /// is called at 1 Hz, not once per frame.
    [[nodiscard]] const ResourceSample& sampleResources();
    /// The last sample, without taking a new one.
    ///
    /// This exists because the resources panel is drawn every frame and must not
    /// re-measure to do it.  Drawing and sampling were the same call, so every frame
    /// re-ran GetSystemTimes over a ~5 ms window and re-collected the PDH counters
    /// over the same window: the CPU figure flickered between 0 and 100 because it
    /// was a rate over five milliseconds rather than over a second, and the disk
    /// figure swung by hundreds of MiB/s for the same reason.  Reading the cached
    /// sample is what makes the number on screen and the line in the graph agree.
    [[nodiscard]] const ResourceSample& resourceSnapshot() const noexcept { return lastSample_; }
    [[nodiscard]] const std::string& resourceAvailabilityNote() const noexcept {
        return monitor_.availabilityNote();
    }

    /// The display adapters on this machine, e.g. "Intel(R) UHD Graphics".
    ///
    /// The name is available whatever the vendor, which is the point: the panel used
    /// to be able to say only that there was "no GPU", on a machine with an Intel
    /// integrated GPU plainly doing the compositing.
    [[nodiscard]] std::string gpuAdapterDescription() const { return monitor_.gpuDescription(); }
    [[nodiscard]] ResourcePolicyInput resourceInput() const;

    // ---- hardware encoder capability ------------------------------------------------
    /// True until a hardware probe has run.  The resources panel says "not probed
    /// yet" rather than "no hardware encoder", because those are different claims
    /// and only the second one is supported by evidence.
    [[nodiscard]] bool hardwareProbed() const;
    [[nodiscard]] bool hardwareProbeRunning() const;
    /// One paragraph for the resources panel, saying what was checked.
    [[nodiscard]] std::string hardwareSummary() const;
    /// The encoders as the machine answered, for the panel's detail listing.
    [[nodiscard]] std::vector<EncoderProbe> hardwareEncoders() const;

    // ---- merging ---------------------------------------------------------------------
    /// Opens the merge panel and puts it in front of the split panel.  The two are
    /// separate sessions on purpose: a merge has no size or duration limit to edit,
    /// so sharing the constraint panel would show controls that cannot mean anything.
    void showMerge();
    [[nodiscard]] bool queueVerifiedPartsForMerge();
    void hideMerge();
    [[nodiscard]] bool mergeVisible() const noexcept { return merge_.active; }
    [[nodiscard]] const MergeSession& merge() const noexcept { return merge_; }

    /// Adds a file to the merge, at the end.  Probes nothing: the merge plan needs
    /// every input's codec parameters, and it reads them itself, so a file that
    /// cannot be read is reported by the plan rather than here.
    void addMergeInput(const std::string& path);
    void removeMergeInput(std::size_t index);
    void clearMergeInputs();
    /// Moves an input up or down.  The order is the join order and is not cosmetic:
    /// a concatenation plays in the order given.
    void moveMergeInput(std::size_t index, int delta);
    /// Changing either field invalidates the preview and any result for the old destination.
    void setMergeDestination(const std::string& outputDirectory, const std::string& outputName);
    /// Plans the merge without writing.  Refuses (and says why) with fewer than two
    /// inputs, or while a split job is running.
    void previewMergeAsync(const std::string& outputDirectory, const std::string& outputName);
    /// Runs the merge on a worker thread.  Refuses (and says why) when there is no
    /// valid plan, or a job of either kind is already running.
    void startMerge();
    void requestMergeCancel();
    [[nodiscard]] bool mergeRunning() const noexcept {
        return operation_ == Operation::MergePreview || operation_ == Operation::Merge;
    }
    /// Waits for a running merge to finish and joins its worker.  Used on shutdown
    /// and by the tests.
    void waitForMerge();

    // ---- job history -----------------------------------------------------------------
    void setDatabasePath(const std::string& path);
    /// Load history on demand. Opening the window performs no job store I/O.
    void refreshHistory();
    [[nodiscard]] const std::vector<JobRecord>& history() const noexcept { return history_; }
    [[nodiscard]] const std::string& historyProblem() const noexcept { return historyProblem_; }

    // ---- help ------------------------------------------------------------------------
    void showHelp(HelpTopicId id);
    /// Select within the current search without invalidating helpResults().
    void selectHelpTopic(HelpTopicId id);
    void closeHelp();
    [[nodiscard]] bool helpVisible() const noexcept { return helpVisible_; }
    [[nodiscard]] const HelpTopic* helpTopic() const noexcept { return helpTopic_; }
    void setHelpQuery(const std::string& query);
    [[nodiscard]] const std::string& helpQuery() const noexcept { return helpQuery_; }
    [[nodiscard]] const std::vector<const HelpTopic*>& helpResults() const noexcept { return helpResults_; }

    // ---- settings --------------------------------------------------------------------
    /// The planner settings the UI exposes (calibration renders etc.).
    [[nodiscard]] PlannerSettings& plannerSettings() noexcept { return plannerSettings_; }
    [[nodiscard]] const std::string& outputDirectory() const noexcept { return outputDirectory_; }
    void setOutputDirectory(const std::string& directory);
    [[nodiscard]] int ffmpegThreads() const noexcept { return ffmpegThreads_; }
    void setFfmpegThreads(int threads) { ffmpegThreads_ = threads; }
    [[nodiscard]] bool lowPriority() const noexcept { return lowPriority_; }
    void setLowPriority(bool value) { lowPriority_ = value; }
    /// The user's own choice about GPU use.  Kept apart from the probe's answer
    /// because "the card can encode" and "the user wants it to" are separate
    /// decisions, and the resource policy needs both.
    [[nodiscard]] bool gpuEnabled() const noexcept { return userEnabledGpu_; }
    void setGpuEnabled(bool value) { userEnabledGpu_ = value; }
    [[nodiscard]] bool hardwareDecodingEnabled() const noexcept { return userEnabledHardwareDecoding_; }
    void setHardwareDecodingEnabled(bool value) { userEnabledHardwareDecoding_ = value; }
    /// True when the current selection would need a re-encoded boundary, and so is
    /// the only case where a GPU encoder could matter at all.
    [[nodiscard]] bool jobWillEncode() const noexcept;

    // ---- what the panels read --------------------------------------------------------
    [[nodiscard]] const SessionSnapshot& snapshot() const noexcept { return snapshot_; }
    [[nodiscard]] std::size_t logGeneration() const noexcept { return logGeneration_; }
    /// The whole status line as the header shows it.
    [[nodiscard]] JobStatusLine statusLine() const;
    [[nodiscard]] ProgressView progressView() const;
    /// Verification summary of the last job, or the reason there is none.
    [[nodiscard]] const JobStatusLine& verificationLine() const;

private:
    enum class Operation { Idle, Probe, SplitPreview, Split, MergePreview, Merge };
    struct PreparedPlan {
        explicit PreparedPlan(SplitPlan plan);
        SessionSnapshot view;
        bool willEncode = false;
    };
    struct ProgressUpdate {
        int done;
        int total;
        std::string stage;
    };
    struct SplitResult {
        JobOutcome outcome;
        int plannedParts;
    };
    // Each frame needs only the newest state, plan and progress, plus a bounded
    // log and the single completion. The worker never modifies the displayed data.
    struct PendingEvents {
        std::vector<std::string> log;
        bool logTrimmed = false;
        std::optional<std::pair<JobState, std::string>> state;
        std::unique_ptr<PreparedPlan> plan;
        std::optional<ProgressUpdate> progress;
        std::function<void()> finish;
    };
    struct Validation {
        UserConstraint constraint;
        std::string pattern;
        int partCount;
        ConstraintReport report;
    };
    void finishMergePreview(Result<MergePlan> plan);
    void invalidateMergePreview();
    void clearMergeResult();
    void finishPreview(Result<PreparedPlan> planned);
    void applyPlan(PreparedPlan&& prepared);
    void updateProgress(int done, int total);
    [[nodiscard]] ConstraintReport validateRequest(int partCount) const;
    void setSelection(std::size_t index);
    void resetSplit();
    void finishProbe(Result<MediaModel> result);
    template<class Work, class T>
    void launch(Operation operation, Work work, void (UiController::*finish)(Result<T>));
    void applyState(JobState state, const std::string& message);
    void finishSplit(Result<SplitResult> result);
    void finishMerge(Result<MergeOutcome> result);
    void pushLog(std::string line);
    void updatePreviewStatus();
    [[nodiscard]] JobRequest makeRequest() const;
    [[nodiscard]] MergeJobRequest makeMergeRequest() const;
    [[nodiscard]] JobEvents makeEvents();

    UiEngine& engine_;
    HardwareCapabilitySource* hardware_ = nullptr;
    bool userEnabledGpu_ = true;
    bool userEnabledHardwareDecoding_ = true;
    std::vector<QueueItem> queue_;
    int nextId_ = 1;
    std::size_t selectedIndex_ = 0;
    std::optional<MediaModel> probed_;
    UserConstraint constraint_;
    NamingPolicy naming_;
    VerificationPolicy verification_;
    PlannerSettings plannerSettings_;
    PlannerSettings previewSettings_;
    mutable std::optional<Validation> validation_;
    bool planWillEncode_ = false;
    std::string outputDirectory_;
    int ffmpegThreads_ = 0;
    bool lowPriority_ = false;
    std::string previewPattern_;
    SessionSnapshot snapshot_;
    std::size_t logGeneration_ = 0;
    SystemMonitor monitor_;
    double jobStartSeconds_ = 0.0;

    std::mutex eventMutex_;
    PendingEvents pending_;
    std::atomic<bool> cancelRequested_{false};
    std::atomic<bool> pauseRequested_{false};
    Operation operation_ = Operation::Idle;
    std::thread worker_;
    MergeSession merge_;

    ResourceSample lastSample_;
    std::string databasePath_;
    std::vector<JobRecord> history_;
    std::string historyProblem_;

    bool helpVisible_ = false;
    const HelpTopic* helpTopic_ = nullptr;
    std::string helpQuery_;
    std::vector<const HelpTopic*> helpResults_;
};

} // namespace monosect::core
