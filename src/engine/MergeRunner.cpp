#include "engine/MergeRunner.hpp"

#include "core/OutputNaming.hpp"
#include "core/Sha256.hpp"
#include "engine/FfmpegArgs.hpp"
#include "engine/JobStore.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string_view>
#include <system_error>

namespace monosect::core {
namespace {

// The input consists of fixed-width SHA-256 strings in demux or decode order.
// Keep a running digest and count, independent of the number of packets/frames.
struct HashSequence {
    Sha256 hash;
    std::size_t count = 0;

    void append(std::string_view digest) {
        hash.update(digest);
        ++count;
    }

    bool matches(HashSequence& other) {
        return count == other.count && hash.digest() == other.hash.digest();
    }
};

using StreamHashes = std::map<int, HashSequence>;

PacketHashCallback collectPacketHashes(StreamHashes& streams) {
    return [&streams](int streamIndex, std::string_view digest) {
        streams[streamIndex].append(digest);
        return Status::success();
    };
}

/// Reuse the open file and its buffered reads across consecutive packets.
class PacketReader {
public:
    explicit PacketReader(const std::filesystem::path& path)
        : file_(path, std::ios::binary | std::ios::ate), size_(file_.tellg()) {}

    [[nodiscard]] bool read(const PacketRecord& packet, std::string& bytes) {
        if (!file_ || packet.filePosition < 0 || packet.filePosition > size_ ||
            packet.sizeBytes < 0 || packet.sizeBytes > size_ - packet.filePosition) {
            return false;
        }
        if (packet.filePosition != position_) {
            file_.seekg(packet.filePosition);
        }
        bytes.resize(static_cast<std::size_t>(packet.sizeBytes));
        file_.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        position_ = packet.filePosition + packet.sizeBytes;
        return file_.good();
    }

private:
    std::ifstream file_;
    std::streamoff size_;
    std::int64_t position_ = -1;
};

[[nodiscard]] std::string_view nextNalUnit(std::string_view& packet) {
    if (packet.size() < 4) {
        return {};
    }
    std::uint32_t length = 0;
    for (const unsigned char byte : packet.substr(0, 4)) {
        length = (length << 8) | byte;
    }
    packet.remove_prefix(4);
    if (!length || length > packet.size()) {
        return {};
    }
    const auto unit = packet.substr(0, length);
    packet.remove_prefix(length);
    return unit;
}

/// At a junction FFmpeg may insert parameter sets or SEI. Every original
/// length-prefixed NAL unit must still be present in the original order.
[[nodiscard]] bool packetDiffersOnlyByParameterSets(std::string_view merged, std::string_view part,
                                                   const StreamSignature& stream) {
    if (stream.kind != StreamKind::Video || (stream.codecName != "h264" && stream.codecName != "hevc") ||
        merged.size() <= part.size() || part.empty()) {
        return false;
    }
    auto expected = nextNalUnit(part);
    if (expected.empty()) {
        return false;
    }
    while (!merged.empty()) {
        const auto unit = nextNalUnit(merged);
        if (unit.empty()) {
            return false;
        }
        if (unit == expected) {
            if (part.empty()) {
                expected = {};
            } else {
                expected = nextNalUnit(part);
                if (expected.empty()) {
                    return false;
                }
            }
            continue;
        }
        const auto header = static_cast<unsigned char>(unit.front());
        if (header & 0x80) {
            return false;
        }
        if (stream.codecName == "h264") {
            const int type = header & 0x1F;
            if (type != 6 && type != 7 && type != 8) {
                return false;
            }
        } else {
            const int type = header >> 1;
            if (unit.size() < 2 || (unit[1] & 7) == 0 ||
                (type != 32 && type != 33 && type != 34 && type != 39 && type != 40)) {
                return false;
            }
        }
    }
    return expected.empty();
}

} // namespace

std::string MergeOutcome::summary() const {
    std::string text;
    if (canceled) {
        return "The merge was cancelled." + (path.empty() ? std::string() : " " + path);
    }
    if (!succeeded) {
        return "The merge failed: " + message;
    }
    text = "Merged " + std::to_string(plan.inputs.size()) + " file(s) into " +
           std::filesystem::path(path).filename().string() + " (" + formatBytesExact(fileSizeBytes);
    if (durationMeasured) {
        text += ", " + formatDuration(duration);
    }
    text += "). ";
    if (verified) {
        text += "Verified that the streams and packet counts match the inputs.";
        text += plan.expectedDurationKnown && durationMeasured
                    ? " The duration matches the sum of the parts within tolerance."
                    : " The total duration could not be compared.";
    } else {
        text += "The result was NOT verified.";
    }
    return text;
}

MergeRunner::MergeRunner(FFprobeService& prober, IProcessRunner& runner, std::string ffmpegPath)
    : prober_(prober), runner_(runner), ffmpegPath_(std::move(ffmpegPath)) {}

Result<MergePlan> MergeRunner::planOnly(const MergeJobRequest& request, const JobEvents& events) {
    auto plan = preparePlan(request, events);
    prober_.clearCache();
    return plan;
}

Result<MergePlan> MergeRunner::preparePlan(const MergeJobRequest& request, const JobEvents& events) {
    prober_.clearCache();
    if (request.inputs.size() < 2) {
        return Error{ErrorCode::ConstraintInvalid, "A merge needs at least two files.",
                     "got " + std::to_string(request.inputs.size()), "Add another file to the merge list."};
    }
    if (request.outputDirectory.empty() || request.outputDirectory.find('\0') != std::string::npos ||
        request.outputFileName.empty()) {
        return Error{ErrorCode::ConstraintInvalid, "A merge needs an output folder and name.",
                     {}, "Choose where the merged file should be written."};
    }
    const auto output = validateOutputPath(request.outputDirectory, request.outputFileName);
    if (!output.has_value()) {
        return failure<MergePlan>(output.error());
    }
    std::error_code error;
    const auto outputPath = std::filesystem::absolute(
        std::filesystem::path(request.outputDirectory) / request.outputFileName, error);
    if (error) {
        return Error{ErrorCode::OutputWriteFailed, "The output path could not be resolved.", error.message()};
    }
    // This preflight avoids a full write and verification for an occupied name.
    // OutputCommitter still checks again at publication in case the target changed.
    const auto target = std::filesystem::symlink_status(outputPath, error);
    if (!std::filesystem::status_known(target)) {
        return Error{ErrorCode::OutputWriteFailed, "The output path could not be checked.", error.message()};
    }
    const bool exists = std::filesystem::exists(target);
    if (exists && (!request.overwriteExisting || !std::filesystem::is_regular_file(target))) {
        return Error{ErrorCode::OutputCollisionUnresolved, "The merged output name is already in use.",
                     outputPath.string(), "Choose a different output name."};
    }
    std::vector<MergeInput> inputs;
    inputs.reserve(request.inputs.size());
    for (const std::string& input : request.inputs) {
        if (events.shouldCancel && events.shouldCancel()) {
            return Error{ErrorCode::ProcessCanceled, "Cancelled while checking merge inputs."};
        }
        if (!validConcatPath(input)) {
            return Error{ErrorCode::ConstraintInvalid, "A merge input has an invalid file name.", {},
                         "Choose a file name without line breaks or null characters."};
        }
        // FFconcat interprets relative paths from the temporary manifest folder.
        // Probe, join and verify the same absolute paths even for CLI input.
        const auto path = std::filesystem::absolute(input, error);
        if (error) {
            return Error{ErrorCode::FileNotReadable, "A merge input could not be resolved.", input};
        }
        if (exists) {
            if (std::filesystem::equivalent(path, outputPath, error)) {
                return Error{ErrorCode::ConstraintInvalid, "The merged output cannot replace an input file.", input,
                             "Choose a different output name."};
            }
            if (error) {
                return Error{ErrorCode::FileNotReadable, "A merge input could not be checked against the output.",
                             input + " (" + error.message() + ")"};
            }
        }
        // Collect decoder configuration hashes in the existing stream probe.
        auto model = prober_.probe(path, events.shouldCancel, /*hashExtradata=*/true);
        if (!model.has_value()) {
            return failure<MergePlan>(model.error());
        }
        inputs.push_back(MergeInput::from(model.value()));
        if (events.onLog) {
            events.onLog("probed " + input);
        }
    }
    auto plan = planMergeInputs(std::move(inputs), outputPath.string());
    if (plan.has_value()) {
        plan.value().containerFormat = containerNameForExtension(plan.value().outputExtension);
    }
    return plan;
}

Result<MergeOutcome> MergeRunner::run(const MergeJobRequest& request, const JobEvents& events) {
    // Every terminal state is remembered, exactly as in the split runner: a merge
    // that was refused or that failed verification is a fact about the job
    // history too, and a history that only contains successes cannot be used to
    // tell what was already done.
    auto outcome = runInternal(request, events);
    prober_.clearCache();
    if (outcome.has_value()) {
        recordJob(request, events, outcome.value());
    } else {
        recordFailure(request, events, outcome.error());
    }
    return outcome;
}

Result<MergeOutcome> MergeRunner::runInternal(const MergeJobRequest& request, const JobEvents& events) {
    const auto started = std::chrono::steady_clock::now();
    MergeOutcome outcome;
    outcome.jobId = makeJobId();
    currentJobId_ = outcome.jobId;
    jobStartedAt_ = currentTimestamp();

    const auto setState = [&events, &outcome](JobState state, const std::string& message) {
        outcome.finalState = state;
        if (events.onState) {
            events.onState(state, message);
        }
    };
    const auto log = [&outcome, &events](const std::string& line) {
        outcome.log.push_back(line);
        if (events.onLog) {
            events.onLog(line);
        }
    };
    const auto canceled = [&events]() { return events.shouldCancel && events.shouldCancel(); };
    const auto cancelledMerge = [&]() -> MergeOutcome {
        outcome.canceled = true;
        outcome.message = "The merge was cancelled. No file was published.";
        setState(JobState::Cancelled, outcome.message);
        return std::move(outcome);
    };
    constexpr std::size_t hashChars = 64; // SHA-256 in hexadecimal
    bool frameCheckCanceled = false;
    const auto frameHashes = [&](const std::string& file, int streamIndex, HashSequence& sequence) -> bool {
        ProcessSpec spec;
        spec.program = ffmpegPath_;
        spec.arguments = frameHashArgs(file, streamIndex);
        spec.lowPriority = request.lowPriority;
        // The text capture is capped. Process every line, even on long videos.
        spec.maxCapturedBytes = 0;
        bool sawFrame = false;
        bool valid = true;
        ProcessCallbacks callbacks;
        callbacks.shouldCancel = events.shouldCancel;
        callbacks.onStdoutLine = [&](std::string_view line) {
            if (!valid || line.empty() || line.front() == '#') {
                return;
            }
            // framemd5 emits stream, DTS, PTS, duration, size, hash, then optional side data.
            for (int field = 0; field < 5; ++field) {
                const auto comma = line.find(',');
                if (comma == std::string_view::npos) {
                    valid = false;
                    return;
                }
                line.remove_prefix(comma + 1);
            }
            while (line.starts_with(' ')) { line.remove_prefix(1); }
            const auto hash = line.substr(0, line.find(','));
            if (hash.size() != hashChars || hash.find_first_not_of("0123456789abcdefABCDEF") != std::string_view::npos) {
                valid = false;
                return;
            }
            try {
                sequence.append(hash);
                sawFrame = true;
            } catch (const std::exception&) {
                valid = false; // Keep draining the pipe if the reader thread runs out of memory.
            }
        };
        const ProcessResult result = runner_.run(spec, callbacks);
        frameCheckCanceled = result.canceled;
        return result.launched && !result.canceled && result.exitCode == 0 && valid && sawFrame;
    };

    setState(JobState::Planning, "Planning the merge");
    auto plan = preparePlan(request, events);
    if (canceled() || (!plan && plan.error().code == ErrorCode::ProcessCanceled)) { return cancelledMerge(); }
    if (!plan.has_value()) {
        outcome.finalState = JobState::Failed;
        outcome.message = plan.error().message;
        setState(JobState::Failed, outcome.message);
        return failure<MergeOutcome>(plan.error());
    }
    outcome.plan = std::move(plan.value());
    if (!outcome.plan.planned) {
        outcome.finalState = JobState::Failed;
        outcome.message = outcome.plan.failureExplanation;
        log(outcome.message);
        for (const std::string& difference : outcome.plan.compatibility.differences) {
            log("  " + difference);
        }
        setState(JobState::Failed, outcome.message);
        return failure<MergeOutcome>(Error{ErrorCode::PlanFailed, outcome.plan.failureExplanation,
                                           {},
                                           "Convert the files to one format first, or merge the parts that "
                                           "belong together."});
    }

    const std::filesystem::path outputPath(outcome.plan.outputPath);
    outcome.expectedPayloadBytes = outcome.plan.expectedPayloadBytes;
    outcome.warnings = outcome.plan.warnings;

    OutputCommitter committer(outputPath.parent_path(), request.jobTag, request.overwriteExisting);
    const Status began = committer.begin();
    if (!began.ok()) {
        outcome.finalState = JobState::Failed;
        outcome.message = began.error.message;
        return failure<MergeOutcome>(began.error);
    }

    // The manifest lives in the job folder, so it cannot collide with a user file
    // and two merges running at once cannot overwrite each other's list
    // (TODO 163-165).
    const std::filesystem::path manifestPath = committer.jobDirectory() / uniqueManifestName(outcome.jobId);
    {
        std::ofstream manifest(manifestPath, std::ios::binary | std::ios::trunc);
        if (!manifest) {
            committer.cleanUp();
            return failure<MergeOutcome>(Error{ErrorCode::OutputWriteFailed,
                                               "The merge list could not be written.",
                                               manifestPath.string(),
                                               "Check that the output folder is writable."});
        }
        const bool written = writeConcatManifest(manifest, outcome.plan.inputs);
        manifest.close();
        if (!written || !manifest) {
            committer.cleanUp();
            return failure<MergeOutcome>(Error{ErrorCode::OutputWriteFailed,
                                               "The merge list could not be written completely.",
                                               manifestPath.string(), "Check the free space on the output volume."});
        }
    }

    const std::filesystem::path temporaryPath = committer.temporaryPathFor(request.outputFileName);

    setState(JobState::Executing, "Joining " + std::to_string(request.inputs.size()) + " file(s)");
    MergeArgsRequest merge;
    merge.manifest = manifestPath.string();
    merge.output = temporaryPath.string();
    merge.containerFormat = outcome.plan.containerFormat;
    merge.threads = request.threads;
    // In Matroska, packet.pos can point at a block header shared by multiple
    // packets. Compare the demuxed packet digests from the normal probe pass.
    const bool hashPackets = std::any_of(outcome.plan.inputs.begin(), outcome.plan.inputs.end(),
        [](const MergeInput& input) { return isMatroskaFormat(input.formatNames); });
    merge.autoConvert = !outcome.plan.preserveH264Packets;

    ProcessSpec spec;
    spec.program = ffmpegPath_;
    spec.arguments = mergeArgs(merge);
    spec.lowPriority = request.lowPriority;
    ProcessCallbacks callbacks;
    callbacks.shouldCancel = events.shouldCancel;
    const std::string commandLine = formatCommandLineForDisplay(spec);
    const ProcessResult result = runner_.run(spec, callbacks);
    const auto discardCancelled = [&]() {
        committer.discard(temporaryPath);
        committer.cleanUp();
        return cancelledMerge();
    };
    if (result.canceled || canceled()) { return discardCancelled(); }
    if (!result.launched || result.exitCode != 0) {
        committer.discard(temporaryPath);
        if (request.keepTemporaryFilesOnFailure) {
            log("the temporary folder was kept: " + committer.jobDirectory().string());
        } else {
            committer.cleanUp();
        }
        const std::string detail = commandLine + (result.stderrText.empty() ? std::string()
                                                                              : "; " + result.stderrText);
        Error error{ErrorCode::ProcessFailed, "FFmpeg could not join the files.", detail,
                    "Open the log for FFmpeg's own message; the first line usually names the stream that "
                    "differs."};
        outcome.finalState = JobState::Failed;
        outcome.message = error.message;
        setState(JobState::Failed, outcome.message);
        return failure<MergeOutcome>(error);
    }

    // ---- verification ------------------------------------------------
    //
    // Compare stream signatures, packet counts, payloads and total duration.
    // The optional decode pass also checks the ordered sequence of video frames.
    // Neither test establishes sample-exact audio at a join.
    setState(JobState::Verifying, "Verifying the merged file");
    StreamHashes mergedHashes;
    StreamHashes inputHashes;
    const PacketHashCallback collectInputs = hashPackets ? collectPacketHashes(inputHashes) : PacketHashCallback{};
    VerificationEngine verifier(prober_, runner_, ffmpegPath_, request.verification);
    auto measurement = verifier.measure(temporaryPath, events.shouldCancel,
                                        hashPackets ? collectPacketHashes(mergedHashes) : PacketHashCallback{});
    if (canceled() || (!measurement && measurement.error().code == ErrorCode::ProcessCanceled)) {
        return discardCancelled();
    }
    if (!measurement.has_value()) {
        committer.discard(temporaryPath);
        committer.cleanUp();
        outcome.finalState = JobState::Failed;
        outcome.message = measurement.error().message;
        setState(JobState::Failed, outcome.message);
        return failure<MergeOutcome>(measurement.error());
    }
    const SegmentMeasurement& measured = measurement.value();
    outcome.fileSizeBytes = measured.fileSizeBytes;
    outcome.durationMeasured = measured.durationKnown;
    outcome.duration = measured.duration;

    bool passed = true;
    if (!measured.exists) {
        passed = false;
        outcome.findings.push_back("The merged file does not exist.");
    }
    if (!measured.readable) {
        passed = false;
        outcome.findings.push_back("The merged file could not be opened by ffprobe.");
    }
    for (const std::string& difference :
         compareSignatureSets(outcome.plan.expectedSignatures, measured.signatures)) {
        passed = false;
        outcome.findings.push_back("The merged file's streams differ from the inputs': " + difference);
    }
    if (passed && outcome.plan.preserveH264Packets) {
        for (std::size_t i = 0; i < measured.signatures.size(); ++i) {
            const auto& expected = outcome.plan.expectedSignatures[i];
            if (expected.codecName == "h264" && measured.signatures[i].extradataHash != expected.extradataHash) {
                passed = false;
                outcome.findings.push_back("The merged H.264 decoder settings differ for stream " +
                                           std::to_string(expected.index) + ".");
            }
        }
    }

    bool packetCheckCanceled = false;
    PacketIndex mergedPackets;
    if (passed) {
        auto index = prober_.packetIndex(temporaryPath, events.shouldCancel);
        if (!index.has_value()) {
            passed = false;
            packetCheckCanceled = index.error().code == ErrorCode::ProcessCanceled;
            outcome.findings.push_back("The merged file's packets could not be read: " + index.error().message);
        } else {
            mergedPackets = std::move(index.value());
        }
    }
    prober_.forget(temporaryPath);

    // Compare in input order, retaining only the merged index and the current
    // input. Each stream has its own cursor because packet interleaving can vary.
    Rational longestInputPacket;
    if (passed) {
        std::map<int, std::size_t> positions;
        std::int64_t packetsCompared = 0;
        std::size_t packetsWithoutOffsets = 0;
        std::int64_t extendedPackets = 0;
        std::int64_t extendedBytes = 0;
        std::optional<PacketReader> mergedFile;
        if (!hashPackets) {
            mergedFile.emplace(temporaryPath);
        }
        std::string expectedBytes;
        std::string actualBytes;
        for (const auto& part : outcome.plan.inputs) {
            const std::string& input = part.path;
            auto index = prober_.packetIndex(input, events.shouldCancel, collectInputs);
            prober_.forget(input);
            if (!index.has_value()) {
                passed = false;
                packetCheckCanceled = index.error().code == ErrorCode::ProcessCanceled;
                outcome.findings.push_back("The packets of " + input + " could not be read: " +
                                           index.error().message);
                break;
            }
            std::optional<PacketReader> inputFile;
            if (!hashPackets) {
                inputFile.emplace(input);
            }
            for (const StreamPacketTrack& track : index.value().tracks()) {
                if (!passed) {
                    break;
                }
                const StreamPacketTrack* mergedTrack = mergedPackets.track(track.streamIndex());
                if (mergedTrack == nullptr) {
                    passed = false;
                    outcome.findings.push_back("Stream " + std::to_string(track.streamIndex()) +
                                               " from the inputs is missing in the merged file.");
                    break;
                }
                auto& position = positions[track.streamIndex()];
                if (track.size() > mergedTrack->size() - position) {
                    passed = false;
                    outcome.findings.push_back("The merged file ends before the inputs' packets do.");
                    break;
                }
                const auto signature = std::find_if(measured.signatures.begin(), measured.signatures.end(),
                    [&](const StreamSignature& stream) { return stream.index == track.streamIndex(); });
                std::int64_t longestTicks = 0;
                for (std::size_t i = 0; i < track.size(); ++i) {
                    if (i % 256 == 0 && canceled()) {
                        packetCheckCanceled = true;
                        passed = false;
                        break;
                    }
                    const PacketRecord& expectedPacket = track.packets()[i];
                    const PacketRecord& actualPacket = mergedTrack->packets()[position++];
                    if (expectedPacket.hasDuration && !expectedPacket.isDiscard()) {
                        longestTicks = std::max(longestTicks, expectedPacket.durationTicks);
                    }
                    if (hashPackets) {
                        if (expectedPacket.sizeBytes != actualPacket.sizeBytes) {
                            passed = false;
                            outcome.findings.push_back("A packet of stream " + std::to_string(track.streamIndex()) +
                                                       " changed size in the merged file.");
                            break;
                        }
                        continue;
                    }
                    if (expectedPacket.filePosition < 0 || actualPacket.filePosition < 0) {
                        ++packetsWithoutOffsets;
                        continue;
                    }
                    if (!inputFile->read(expectedPacket, expectedBytes) ||
                        !mergedFile->read(actualPacket, actualBytes)) {
                        passed = false;
                        outcome.findings.push_back("A packet could not be read at its reported file offset.");
                        break;
                    }
                    ++packetsCompared;
                    if (expectedBytes == actualBytes) {
                        continue;
                    }
                    if (i != 0 || signature == measured.signatures.end() ||
                        (outcome.plan.preserveH264Packets && signature->codecName == "h264") ||
                        !packetDiffersOnlyByParameterSets(actualBytes, expectedBytes, *signature)) {
                        passed = false;
                        outcome.findings.push_back("A packet of stream " + std::to_string(track.streamIndex()) +
                                                   " differs from the input's packet (" +
                                                   std::to_string(actualBytes.size()) + " against " +
                                                   std::to_string(expectedBytes.size()) + " bytes).");
                        break;
                    }
                    ++extendedPackets;
                    extendedBytes += static_cast<std::int64_t>(actualBytes.size()) -
                                     static_cast<std::int64_t>(expectedBytes.size());
                }
                // A long subtitle cue or a stretched output packet cannot justify a gap.
                if (signature != measured.signatures.end() &&
                    (signature->kind == StreamKind::Video || signature->kind == StreamKind::Audio)) {
                    const auto duration = TickTime{longestTicks, track.timebase()}.seconds();
                    if (duration.isValid() && duration > longestInputPacket) {
                        longestInputPacket = duration;
                    }
                }
            }
            if (!passed) {
                break;
            }
        }
        for (const auto& track : mergedPackets.tracks()) {
            if (!passed) {
                break;
            }
            const auto position = positions.find(track.streamIndex());
            if (position == positions.end() || position->second != track.size()) {
                passed = false;
                outcome.findings.push_back("The merged file has more packets of stream " +
                                           std::to_string(track.streamIndex()) + " than the inputs together.");
            } else if (hashPackets && !track.empty()) {
                auto& expected = inputHashes[track.streamIndex()];
                auto& actual = mergedHashes[track.streamIndex()];
                if (expected.count != track.size() || !expected.matches(actual)) {
                    passed = false;
                    outcome.findings.push_back("The merged packet hashes differ from the inputs for stream " +
                                               std::to_string(track.streamIndex()) + ".");
                }
            }
        }
        if (passed) {
            log("packet counts match for every stream");
            if (hashPackets) {
                log("compared " + std::to_string(mergedPackets.totalPacketCount()) + " demuxed packet hashes in order");
            } else {
                log("compared " + std::to_string(packetsCompared) + " packet(s) byte for byte");
                if (packetsWithoutOffsets != 0) {
                    outcome.warnings.push_back(std::to_string(packetsWithoutOffsets) +
                        " packet(s) had no file offset. They were counted but their bytes could not be compared.");
                    log(outcome.warnings.back());
                }
            }
        }
        if (passed && extendedPackets > 0) {
            log("the first packet of " + std::to_string(extendedPackets) +
                " input(s) carries in-band parameter sets in the merged file (" +
                formatBytesExact(extendedBytes) +
                " extra)");
        }
    }

    // Close the packet readers before removing the temporary file on Windows.
    if (packetCheckCanceled || canceled()) { return discardCancelled(); }

    // Both gaps and overlaps matter. Fall back to 40 ms only when the inputs
    // have no usable audio or video packet durations.
    if (passed && outcome.plan.expectedDurationKnown) {
        const Rational perJunction = longestInputPacket.isPositive() ? longestInputPacket : Rational{1, 25};
        const Rational junctions{static_cast<std::int64_t>(request.inputs.size() - 1)};
        const auto tolerance = multiplyRational(perJunction, junctions);
        const Rational expected = outcome.plan.expectedDuration;
        const auto difference = subtractRational(std::max(expected, measured.duration),
                                                 std::min(expected, measured.duration));
        if (!measured.durationKnown || !tolerance || !difference) {
            passed = false;
            outcome.findings.push_back("The merged duration could not be compared with the sum of the inputs.");
        } else if (difference.value() > tolerance.value()) {
            passed = false;
            outcome.findings.push_back("The merged duration differs from the sum of the inputs by " +
                                       formatDuration(difference.value()) + ", above the allowed " +
                                       formatDuration(tolerance.value()) + ".");
        }
    }

    mergedPackets = {};

    // Decoded video frames: the merged file must decode to exactly the frames of
    // the inputs, in order.  Audio is not compared this way on purpose: AAC and
    // other lossy audio decoders are stateful, so decoding a part on its own and
    // decoding it after the previous part give slightly different samples near a
    // junction even when the encoded packets are identical.
    if (passed && request.verification.decodeCheck) {
        for (const StreamSignature& signature : measured.signatures) {
            if (!passed) {
                break;
            }
            if (signature.kind != StreamKind::Video) {
                continue;
            }
            HashSequence mergedFrames;
            HashSequence inputFrames;
            if (!frameHashes(temporaryPath.string(), signature.index, mergedFrames)) {
                passed = false;
                outcome.findings.push_back("The merged video stream could not be decoded for the frame check.");
                break;
            }
            for (const auto& input : outcome.plan.inputs) {
                if (!frameHashes(input.path, signature.index, inputFrames)) {
                    passed = false;
                    outcome.findings.push_back("The video stream of " + input.path + " could not be decoded for the "
                                               "frame check.");
                    break;
                }
            }
            if (passed && !inputFrames.matches(mergedFrames)) {
                passed = false;
                outcome.findings.push_back("The merged video frames are not the inputs' frames in order (" +
                                           std::to_string(mergedFrames.count) + " against " +
                                           std::to_string(inputFrames.count) + " frame(s)).");
            } else if (passed) {
                log("decoded video frames match the inputs frame by frame (" +
                    std::to_string(mergedFrames.count) + " frame(s))");
            }
        }
    }

    if (frameCheckCanceled || canceled()) { return discardCancelled(); }
    if (!passed) {
        for (const std::string& finding : outcome.findings) {
            log("not verified: " + finding);
        }
        outcome.warnings.push_back("The merged file did not pass verification and was not published.");
        if (request.keepTemporaryFilesOnFailure) {
            // The user asked to keep what was written so the failure can be
            // inspected; the file stays in the job folder under its temporary
            // name, so it can never be mistaken for a published result.
            log("the temporary folder was kept: " + committer.jobDirectory().string());
        } else {
            committer.discard(temporaryPath);
            committer.cleanUp();
        }
        outcome.finalState = JobState::Failed;
        outcome.message = "The merged file did not pass verification: " + outcome.findings.front();
        setState(JobState::Failed, outcome.message);
        return failure<MergeOutcome>(Error{ErrorCode::VerificationFailed, outcome.message, commandLine,
                                           "Try merging the parts in the order they were written, or check the log."});
    }
    outcome.verified = true;
    log("verified: " + std::to_string(measured.signatures.size()) + " stream(s), " +
        formatBytesExact(measured.fileSizeBytes) +
        (measured.durationKnown ? ", " + formatDuration(measured.duration) : std::string()));

    setState(JobState::Publishing, "Publishing the merged file");
    const Status flushStatus = committer.flushToDisk(temporaryPath);
    if (!flushStatus.ok()) {
        log(flushStatus.error.toString());
        log("the verified temporary file was kept: " + temporaryPath.string());
        return failure<MergeOutcome>(flushStatus.error);
    }
    if (canceled()) { return discardCancelled(); }
    const Status commitStatus = committer.commit(temporaryPath, outputPath);
    if (!commitStatus.ok()) {
        committer.discard(temporaryPath);
        committer.cleanUp();
        outcome.finalState = JobState::Failed;
        outcome.message = commitStatus.error.message;
        setState(JobState::Failed, outcome.message);
        return failure<MergeOutcome>(commitStatus.error);
    }
    outcome.path = outputPath.string();
    {
        std::error_code sizeError;
        const std::uintmax_t publishedSize = std::filesystem::file_size(outputPath, sizeError);
        if (!sizeError) {
            outcome.fileSizeBytes = static_cast<ByteCount>(publishedSize);
        }
    }
    committer.cleanUp();

    outcome.succeeded = true;
    outcome.message = "Merged " + std::to_string(request.inputs.size()) + " file(s) into " +
                      outputPath.filename().string();
    outcome.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    setState(JobState::Completed, outcome.message);
    return outcome;
}

void MergeRunner::recordFailure(const MergeJobRequest& request, const JobEvents& events, const Error& error) {
    (void)events;
    if (!request.recordHistory) {
        return;
    }
    JobStore store = request.databasePath.empty() ? JobStore::defaultStore() : JobStore(request.databasePath);
    JobRecord record;
    record.jobId = currentJobId_.empty() ? makeJobId() : currentJobId_;
    record.startedAt = jobStartedAt_;
    record.finishedAt = currentTimestamp();
    record.finalState = jobStateName(JobState::Failed);
    record.message = error.message;
    record.sourcePath = request.inputs.empty() ? std::string() : request.inputs.front();
    record.outputDirectory = request.outputDirectory;
    record.constraintDescription = "merge of " + std::to_string(request.inputs.size()) + " file(s)";
    record.modeDescription = "Merge, Stream copy";
    record.appVersion = request.appVersion;
    record.ffmpegVersion = request.ffmpegVersion;
    record.ffprobeVersion = request.ffprobeVersion;
    record.warnings.push_back(error.toString());
    (void)store.append(record);
}

void MergeRunner::recordJob(const MergeJobRequest& request, const JobEvents& events, MergeOutcome& outcome) {
    if (!request.recordHistory) {
        return;
    }
    JobStore store = request.databasePath.empty() ? JobStore::defaultStore() : JobStore(request.databasePath);
    JobRecord record;
    record.jobId = outcome.jobId;
    record.startedAt = jobStartedAt_;
    record.finishedAt = currentTimestamp();
    record.finalState = jobStateName(outcome.finalState);
    record.message = outcome.message;
    record.sourcePath = request.inputs.empty() ? std::string() : request.inputs.front();
    record.sourceBytes = outcome.expectedPayloadBytes;
    record.sourceDuration = outcome.plan.expectedDuration;
    record.outputDirectory = request.outputDirectory;
    record.constraintDescription =
        "merge of " + std::to_string(request.inputs.size()) + " file(s), copied without re-encoding";
    record.modeDescription = "Merge, Stream copy";
    record.appVersion = request.appVersion;
    record.ffmpegVersion = request.ffmpegVersion;
    record.ffprobeVersion = request.ffprobeVersion;
    record.planJson = outcome.plan.toJson();
    record.warnings = outcome.warnings;

    SegmentOutcome merged;
    merged.index = 1;
    merged.wrote = outcome.succeeded;
    merged.path = outcome.path;
    merged.fileSizeBytes = outcome.fileSizeBytes;
    merged.duration = outcome.durationMeasured ? outcome.duration : Rational{0, 1};
    merged.method = SegmentMethod::Copy;
    merged.verified = outcome.verified;
    merged.committed = outcome.succeeded;
    merged.verificationSummary = outcome.verified ? "merged file verified" : "not verified";
    record.largestPartBytes = outcome.fileSizeBytes;
    record.longestPartDuration = merged.duration;
    if (outcome.succeeded) { record.parts.push_back(std::move(merged)); }

    const Status status = store.append(record);
    if (!status.ok()) {
        const std::string warning = "The merge record could not be written to " + store.path().string() + ": " +
                                    status.error.message + " The merged file itself is unaffected.";
        outcome.warnings.push_back(warning);
        outcome.log.push_back(warning);
        if (events.onLog) {
            events.onLog(warning);
        }
    }
}

} // namespace monosect::core
