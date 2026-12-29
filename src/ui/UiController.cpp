#include "ui/UiController.hpp"

#include "core/Bytes.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <system_error>

namespace monosect::core {

UiEngine::~UiEngine() = default;

HardwareCapabilitySource::~HardwareCapabilitySource() = default;

EngineUiEngine::EngineUiEngine(FFprobeService& prober, IProcessRunner& runner, std::string ffmpegPath)
    : prober_(prober), runner_(runner), ffmpegPath_(std::move(ffmpegPath)) {}

Result<MediaModel> EngineUiEngine::probe(const std::string& path, const CancelCheck& shouldCancel) {
    auto snapshot = prober_.probeAll(path, shouldCancel);
    // Planning always rescans the source. Keep only the refined metadata between reads.
    prober_.clearCache();
    if (!snapshot.has_value()) {
        return snapshot.error();
    }
    return std::move(snapshot.value().container);
}

Result<SplitPlan> EngineUiEngine::plan(const JobRequest& request, const JobEvents& events) {
    JobRunner runner(prober_, runner_, ffmpegPath_);
    return runner.planOnly(request, events);
}

Result<JobOutcome> EngineUiEngine::run(const JobRequest& request, const JobEvents& events) {
    JobRunner runner(prober_, runner_, ffmpegPath_);
    return runner.run(request, events);
}

Result<MergePlan> EngineUiEngine::planMerge(const MergeJobRequest& request, const JobEvents& events) {
    // The runner is constructed per call rather than held: it owns no state that
    // outlives a job, and the split path already does the same, so there is one
    // answer to "what does a job need" rather than two.
    MergeRunner runner(prober_, runner_, ffmpegPath_);
    return runner.planOnly(request, events);
}

Result<MergeOutcome> EngineUiEngine::runMerge(const MergeJobRequest& request, const JobEvents& events) {
    MergeRunner runner(prober_, runner_, ffmpegPath_);
    return runner.run(request, events);
}

std::string EngineUiEngine::ffmpegVersion() {
    // Recorded in the job history.  A missing version is empty, never invented.
    return {};
}

std::string EngineUiEngine::ffprobeVersion() {
    auto version = prober_.version();
    return version.has_value() ? version.value() : std::string{};
}

const char* sessionPhaseName(SessionPhase phase) noexcept {
    switch (phase) {
        case SessionPhase::Empty: return "no source";
        case SessionPhase::Probing: return "reading the source";
        case SessionPhase::Ready: return "ready to plan";
        case SessionPhase::Planning: return "planning";
        case SessionPhase::Planned: return "plan ready";
        case SessionPhase::Running: return "running";
        case SessionPhase::Pausing: return "pausing";
        case SessionPhase::Paused: return "paused";
        case SessionPhase::Cancelling: return "cancelling";
        case SessionPhase::Completed: return "finished";
        case SessionPhase::Failed: return "failed";
    }
    return "unknown";
}

namespace {

std::string sourceHeadline(const QueueItem& item) {
    std::string text = formatBytesShort(item.sizeBytes);
    if (item.duration.isPositive()) {
        text.append(", ").append(formatDuration(item.duration));
    }
    text.append(", ").append(std::to_string(item.streamCount)).append(item.streamCount == 1 ? " stream" : " streams");
    if (!item.summary.empty()) {
        text.append(" - ").append(item.summary);
    }
    return text;
}

double steadyNow() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool sameConstraint(const UserConstraint& a, const UserConstraint& b) noexcept {
    return a.preservation == b.preservation && a.maxParts == b.maxParts &&
           a.size.has_value() == b.size.has_value() &&
           (!a.size || (a.size->maxBytes == b.size->maxBytes && a.size->minBytes == b.size->minBytes)) &&
           a.duration.has_value() == b.duration.has_value() &&
           (!a.duration || a.duration->maxSeconds == b.duration->maxSeconds) &&
           a.splitAtSeconds == b.splitAtSeconds && a.targetPartSeconds == b.targetPartSeconds &&
           a.requiredStreamIndexes == b.requiredStreamIndexes;
}

std::string validationErrors(const ConstraintReport& report) {
    std::string text;
    for (const auto& issue : report.issues) {
        if (issue.severity != ConstraintIssue::Severity::Error) { continue; }
        if (!text.empty()) { text.append(" "); }
        text.append(issue.message);
        if (!issue.remedy.empty()) { text.append(" ").append(issue.remedy); }
    }
    return text.empty() ? "The request is not valid." : text;
}

// The on-screen log is bounded even if a slow frame or a modal dialog delays poll().
bool trimLog(std::vector<std::string>& log) {
    constexpr std::size_t kMaxLogLines = 2000;
    if (log.size() <= kMaxLogLines) { return false; }
    log.erase(log.begin(), log.begin() + 500);
    return true;
}

} // namespace

UiController::UiController(UiEngine& engine, HardwareCapabilitySource* hardware)
    : engine_(engine), hardware_(hardware) {}

// The completion is published last and consumed after the worker's other updates.
template<class Work, class T>
void UiController::launch(Operation operation, Work work, void (UiController::*finish)(Result<T>)) {
    operation_ = operation;
    cancelRequested_ = false;
    pauseRequested_ = false;
    try {
        worker_ = std::thread([this, work = std::move(work), events = makeEvents(), finish]() mutable {
            auto run = [&]() -> Result<T> {
                try {
                    return work(events);
                } catch (const std::exception& error) {
                    return Error{ErrorCode::Internal, "Media processing failed.", error.what()};
                } catch (...) {
                    return Error{ErrorCode::Internal, "The media engine stopped unexpectedly."};
                }
            };
            auto complete = [this, finish, result = run()]() mutable {
                if (worker_.joinable()) { worker_.join(); }
                operation_ = Operation::Idle;
                (this->*finish)(std::move(result));
            };
            std::lock_guard lock(eventMutex_);
            pending_.finish = std::move(complete);
        });
    } catch (const std::system_error& error) {
        operation_ = Operation::Idle;
        (this->*finish)(Error{ErrorCode::Internal, "Could not start the worker.", error.what()});
    }
}

// -------------------------------------------------------------------------------------
// Queue

int UiController::addSource(const std::string& path, bool selectNew) {
    if (jobRunning() || mergeRunning()) { return 0; }
    QueueItem item;
    item.id = nextId_++;
    item.path = path;
    // Queuing a file must not touch a potentially slow network drive.
    const auto slash = path.find_last_of("/\\");
    item.displayName = slash == std::string::npos ? path : path.substr(slash + 1);
    if (item.displayName.empty()) { item.displayName = path; }
    item.status = "not read yet";
    queue_.push_back(std::move(item));
    if (selectNew || queue_.size() == 1) { setSelection(queue_.size() - 1); }
    return queue_.back().id;
}

void UiController::removeSource(int id) {
    if (jobRunning() || mergeRunning()) { return; }
    // IDs are assigned on append. Even after removals they remain in ascending order.
    const auto found = std::ranges::lower_bound(queue_, id, {}, &QueueItem::id);
    if (found == queue_.end() || found->id != id) { return; }
    const auto removed = static_cast<std::size_t>(found - queue_.begin());
    queue_.erase(found);
    if (removed == selectedIndex_) { setSelection(0); }
    else if (removed < selectedIndex_) { --selectedIndex_; }
}

void UiController::clearSources() {
    if (jobRunning() || mergeRunning()) { return; }
    queue_.clear();
    setSelection(0);
}

void UiController::select(int id) {
    if (jobRunning() || mergeRunning() || id == selectedId()) { return; }
    const auto found = std::ranges::lower_bound(queue_, id, {}, &QueueItem::id);
    if (found != queue_.end() && found->id == id) {
        setSelection(static_cast<std::size_t>(found - queue_.begin()));
    }
}

void UiController::setSelection(std::size_t index) {
    selectedIndex_ = index;
    ++logGeneration_;
    validation_.reset();
    probed_.reset();
    snapshot_ = {};
    if (queue_.empty()) { return; }
    auto& item = queue_[index];
    item.probed = false;
    item.status = "not read yet";
    item.problem.clear();
    item.summary.clear();
    item.sizeBytes = 0;
    item.duration = {};
    item.streamCount = 0;
    snapshot_.statusHeadline = "Not read yet - press Read";
}

// -------------------------------------------------------------------------------------
// Probing

void UiController::resetSplit() {
    auto log = std::move(snapshot_.log);
    snapshot_ = {};
    snapshot_.log = std::move(log);
}

void UiController::probeSelectedAsync() {
    if (jobRunning() || mergeRunning()) { return; }
    auto log = std::move(snapshot_.log);
    setSelection(selectedIndex_);
    snapshot_.log = std::move(log);
    if (queue_.empty()) {
        snapshot_.statusHeadline = "Add a source first";
        snapshot_.tone = StatusTone::Warning;
        return;
    }
    auto& item = queue_[selectedIndex_];
    item.status = "reading";
    snapshot_.phase = SessionPhase::Probing;
    snapshot_.statusHeadline = "Reading " + item.displayName;
    snapshot_.statusDetail = "Probing the container and indexing every packet.";
    snapshot_.tone = StatusTone::Working;
    pushLog("probing " + item.path);
    launch(Operation::Probe, [this, path = item.path](const JobEvents& events) {
        return engine_.probe(path, events.shouldCancel);
    }, &UiController::finishProbe);
}

void UiController::finishProbe(Result<MediaModel> probed) {
    auto& mutableItem = queue_[selectedIndex_];
    if (cancelRequested_) {
        mutableItem.status = "not read yet";
        snapshot_.phase = SessionPhase::Empty;
        snapshot_.tone = StatusTone::Warning;
        snapshot_.statusHeadline = "Read cancelled";
        snapshot_.statusDetail = "Press Read to try again.";
        return;
    }
    if (!probed) {
        mutableItem.problem = probed.error().toString();
        mutableItem.status = "read failed";
        snapshot_.phase = SessionPhase::Failed;
        snapshot_.tone = StatusTone::Bad;
        snapshot_.statusHeadline = "The source could not be read";
        snapshot_.statusDetail = probed.error().message;
        if (!probed.error().detail.empty()) {
            snapshot_.statusDetail.append(" ").append(probed.error().detail);
        }
        pushLog("probe failed: " + mutableItem.problem);
        return;
    }
    probed_ = std::move(probed.value());
    validation_.reset(); // The window may have validated while the probe was in flight.
    mutableItem.probed = true;
    mutableItem.problem.clear();
    mutableItem.sizeBytes = probed_->fileSize;
    const DurationTruth truth = probed_->durationTruth();
    mutableItem.duration = truth.seconds.value_or(Rational{0, 1});
    mutableItem.streamCount = static_cast<int>(probed_->streams.size());
    const auto* video = probed_->videoStream();
    mutableItem.summary = video ? video->parameterSummary() : "no video stream";
    mutableItem.status = "read";
    snapshot_.phase = SessionPhase::Ready;
    snapshot_.statusHeadline = "Source ready";
    snapshot_.statusDetail = sourceHeadline(mutableItem);
    snapshot_.tone = StatusTone::Neutral;
    pushLog("probe: " + snapshot_.statusDetail);
}

// -------------------------------------------------------------------------------------
// Constraint

bool UiController::previewIsStale() const noexcept {
    // The window reapplies every setting at once, including unchanged limits.
    // Compare with the request that produced the preview so edits can be undone.
    if (snapshot_.phase != SessionPhase::Planned || !snapshot_.plan) { return false; }
    return snapshot_.plan->outputDirectory != outputDirectory_ || previewPattern_ != naming_.pattern ||
           previewSettings_.minimumPartDuration != plannerSettings_.minimumPartDuration ||
           previewSettings_.minimumPartBytes != plannerSettings_.minimumPartBytes ||
           previewSettings_.maximumParts != plannerSettings_.maximumParts ||
           previewSettings_.subtractFrameDurationFromDurationLimit !=
               plannerSettings_.subtractFrameDurationFromDurationLimit ||
           !sameConstraint(snapshot_.plan->constraint, constraint_);
}

void UiController::setSizeLimitBytes(ByteCount bytes) {
    constraint_.size = SizeLimit{bytes, std::nullopt};
}

void UiController::clearSizeLimit() {
    constraint_.size.reset();
}

void UiController::setDurationLimit(Rational seconds) {
    constraint_.duration = DurationLimit{seconds};
}

void UiController::clearDurationLimit() {
    constraint_.duration.reset();
}

void UiController::setPreservation(PreservationMode mode) {
    constraint_.preservation = mode;
}

void UiController::setNamingPattern(const std::string& pattern) {
    naming_.pattern = pattern;
}

void UiController::setOutputDirectory(const std::string& directory) {
    outputDirectory_ = directory;
}

ConstraintReport UiController::validate() const {
    // The source is immutable between probes. Compare the actual constraints
    // because callers may retain and edit a reference returned by constraint().
    const int partCount = snapshot_.plan ? static_cast<int>(snapshot_.plan->segments.size()) : 1;
    if (!validation_ || validation_->partCount != partCount || validation_->pattern != naming_.pattern ||
        !sameConstraint(validation_->constraint, constraint_)) {
        validation_ = Validation{constraint_, naming_.pattern, partCount, validateRequest(partCount)};
    }
    return validation_->report;
}

ConstraintReport UiController::validateRequest(int partCount) const {
    ConstraintReport report;
    if (probed_.has_value()) {
        report = validateConstraint(constraint_, *probed_);
    } else {
        report.valid = false;
        ConstraintIssue issue;
        issue.severity = ConstraintIssue::Severity::Error;
        issue.message = "No source has been read yet.";
        issue.remedy = "Add a source and press Read.";
        report.issues.push_back(issue);
    }
    // The naming pattern is checked here too, because an invalid pattern would
    // otherwise fail after the first part had already been written.
    NamingContext context;
    if (const QueueItem* item = selected(); item != nullptr) {
        context.sourceStem = std::filesystem::path(item->path).stem().string();
    }
    context.extension = "mkv";
    context.index = 1;
    context.total = partCount;
    context.startSeconds = Rational{0, 1};
    context.endSeconds = Rational{1, 1};
    context.duration = Rational{1, 1};
    auto name = renderOutputName(naming_, context);
    if (!name.has_value()) {
        ConstraintIssue issue;
        issue.severity = ConstraintIssue::Severity::Error;
        issue.message = "The output name pattern is invalid: " + name.error().message;
        issue.remedy = "Use the placeholders {name} {index} {total} {ext}, or reset the pattern.";
        report.issues.push_back(issue);
        report.valid = false;
    }
    for (const ConstraintIssue& issue : report.issues) {
        if (issue.severity == ConstraintIssue::Severity::Error) {
            report.valid = false;
        }
    }
    return report;
}

// -------------------------------------------------------------------------------------
// Planning

JobRequest UiController::makeRequest() const {
    JobRequest request;
    if (const QueueItem* item = selected(); item != nullptr) {
        request.sourcePath = item->path;
    }
    request.outputDirectory = outputDirectory_;
    request.constraint = constraint_;
    request.naming = naming_;
    request.verification = verification_;
    request.plannerSettings = plannerSettings_;
    request.ffmpegThreads = ffmpegThreads_;
    request.lowPriority = lowPriority_;
    request.databasePath = databasePath_;
    request.recordHistory = true;
    request.jobTag = "ui";
    return request;
}

void UiController::previewPlanAsync(const std::string& outputDirectory) {
    if (jobRunning() || mergeRunning()) { return; }
    outputDirectory_ = outputDirectory;
    resetSplit();
    const ConstraintReport report = validate();
    if (!report.valid) {
        snapshot_.phase = SessionPhase::Failed;
        snapshot_.tone = StatusTone::Bad;
        snapshot_.statusHeadline = "This request cannot be planned";
        snapshot_.statusDetail = validationErrors(report);
        return;
    }
    snapshot_.phase = SessionPhase::Planning;
    snapshot_.statusHeadline = "Planning";
    snapshot_.statusDetail = "Finding boundaries that respect the limits.";
    snapshot_.tone = StatusTone::Working;

    previewPattern_ = naming_.pattern;
    previewSettings_ = plannerSettings_;
    launch(Operation::SplitPreview, [this, request = makeRequest()](const JobEvents& events) -> Result<PreparedPlan> {
        auto result = engine_.plan(request, events);
        if (!result) { return result.error(); }
        return PreparedPlan(std::move(result.value()));
    }, &UiController::finishPreview);
}

void SessionSnapshot::setPlan(SplitPlan value) {
    plan = std::move(value);
    partsTotal = static_cast<int>(plan->segments.size());
    planSummary = UiModel::planSummary(*plan);
    planNotes = UiModel::planCaveats(*plan);
}

// Formatting boundaries and scanning a long plan belong on the worker.
UiController::PreparedPlan::PreparedPlan(SplitPlan plan) {
    willEncode = plan.planned && std::ranges::any_of(plan.segments, [](const SegmentPlan& segment) {
        return !segment.reencodedStreamIndexes.empty();
    });
    view.setPlan(std::move(plan));
}

void UiController::applyPlan(PreparedPlan&& prepared) {
    planWillEncode_ = prepared.willEncode;
    snapshot_.plan = std::move(prepared.view.plan);
    snapshot_.planSummary = std::move(prepared.view.planSummary);
    snapshot_.planNotes = std::move(prepared.view.planNotes);
    updateProgress(snapshot_.partsDone, prepared.view.partsTotal);
}

void UiController::updateProgress(int done, int total) {
    snapshot_.partsTotal = std::max(0, total);
    snapshot_.partsDone = std::clamp(done, 0, snapshot_.partsTotal);
    snapshot_.fraction = snapshot_.partsTotal > 0
        ? static_cast<double>(snapshot_.partsDone) / snapshot_.partsTotal : 0.0;
}

void UiController::finishPreview(Result<PreparedPlan> planned) {
    if (cancelRequested_) {
        snapshot_.phase = SessionPhase::Ready;
        snapshot_.tone = StatusTone::Warning;
        snapshot_.statusHeadline = "Preview cancelled";
        snapshot_.statusDetail = "No files were written.";
        return;
    }
    if (!planned.has_value()) {
        snapshot_.phase = SessionPhase::Failed;
        snapshot_.tone = StatusTone::Bad;
        snapshot_.statusHeadline = "The plan was refused";
        snapshot_.statusDetail = planned.error().toString();
        pushLog("planning failed: " + snapshot_.statusDetail);
        return;
    }
    applyPlan(std::move(planned.value()));
    if (!snapshot_.plan->planned) {
        snapshot_.phase = SessionPhase::Failed;
        snapshot_.tone = StatusTone::Bad;
        snapshot_.statusHeadline = "The plan is not usable";
        snapshot_.statusDetail = snapshot_.plan->failureExplanation;
        return;
    }
    snapshot_.phase = SessionPhase::Planned;
    snapshot_.jobState = JobState::Planned;
    updatePreviewStatus();
}

void UiController::updatePreviewStatus() {
    if (previewIsStale()) {
        snapshot_.tone = StatusTone::Warning;
        snapshot_.statusHeadline = "The plan is out of date";
        snapshot_.statusDetail = "The split settings changed. Preview again to see the updated plan.";
        return;
    }
    snapshot_.tone = StatusTone::Neutral;
    snapshot_.statusHeadline = std::to_string(snapshot_.partsTotal) + (snapshot_.partsTotal == 1 ? " part planned" : " parts planned");
    snapshot_.statusDetail = snapshot_.planSummary;
}

void UiController::discardPreview() {
    if (snapshot_.phase != SessionPhase::Planned) { return; }
    resetSplit();
    snapshot_.phase = SessionPhase::Ready;
    snapshot_.statusHeadline = "Preview discarded";
}

// -------------------------------------------------------------------------------------
// Running

JobEvents UiController::makeEvents() {
    JobEvents events;
    events.onLog = [this](const std::string& line) {
        std::lock_guard lock(eventMutex_);
        pending_.log.push_back(line);
        if (trimLog(pending_.log)) { pending_.logTrimmed = true; }
    };
    events.shouldCancel = [this] { return cancelRequested_.load(); };
    if (operation_ != Operation::Split) { return events; }

    events.shouldPause = [this] { return pauseRequested_.load(); };
    events.onState = [this](JobState state, const std::string& message) {
        // The final status and verification details must appear together.
        if (state == JobState::Completed || state == JobState::Cancelled || state == JobState::Failed) { return; }
        std::lock_guard lock(eventMutex_);
        pending_.state.emplace(state, message);
        if (pending_.progress) { pending_.progress->stage.clear(); }
    };
    events.onPlanReady = [this](const SplitPlan& plan) {
        auto prepared = std::make_unique<PreparedPlan>(plan);
        // Copy and release superseded plans outside the lock taken by poll().
        std::lock_guard lock(eventMutex_);
        pending_.plan.swap(prepared);
        if (pending_.progress) { pending_.progress->total = pending_.plan->view.partsTotal; }
    };
    events.onProgress = [this](int index, int total, double, const std::string& stage) {
        std::lock_guard lock(eventMutex_);
        pending_.progress = ProgressUpdate{index, total, stage};
    };
    return events;
}

void UiController::start(const std::string& outputDirectory) {
    if (jobRunning()) { return; }
    if (mergeRunning()) {
        snapshot_.statusDetail = "Another job is already running.";
        return;
    }
    poll();
    outputDirectory_ = outputDirectory;
    // A rejected request must not inherit verified parts from an earlier run.
    resetSplit();
    if (outputDirectory_.empty()) {
        snapshot_.phase = SessionPhase::Failed;
        snapshot_.tone = StatusTone::Warning;
        snapshot_.statusHeadline = "No output folder";
        snapshot_.statusDetail = "Choose the folder the parts are written to.";
        return;
    }
    const ConstraintReport report = validate();
    if (!report.valid) {
        snapshot_.phase = SessionPhase::Failed;
        snapshot_.tone = StatusTone::Bad;
        snapshot_.statusHeadline = "This request cannot be started";
        snapshot_.statusDetail = validationErrors(report);
        return;
    }

    snapshot_.phase = SessionPhase::Running;
    snapshot_.tone = StatusTone::Working;
    snapshot_.statusHeadline = "Starting";
    snapshot_.statusDetail = UiModel::constraintHeadline(constraint_);
    jobStartSeconds_ = steadyNow();

    launch(Operation::Split, [this, request = makeRequest()](const JobEvents& events) mutable -> Result<SplitResult> {
        request.ffmpegVersion = engine_.ffmpegVersion();
        request.ffprobeVersion = engine_.ffprobeVersion();
        auto result = engine_.run(request, events);
        if (!result) { return result.error(); }
        // Retain the final count even if no progress callback ran. Release the
        // engine's duplicate plan and log on this thread before publishing.
        auto& outcome = result.value();
        const int planned = static_cast<int>(outcome.plan.partCount());
        outcome.plan = {};
        outcome.log.clear();
        outcome.publishedFiles.clear();
        return SplitResult{std::move(outcome), planned};
    }, &UiController::finishSplit);
}

void UiController::finishSplit(Result<SplitResult> result) {
    snapshot_.stage.clear();
    if (!result) {
        applyState(JobState::Failed, result.error().toString());
        return;
    }
    auto& outcome = result.value().outcome;
    snapshot_.parts = std::move(outcome.parts);
    snapshot_.jobId = std::move(outcome.jobId);
    snapshot_.warnings = std::move(outcome.warnings);
    snapshot_.canceled = outcome.canceled;
    // The results panel redraws while idle. Summarize the parts once, keeping
    // the first finding for the summary and all findings on the parts.
    VerificationResult verification;
    std::size_t verified = 0;
    int published = 0;
    for (const auto& part : snapshot_.parts) {
        if (part.committed) {
            ++published;
            snapshot_.bytesWritten += part.fileSizeBytes;
            if (part.verified) { ++verified; }
        }
        if (verification.findings.empty() && !part.findings.empty()) {
            verification.findings.push_back({FindingSeverity::Error, {}, part.findings.front(), {}});
        }
    }
    const int planned = result.value().plannedParts > 0 ? result.value().plannedParts : snapshot_.partsTotal;
    updateProgress(published, std::max(planned, static_cast<int>(snapshot_.parts.size())));
    applyState(outcome.finalState, outcome.message);
    if (snapshot_.parts.empty()) { return; }
    const auto total = static_cast<std::size_t>(snapshot_.partsTotal);
    snapshot_.verified = outcome.finalState == JobState::Completed && outcome.succeeded &&
                         !snapshot_.canceled && verified == total;
    verification.passed = snapshot_.verified;
    verification.summary = std::to_string(verified) + " of " + std::to_string(total) +
                           (total == 1 ? " part verified" : " parts verified");
    snapshot_.verificationSummary = UiModel::verificationLine(verification);
}

void UiController::requestCancel() {
    if (!jobRunning()) {
        return;
    }
    cancelRequested_ = true;
    pauseRequested_ = false;
    snapshot_.stage.clear();
    snapshot_.phase = SessionPhase::Cancelling;
    snapshot_.tone = StatusTone::Warning;
    snapshot_.statusHeadline = "Cancelling";
    snapshot_.statusDetail = preparing()
        ? "Stopping the current read or preview."
        : "Stopping FFmpeg and discarding the unfinished part. Already published parts stay on disk.";
}

void UiController::requestPause() {
    if (operation_ != Operation::Split || pauseRequested_ || cancelRequested_) { return; }
    pauseRequested_ = true;
    snapshot_.phase = SessionPhase::Pausing;
    snapshot_.tone = StatusTone::Warning;
    snapshot_.statusHeadline = "Pausing";
    snapshot_.statusDetail = "The pause takes effect at the next part boundary; the current part is finished.";
}

void UiController::requestResume() {
    if (!jobRunning() || !pauseRequested_.load()) {
        return;
    }
    pauseRequested_ = false;
    snapshot_.phase = SessionPhase::Running;
    snapshot_.tone = StatusTone::Working;
    snapshot_.statusHeadline = "Resuming";
    snapshot_.statusDetail = "The job continues with the next part.";
}

void UiController::applyState(JobState state, const std::string& message) {
    snapshot_.jobState = state;
    snapshot_.statusDetail = message;
    switch (state) {
        case JobState::Planning:
            snapshot_.phase = SessionPhase::Planning;
            snapshot_.statusHeadline = "Planning";
            snapshot_.tone = StatusTone::Working;
            break;
        case JobState::Planned:
            snapshot_.phase = SessionPhase::Running;
            snapshot_.statusHeadline = "Running";
            snapshot_.tone = StatusTone::Working;
            break;
        case JobState::Executing:
            snapshot_.phase = SessionPhase::Running;
            snapshot_.statusHeadline = "Writing parts";
            snapshot_.tone = StatusTone::Working;
            break;
        case JobState::Verifying:
            snapshot_.phase = SessionPhase::Running;
            snapshot_.statusHeadline = "Verifying";
            snapshot_.tone = StatusTone::Working;
            break;
        case JobState::Publishing:
            snapshot_.phase = SessionPhase::Running;
            snapshot_.statusHeadline = "Publishing";
            snapshot_.tone = StatusTone::Working;
            break;
        case JobState::Paused:
            snapshot_.phase = SessionPhase::Paused;
            snapshot_.statusHeadline = "Paused";
            snapshot_.tone = StatusTone::Warning;
            break;
        case JobState::Completed:
            snapshot_.phase = SessionPhase::Completed;
            snapshot_.statusHeadline = "Finished";
            snapshot_.tone = StatusTone::Good;
            break;
        case JobState::Cancelled:
            snapshot_.phase = SessionPhase::Completed;
            snapshot_.canceled = true;
            snapshot_.statusHeadline = "Cancelled";
            snapshot_.tone = StatusTone::Warning;
            break;
        case JobState::Failed:
            snapshot_.phase = SessionPhase::Failed;
            snapshot_.tone = StatusTone::Bad;
            snapshot_.statusHeadline = "Failed";
            break;
        case JobState::Idle:
            break;
    }
}

void UiController::poll() {
    PendingEvents drained;
    {
        std::lock_guard lock(eventMutex_);
        std::swap(drained, pending_);
    }
    if (drained.logTrimmed) {
        snapshot_.log = std::move(drained.log);
        ++logGeneration_;
    } else {
        for (auto& line : drained.log) { pushLog(std::move(line)); }
    }
    if (drained.plan) { applyPlan(std::move(*drained.plan)); }
    if (drained.state) {
        const auto& [state, message] = *drained.state;
        // A late worker update must not undo a pause, resume or cancellation.
        if (!cancelRequested_ && pauseRequested_.load() == (state == JobState::Paused)) {
            snapshot_.stage.clear();
            applyState(state, message);
        }
    }
    if (drained.progress) {
        updateProgress(drained.progress->done, drained.progress->total);
        if (!cancelRequested_) { snapshot_.stage = std::move(drained.progress->stage); }
    }
    if (drained.finish) { drained.finish(); }

    if (jobStartSeconds_ > 0.0) {
        snapshot_.elapsedSeconds = steadyNow() - jobStartSeconds_;
        if (!jobRunning()) { jobStartSeconds_ = 0.0; }
    }
    if (snapshot_.phase == SessionPhase::Planned && previewIsStale() != (snapshot_.tone == StatusTone::Warning)) {
        updatePreviewStatus();
    }
}

void UiController::waitForJob() {
    if (jobRunning()) { worker_.join(); }
    poll();
}

void UiController::pushLog(std::string line) {
    snapshot_.log.push_back(std::move(line));
    if (trimLog(snapshot_.log)) { ++logGeneration_; }
}

// -------------------------------------------------------------------------------------
// Resources and history

const ResourceSample& UiController::sampleResources() {
    ResourceSample sample = monitor_.sample(static_cast<std::int64_t>(snapshot_.bytesWritten),
                                            snapshot_.elapsedSeconds, 0.0);
    lastSample_ = std::move(sample);
    return lastSample_;
}

ResourcePolicyInput UiController::resourceInput() const {
    ResourcePolicyInput input;
    input.jobWillEncode = jobWillEncode();
    input.topology.logicalCores = monitor_.logicalCores();
    input.topology.physicalCores = monitor_.physicalCores();
    // The GPU capability comes from the probe, not from an assumption.  The comment
    // this replaces said the caller would fill it in - and no caller did, so
    // ResourcePolicy always saw a GPU that was neither present nor usable and the
    // resource panel could not tell a machine with no card from one MonoSect had
    // not asked yet.  toGpuCapability distinguishes those three cases itself, which
    // is exactly why it exists.
    if (hardware_ != nullptr) {
        input.gpu = hardware_->capabilities().toGpuCapability(userEnabledGpu_, input.jobWillEncode);
    }
    input.userEnabledGpu = userEnabledGpu_;
    input.userEnabledHardwareDecoding = userEnabledHardwareDecoding_;
    return input;
}

bool UiController::jobWillEncode() const noexcept {
    // A stream copy needs no encoder at all, so GPU settings only come into play
    // when the plan has to re-encode a boundary.
    return planWillEncode_ && snapshot_.plan && !previewIsStale();
}

bool UiController::hardwareProbed() const {
    return hardware_ != nullptr && hardware_->capabilities().probed;
}

bool UiController::hardwareProbeRunning() const {
    return hardware_ != nullptr && hardware_->probeRunning();
}

std::string UiController::hardwareSummary() const {
    if (hardware_ == nullptr) {
        return "The hardware encoder probe is not available in this build.";
    }
    if (hardwareProbeRunning()) {
        return "Testing whether this machine's hardware encoders work. "
               "A listed encoder is not a working one, so each one is asked to encode a frame.";
    }
    return hardware_->capabilities().describe();
}

std::vector<EncoderProbe> UiController::hardwareEncoders() const {
    return hardware_ != nullptr ? hardware_->capabilities().encoders : std::vector<EncoderProbe>();
}

void UiController::setDatabasePath(const std::string& path) {
    if (databasePath_ != path) {
        databasePath_ = path;
        refreshHistory();
    }
}

void UiController::refreshHistory() {
    if (!databasePath_.empty()) {
        // A path that exists but is not a file (a folder, a device) is a
        // problem to report, not an empty history to hide behind.
        std::error_code error;
        const std::filesystem::path path(databasePath_);
        if (std::filesystem::exists(path, error) && !std::filesystem::is_regular_file(path, error)) {
            history_.clear();
            historyProblem_ = "The job history path is not a file: " + databasePath_;
            return;
        }
    }
    JobStore store = databasePath_.empty() ? JobStore::defaultStore() : JobStore(databasePath_);
    auto records = store.loadRecent(200);
    if (!records.has_value()) {
        history_.clear();
        historyProblem_ = "The job history could not be read: " + records.error().message;
        return;
    }
    historyProblem_.clear();
    history_ = std::move(records.value());
}

// -------------------------------------------------------------------------------------
// Help

void UiController::showHelp(HelpTopicId id) {
    setHelpQuery({});
    selectHelpTopic(id);
    helpVisible_ = helpTopic_ != nullptr;
}

void UiController::selectHelpTopic(HelpTopicId id) {
    helpTopic_ = HelpContent::find(id);
}

void UiController::closeHelp() {
    helpVisible_ = false;
    helpTopic_ = nullptr;
    helpQuery_.clear();
    helpResults_.clear();
}

void UiController::setHelpQuery(const std::string& query) {
    helpQuery_ = query;
    helpResults_ = HelpContent::search(query);
    helpTopic_ = helpResults_.empty() ? nullptr : helpResults_.front();
}

// -------------------------------------------------------------------------------------
// What the panels read

JobStatusLine UiController::statusLine() const {
    if (snapshot_.phase == SessionPhase::Empty && snapshot_.statusHeadline.empty()) {
        JobStatusLine line;
        line.headline = "Add a source to begin";
        line.detail = "MonoSect splits a file into parts that never exceed the limits you set.";
        return line;
    }
    JobStatusLine line;
    line.headline = snapshot_.statusHeadline;
    line.detail = snapshot_.statusDetail;
    line.tone = snapshot_.tone;
    if (snapshot_.phase == SessionPhase::Completed && !snapshot_.canceled) {
        if (snapshot_.verified) {
            line.headline = "Finished and verified";
            line.tone = StatusTone::Good;
        } else {
            line.headline = "Finished (not verified)";
            line.tone = StatusTone::Warning;
        }
    }
    return line;
}

ProgressView UiController::progressView() const {
    std::optional<double> remaining;
    if (snapshot_.phase == SessionPhase::Running && snapshot_.fraction > 0.01 && snapshot_.elapsedSeconds > 0.5) {
        remaining = snapshot_.elapsedSeconds * (1.0 - snapshot_.fraction) / snapshot_.fraction;
    }
    return UiModel::progress(snapshot_.partsDone, snapshot_.partsTotal, static_cast<double>(snapshot_.bytesWritten),
                             remaining);
}

const JobStatusLine& UiController::verificationLine() const {
    if (!snapshot_.parts.empty()) { return snapshot_.verificationSummary; }
    static const JobStatusLine preview{"Preview only", "No files have been written."};
    static const JobStatusLine empty{"Nothing has been written yet", {}};
    return snapshot_.phase == SessionPhase::Planned ? preview : empty;
}



bool UiController::queueVerifiedPartsForMerge() {
    if (jobRunning() || mergeRunning() || !merge_.inputs.empty() ||
        !snapshot_.verified || snapshot_.parts.size() < 2) { return false; }
    std::vector<std::string> inputs;
    inputs.reserve(snapshot_.parts.size());
    for (const auto& part : snapshot_.parts) {
        if (!part.committed || !part.verified || part.path.empty()) { return false; }
        inputs.push_back(part.path);
    }
    merge_.inputs = std::move(inputs);
    invalidateMergePreview();
    showMerge();
    return true;
}

void UiController::showMerge() {
    if (jobRunning()) { return; }
    merge_.active = true;
}

void UiController::hideMerge() {
    // A running merge is not abandoned by closing the panel: the worker would keep
    // writing with nothing watching it, and a file the user cannot see being made is
    // worse than a panel that will not close.  A finished one closes freely.
    if (mergeRunning()) {
        merge_.headline = "A merge is still running. Cancel it before closing the panel.";
        return;
    }
    merge_.active = false;
}

void UiController::addMergeInput(const std::string& path) {
    if (jobRunning() || mergeRunning()) { return; }
    if (path.empty()) {
        return;
    }
    merge_.inputs.push_back(path);
    invalidateMergePreview();
}

void UiController::removeMergeInput(std::size_t index) {
    if (jobRunning() || mergeRunning()) { return; }
    if (index >= merge_.inputs.size()) {
        return;
    }
    merge_.inputs.erase(merge_.inputs.begin() + static_cast<std::ptrdiff_t>(index));
    invalidateMergePreview();
}

void UiController::clearMergeInputs() {
    if (jobRunning() || mergeRunning()) { return; }
    merge_.inputs.clear();
    invalidateMergePreview();
}

void UiController::moveMergeInput(std::size_t index, int delta) {
    if (jobRunning() || mergeRunning()) { return; }
    const std::size_t count = merge_.inputs.size();
    if (index >= count || delta == 0) {
        return;
    }
    // Computed in signed arithmetic: `index + delta` with unsigned index and a
    // negative delta wraps, which would move an input from the top of the list to
    // the bottom instead of doing nothing.
    const auto target = static_cast<std::ptrdiff_t>(index) + delta;
    if (target < 0 || target >= static_cast<std::ptrdiff_t>(count)) {
        return;
    }
    const auto to = static_cast<std::size_t>(target);
    std::swap(merge_.inputs[index], merge_.inputs[to]);
    invalidateMergePreview();
}

void UiController::setMergeDestination(const std::string& outputDirectory, const std::string& outputName) {
    if (jobRunning() || mergeRunning()) { return; }
    if (merge_.outputDirectory == outputDirectory && merge_.outputName == outputName) { return; }
    merge_.outputDirectory = outputDirectory;
    merge_.outputName = outputName;
    invalidateMergePreview();
}

void UiController::invalidateMergePreview() {
    // A preview, its diagnostics and the last result all describe the same request.
    merge_.planned = false;
    merge_.planSummary.clear();
    merge_.planProblem.clear();
    clearMergeResult();
}

void UiController::clearMergeResult() {
    merge_.succeeded = false;
    merge_.canceled = false;
    merge_.verified = false;
    merge_.findings.clear();
    merge_.warnings.clear();
    merge_.message.clear();
    merge_.headline.clear();
    merge_.jobId.clear();
    merge_.path.clear();
    merge_.fileSizeBytes = 0;
    merge_.duration = {};
    merge_.durationKnown = false;
}

void UiController::previewMergeAsync(const std::string& outputDirectory, const std::string& outputName) {
    if (jobRunning() || mergeRunning()) { return; }
    merge_.outputDirectory = outputDirectory;
    merge_.outputName = outputName;
    invalidateMergePreview();

    if (merge_.inputs.size() < 2) {
        merge_.planProblem = "A merge needs at least two files.";
        return;
    }
    if (outputDirectory.empty()) {
        merge_.planProblem = "Choose the folder the merged file is written to.";
        return;
    }
    if (outputName.empty()) {
        merge_.planProblem = "Enter a name for the merged file.";
        return;
    }

    merge_.running = true;
    merge_.headline = "Checking merge compatibility...";
    launch(Operation::MergePreview, [this, request = makeMergeRequest()](const JobEvents& events) {
        return engine_.planMerge(request, events);
    }, &UiController::finishMergePreview);
}

void UiController::finishMergePreview(Result<MergePlan> plan) {
    merge_.running = false;
    merge_.headline.clear();
    if (cancelRequested_) {
        merge_.planProblem = "Merge preview cancelled.";
    } else if (!plan) {
        merge_.planProblem = plan.error().toString();
    } else if (!plan.value().planned) {
        merge_.planProblem = plan.value().failureExplanation;
    } else {
        merge_.planned = true;
        merge_.planSummary = plan.value().describe();
        merge_.warnings = std::move(plan.value().warnings);
    }
}

MergeJobRequest UiController::makeMergeRequest() const {
    MergeJobRequest request;
    request.inputs = merge_.inputs;
    request.outputDirectory = merge_.outputDirectory;
    request.outputFileName = merge_.outputName;
    request.verification.decodeCheck = verification_.decodeCheck;
    request.overwriteExisting = false;
    request.lowPriority = lowPriority_;
    request.threads = ffmpegThreads_;
    request.databasePath = databasePath_;
    request.recordHistory = true;
    request.jobTag = "merge";
#ifdef MONOSECT_VERSION_STR
    request.appVersion = MONOSECT_VERSION_STR;
#else
    request.appVersion = "0.0.0";
#endif
    return request;
}

void UiController::startMerge() {
    if (mergeRunning()) {
        return;
    }
    // Keep the verified result visible until the user edits the job. A second
    // start would target the same file, which we deliberately never overwrite.
    if (merge_.succeeded) { return; }
    if (!merge_.planned) {
        merge_.message = "Preview the merge before starting it.";
        return;
    }
    // One job at a time, in either direction.  Two jobs writing into the same output
    // folder would collide on names and leave both job records claiming work the
    // other overwrote.
    if (jobRunning()) {
        merge_.message = "A split job is running. Wait for it to finish.";
        return;
    }

    clearMergeResult();
    merge_.running = true;
    merge_.headline = "Joining " + std::to_string(merge_.inputs.size()) + " files...";

    launch(Operation::Merge, [this, request = makeMergeRequest()](const JobEvents& events) mutable {
        request.ffmpegVersion = engine_.ffmpegVersion();
        request.ffprobeVersion = engine_.ffprobeVersion();
        return engine_.runMerge(request, events);
    }, &UiController::finishMerge);
}

void UiController::finishMerge(Result<MergeOutcome> result) {
    merge_.running = false;
    merge_.headline.clear();
    if (!result) {
        merge_.message = result.error().toString();
        return;
    }
    auto& outcome = result.value();
    merge_.succeeded = outcome.succeeded && !outcome.canceled;
    merge_.canceled = outcome.canceled;
    merge_.message = std::move(outcome.message);
    merge_.path = std::move(outcome.path);
    merge_.fileSizeBytes = outcome.fileSizeBytes;
    merge_.duration = outcome.duration;
    merge_.durationKnown = outcome.durationMeasured;
    merge_.verified = merge_.succeeded && outcome.verified;
    merge_.findings = std::move(outcome.findings);
    merge_.warnings = std::move(outcome.warnings);
    merge_.jobId = std::move(outcome.jobId);
}

UiController::~UiController() {
    cancelRequested_ = true;
    pauseRequested_ = false;
    if (worker_.joinable()) { worker_.join(); }
}

void UiController::waitForMerge() {
    if (mergeRunning()) { worker_.join(); }
    poll();
}

void UiController::requestMergeCancel() {
    if (!mergeRunning()) { return; }
    cancelRequested_ = true;
    merge_.headline = "Cancelling...";
}

} // namespace monosect::core
