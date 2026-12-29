#include "engine/VerificationEngine.hpp"

#include "engine/FfmpegArgs.hpp"

#include <algorithm>
#include <system_error>

namespace monosect::core {

VerificationEngine::VerificationEngine(FFprobeService& prober, IProcessRunner& runner, std::string ffmpegPath,
                                       VerificationPolicy policy)
    : prober_(prober), runner_(runner), ffmpegPath_(std::move(ffmpegPath)), policy_(policy) {}

Result<SegmentMeasurement> VerificationEngine::measure(const std::filesystem::path& file,
                                                       const CancelCheck& shouldCancel) const {
    return measure(file, shouldCancel, {});
}

Result<SegmentMeasurement> VerificationEngine::measure(const std::filesystem::path& file,
                                                       const CancelCheck& shouldCancel,
                                                       const PacketHashCallback& onHash) const {
    return measureFile(file, shouldCancel, /*keepIndex=*/true, onHash, {});
}

Result<SegmentMeasurement> VerificationEngine::measureFile(const std::filesystem::path& file,
                                                           const CancelCheck& shouldCancel, bool keepIndex,
                                                           const PacketHashCallback& onHash,
                                                           const PacketObserver& onPacket) const {
    if (shouldCancel && shouldCancel()) {
        return Error{ErrorCode::ProcessCanceled, "Verification was cancelled."};
    }
    SegmentMeasurement measurement;
    measurement.path = file.string();

    std::error_code error;
    if (!std::filesystem::exists(file, error) || error) {
        return measurement;  // exists == false; the caller reports it as a failure
    }
    measurement.exists = true;
    measurement.fileSizeBytes = static_cast<ByteCount>(std::filesystem::file_size(file, error));
    if (error) {
        return Error{ErrorCode::VerificationFailed, "The written part's size could not be measured.",
                     file.string() + ": " + error.message(), "The part was not published."};
    }

    auto model = prober_.probe(file, shouldCancel, /*hashExtradata=*/static_cast<bool>(onHash));
    if (!model.has_value()) {
        if (model.error().code == ErrorCode::ProcessCanceled) {
            return failure<SegmentMeasurement>(model.error());
        }
        return measurement;  // readable == false; the error is reported by the caller
    }
    measurement.readable = true;
    measurement.signatures = signaturesOf(model.value());
    if (model.value().durationResolved.known()) {
        measurement.duration = *model.value().durationResolved.seconds;
        measurement.durationKnown = true;
    }
    PacketSummary summary;
    if (keepIndex) {
        // The merge runner reuses this index for its packet-by-packet checks.
        auto packets = prober_.packetIndex(file, shouldCancel, onHash);
        if (!packets) {
            return packets.error();
        }
        summary.firstVideoPacketIsKeyframe = packets.value().firstVideoPacketIsKeyframe();
        for (const auto& track : packets.value().tracks()) {
            for (const auto& packet : track.packets()) {
                summary.include(packet);
            }
        }
    } else {
        auto scanned = prober_.packetSummary(file, shouldCancel, onPacket);
        if (!scanned) {
            return scanned.error();
        }
        summary = scanned.value();
    }
    measurement.exactPayloadBytes = summary.payloadBytes;
    if (summary.firstPresentation && summary.lastEnd) {
        const auto span = subtractRational(*summary.lastEnd, *summary.firstPresentation);
        if (span.has_value() && (!measurement.durationKnown || compareRational(span.value(), measurement.duration) > 0)) {
            measurement.duration = span.value();
            measurement.durationKnown = true;
        }
    }

    if (shouldCancel && shouldCancel()) {
        return Error{ErrorCode::ProcessCanceled, "Verification was cancelled."};
    }
    if (policy_.requireKeyframeStart) {
        // The scan captured the first video packet across streams in decode
        // order, including untimed and discard packets. Audio-only parts pass.
        measurement.firstVideoPacketChecked = true;
        measurement.firstVideoPacketIsKeyframe = summary.firstVideoPacketIsKeyframe.value_or(true);
    }

    if (policy_.decodeCheck) {
        ProcessSpec spec;
        spec.program = ffmpegPath_;
        spec.arguments = decodeCheckArgs(file.string());
        spec.captureStderr = true;
        ProcessCallbacks callbacks;
        callbacks.shouldCancel = shouldCancel;
        const ProcessResult result = runner_.run(spec, callbacks);
        if (result.canceled) {
            return Error{ErrorCode::ProcessCanceled, "The decode check was cancelled."};
        }
        if (!result.launched) {
            return Error{ErrorCode::FfmpegBinaryMissing, "ffmpeg could not be started for the decode check.",
                         result.launchError, "Install the FFmpeg runtime from Settings."};
        }
        if (result.exitCode != 0) {
            return Error{ErrorCode::DecodeFailed, "The written part failed the decode check.",
                         joinForDisplay(result.stderrTail), "The part was not published."};
        } else {
            measurement.notes.push_back("the decode check passed: the part decodes from start to end");
        }
    }

    if (policy_.contentHashCheck) {
        ProcessSpec spec;
        spec.program = ffmpegPath_;
        spec.arguments = streamHashArgs(file.string());
        spec.captureStdout = true;
        ProcessCallbacks callbacks;
        callbacks.shouldCancel = shouldCancel;
        const ProcessResult result = runner_.run(spec, callbacks);
        if (result.canceled) {
            return Error{ErrorCode::ProcessCanceled, "The content hash check was cancelled."};
        }
        if (result.launched && result.exitCode == 0 && !result.stdoutText.empty()) {
            measurement.contentHash = result.stdoutText;
        } else {
            return Error{ErrorCode::VerificationFailed, "The written part's stream hash could not be computed.",
                         joinForDisplay(result.stderrTail), "The part was not published."};
        }
    }

    return measurement;
}

Result<VerificationResult> VerificationEngine::verifyPart(const SplitPlan& plan, const SegmentPlan& segment,
                                                          const std::filesystem::path& file,
                                                          std::vector<SegmentMeasurement>* measurements,
                                                          const CancelCheck& shouldCancel,
                                                          const PacketObserver& onPacket) const {
    auto measurement = measureFile(file, shouldCancel, /*keepIndex=*/false, {}, onPacket);
    // A split attempt is published, discarded or rewritten after this check.
    // Only the source index is reused for later parts and hash comparisons.
    prober_.forget(file);
    if (!measurement.has_value()) {
        return failure<VerificationResult>(measurement.error());
    }

    if (policy_.contentHashCheck) {
        // Missing and unreadable files return a measurement before the hash pass.
        if (!measurement.value().contentHash) {
            return Error{ErrorCode::VerificationFailed, "The written part could not be read for hash verification.",
                         file.string(), "The part was not published."};
        }
        if (segment.method != SegmentMethod::Copy) {
            return Error{ErrorCode::UnsupportedOperation, "Source hash comparison requires stream-copy mode."};
        }
        auto source = prober_.probeAll(plan.sourcePath, shouldCancel);
        if (!source.has_value()) {
            return failure<VerificationResult>(source.error());
        }
        const auto actual = splitLines(*measurement.value().contentHash);
        std::size_t outputIndex = 0;
        for (const auto& stream : source.value().container.streams) {
            if (!segment.expectedStreamIndexes.empty() &&
                std::find(segment.expectedStreamIndexes.begin(), segment.expectedStreamIndexes.end(), stream.index) ==
                    segment.expectedStreamIndexes.end()) {
                continue;
            }
            const auto* track = source.value().packets.track(stream.index);
            if (track == nullptr || outputIndex >= actual.size()) {
                return Error{ErrorCode::VerificationFailed, "A selected stream could not be compared with the source."};
            }
            StreamTrimRequest trim;
            trim.input = plan.sourcePath;
            trim.output = "-";
            trim.inputStreamIndex = stream.index;
            trim.start = subtractRational(segment.startSeconds, source.value().container.startTime)
                             .value_or(segment.startSeconds);
            trim.seekMode = stream.kind == StreamKind::Video ? StreamTrimRequest::SeekMode::InputKeyframe
                                                            : StreamTrimRequest::SeekMode::OutputPrecise;
            trim.packetCount = track->packetsInRange(segment.startSeconds, segment.endSeconds);
            trim.containerFormat = "streamhash";
            ProcessSpec spec;
            spec.program = ffmpegPath_;
            spec.arguments = trimStreamArgs(trim);
            spec.captureStdout = true;
            ProcessCallbacks callbacks;
            callbacks.shouldCancel = shouldCancel;
            const auto expected = runner_.run(spec, callbacks);
            if (expected.canceled) {
                return Error{ErrorCode::ProcessCanceled, "The source hash check was cancelled."};
            }
            const auto lines = splitLines(expected.stdoutText);
            if (!expected.launched || expected.exitCode != 0 || lines.size() != 1) {
                return Error{ErrorCode::VerificationFailed, "The source stream's hash could not be computed.",
                             joinForDisplay(expected.stderrTail), "The part was not published."};
            }
            const auto expectedComma = lines[0].find(',');
            const auto actualComma = actual[outputIndex].find(',');
            if (expectedComma == std::string::npos || actualComma == std::string::npos ||
                lines[0].substr(expectedComma) != actual[outputIndex].substr(actualComma)) {
                return Error{ErrorCode::VerificationFailed, "The part's stream hash differs from the source range.",
                             "stream " + std::to_string(stream.index), "The part was not published."};
            }
            ++outputIndex;
        }
        if (outputIndex != actual.size()) {
            return Error{ErrorCode::VerificationFailed, "The part has unexpected stream hashes."};
        }
        measurement.value().notes.push_back("every copied stream hash matches its exact source packet range");
    }

    VerificationResult result = evaluateSegment(plan, segment, measurement.value(), policy_);
    if (measurements != nullptr) {
        measurements->push_back(std::move(measurement.value()));
    }
    return result;
}

Result<VerificationResult> VerificationEngine::verifySequence(
    const SplitPlan& plan, const std::vector<SegmentMeasurement>& measurements) const {
    return evaluateSequence(plan, measurements, policy_);
}

} // namespace monosect::core
