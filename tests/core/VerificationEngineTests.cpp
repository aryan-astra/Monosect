#include "TestSupport.hpp"
#include "engine/JobRunner.hpp"
#include "engine/JobStore.hpp"
#include "engine/MergeRunner.hpp"
#include "engine/VerificationEngine.hpp"

#include <algorithm>
#include <fstream>

using namespace monosect::core;

namespace {
struct TemporaryPart {
    std::filesystem::path directory = std::filesystem::temp_directory_path() / makeJobId();
    std::filesystem::path file = directory / "part.wav";
    TemporaryPart() {
        std::filesystem::create_directory(directory);
        std::ofstream(file).put('x');
    }
    ~TemporaryPart() {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }
};

class VerificationRunner final : public IProcessRunner {
public:
    int calls = 0;
    int checkExitCode = 0;
    bool cancel = false;
    bool emptyHash = false;
    bool mismatch = false;
    int packetDuration = 48000;
    int cancelProbeCall = 0;
    std::string containerJson;
    std::string packetJson;
    std::string mergedPacketJson;
    std::string mergedPath;
    std::string mergedBytes;
    std::vector<std::string> mergedFrameLines;
    std::vector<std::string> inputFrameLines;
    ProcessResult run(const ProcessSpec& spec, const ProcessCallbacks& callbacks) override {
        ++calls;
        ProcessResult result;
        result.launched = true;
        result.exitCode = 0;
        if (spec.program == "ffprobe") {
            if (calls == cancelProbeCall && callbacks.shouldCancel) {
                result.canceled = true;
                result.exitCode = 1;
                return result;
            }
            result.stdoutText = R"({"format":{"format_name":"wav","duration":"1"},"streams":[{"index":0,"codec_type":"audio","codec_name":"pcm_s16le","time_base":"1/48000","sample_rate":"48000","channels":1}]})";
            if (!containerJson.empty()) {
                result.stdoutText = containerJson;
            }
            if (std::find(spec.arguments.begin(), spec.arguments.end(), "-show_packets") != spec.arguments.end()) {
                result.stdoutText = "{\"packets\":[{\"stream_index\":0,\"pts\":0,\"duration\":" +
                                    std::to_string(packetDuration) + ",\"size\":1,\"pos\":0}]}";
                if (!packetJson.empty()) {
                    result.stdoutText = packetJson;
                }
                if (spec.arguments.back() == mergedPath) {
                    result.stdoutText = mergedPacketJson;
                }
                if (spec.onStdoutBytes) {
                    spec.onStdoutBytes(result.stdoutText.data(), result.stdoutText.size());
                    result.stdoutText.clear();
                }
            }
        } else if (std::find(spec.arguments.begin(), spec.arguments.end(), "framemd5") != spec.arguments.end()) {
            // Simulate a capped capture. Only the callback receives every frame.
            result.stdoutText = "#hash: SHA256\n";
            if (callbacks.onStdoutLine) {
                callbacks.onStdoutLine("#hash: SHA256");
                const bool merged = std::find(spec.arguments.begin(), spec.arguments.end(), mergedPath) != spec.arguments.end();
                for (const auto& line : merged ? mergedFrameLines : inputFrameLines) {
                    callbacks.onStdoutLine(line);
                }
            }
        } else if (std::find(spec.arguments.begin(), spec.arguments.end(), "null") != spec.arguments.end()) {
            result.exitCode = checkExitCode;
            result.canceled = cancel;
        } else if (!mergedPacketJson.empty()) {
            mergedPath = spec.arguments.back();
            std::ofstream(mergedPath, std::ios::binary) << mergedBytes;
        } else {
            result.exitCode = checkExitCode;
            result.canceled = cancel;
            const bool source = std::any_of(spec.arguments.begin(), spec.arguments.end(), [](const std::string& arg) { return arg.ends_with("source.wav"); });
            result.stdoutText = emptyHash ? "" : (source && mismatch ? "0,a,SHA256=different\n" : "0,a,SHA256=same\n");
        }
        return result;
    }
    void terminateAll() override {}
};

// Four independent one-second packets in a single Matroska track. The trim
// command controls the payload, while the mux overhead is fixed per output.
class CopySplitRunner final : public IProcessRunner {
public:
    ByteCount packetBytes = 40000;
    ByteCount overhead = 30000;
    std::vector<int> attempts;

    ProcessResult run(const ProcessSpec& spec, const ProcessCallbacks& callbacks) override {
        if (spec.program == "ffprobe") {
            const int count = attempts.empty() ? 4 : attempts.back();
            VerificationRunner probe;
            probe.containerJson = R"({"format":{"format_name":"matroska","duration":")" +
                                  std::to_string(count) + R"("},"streams":[
                {"index":0,"codec_type":"video","codec_name":"h264","time_base":"1/25"}]})";
            probe.packetJson = R"({"packets":[)";
            for (int i = 0; i < count; ++i) {
                if (i) { probe.packetJson += ","; }
                probe.packetJson += R"({"stream_index":0,"flags":"K__","duration":25,"pts":)" +
                                    std::to_string(25 * i) + R"(,"size":)" + std::to_string(packetBytes) + "}";
            }
            probe.packetJson += "]}";
            return probe.run(spec, callbacks);
        }
        const auto count = std::find(spec.arguments.begin(), spec.arguments.end(), "-frames:0");
        if (count == spec.arguments.end() || count + 1 == spec.arguments.end()) { return {}; }
        attempts.push_back(std::stoi(*(count + 1)));
        std::ofstream(spec.arguments.back(), std::ios::binary).put('x');
        std::filesystem::resize_file(spec.arguments.back(), attempts.back() * packetBytes + overhead);
        ProcessResult result;
        result.launched = true;
        result.exitCode = 0;
        return result;
    }
    void terminateAll() override {}
};
}

MONOSECT_TEST(an_unmeasurable_part_size_is_an_error_before_probing) {
    TemporaryPart part;
    VerificationRunner runner;
    FFprobeService probe(runner, "ffprobe");
    VerificationEngine verifier(probe, runner, "ffmpeg", {});
    CHECK(!verifier.measure(part.directory).has_value());
    CHECK_EQ(0, runner.calls);
}

MONOSECT_TEST(cancelled_probes_never_cache_incomplete_results_or_mark_parts_unreadable) {
    TemporaryPart part;
    VerificationRunner runner;
    FFprobeService probe(runner, "ffprobe");
    VerificationEngine verifier(probe, runner, "ffmpeg", {});
    const auto active = [] { return false; };
    runner.cancelProbeCall = 1;
    const auto container = verifier.measure(part.file, active);
    CHECK(!container && container.error().code == ErrorCode::ProcessCanceled);
    runner.cancelProbeCall = 3;
    const auto packets = probe.probeAll(part.file, active);
    CHECK(!packets && packets.error().code == ErrorCode::ProcessCanceled);
    CHECK(probe.probeAll(part.file, active).has_value());
    CHECK_EQ(4, runner.calls);
    const auto cached = probe.probeAll(part.file, [] { return true; });
    CHECK(!cached && cached.error().code == ErrorCode::ProcessCanceled);
    CHECK_EQ(4, runner.calls);
}

MONOSECT_TEST(keyframe_verification_reuses_the_packet_scan_and_honors_cancellation) {
    TemporaryPart part;
    VerificationRunner runner;
    FFprobeService probe(runner, "ffprobe");
    VerificationEngine verifier(probe, runner, "ffmpeg", {});
    const auto early = verifier.measure(part.file, [] { return true; });
    CHECK(!early.has_value() && early.error().code == ErrorCode::ProcessCanceled);
    CHECK_EQ(0, runner.calls);
    runner.cancelProbeCall = 2;
    const auto interrupted = verifier.measure(part.file, [] { return false; });
    CHECK(!interrupted.has_value() && interrupted.error().code == ErrorCode::ProcessCanceled);
    const auto audio = verifier.measure(part.file);
    CHECK(audio && audio.value().firstVideoPacketChecked && audio.value().firstVideoPacketIsKeyframe);
    CHECK_EQ(3, runner.calls);
    CHECK(verifier.measure(part.file).has_value());
    CHECK_EQ(3, runner.calls);
}

MONOSECT_TEST(first_video_packet_uses_demux_order_even_for_discarded_or_untimed_packets) {
    TemporaryPart part;
    VerificationRunner runner;
    FFprobeService probe(runner, "ffprobe");
    VerificationEngine verifier(probe, runner, "ffmpeg", {});
    runner.containerJson = R"({"streams":[
        {"index":0,"codec_type":"audio","time_base":"1/48000"},
        {"index":1,"codec_type":"video","time_base":"1/25"},
        {"index":7,"codec_type":"video","time_base":"1/25"}]})";
    runner.packetJson = R"({"packets":[
        {"stream_index":0,"size":1,"flags":"K__","pts":0},
        {"stream_index":7,"size":3,"flags":"_D_"},
        {"stream_index":1,"size":4,"flags":"K__","pts":0},
        {"stream_index":7,"size":4,"flags":"K__","pts":0}]})";
    const auto rejected = verifier.measure(part.file);
    CHECK(rejected && rejected.value().firstVideoPacketChecked && !rejected.value().firstVideoPacketIsKeyframe);
    CHECK_EQ(2, runner.calls);
    probe.clearCache();
    runner.packetJson = R"({"packets":[
        {"stream_index":7,"size":3,"flags":"K__","pts":2,"dts":-1},
        {"stream_index":7,"size":4,"flags":"___","pts":0,"dts":0}]})";
    const auto accepted = verifier.measure(part.file);
    CHECK(accepted && accepted.value().firstVideoPacketIsKeyframe);
    CHECK_EQ(4, runner.calls);
}

MONOSECT_TEST(a_requested_decode_failure_or_cancellation_cannot_verify) {
    TemporaryPart part;
    VerificationRunner runner;
    FFprobeService probe(runner, "ffprobe");
    VerificationPolicy policy;
    policy.requireKeyframeStart = false;
    policy.decodeCheck = true;
    VerificationEngine verifier(probe, runner, "ffmpeg", policy);
    runner.checkExitCode = 1;
    const auto failed = verifier.measure(part.file);
    CHECK(!failed.has_value());
    CHECK(failed.error().code == ErrorCode::DecodeFailed);
    runner.cancel = true;
    const auto cancelled = verifier.measure(part.file);
    CHECK(!cancelled.has_value());
    CHECK(cancelled.error().code == ErrorCode::ProcessCanceled);
    runner.cancel = false;
    runner.checkExitCode = 0;
    CHECK(verifier.measure(part.file).has_value());
}

MONOSECT_TEST(a_requested_hash_must_exist_and_match_even_on_the_last_part) {
    TemporaryPart part;
    VerificationRunner runner;
    FFprobeService probe(runner, "ffprobe");
    VerificationPolicy policy;
    policy.requireKeyframeStart = false;
    policy.checkStreamSignatures = false;
    policy.contentHashCheck = true;
    VerificationEngine verifier(probe, runner, "ffmpeg", policy);
    SplitPlan plan;
    plan.sourcePath = (part.directory / "source.wav").string();
    std::ofstream(plan.sourcePath).put('s');
    SegmentPlan segment;
    segment.method = SegmentMethod::Copy;
    segment.endSeconds = Rational{1, 1};
    segment.endsAtSourceEnd = true;
    runner.emptyHash = true;
    CHECK(!verifier.verifyPart(plan, segment, part.file, nullptr).has_value());
    runner.emptyHash = false;
    runner.mismatch = true;
    CHECK(!verifier.verifyPart(plan, segment, part.file, nullptr).has_value());
    runner.mismatch = false;
    const auto checked = verifier.verifyPart(plan, segment, part.file, nullptr);
    CHECK(checked.has_value());
    CHECK(checked.value().passed);
    segment.method = SegmentMethod::ReEncode;
    CHECK(!verifier.verifyPart(plan, segment, part.file, nullptr).has_value());
}

MONOSECT_TEST(missing_and_unreadable_parts_fail_hash_verification_before_probing_the_source) {
    TemporaryPart part;
    VerificationRunner runner;
    FFprobeService probe(runner, "ffprobe");
    VerificationPolicy policy;
    policy.contentHashCheck = true;
    VerificationEngine verifier(probe, runner, "ffmpeg", policy);
    SplitPlan plan;
    plan.sourcePath = (part.directory / "source.wav").string();
    std::ofstream(plan.sourcePath).put('s');
    SegmentPlan segment;
    segment.method = SegmentMethod::Copy;
    const auto missing = verifier.verifyPart(plan, segment, part.directory / "missing.wav", nullptr);
    CHECK(!missing && missing.error().code == ErrorCode::VerificationFailed);
    CHECK_EQ(0, runner.calls);
    runner.containerJson = "{}";
    const auto unreadable = verifier.verifyPart(plan, segment, part.file, nullptr);
    CHECK(!unreadable && unreadable.error().code == ErrorCode::VerificationFailed);
    CHECK_EQ(1, runner.calls);
}

MONOSECT_TEST(packet_duration_cannot_be_hidden_by_shorter_container_metadata) {
    TemporaryPart part;
    VerificationRunner runner;
    runner.packetDuration = 96000;
    FFprobeService probe(runner, "ffprobe");
    VerificationPolicy policy;
    policy.requireKeyframeStart = false;
    VerificationEngine verifier(probe, runner, "ffmpeg", policy);
    const auto measured = verifier.measure(part.file);
    CHECK(measured.has_value());
    CHECK(measured.value().durationKnown);
    CHECK_EQ((Rational{2, 1}), measured.value().duration);
}

MONOSECT_TEST(split_measurement_matches_the_full_index_and_observes_packets_in_demux_order) {
    TemporaryPart part;
    VerificationRunner runner;
    runner.containerJson = R"({"format":{"duration":"1"},"streams":[
        {"index":0,"codec_type":"audio","time_base":"1/48000"},
        {"index":1,"codec_type":"video","time_base":"1/25"},
        {"index":7,"codec_type":"video","time_base":"1/25"}]})";
    runner.packetJson = R"({"packets":[
        { "stream_index": 7, "size": "2", "flags": "_D_" },
        { "stream_index": 1, "pts": 0, "size": "3", "flags": "K__" },
        { "stream_index": 0, "dts": -48000, "duration": 240000, "size": "5", "flags": "K__" },
        { "stream_index": 7, "pts": 25, "dts": -1, "duration": 25, "size": "7", "flags": "K__" },
        {"stream_index":7,"pts":0,"dts":0,"size":11,"side_data_list":[{}]},
        {"stream_index":1,"pts":10000,"duration":3000,"flags":"_D_","size":13}]})";
    FFprobeService probe(runner, "ffprobe");
    VerificationPolicy policy;
    policy.checkStreamSignatures = false;
    VerificationEngine verifier(probe, runner, "ffmpeg", policy);
    const auto full = verifier.measure(part.file);
    CHECK(full && full.value().durationKnown && full.value().duration == Rational{5});
    CHECK(full && !full.value().firstVideoPacketIsKeyframe && full.value().exactPayloadBytes == 41);
    probe.clearCache();

    SegmentPlan segment;
    segment.method = SegmentMethod::Copy;
    segment.endSeconds = Rational{5};
    std::vector<SegmentMeasurement> measured;
    std::vector<PacketRecord> observed;
    const auto result = verifier.verifyPart({}, segment, part.file, &measured, {},
        [&](const PacketRecord& packet) { observed.push_back(packet); });
    CHECK(result && !result.value().passed); // The first video packet was not a keyframe.
    CHECK_EQ(2, probe.stats().packetProbes);
    CHECK_EQ(1u, measured.size());
    CHECK_EQ(6u, observed.size());
    if (full && measured.size() == 1 && observed.size() == 6) {
        CHECK_EQ(full.value().duration, measured[0].duration);
        CHECK_EQ(full.value().firstVideoPacketIsKeyframe, measured[0].firstVideoPacketIsKeyframe);
        CHECK_EQ(full.value().exactPayloadBytes, measured[0].exactPayloadBytes);
        CHECK_EQ(7, observed[0].streamIndex);
        CHECK(observed[0].isDiscard() && !observed[0].hasPts);
        CHECK_EQ(Rational{-1}, observed[2].presentationSeconds);
        CHECK_EQ(-1, observed[3].dtsTicks);
        CHECK_EQ(11, observed[4].sizeBytes);
        CHECK(observed[5].isDiscard());
    }
}

MONOSECT_TEST(split_measurement_rejects_cancelled_and_truncated_packet_evidence) {
    TemporaryPart part;
    VerificationRunner runner;
    FFprobeService probe(runner, "ffprobe");
    VerificationEngine verifier(probe, runner, "ffmpeg", {});
    std::vector<SegmentMeasurement> measured;
    bool cancel = false;
    const auto cancelled = verifier.verifyPart({}, {}, part.file, &measured, [&] { return cancel; },
        [&](const PacketRecord&) { cancel = true; });
    CHECK(!cancelled && cancelled.error().code == ErrorCode::ProcessCanceled);
    runner.packetJson = R"({"packets":[{"stream_index":0,"size":1})";
    const auto truncated = verifier.verifyPart({}, {}, part.file, &measured);
    CHECK(!truncated && truncated.error().code == ErrorCode::ProbeFailed);
    CHECK(measured.empty());

    CHECK(probe.probe(part.file));
    std::filesystem::resize_file(part.file, 2);
    const auto replaced = probe.packetSummary(part.file, {});
    CHECK(!replaced && replaced.error().code == ErrorCode::ProbeFailed);
    CHECK_EQ(2, probe.stats().packetProbes);
}

MONOSECT_TEST(split_verification_releases_each_attempt_and_keeps_the_source_index) {
    TemporaryPart part;
    VerificationRunner runner;
    FFprobeService probe(runner, "ffprobe");
    VerificationPolicy policy;
    policy.checkStreamSignatures = false;
    VerificationEngine verifier(probe, runner, "ffmpeg", policy);
    SplitPlan plan;
    plan.sourcePath = (part.directory / "source.wav").string();
    std::ofstream(plan.sourcePath).put('s');
    CHECK(probe.probeAll(plan.sourcePath).has_value());
    SegmentPlan segment;
    segment.endSeconds = Rational{1, 1};
    segment.endsAtSourceEnd = true;

    const auto first = verifier.verifyPart(plan, segment, part.file, nullptr);
    CHECK(first && first.value().passed);
    // A retry can reuse the name, size and timestamp of the previous attempt.
    runner.packetJson = R"({"packets":[]})";
    const auto retry = verifier.verifyPart(plan, segment, part.file, nullptr);
    CHECK(!retry && retry.error().code == ErrorCode::ProbeFailed);
    CHECK(probe.probeAll(plan.sourcePath).has_value());
    CHECK_EQ(3, probe.stats().containerProbes);
    CHECK_EQ(3, probe.stats().packetProbes);
}

MONOSECT_TEST(refused_split_previews_and_jobs_release_the_probed_source) {
    TemporaryPart part;
    VerificationRunner runner;
    FFprobeService probe(runner, "ffprobe");
    JobRunner split(probe, runner, "ffmpeg");
    JobRequest request;
    request.sourcePath = part.file.string();
    request.outputDirectory = part.directory.string();
    request.recordHistory = false;
    request.constraint.duration = DurationLimit{Rational{-1, 1}};

    CHECK(!split.planOnly(request, {}).has_value());
    CHECK(probe.probeAll(part.file).has_value());
    CHECK_EQ(2, probe.stats().packetProbes);
    const auto outcome = split.run(request, {});
    CHECK(outcome && !outcome.value().succeeded);
    CHECK(probe.probeAll(part.file).has_value());
    CHECK_EQ(4, probe.stats().packetProbes);
}

MONOSECT_TEST(cancel_during_split_publish_discards_the_verified_part_before_rename) {
    TemporaryPart part;
    CopySplitRunner runner;
    FFprobeService probe(runner, "ffprobe");
    JobRunner split(probe, runner, "ffmpeg");
    JobRequest request;
    request.sourcePath = (part.directory / "source.mkv").string();
    std::ofstream(request.sourcePath).put('s');
    std::filesystem::resize_file(request.sourcePath, 4 * runner.packetBytes);
    request.outputDirectory = part.directory.string();
    request.recordHistory = false;
    request.constraint.size = SizeLimit{100000, std::nullopt};
    bool publishing = false;
    JobEvents events;
    events.onState = [&](JobState state, const std::string&) {
        if (state == JobState::Publishing) { publishing = true; }
    };
    events.shouldCancel = [&] { return publishing; };
    const auto result = split.run(request, events);
    CHECK(publishing);
    CHECK(result && result.value().canceled);
    CHECK(result && result.value().finalState == JobState::Cancelled);
    CHECK(result && result.value().publishedFiles.empty());
    CHECK(std::filesystem::exists(request.sourcePath));
}

MONOSECT_TEST(oversized_copy_replans_from_the_measured_file_size_and_keeps_every_packet) {
    TemporaryPart part;
    CopySplitRunner runner;
    FFprobeService probe(runner, "ffprobe");
    JobRunner split(probe, runner, "ffmpeg");
    JobRequest request;
    request.sourcePath = (part.directory / "source.mkv").string();
    std::ofstream(request.sourcePath).put('s');
    std::filesystem::resize_file(request.sourcePath, 4 * runner.packetBytes);
    request.outputDirectory = part.directory.string();
    request.recordHistory = false;
    request.constraint.size = SizeLimit{100000, std::nullopt};
    const auto result = split.run(request, {});
    CHECK(result && result.value().succeeded);
    CHECK((runner.attempts == std::vector<int>{2, 1, 1, 1, 1}));
    CHECK_EQ(1, result.value().partsRewrittenAfterFailure);
    CHECK_EQ(4u, result.value().parts.size());
    CHECK_EQ(70000, result.value().largestPublishedBytes());
    const auto& observations = result.value().plan.sizeModel.observations();
    CHECK(!observations.empty());
    if (!observations.empty()) {
        CHECK_EQ(110000, observations.front().actualFileBytes);
        CHECK_EQ(30000, observations.front().observedOverhead());
    }
}

MONOSECT_TEST(copy_closeness_retry_keeps_the_larger_verified_part_and_replans_the_tail) {
    TemporaryPart part;
    CopySplitRunner runner;
    runner.packetBytes = kMiB;
    runner.overhead = 8 * kKiB;
    FFprobeService probe(runner, "ffprobe");
    JobRunner split(probe, runner, "ffmpeg");
    JobRequest request;
    request.sourcePath = (part.directory / "source.mkv").string();
    std::ofstream(request.sourcePath).put('s');
    std::filesystem::resize_file(request.sourcePath, 4 * runner.packetBytes + 1536 * kKiB);
    request.outputDirectory = part.directory.string();
    request.recordHistory = false;
    request.constraint.size = SizeLimit{4 * kMiB, std::nullopt};
    const auto result = split.run(request, {});
    CHECK(result && result.value().succeeded);
    CHECK((runner.attempts == std::vector<int>{2, 3, 1}));
    CHECK_EQ(1, result.value().partsRewrittenForCloseness);
    CHECK_EQ(2u, result.value().parts.size());
    CHECK_EQ(3 * kMiB + runner.overhead, result.value().largestPublishedBytes());
    const auto& observations = result.value().plan.sizeModel.observations();
    CHECK_EQ(2u, observations.size());
    if (observations.size() == 2) {
        CHECK_EQ(3 * kMiB, observations.back().predictedPayloadBytes);
        CHECK_EQ(runner.overhead, observations.back().observedOverhead());
    }
    if (result.value().parts.size() == 2) {
        CHECK_EQ(Rational{3}, result.value().parts.front().duration);
        CHECK_EQ(Rational{3}, result.value().parts.back().startSeconds);
    }
}

MONOSECT_TEST(merged_packets_must_match_each_input_and_fit_the_file) {
    TemporaryPart part;
    const auto second = part.directory / "second.wav";
    std::ofstream(second).put('y');
    VerificationRunner runner;
    runner.mergedPacketJson = R"({"packets":[
        {"stream_index":0,"pts":0,"duration":48000,"size":1,"pos":0},
        {"stream_index":0,"pts":48000,"duration":48000,"size":1,"pos":1}]})";
    FFprobeService probe(runner, "ffprobe");
    MergeRunner merge(probe, runner, "ffmpeg");
    MergeJobRequest request;
    request.inputs = {part.file.string(), second.string()};
    request.outputDirectory = part.directory.string();
    request.outputFileName = "joined.wav";
    request.recordHistory = false;
    const auto output = part.directory / request.outputFileName;

    runner.mergedBytes = "x";
    const auto shortRead = merge.run(request, {});
    CHECK(!shortRead && shortRead.error().code == ErrorCode::VerificationFailed);
    CHECK(!std::filesystem::exists(output));
    runner.mergedBytes = "xx";
    const auto mismatch = merge.run(request, {});
    CHECK(!mismatch && mismatch.error().code == ErrorCode::VerificationFailed);
    CHECK(!std::filesystem::exists(output));
    runner.mergedBytes = "xy";
    const auto correct = merge.run(request, {});
    CHECK(correct && correct.value().verified && correct.value().succeeded);
    CHECK(std::filesystem::exists(output));
    CHECK_EQ(9, probe.stats().packetProbes);
}

MONOSECT_TEST(deep_merge_check_requires_complete_decoded_frame_hashes_beyond_the_capture_limit) {
    TemporaryPart part;
    const auto second = part.directory / "second.mp4";
    std::ofstream(second).put('y');
    VerificationRunner runner;
    runner.containerJson = R"({"format":{"format_name":"mp4","duration":"1"},"streams":[
        {"index":0,"codec_type":"video","codec_name":"h264","time_base":"1/48000"}]})";
    runner.mergedPacketJson = R"({"packets":[
        {"stream_index":0,"pts":0,"duration":48000,"size":1,"pos":0},
        {"stream_index":0,"pts":48000,"duration":48000,"size":1,"pos":1}]})";
    runner.mergedBytes = "xy";
    FFprobeService probe(runner, "ffprobe");
    MergeRunner merge(probe, runner, "ffmpeg");
    MergeJobRequest request;
    request.inputs = {part.file.string(), second.string()};
    request.outputDirectory = part.directory.string();
    request.outputFileName = "joined.mp4";
    request.recordHistory = false;
    request.verification.decodeCheck = true;
    const auto headersOnly = merge.run(request, {});
    CHECK(!headersOnly && headersOnly.error().code == ErrorCode::VerificationFailed);
    const std::string frame = "0, 0, 0, 1, 384, " + std::string(64, 'a');
    runner.inputFrameLines = {frame};
    runner.mergedFrameLines = {frame, frame.substr(0, frame.size() - 1)};
    const auto malformed = merge.run(request, {});
    CHECK(!malformed && malformed.error().code == ErrorCode::VerificationFailed);
    runner.mergedFrameLines.back().push_back('b');
    const auto changed = merge.run(request, {});
    CHECK(!changed && changed.error().code == ErrorCode::VerificationFailed);
    CHECK(!std::filesystem::exists(part.directory / request.outputFileName));
    runner.mergedFrameLines.back() = "0, 1, 1, 1, 384, " + std::string(64, 'a');
    const auto correct = merge.run(request, {});
    CHECK(correct && correct.value().verified);
}

MONOSECT_TEST(merge_accepts_only_codec_specific_header_insertions_with_original_slices_in_order) {
    TemporaryPart part;
    const auto second = part.directory / "second.mp4";
    const auto nal = [](char header) { return std::string("\0\0\0\2", 4) + header + '\1'; };
    const std::string slices = nal(0x65) + nal(0x61);
    std::ofstream(part.file, std::ios::binary) << slices;
    std::ofstream(second, std::ios::binary) << slices;
    VerificationRunner runner;
    runner.containerJson = R"({"format":{"format_name":"mp4","duration":"1"},"streams":[
        {"index":0,"codec_type":"video","codec_name":"h264","time_base":"1/25"}]})";
    runner.packetJson = R"({"packets":[{"stream_index":0,"pts":0,"duration":25,"size":12,"pos":0}]})";
    runner.mergedPacketJson = R"({"packets":[
        {"stream_index":0,"pts":0,"duration":25,"size":12,"pos":0},
        {"stream_index":0,"pts":25,"duration":25,"size":18,"pos":12}]})";
    FFprobeService probe(runner, "ffprobe");
    MergeRunner merge(probe, runner, "ffmpeg");
    MergeJobRequest request;
    request.inputs = {part.file.string(), second.string()};
    request.outputDirectory = part.directory.string();
    request.outputFileName = "joined.mp4";
    request.recordHistory = false;
    runner.mergedBytes = slices + nal(0x67) + nal(0x61) + nal(0x65);
    const auto reordered = merge.run(request, {});
    CHECK(!reordered && reordered.error().code == ErrorCode::VerificationFailed);
    runner.mergedBytes = slices + nal(0x42) + slices; // HEVC SPS, but H.264 slice data.
    const auto extraSlice = merge.run(request, {});
    CHECK(!extraSlice && extraSlice.error().code == ErrorCode::VerificationFailed);
    CHECK(!std::filesystem::exists(part.directory / request.outputFileName));
    runner.mergedBytes = slices + nal(0x67) + slices;
    const auto headers = merge.run(request, {});
    CHECK(headers && headers.value().verified);
}

MONOSECT_TEST(merge_duration_allows_one_input_packet_per_junction_in_either_direction) {
    TemporaryPart part;
    const auto second = part.directory / "second.wav";
    std::ofstream(second).put('y');
    VerificationRunner runner;
    runner.containerJson = R"({"format":{"format_name":"wav","duration":"0.300"},"streams":[
        {"index":0,"codec_type":"audio","codec_name":"pcm_s16le","time_base":"3/1000"}]})";
    runner.packetDuration = 20; // One input packet is 60 ms.
    runner.mergedBytes = "xy";
    FFprobeService probe(runner, "ffprobe");
    MergeRunner merge(probe, runner, "ffmpeg");
    MergeJobRequest request;
    request.inputs = {part.file.string(), second.string()};
    request.outputDirectory = part.directory.string();
    request.outputFileName = "joined.wav";
    request.recordHistory = false;
    const auto joinAt = [&](int secondPts, int secondDuration) {
        runner.mergedPacketJson = R"({"packets":[
            {"stream_index":0,"pts":0,"duration":20,"size":1,"pos":0},
            {"stream_index":0,"size":1,"pos":1,"pts":)" + std::to_string(secondPts) +
            R"(,"duration":)" + std::to_string(secondDuration) + "}]}";
        return merge.run(request, {});
    };
    const auto shortBy63ms = joinAt(159, 20);
    CHECK(!shortBy63ms && shortBy63ms.error().code == ErrorCode::VerificationFailed);
    const auto longBy63ms = joinAt(201, 20);
    CHECK(!longBy63ms && longBy63ms.error().code == ErrorCode::VerificationFailed);
    const auto stretched = joinAt(180, 41);
    CHECK(!stretched && stretched.error().code == ErrorCode::VerificationFailed);
    CHECK(!std::filesystem::exists(part.directory / request.outputFileName));
    const auto exactTolerance = joinAt(160, 20);
    CHECK(exactTolerance && exactTolerance.value().verified);
    CHECK_EQ((Rational{540, 1000}), exactTolerance.value().duration);
}

MONOSECT_TEST(merge_verification_tracks_each_stream_across_interleaved_inputs) {
    TemporaryPart part;
    std::ofstream(part.file) << "ab";
    const auto second = part.directory / "second.mp4";
    std::ofstream(second) << "cd";
    VerificationRunner runner;
    runner.containerJson = R"({"format":{"format_name":"mp4"},"streams":[
        {"index":0,"codec_type":"audio","codec_name":"aac","time_base":"1/48000"},
        {"index":7,"codec_type":"audio","codec_name":"aac","time_base":"1/48000"}]})";
    runner.packetJson = R"({"packets":[
        {"stream_index":0,"pts":0,"size":1,"pos":0},
        {"stream_index":7,"pts":0,"size":1,"pos":1}]})";
    runner.mergedBytes = "acbd";
    FFprobeService probe(runner, "ffprobe");
    MergeRunner merge(probe, runner, "ffmpeg");
    MergeJobRequest request;
    request.inputs = {part.file.string(), second.string()};
    request.outputDirectory = part.directory.string();
    request.outputFileName = "joined.mp4";
    request.recordHistory = false;
    const std::string rows = R"({"packets":[
        {"stream_index":0,"pts":0,"size":1,"pos":0},
        {"stream_index":0,"pts":1,"size":1,"pos":1},
        {"stream_index":7,"pts":0,"size":1,"pos":2})";
    runner.mergedPacketJson = rows + "]}";
    const auto missing = merge.run(request, {});
    CHECK(!missing && missing.error().code == ErrorCode::VerificationFailed);
    const std::string complete = rows + R"(,{"stream_index":7,"pts":1,"size":1,"pos":3})";
    runner.mergedPacketJson = complete + R"(,{"stream_index":7,"pts":2,"size":1}]})";
    const auto extra = merge.run(request, {});
    CHECK(!extra && extra.error().code == ErrorCode::VerificationFailed);
    runner.mergedPacketJson = complete + "]}";
    const auto correct = merge.run(request, {});
    CHECK(correct && correct.value().verified && correct.value().succeeded);
}
