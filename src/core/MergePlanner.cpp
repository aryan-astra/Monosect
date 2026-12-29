#include "core/MergePlanner.hpp"

#include "core/Json.hpp"
#include "core/OutputNaming.hpp"
#include "core/ProbeParsing.hpp"
#include "core/Rational.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace monosect::core {
namespace {

[[nodiscard]] JsonValue rationalJson(const Rational& value) {
    JsonValue object = JsonValue::makeObject();
    object.set("num", JsonValue::makeInt(value.numerator));
    object.set("den", JsonValue::makeInt(value.denominator));
    object.set("seconds", JsonValue::makeDouble(value.toDouble()));
    return object;
}

[[nodiscard]] std::string describeSignature(const StreamSignature& signature) {
    return "#" + std::to_string(signature.index) + " " + std::string(streamKindName(signature.kind)) + " " +
           signature.describe();
}

[[nodiscard]] std::string mergeDifference(const StreamSignature& expected, const StreamSignature& actual) {
    if (auto difference = signatureDifference(expected, actual); !difference.empty()) {
        return difference;
    }
    // FFconcat uses the first input's time base for each corresponding stream.
    // A remuxer may choose a new one for the output, so this check belongs here.
    const auto label = [&] {
        return std::string(streamKindName(expected.kind)) + " stream " + std::to_string(expected.index);
    };
    if (!expected.timebase.isPositive() || !actual.timebase.isPositive() ||
        !expected.timebase.isValid() || !actual.timebase.isValid()) {
        if (expected.kind == StreamKind::Audio || expected.kind == StreamKind::Video ||
            expected.kind == StreamKind::Subtitle) {
            return label() + " has no usable time base";
        }
    } else if (expected.timebase != actual.timebase) {
        return label() + " changed time base from " + rationalToString(expected.timebase) + " to " +
               rationalToString(actual.timebase);
    }
    if (expected.kind == StreamKind::Audio) {
        if (!expected.channelLayout.empty() && !actual.channelLayout.empty() &&
            expected.channelLayout != actual.channelLayout) {
            return label() + " changed channel layout from " + expected.channelLayout + " to " + actual.channelLayout;
        }
        if (expected.bitsPerSample && actual.bitsPerSample && expected.bitsPerSample != actual.bitsPerSample) {
            return label() + " changed bit depth from " + std::to_string(*expected.bitsPerSample) + " to " +
                   std::to_string(*actual.bitsPerSample);
        }
    }
    if (expected.kind == StreamKind::Video && expected.level > 0 && actual.level > 0 &&
        expected.level != actual.level) {
        return label() + " changed codec level from " + std::to_string(expected.level) + " to " +
               std::to_string(actual.level);
    }
    return {};
}

} // namespace

MergeCompatibility checkMergeCompatibility(const std::vector<StreamSignature>& reference,
                                          const std::vector<StreamSignature>& candidate,
                                          const std::string& referencePath,
                                          const std::string& candidatePath) {
    MergeCompatibility result;
    if (reference.empty() || candidate.empty()) {
        result.differences.push_back("One of the files reports no streams at all, so there is nothing to join.");
        result.explanation = "A merge needs both files to contain the same streams.";
        return result;
    }
    if (reference.size() != candidate.size()) {
        const std::string here = referencePath.empty() ? std::string("the first file") : referencePath;
        const std::string there = candidatePath.empty() ? std::string("this file") : candidatePath;
        result.differences.push_back("The files do not carry the same streams: " + here + " has " +
                                     std::to_string(reference.size()) + " and " + there + " has " +
                                     std::to_string(candidate.size()) + ".");
        result.explanation = "The files have a different set of streams.";
        return result;
    }

    bool sameKinds = true;
    for (std::size_t i = 0; i < reference.size(); ++i) {
        const StreamSignature& expected = reference[i];
        const StreamSignature& actual = candidate[i];
        sameKinds = sameKinds && expected.kind == actual.kind;
        const std::string difference = mergeDifference(expected, actual);
        if (!difference.empty()) {
            result.differences.push_back(candidatePath.empty() ? difference : candidatePath + ": " + difference);
        }
    }
    if (!sameKinds) {
        result.explanation = "The files have different stream types or a different stream order.";
        return result;
    }

    if (result.differences.empty()) {
        result.compatible = true;
        result.reencodeCouldHelp = false;
        result.explanation = "Every input carries the same streams with the same parameters.";
        return result;
    }

    // Codec/parameter differences can in principle be repaired by re-encoding the
    // differing streams - that changes the media, so it is never the default and
    // it is never done silently.
    result.reencodeCouldHelp = true;
    result.explanation = "The inputs differ in at least one stream parameter, so joining them by copying would "
                         "produce a file whose streams change halfway through.";
    return result;
}

MergeInput MergeInput::from(const MediaModel& model) {
    MergeInput input;
    input.path = model.path;
    input.fileSize = model.fileSize;
    input.formatNames = model.formatNames;
    input.chapterCount = model.chapters.size();
    input.signatures = signaturesOf(model);
    for (const auto& tag : model.tags) {
        if (tag.first == "title") {
            input.title = tag.second;
        }
    }
    for (const auto& signature : input.signatures) {
        if (signature.kind == StreamKind::Attachment) {
            ++input.attachmentCount;
        }
    }
    if (model.durationResolved.known()) {
        input.duration = *model.durationResolved.seconds;
        input.durationKnown = true;
    }
    return input;
}

Result<MergePlan> planMerge(const std::vector<MediaModel>& models, const std::string& outputPath) {
    std::vector<MergeInput> inputs;
    inputs.reserve(models.size());
    for (const auto& model : models) {
        inputs.push_back(MergeInput::from(model));
    }
    return planMergeInputs(std::move(inputs), outputPath);
}

Result<MergePlan> planMergeInputs(std::vector<MergeInput> inputs, const std::string& outputPath) {
    if (inputs.size() < 2) {
        return failure<MergePlan>(Error{ErrorCode::ConstraintInvalid, "A merge needs at least two files.",
                                        "got " + std::to_string(inputs.size()),
                                        "Add another file to the merge list."});
    }

    MergePlan plan;
    plan.outputPath = outputPath;
    plan.inputs = std::move(inputs);

    // Compatibility: every file against the first one.  Comparing each file to
    // the reference (not to its neighbour) means one bad file is reported once,
    // against the file that defines the stream layout.
    plan.expectedSignatures = plan.inputs.front().signatures;
    const bool samePacketFormat =
        std::all_of(plan.inputs.begin(), plan.inputs.end(),
                    [](const MergeInput& input) { return isMatroskaFormat(input.formatNames); }) ||
        std::all_of(plan.inputs.begin(), plan.inputs.end(),
                    [](const MergeInput& input) { return isIsoBaseMediaFormat(input.formatNames); });
    bool hasH264 = false;
    bool knownHeaders = true;
    bool allCompatible = true;
    bool reencodeCouldHelp = true;
    for (std::size_t i = 1; i < plan.inputs.size(); ++i) {
        MergeCompatibility check = checkMergeCompatibility(plan.expectedSignatures, plan.inputs[i].signatures,
                                                           plan.inputs.front().path, plan.inputs[i].path);
        // FFconcat's Annex B conversion can insert parameter sets at every IDR,
        // including keyframes inside a part. Bypass it only for matching headers.
        if (samePacketFormat && check.compatible) {
            for (std::size_t j = 0; j < plan.expectedSignatures.size(); ++j) {
                const auto& expected = plan.expectedSignatures[j];
                if (expected.codecName != "h264") {
                    continue;
                }
                hasH264 = true;
                const auto& actual = plan.inputs[i].signatures[j];
                if (expected.extradataHash.empty() || actual.extradataHash.empty()) {
                    knownHeaders = false;
                } else if (expected.extradataHash != actual.extradataHash) {
                    check.compatible = false;
                    check.reencodeCouldHelp = true;
                    check.differences.push_back(plan.inputs[i].path + " has different H.264 decoder settings for stream " +
                                                std::to_string(expected.index) + ".");
                }
            }
        }
        if (!check.compatible) {
            allCompatible = false;
            reencodeCouldHelp = reencodeCouldHelp && check.reencodeCouldHelp;
            for (std::string& difference : check.differences) {
                plan.compatibility.differences.push_back(std::move(difference));
            }
        }
    }

    plan.compatibility.compatible = allCompatible;
    plan.preserveH264Packets = allCompatible && hasH264 && knownHeaders;
    plan.compatibility.reencodeCouldHelp = !allCompatible && reencodeCouldHelp;
    plan.compatibility.explanation = allCompatible
                                         ? "Every input carries the same streams with the same parameters."
                                         : "The inputs are not interchangeable; see the differences below.";

    // Duration and container.
    bool durationKnown = true;
    Rational total{0, 1};
    for (const MergeInput& input : plan.inputs) {
        if (!validConcatPath(input.path)) {
            return Error{ErrorCode::ConstraintInvalid, "A merge input has an invalid file name.", {},
                         "Choose a file name without line breaks or null characters."};
        }
        plan.expectedPayloadBytes = saturatingAdd(plan.expectedPayloadBytes, input.fileSize);
        if (!durationKnown || !input.durationKnown) {
            durationKnown = false;
            continue;
        }
        auto sum = addRational(total, input.duration);
        if (!sum.has_value()) {
            durationKnown = false;
            continue;
        }
        total = sum.value();
    }
    plan.expectedDuration = durationKnown ? total : Rational{};
    plan.expectedDurationKnown = durationKnown;

    // The extension is decided here; the matching FFmpeg container name is filled
    // in by the engine (core does not know FFmpeg's own naming).
    plan.outputExtension = extensionForFormat(plan.inputs.front().formatNames, plan.inputs.front().path);

    // Container differences are reported, not silently repaired: a merge always
    // writes the container of the *first* input.
    for (std::size_t i = 1; i < plan.inputs.size(); ++i) {
        if (plan.inputs[i].formatNames != plan.inputs.front().formatNames) {
            plan.warnings.push_back("The inputs are not the same container (" + plan.inputs.front().formatNames +
                                    " against " + plan.inputs[i].formatNames +
                                    "); the merged file uses the first file's container, " + plan.outputExtension +
                                    ".");
            break;
        }
    }
    for (const MergeInput& input : plan.inputs) {
        if (input.chapterCount > 0) {
            plan.warnings.push_back("The inputs contain chapters. The merge does not rebuild chapter markers "
                                    "on the combined timeline.");
            break;
        }
    }

    if (!allCompatible) {
        plan.planned = false;
        plan.failureExplanation = "The files cannot be joined by copying. " + plan.compatibility.differences.front();
        if (plan.failureExplanation.back() != '.') {
            plan.failureExplanation += '.';
        }
        if (!reencodeCouldHelp) {
            plan.failureExplanation += " Re-encoding cannot repair a different set of streams.";
        } else {
            plan.failureExplanation += " MonoSect does not silently re-encode a merge; the files would have to be "
                                       "converted to a common format first.";
        }
        return plan;
    }

    const auto dot = outputPath.find_last_of('.');
    std::string suffix = dot == std::string::npos ? "" : outputPath.substr(dot + 1);
    std::transform(suffix.begin(), suffix.end(), suffix.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (suffix != plan.outputExtension) {
        plan.failureExplanation = "Use a ." + plan.outputExtension +
            " file name to match the first input. Merging keeps its container format.";
        return plan;
    }

    plan.planned = true;
    return plan;
}

bool validConcatPath(std::string_view path) {
    return !path.empty() && path.find_first_of("\r\n\0", 0, 3) == std::string_view::npos;
}

namespace {
constexpr std::string_view manifestHeader = "ffconcat version 1.0\n";

bool writeConcatPath(std::ostream& stream, std::string_view path) {
    if (!validConcatPath(path)) {
        return false;
    }
    stream << "file '";
    auto quote = path.find('\'');
    while (quote != std::string_view::npos) {
        stream << path.substr(0, quote) << "'\\''";
        path.remove_prefix(quote + 1);
        quote = path.find('\'');
    }
    stream << path << "'\n";
    return stream.good();
}
} // namespace

bool writeConcatManifest(std::ostream& stream, const std::vector<MergeInput>& inputs) {
    stream << manifestHeader;
    for (const auto& input : inputs) {
        if (!writeConcatPath(stream, input.path)) {
            return false;
        }
    }
    return stream.good();
}

std::string concatManifestContents(const std::vector<std::string>& paths) {
    std::ostringstream stream;
    stream << manifestHeader;
    for (const auto& path : paths) {
        if (!writeConcatPath(stream, path)) {
            return {};
        }
    }
    return std::move(stream).str();
}

std::string uniqueManifestName(std::string_view token) {
    std::string safe;
    for (char c : token) {
        const bool allowed = std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '-' || c == '_';
        safe += allowed ? c : '_';
    }
    if (safe.empty()) {
        safe = "job";
    }
    return ".monosect-merge-" + safe + ".ffconcat";
}

std::string MergePlan::describe() const {
    std::string text;
    if (!planned) {
        return "The merge could not be planned: " + failureExplanation;
    }
    text += "Merge plan for " + std::to_string(inputs.size()) + " file(s)\n";
    for (const MergeInput& input : inputs) {
        text += "  " + input.path + ": " + formatBytesShort(input.fileSize) + ", " +
                (input.durationKnown ? formatDuration(input.duration) : std::string("duration unknown")) + ", " +
                friendlyFormatName(input.formatNames) + "\n";
    }
    text += "  output: " + outputPath + " (" + outputExtension + ")\n";
    text += "  streams: " + std::to_string(expectedSignatures.size()) + " (copied without re-encoding)\n";
    if (expectedDurationKnown) {
        text += "  expected duration: " + formatDuration(expectedDuration) + " (the sum of the parts)\n";
    } else {
        text += "  expected duration: unknown, because at least one input has no trustworthy duration\n";
    }
    text += "  combined input size: " + formatBytesShort(expectedPayloadBytes) +
            " (the output container can change this)\n";
    for (const std::string& warning : warnings) {
        text += "  warning: " + warning + "\n";
    }
    for (const std::string& note : notes) {
        text += "  note: " + note + "\n";
    }
    return text;
}

std::string MergePlan::toJson() const {
    JsonValue root = JsonValue::makeObject();
    root.set("planned", JsonValue::makeBool(planned));
    if (!planned) {
        root.set("failure", JsonValue::makeString(failureExplanation));
    }
    root.set("output_path", JsonValue::makeString(outputPath));
    root.set("output_extension", JsonValue::makeString(outputExtension));
    root.set("container_format", JsonValue::makeString(containerFormat));
    root.set("compatible", JsonValue::makeBool(compatibility.compatible));
    root.set("reencode_could_help", JsonValue::makeBool(compatibility.reencodeCouldHelp));
    root.set("expected_duration_known", JsonValue::makeBool(expectedDurationKnown));
    root.set("expected_duration", rationalJson(expectedDuration));
    root.set("expected_payload_bytes", JsonValue::makeInt(expectedPayloadBytes));

    JsonValue inputsJson = JsonValue::makeArray();
    for (const MergeInput& input : inputs) {
        JsonValue item = JsonValue::makeObject();
        item.set("path", JsonValue::makeString(input.path));
        item.set("bytes", JsonValue::makeInt(input.fileSize));
        item.set("duration_known", JsonValue::makeBool(input.durationKnown));
        item.set("duration", rationalJson(input.duration));
        item.set("format", JsonValue::makeString(input.formatNames));
        item.set("stream_count", JsonValue::makeInt(static_cast<std::int64_t>(input.signatures.size())));
        inputsJson.push(std::move(item));
    }
    root.set("inputs", std::move(inputsJson));

    JsonValue signaturesJson = JsonValue::makeArray();
    for (const StreamSignature& signature : expectedSignatures) {
        JsonValue item = JsonValue::makeObject();
        item.set("index", JsonValue::makeInt(signature.index));
        item.set("kind", JsonValue::makeString(streamKindName(signature.kind)));
        item.set("codec", JsonValue::makeString(signature.codecName));
        item.set("profile", JsonValue::makeString(signature.profile));
        item.set("level", JsonValue::makeInt(signature.level));
        item.set("width", JsonValue::makeInt(signature.width));
        item.set("height", JsonValue::makeInt(signature.height));
        item.set("pixel_format", JsonValue::makeString(signature.pixelFormat));
        item.set("timebase", JsonValue::makeString(rationalToString(signature.timebase)));
        item.set("description", JsonValue::makeString(describeSignature(signature)));
        signaturesJson.push(std::move(item));
    }
    root.set("expected_signatures", std::move(signaturesJson));

    JsonValue differencesJson = JsonValue::makeArray();
    for (const std::string& difference : compatibility.differences) {
        differencesJson.push(JsonValue::makeString(difference));
    }
    root.set("differences", std::move(differencesJson));

    JsonValue warningsJson = JsonValue::makeArray();
    for (const std::string& warning : warnings) {
        warningsJson.push(JsonValue::makeString(warning));
    }
    root.set("warnings", std::move(warningsJson));
    return root.dump();
}

} // namespace monosect::core
