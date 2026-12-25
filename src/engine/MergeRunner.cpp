#include "engine/MergeRunner.hpp"

#include "core/OutputNaming.hpp"
#include "engine/FfmpegArgs.hpp"
#include "engine/JobStore.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <map>
#include <fstream>
#include <string_view>
#include <system_error>

namespace monosect::core {
namespace {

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
    prober_.clearCache();
    const auto output = validateOutputPath(request.outputDirectory, request.outputFileName);
    if (!output.has_value()) {
        return failure<MergePlan>(output.error());
    }
    std::vector<MediaModel> models;
    for (const std::string& input : request.inputs) {
        std::error_code error;
        if (request.overwriteExisting && std::filesystem::equivalent(input, output.value(), error)) {
            return Error{ErrorCode::ConstraintInvalid, "The merged output cannot replace an input file.", input,
                         "Choose a different output name."};
        }
        if (events.shouldCancel && events.shouldCancel()) {
            return Error{ErrorCode::ProcessCanceled, "Cancelled while checking merge inputs."};
        }
        auto model = prober_.probe(input, events.shouldCancel);
        if (!model.has_value()) {
            return failure<MergePlan>(model.error());
        }
        models.push_back(std::move(model.value()));
        if (events.onLog) {
            events.onLog("probed " + input);
        }
    }
    const std::filesystem::path outputPath =
        std::filesystem::path(request.outputDirectory) / request.outputFileName;
    auto plan = planMerge(models, outputPath.string());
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
    const auto frameHashes = [&](const std::filesystem::path& file, int streamIndex, auto consume) -> bool {
        ProcessSpec spec;
        spec.program = ffmpegPath_;
        spec.arguments = frameHashArgs(file.string(), streamIndex);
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
                consume(hash);
                sawFrame = true;
            } catch (const std::exception&) {
                valid = false; // Keep draining the pipe if the reader thread runs out of memory.
            }
        };
        const ProcessResult result = runner_.run(spec, callbacks);
        frameCheckCanceled = result.canceled;
        return result.launched && !result.canceled && result.exitCode == 0 && valid && sawFrame;
    };

    if (request.inputs.size() < 2) {
        return failure<MergeOutcome>(Error{ErrorCode::ConstraintInvalid, "A merge needs at least two files.",
                                           "got " + std::to_string(request.inputs.size()),
                                           "Add another file to the merge list."});
    }
    if (request.outputFileName.empty() || request.outputDirectory.empty()) {
        return failure<MergeOutcome>(Error{ErrorCode::ConstraintInvalid, "A merge needs an output folder and name.",
                                           {}, "Choose where the merged file should be written."});
    }

    setState(JobState::Planning, "Planning the merge");
    auto plan = planOnly(request, events);
    if (canceled() || (!plan && plan.error().code == ErrorCode::ProcessCanceled)) { return cancelledMerge(); }
    if (!plan.has_value()) {
        outcome.finalState = JobState::Failed;
        outcome.message = plan.error().message;
        setState(JobState::Failed, outcome.message);
        return failure<MergeOutcome>(plan.error());
    }
    outcome.plan = std::move(plan.value());
    outcome.plan.containerFormat = containerNameForExtension(outcome.plan.outputExtension);
    if (!outcome.plan.planned) {
        outcome.finalState = JobState::Failed;
        outcome.message = outcome.plan.failureExplanation;
        log(outcome.message);
        for (const std::string& difference : outcome.plan.compatibility.differences) {
            log("  " + difference);
        }
        setState(JobState::Failed, outcome.message);
        return failure<MergeOutcome>(Error{ErrorCode::PlanFailed, outcome.plan.failureExplanation,
                                           describeConstraint(UserConstraint{}),
                                           "Convert the files to one format first, or merge the parts that "
                                           "belong together."});
    }

    const std::filesystem::path outputPath =
        std::filesystem::path(request.outputDirectory) / request.outputFileName;
    outcome.expectedPayloadBytes = outcome.plan.expectedPayloadBytes;

    OutputCommitter committer(std::filesystem::path(request.outputDirectory), request.jobTag,
                              request.overwriteExisting);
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
        manifest << concatManifestContents(request.inputs);
        manifest.flush();
        if (!manifest) {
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
    // A concatenation by copying is exact in a precise sense, and the checks
    // below are the ones that can prove it:
    //
    //  1. the merged file carries the same streams as the inputs (signatures);
    //  2. every input's packets are present: per stream, the merged file has
    //     exactly as many packets as the inputs together;
    //  3. every packet except the first one of each input is *byte identical* to
    //     the input's packet.  The first packet after each junction may be
    //     longer: FFmpeg's demuxer writes the parameter sets (SPS/PPS/SEI) of the
    //     next input in band, which measured as +36 bytes on the H.264 fixture.
    //     That is a redundant copy of information that is already in the
    //     container's header, so it changes no decoded sample - and it is checked
    //     here rather than assumed (only parameter-set NAL units may be added);
    //  4. the merged duration is the sum of the parts, within one packet per
    //     junction (the container-level overlap that a concatenation legitimately
    //     drops);
    //  5. when the caller asked for the deep check, the *decoded video frames*
    //     are the concatenation of the inputs' decoded frames, frame hash by
    //     frame hash.
    setState(JobState::Verifying, "Verifying the merged file");
    VerificationEngine verifier(prober_, runner_, ffmpegPath_, request.verification);
    auto measurement = verifier.measure(temporaryPath, events.shouldCancel);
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

    PacketIndex mergedPackets;
    if (passed) {
        auto index = prober_.packetIndex(temporaryPath, events.shouldCancel);
        if (!index.has_value()) {
            passed = false;
            outcome.findings.push_back("The merged file's packets could not be read: " + index.error().message);
        } else {
            mergedPackets = std::move(index.value());
        }
    }
    prober_.forget(temporaryPath);

    // Compare in input order, retaining only the merged index and the current
    // input. Each stream has its own cursor because packet interleaving can vary.
    bool packetCheckCanceled = false;
    Rational longestInputPacket;
    if (passed) {
        std::map<int, std::size_t> positions;
        std::int64_t packetsCompared = 0;
        std::int64_t extendedPackets = 0;
        std::int64_t extendedBytes = 0;
        PacketReader mergedFile(temporaryPath);
        std::string expectedBytes;
        std::string actualBytes;
        for (const std::string& input : request.inputs) {
            auto index = prober_.packetIndex(input, events.shouldCancel);
            prober_.forget(input);
            if (!index.has_value()) {
                passed = false;
                packetCheckCanceled = index.error().code == ErrorCode::ProcessCanceled;
                outcome.findings.push_back("The packets of " + input + " could not be read: " +
                                           index.error().message);
                break;
            }
            PacketReader inputFile(input);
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
                    if (expectedPacket.filePosition < 0 || actualPacket.filePosition < 0) {
                        continue;   // no byte offsets in the container: the count check is all that is possible
                    }
                    if (!inputFile.read(expectedPacket, expectedBytes) ||
                        !mergedFile.read(actualPacket, actualBytes)) {
                        passed = false;
                        outcome.findings.push_back("A packet could not be read at its reported file offset.");
                        break;
                    }
                    ++packetsCompared;
                    if (expectedBytes == actualBytes) {
                        continue;
                    }
                    if (i != 0 || signature == measured.signatures.end() ||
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
            }
        }
        if (passed) {
            log("packet counts match: every packet of every input is present in the merged file");
            log("compared " + std::to_string(packetsCompared) + " packet(s) byte for byte");
        }
        if (passed && extendedPackets > 0) {
            log("the first packet of " + std::to_string(extendedPackets) +
                " input(s) carries in-band parameter sets in the merged file (" +
                formatBytesExact(extendedBytes) +
                " extra, redundant: the decoder already has them in the container header)");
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
    // junction even though the encoded packets are identical.  The packet checks
    // above already prove the encoded audio is present unchanged.
    if (passed && request.verification.decodeCheck) {
        for (const StreamSignature& signature : measured.signatures) {
            if (!passed) {
                break;
            }
            if (signature.kind != StreamKind::Video) {
                continue;
            }
            std::string mergedHashes;
            const auto remember = [&](std::string_view hash) { mergedHashes.append(hash); };
            if (!frameHashes(temporaryPath, signature.index, remember)) {
                passed = false;
                outcome.findings.push_back("The merged video stream could not be decoded for the frame check.");
                break;
            }
            const auto mergedCount = mergedHashes.size() / hashChars;
            std::size_t inputCount = 0;
            bool matches = true;
            const auto compare = [&](std::string_view hash) {
                if (inputCount >= mergedCount || mergedHashes.compare(inputCount * hashChars, hashChars, hash) != 0) {
                    matches = false;
                }
                ++inputCount;
            };
            for (const std::string& input : request.inputs) {
                if (!frameHashes(input, signature.index, compare)) {
                    passed = false;
                    outcome.findings.push_back("The video stream of " + input + " could not be decoded for the "
                                               "frame check.");
                    break;
                }
            }
            if (passed && (!matches || inputCount != mergedCount)) {
                passed = false;
                outcome.findings.push_back("The merged video frames are not the inputs' frames in order (" +
                                           std::to_string(mergedCount) + " against " +
                                           std::to_string(inputCount) + " frame(s)).");
            } else if (passed) {
                log("decoded video frames match the inputs frame by frame (" +
                    std::to_string(mergedCount) + " frame(s))");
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
    if (outcome.succeeded) { record.parts.push_back(std::move(merged)); }
    record.largestPartBytes = outcome.fileSizeBytes;
    record.longestPartDuration = merged.duration;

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
