// MonoSect — merge compatibility and the concat manifest (TODO 155-167).
#include "TestSupport.hpp"
#include "Fixtures.hpp"

#include "core/MergePlanner.hpp"
#include "core/OutputNaming.hpp"
#include "engine/FfmpegArgs.hpp"
#include "engine/JobStore.hpp"
#include "engine/MergeRunner.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

using namespace monosect::core;
using namespace monosect::test;

MONOSECT_TEST(parts_of_one_source_are_compatible) {
    const SyntheticSource source = makeSyntheticSource();
    std::vector<MediaModel> models{source.model, source.model, source.model};
    auto plan = planMerge(models, "merged.mp4");
    CHECK(plan.has_value());
    CHECK(plan.value().planned);
    CHECK(plan.value().compatibility.compatible);
    CHECK_EQ(3u, plan.value().inputs.size());
    CHECK(plan.value().expectedDurationKnown);
    CHECK(compareRational(plan.value().expectedDuration, Rational{30, 1}) == 0);
    CHECK_EQ(std::string("mp4"), plan.value().outputExtension);
}

MONOSECT_TEST(merge_names_match_the_actual_container_and_muxer) {
    const auto input = makeSyntheticSource().model;
    CHECK(planMerge({input, input}, "case.MP4").value().planned);
    for (const char* name : {"video.mkv", "no_extension", "video.mp4.exe"}) {
        auto refused = planMerge({input, input}, name);
        CHECK(refused && !refused.value().planned);
        CHECK(refused.value().failureExplanation.find(".mp4") != std::string::npos);
    }
    CHECK_EQ(std::string("ts"), suggestedMergeExtension("camera.M2TS"));
    CHECK_EQ(std::string("mkv"), suggestedMergeExtension("folder.mp4\\no_ext"));
    CHECK_EQ(std::string("mka"), suggestedMergeExtension("speech.MKA"));
    CHECK_EQ(std::string("matroska"), containerNameForExtension("mka"));
    CHECK_EQ(std::string("mp4"), containerNameForExtension("m4v"));
}

MONOSECT_TEST(a_different_codec_is_refused_with_the_difference_spelled_out) {
    const SyntheticSource first = makeSyntheticSource();
    const SyntheticSource second = makeSyntheticSource();
    MediaModel other = second.model;
    other.streams[0].codecName = "hevc";
    std::vector<MediaModel> models{first.model, other};
    auto plan = planMerge(models, "merged.mp4");
    CHECK(plan.has_value());
    CHECK(!plan.value().planned);
    CHECK(!plan.value().compatibility.compatible);
    CHECK(!plan.value().compatibility.differences.empty());
    CHECK(plan.value().compatibility.differences.front().find("codec") != std::string::npos ||
          plan.value().compatibility.differences.front().find("h264") != std::string::npos);
    CHECK(plan.value().failureExplanation.find("cannot") != std::string::npos);
}

MONOSECT_TEST(a_different_stream_count_is_refused_and_re_encoding_cannot_help) {
    const SyntheticSource withAudio = makeSyntheticSource();
    const SyntheticSource videoOnly = makeSyntheticSource(250, 50, 25, 0, 44100, false);
    std::vector<MediaModel> models{withAudio.model, videoOnly.model};
    auto plan = planMerge(models, "merged.mp4");
    CHECK(plan.has_value());
    CHECK(!plan.value().planned);
    CHECK(!plan.value().compatibility.reencodeCouldHelp);
}

MONOSECT_TEST(one_file_is_not_a_merge) {
    const SyntheticSource source = makeSyntheticSource();
    auto plan = planMerge({source.model}, "merged.mp4");
    CHECK(!plan.has_value());
}

MONOSECT_TEST(the_manifest_escapes_quotes_the_way_ffmpeg_documents) {
    const std::string manifest = concatManifestContents({"a.mp4", "l'apostrophe & spaces.mp4"});
    CHECK(manifest.rfind("ffconcat version 1.0\n", 0) == 0);
    CHECK(manifest.find("file 'a.mp4'\n") != std::string::npos);
    // The documented escaping for a quote inside a quoted path.
    CHECK(manifest.find("file 'l'\\''apostrophe & spaces.mp4'\n") != std::string::npos);
    CHECK(manifest.find("file 'l'apostrophe") == std::string::npos);
}

MONOSECT_TEST(manifest_names_cannot_collide) {
    const std::string name = uniqueManifestName("18db2a70a70f9e646be1c1c5547a");
    CHECK_EQ(std::string(".monosect-merge-18db2a70a70f9e646be1c1c5547a.ffconcat"), name);
    CHECK_EQ(std::string(".monosect-merge-a_b.ffconcat"), uniqueManifestName("a b"));
    CHECK_EQ(std::string(".monosect-merge-job.ffconcat"), uniqueManifestName(""));
}

MONOSECT_TEST(merge_compares_the_time_base_and_layout_of_each_audio_stream_independently) {
    auto first = makeSyntheticSource().model;
    auto extra = first.streams.back();
    extra.index = 7;
    extra.timebase = Rational{1, 48000};
    extra.sampleRate = 48000;
    extra.channels = 6;
    extra.channelLayout = "5.1";
    first.streams.push_back(extra);
    auto other = first;
    other.path = "second.mp4";
    other.streams.back().timebase = Rational{2, 96000};
    auto plan = planMerge({first, other}, "out.mp4");
    CHECK(plan && plan.value().planned);
    other.streams.back().timebase = Rational{1, 1000};
    plan = planMerge({first, other}, "out.mp4");
    CHECK(plan && !plan.value().planned);
    CHECK(plan.value().failureExplanation.find("second.mp4") != std::string::npos);
    CHECK(plan.value().failureExplanation.find("audio stream 7 changed time base") != std::string::npos);
    other.streams.back().timebase = Rational{0, 0};
    CHECK(!planMerge({first, other}, "out.mp4").value().planned);
    other.streams.back() = extra;
    other.streams.back().channelLayout = "5.1(side)";
    plan = planMerge({first, other}, "out.mp4");
    CHECK(plan && !plan.value().planned && plan.value().compatibility.reencodeCouldHelp);
    CHECK(plan.value().failureExplanation.find("channel layout") != std::string::npos);
    auto shorter = first;
    shorter.streams.pop_back();
    plan = planMerge({first, other, shorter}, "out.mp4");
    CHECK(plan && !plan.value().planned && !plan.value().compatibility.reencodeCouldHelp);
}

MONOSECT_TEST(merge_manifest_rejects_broken_directives_and_preserves_order_and_repetitions) {
    const std::vector<std::string> paths{"one.mkv", "it's 'two'.mkv", "one.mkv"};
    std::vector<MergeInput> inputs(paths.size());
    for (std::size_t i = 0; i < paths.size(); ++i) {
        inputs[i].path = paths[i];
    }
    std::ostringstream manifest;
    CHECK(writeConcatManifest(manifest, inputs));
    CHECK_EQ(concatManifestContents(paths), manifest.str());
    CHECK(!validConcatPath(""));
    CHECK(!validConcatPath("x\rfile another.mkv"));
    CHECK(!validConcatPath(std::string("a\0b", 3)));
    inputs[1].path = "first.mkv'\nfile 'other.mkv";
    CHECK(!writeConcatManifest(manifest, inputs));
    CHECK(concatManifestContents({inputs[1].path}).empty());
    const auto plan = planMergeInputs(std::move(inputs), "out.mkv");
    CHECK(!plan && plan.error().code == ErrorCode::ConstraintInvalid);
}

MONOSECT_TEST(large_merge_retains_the_input_size_but_never_reports_a_partial_duration_as_the_total) {
    const auto input = MergeInput::from(makeSyntheticSource(1, 1, 1, 1).model);
    std::vector<MergeInput> inputs(1024, input);
    inputs[1].durationKnown = false;
    inputs.back().path = "last.mp4";
    const auto plan = planMergeInputs(std::move(inputs), "out.mp4");
    CHECK(plan && plan.value().planned);
    CHECK_EQ(input.fileSize * 1024, plan.value().expectedPayloadBytes);
    CHECK(!plan.value().expectedDurationKnown);
    CHECK(plan.value().expectedDuration.isZero());
    CHECK_EQ(std::string("last.mp4"), plan.value().inputs.back().path);
}

MONOSECT_TEST(mp4_preserves_h264_packets_only_with_matching_known_decoder_settings) {
    auto first = makeSyntheticSource().model;
    first.formatNames = "mov,mp4,m4a,3gp,3g2,mj2";
    first.streams.front().extradataHash = "SHA256:" + std::string(64, 'a');
    auto other = first;
    CHECK(planMerge({first, other}, "out.mp4").value().preserveH264Packets);
    other.formatNames = "matroska,webm";
    CHECK(!planMerge({first, other}, "out.mp4").value().preserveH264Packets);
    other.formatNames = first.formatNames;
    other.streams.front().extradataHash.clear();
    CHECK(!planMerge({first, other}, "out.mp4").value().preserveH264Packets);
    other.streams.front().extradataHash = "SHA256:" + std::string(64, 'b');
    const auto mismatch = planMerge({first, other}, "out.mp4");
    CHECK(mismatch && !mismatch.value().planned);
    CHECK(mismatch.value().failureExplanation.find("H.264 decoder settings") != std::string::npos);
}

MONOSECT_TEST(matroska_preserves_h264_packets_only_with_matching_known_decoder_settings) {
    auto first = makeSyntheticSource().model;
    first.streams.front().extradataHash = "SHA256:" + std::string(64, 'a');
    first.formatNames = "matroska,webm";
    first.path = "part.mkv";
    auto other = first;
    CHECK(planMerge({first, other}, "out.mkv").value().preserveH264Packets);
    other.streams.front().extradataHash.clear();
    CHECK(!planMerge({first, other}, "out.mkv").value().preserveH264Packets);
    other.streams.front().extradataHash = "SHA256:" + std::string(64, 'b');
    const auto mismatch = planMerge({first, other}, "out.mkv");
    CHECK(mismatch && !mismatch.value().planned);
    CHECK(mismatch.value().failureExplanation.find("H.264 decoder settings") != std::string::npos);
}

namespace {
// Both packets share the same block offset. Their demuxed payloads have
// different hashes, and the muxer may interleave streams in another order.
struct MatroskaMergeRunner final : IProcessRunner {
    std::filesystem::path directory = std::filesystem::temp_directory_path() / makeJobId();
    MergeJobRequest request;
    bool swapAudio = false;
    bool changeOutputHeader = false;
    bool keptPacketFormat = false;

    MatroskaMergeRunner() {
        std::filesystem::create_directory(directory);
        request.inputs = {(directory / "one.mkv").string(), (directory / "two.mkv").string()};
        request.outputDirectory = directory.string();
        request.outputFileName = "merged.mkv";
        request.recordHistory = false;
        for (const auto& file : request.inputs) {
            std::ofstream(file) << "block";
        }
    }
    ~MatroskaMergeRunner() override {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }

    ProcessResult run(const ProcessSpec& spec, const ProcessCallbacks&) override {
        ProcessResult result;
        result.launched = true;
        result.exitCode = 0;
        const auto& args = spec.arguments;
        const auto find = [&](const char* option) { return std::find(args.begin(), args.end(), option); };
        if (spec.program == "ffmpeg") {
            const auto conversion = find("-auto_convert");
            keptPacketFormat = conversion < find("-i") && *(conversion + 1) == "0";
            std::ofstream(args.back()) << "different block header";
            return result;
        }
        const bool merged = args.back().ends_with(".partial");
        if (find("-show_packets") == args.end()) {
            const std::string header(64, merged && changeOutputHeader ? 'b' : 'a');
            result.stdoutText = R"({"format":{"format_name":"matroska,webm","duration":"1"},"streams":[
                {"index":0,"codec_type":"video","codec_name":"h264","time_base":"1/1000","extradata_hash":"SHA256:)" +
                header + R"("},{"index":7,"codec_type":"audio","codec_name":"aac","time_base":"1/1000"}]})";
            return result;
        }
        CHECK(find("-show_data_hash") != args.end());
        const auto packet = [](int index, int pts, char digest) {
            return R"({"stream_index":)" + std::to_string(index) + R"(,"pts":)" + std::to_string(pts) +
                   R"(,"duration":1000,"size":1,"pos":0,"data_hash":"SHA256:)" + std::string(64, digest) + R"("})";
        };
        const bool second = args.back().ends_with("two.mkv");
        const std::string rows = merged
            ? packet(7, 0, swapAudio ? 'd' : 'c') + "," + packet(0, 0, 'a') + "," +
                  packet(0, 1000, 'b') + "," + packet(7, 1000, swapAudio ? 'c' : 'd')
            : packet(0, 0, second ? 'b' : 'a') + "," + packet(7, 0, second ? 'd' : 'c');
        result.stdoutText = R"({"packets":[)" + rows + "]}";
        return result;
    }
    void terminateAll() override {}
};
} // namespace

MONOSECT_TEST(matroska_merge_checks_ordered_demuxed_packets_and_decoder_settings_before_publishing) {
    MatroskaMergeRunner runner;
    FFprobeService probe(runner, "ffprobe");
    MergeRunner merge(probe, runner, "ffmpeg");
    const auto output = runner.directory / runner.request.outputFileName;
    runner.swapAudio = true;
    auto result = merge.run(runner.request, {});
    CHECK(!result && result.error().code == ErrorCode::VerificationFailed);
    CHECK(!result && result.error().message.find("stream 7") != std::string::npos);
    CHECK(!std::filesystem::exists(output));
    runner.swapAudio = false;
    runner.changeOutputHeader = true;
    result = merge.run(runner.request, {});
    CHECK(!result && result.error().code == ErrorCode::VerificationFailed);
    CHECK(!std::filesystem::exists(output));
    runner.changeOutputHeader = false;
    const int scans = probe.stats().packetProbes;
    result = merge.run(runner.request, {});
    CHECK(result && result.value().succeeded && result.value().verified);
    CHECK(runner.keptPacketFormat);
    CHECK_EQ(3, probe.stats().packetProbes - scans);
    CHECK(std::filesystem::exists(output));
}

MONOSECT_TEST(merge_preview_rejects_collisions_before_probing_and_releases_cached_models) {
    MatroskaMergeRunner runner;
    FFprobeService probe(runner, "ffprobe");
    MergeRunner merge(probe, runner, "ffmpeg");
    auto request = runner.request;
    request.outputFileName = "one.mkv";
    const auto occupied = merge.planOnly(request, {});
    CHECK(!occupied && occupied.error().code == ErrorCode::OutputCollisionUnresolved);
    request.overwriteExisting = true;
    const auto unsafe = merge.planOnly(request, {});
    CHECK(!unsafe && unsafe.error().code == ErrorCode::ConstraintInvalid);
    CHECK_EQ(0, probe.stats().containerProbes);
    const auto plan = merge.planOnly(runner.request, {});
    CHECK(plan && plan.value().planned);
    CHECK_EQ(2, probe.stats().containerProbes);
    CHECK(probe.probe(runner.request.inputs[0]).has_value());
    CHECK_EQ(3, probe.stats().containerProbes);
}
