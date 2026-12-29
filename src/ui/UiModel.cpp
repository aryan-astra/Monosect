#include "ui/UiModel.hpp"

#include "core/Bytes.hpp"
#include "core/ResourcePolicy.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

namespace monosect::core {
namespace {

std::string percentValue(double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.0f%%", value);
    return buffer;
}

} // namespace

std::string percentText(const MeasuredValue& value) {
    if (!value.known) {
        return "n/a";
    }
    return percentValue(value.value);
}

std::string bytesPerSecondText(const MeasuredValue& value) {
    if (!value.known) {
        return "n/a";
    }
    return formatBytesShort(static_cast<ByteCount>(value.value)) + "/s";
}

std::string UiModel::meterText(const MeasuredValue& value, const char* unit, int decimals) {
    if (!value.known) {
        // The reason is shown as a tooltip, not invented as a number.
        return "n/a";
    }
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.*f %s", decimals, value.value, unit);
    return buffer;
}

std::string UiModel::constraintHeadline(const UserConstraint& constraint) {
    if (!constraint.hasAnyHardLimit() && !constraint.splitAtSeconds.has_value()) {
        return "no limits set";
    }
    return describeConstraint(constraint);
}

std::string UiModel::limitExplanation(const UserConstraint& constraint) {
    if (!constraint.hasSizeLimit()) {
        return constraint.hasDurationLimit()
                   ? "No size limit: parts are bounded by time only."
                   : "No limit is set, so a single part would contain the whole file.";
    }
    std::string text = "The limit is stored as an exact byte count: ";
    text.append(formatBytesExact(constraint.size->maxBytes));
    if (constraint.size->minBytes.has_value()) {
        text.append(" (aiming for at least ");
        text.append(formatBytesExact(*constraint.size->minBytes));
        text.append(" so that parts are not needlessly small)");
    }
    text.append(". No part is ever published above it.");
    return text;
}

const HelpTopic* UiModel::helpForConstraint(const UserConstraint& constraint) {
    if (constraint.preservation == PreservationMode::SmartCut) {
        return HelpContent::find(HelpTopicId::SmartCut);
    }
    if (constraint.hasSizeLimit()) {
        return HelpContent::find(HelpTopicId::SizeLimit);
    }
    if (constraint.hasDurationLimit()) {
        return HelpContent::find(HelpTopicId::DurationLimit);
    }
    return HelpContent::find(HelpTopicId::FirstRun);
}

bool UiModel::boundaryIsExact(const SegmentPlan& segment) {
    // The plan records whether an exact boundary exists; the UI must not derive
    // its own answer from a rounded display value.
    if (!segment.startBoundary.exact) {
        return false;
    }
    // ... and it must actually be exact: the two times have to be equal.
    return compareRational(segment.startBoundary.actualSeconds, segment.startSeconds) == 0 &&
           (!segment.startBoundary.requested ||
            compareRational(segment.startBoundary.requestedSeconds, segment.startBoundary.actualSeconds) == 0);
}

UiModel::PartLine UiModel::partLine(const SegmentPlan& segment) {
    PartLine line;
    line.index = segment.index;
    line.range = formatDuration(segment.startSeconds) + " - " + formatDuration(segment.endSeconds);
    line.size = formatBytesShort(segment.predictedFileBytes) + " (" +
                formatBytesExact(segment.predictedFileBytes) + " predicted)";
    line.method = segmentMethodName(segment.method);
    line.exactBoundary = boundaryIsExact(segment);
    if (!segment.startBoundary.requested) {
        line.boundary = "start of the file";
        line.cut = "File start";
    } else {
        line.cut = line.exactBoundary ? "Exact" : "Adjusted";
        line.boundary = "requested " + formatDuration(segment.startBoundary.requestedSeconds) + ", actual " +
                        formatDuration(segment.startBoundary.actualSeconds);
        const Rational delta = subtractRational(segment.startBoundary.actualSeconds,
                                                segment.startBoundary.requestedSeconds)
                                   .value_or(Rational{0, 1});
        if (!delta.isZero()) {
            const bool late = delta.isPositive();
            const Rational magnitude = late ? delta : Rational{-delta.numerator, delta.denominator};
            line.cut = formatDuration(magnitude) + (late ? " later" : " earlier");
            line.boundary += " (" + std::string(late ? "later" : "earlier") + " by " +
                             formatDuration(magnitude) + ")";
        }
    }
    return line;
}

std::optional<std::size_t> UiModel::timelinePart(const SplitPlan& plan, double fraction) {
    if (plan.segments.empty() || !std::isfinite(fraction)) { return {}; }
    const auto& parts = plan.segments;
    const auto first = parts.front().startSeconds;
    const auto last = parts.back().endSeconds;
    if (!first.isValid() || !last.isValid() || last.toDouble() <= first.toDouble()) { return {}; }
    const double position = std::lerp(first.toDouble(), last.toDouble(), std::clamp(fraction, 0.0, 1.0));
    const auto it = std::upper_bound(parts.begin(), parts.end(), position, [](double time, const SegmentPlan& part) {
        return time < part.endSeconds.toDouble();
    });
    return std::min(parts.size() - 1, static_cast<std::size_t>(it - parts.begin()));
}

std::string UiModel::planSummary(const SplitPlan& plan) {
    if (!plan.planned) {
        return "Not planned: " + plan.failureExplanation;
    }
    const auto count = plan.segments.size();
    std::string text = std::to_string(count) + (count == 1 ? " part" : " parts");
    if (count != 0) {
        text += ". Largest estimate " + formatBytesShort(plan.largestPredictedBytes()) + ".";
    }
    if (plan.constraint.hasSizeLimit()) {
        text += " Size limit " + formatBytesExact(plan.constraint.size->maxBytes) + ".";
        if (!plan.respectsHardSizeLimit()) { text += " A part exceeds this limit."; }
    }
    if (plan.constraint.hasDurationLimit()) {
        text += " Duration limit " + formatDuration(plan.constraint.duration->maxSeconds) + ".";
        if (!plan.respectsHardDurationLimit()) { text += " A part exceeds this duration."; }
    }
    if (plan.sizeModel.calibrated()) {
        text += " Based on measured overhead from " + std::to_string(plan.sizeModel.observationCount()) + " samples.";
    }
    return text;
}

std::vector<std::string> UiModel::planCaveats(const SplitPlan& plan) {
    std::vector<std::string> caveats;
    if (!plan.planned) {
        caveats.push_back(plan.failureExplanation);
        return caveats;
    }
    for (const SegmentPlan& segment : plan.segments) {
        if (segment.method == SegmentMethod::SmartCut) {
            std::string text = "part " + std::to_string(segment.index) + ": the region ";
            bool first = true;
            for (const ReencodeRegion& region : segment.reencodeRegions) {
                if (!first) {
                    text.append(", ");
                }
                text.append(formatDuration(region.startSeconds)).append(" - ").append(formatDuration(region.endSeconds));
                first = false;
            }
            text.append(" is re-encoded (copied elsewhere).");
            caveats.push_back(text);
        } else if (segment.method == SegmentMethod::ReEncode) {
            caveats.push_back("part " + std::to_string(segment.index) + ": the whole part is re-encoded.");
        }
        if (segment.startBoundary.requested && !boundaryIsExact(segment)) {
            caveats.push_back("part " + std::to_string(segment.index) + ": the cut is not exactly where the limit "
                              "asked for it - " + segment.startBoundary.explanation);
        }
    }
    return caveats;
}

JobStatusLine UiModel::verificationLine(const VerificationResult& result) {
    JobStatusLine line;
    if (result.passed) {
        line.headline = "Verified";
        line.detail = result.summary.empty() ? "every check passed" : result.summary;
        line.tone = StatusTone::Good;
        return line;
    }
    line.headline = "Not verified";
    line.tone = StatusTone::Bad;
    std::string first;
    for (const VerificationFinding& finding : result.findings) {
        if (finding.severity == FindingSeverity::Error) {
            first = finding.message;
            break;
        }
    }
    line.detail = first.empty() ? result.summary : first;
    return line;
}

JobStatusLine UiModel::jobLine(const std::string& message, bool succeeded, bool canceled, bool verified) {
    JobStatusLine line;
    line.detail = message;
    if (canceled) {
        line.headline = "Cancelled";
        line.tone = StatusTone::Warning;
        return line;
    }
    if (!succeeded) {
        line.headline = "Failed";
        line.tone = StatusTone::Bad;
        return line;
    }
    if (!verified) {
        // A job that claims success without a verification result would be
        // claiming something that was not checked.
        line.headline = "Finished (not verified)";
        line.tone = StatusTone::Warning;
        return line;
    }
    line.headline = "Finished and verified";
    line.tone = StatusTone::Good;
    return line;
}

ProgressView UiModel::progress(int partsDone, int partsTotal, double bytesWritten,
                               std::optional<double> remainingSeconds) {
    ProgressView view;
    partsTotal = std::max(0, partsTotal);
    partsDone = std::clamp(partsDone, 0, partsTotal);
    view.partsDone = partsDone;
    view.partsTotal = partsTotal;
    // describe() converts these display values to integer bytes and milliseconds.
    if (bytesWritten > 0.0 && bytesWritten < static_cast<double>(std::numeric_limits<ByteCount>::max())) {
        view.bytesWritten = bytesWritten;
    }
    view.fraction = partsTotal > 0 ? static_cast<double>(partsDone) / partsTotal : 0.0;
    if (partsTotal > 0 && partsDone >= partsTotal) {
        // There is no remaining work to estimate once every part is done.
    } else if (partsTotal == 0) {
        view.etaExplanation = "The number of parts is not known yet.";
    } else if (remainingSeconds && *remainingSeconds >= 0.0 &&
               *remainingSeconds < static_cast<double>(std::numeric_limits<std::int64_t>::max()) / 1000.0) {
        view.secondsRemaining = remainingSeconds;
    } else if (partsDone == 0) {
        view.etaExplanation = "No part has finished yet, so a time estimate would be a guess.";
    } else {
        view.etaExplanation = "The remaining parts have no trustworthy duration yet.";
    }
    return view;
}

std::string ProgressView::describe() const {
    if (partsTotal == 0) {
        return "no part count yet";
    }
    std::string text = std::to_string(partsDone) + " of " + std::to_string(partsTotal) + " part(s) done";
    if (bytesWritten > 0.0) {
        text.append(", ");
        text.append(formatBytesShort(static_cast<ByteCount>(bytesWritten)));
        text.append(" written");
    }
    if (secondsRemaining.has_value()) {
        text.append(", about ");
        text.append(formatDuration(Rational{static_cast<std::int64_t>(*secondsRemaining * 1000 + 0.5), 1000}));
        text.append(" remaining");
    } else if (!etaExplanation.empty()) {
        text.append(" (no estimate: ");
        text.append(etaExplanation);
        text.append(")");
    }
    return text;
}

std::string UiModel::resourcePolicySummary(const ResourcePolicy& policy) {
    std::string text = resourceModeName(policy.mode);
    text.append(": ");
    text.append(std::to_string(policy.encoderThreads));
    text.append(" encoder thread(s)");
    if (policy.filterThreads > 0) {
        text.append(", ");
        text.append(std::to_string(policy.filterThreads));
        text.append(" filter thread(s)");
    }
    if (policy.useGpuEncoder && !policy.gpuEncoder.empty()) {
        text.append(", GPU encoder ");
        text.append(policy.gpuEncoder);
    }
    text.append(". ");
    text.append(policy.rationale);
    return text;
}

} // namespace monosect::core
