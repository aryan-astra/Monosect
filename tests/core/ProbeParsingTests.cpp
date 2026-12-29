// MonoSect — probing the real ffprobe JSON (TODO 041-050).
#include "TestSupport.hpp"
#include "Fixtures.hpp"

#include "core/ProbeParsing.hpp"
#include "engine/VerificationEngine.hpp"

#include <algorithm>
#include <tuple>

using namespace monosect::core;
using namespace monosect::test;

MONOSECT_TEST(container_probe_reads_the_documented_fields) {
    const SyntheticSource source = makeSyntheticSource();
    const MediaModel& model = source.model;
    CHECK_EQ(std::string("synthetic.mp4"), model.path);
    CHECK_EQ(2u, model.streams.size());
    CHECK_EQ(StreamKind::Video, model.streams[0].kind);
    CHECK_EQ(std::string("h264"), model.streams[0].codecName);
    CHECK_EQ(320, model.streams[0].width);
    CHECK_EQ(240, model.streams[0].height);
    CHECK_EQ(std::string("yuv420p"), model.streams[0].pixelFormat);
    CHECK_EQ(1, model.streams[0].isDefault ? 1 : 0);
    CHECK_EQ(StreamKind::Audio, model.streams[1].kind);
    CHECK_EQ(44100, model.streams[1].sampleRate.value());
    CHECK_EQ(1, model.streams[1].channels.value());
    CHECK(model.videoStream() != nullptr);
    CHECK_EQ(0, model.videoStream()->index);
}

MONOSECT_TEST(format_names_do_not_decide_the_family_by_accident) {
    // Every MP4 reports "mov,mp4,m4a,3gp,3g2,mj2"; saying M4A for that would be
    // wrong, and it was the bug this overload exists to prevent.
    CHECK_EQ(std::string("MP4/MOV"), friendlyFormatName("mov,mp4,m4a,3gp,3g2,mj2"));
    // "matroska,webm" is the demuxer name for both formats: without a path the
    // honest name is "Matroska".  Only friendlyFormatName(model), which also sees
    // the file name, says MKV or WebM.
    CHECK_EQ(std::string("Matroska"), friendlyFormatName("matroska,webm"));
    CHECK_EQ(std::string("WebM"), friendlyFormatName("webm"));
    CHECK_EQ(std::string("MPEG-TS"), friendlyFormatName("mpegts"));

    const SyntheticSource video = makeSyntheticSource();
    CHECK_EQ(std::string("MP4/MOV"), friendlyFormatName(video.model));

    SyntheticSource audioOnly = makeSyntheticSource(0, 50, 25, 100, 44100, true);
    audioOnly.model.streams.erase(audioOnly.model.streams.begin());
    audioOnly.model.path = "song.m4a";
    CHECK_EQ(std::string("M4A"), friendlyFormatName(audioOnly.model));
}

MONOSECT_TEST(unknown_values_stay_unknown) {
    auto root = parseJson(R"({
      "streams": [{
        "index": 0, "codec_type": "video", "codec_name": "h264",
        "width": 640, "height": 360, "time_base": "1/90000",
        "avg_frame_rate": "0/0", "r_frame_rate": "30000/1001",
        "duration": "N/A", "bit_rate": "N/A", "nb_frames": "N/A"
      }],
      "format": {"format_name": "mpegts", "duration": "N/A", "size": "1234"}
    })");
    CHECK(root.has_value());
    auto model = parseContainerModel(root.value(), "live.ts", 1234);
    CHECK(model.has_value());
    CHECK(!model.value().streams[0].averageFrameRate.isValid());
    CHECK_EQ(std::string("30000/1001"), rationalToString(model.value().streams[0].baseFrameRate));
    CHECK(!model.value().streams[0].bitRate.has_value());
    CHECK(!model.value().streams[0].frameCount.has_value());
    CHECK(!model.value().duration.has_value());
    CHECK_EQ(std::string("unknown"), std::string(durationSourceName(model.value().durationTruth().source)));
    CHECK(!model.value().durationTruth().reliable);
}

MONOSECT_TEST(argument_lists_are_built_without_a_shell) {
    const auto container = probeArguments("C:\\videos\\a file.mp4", true);
    CHECK(container.size() >= 8);
    CHECK_EQ(std::string("-show_streams"), container[container.size() - 4]);
    CHECK_EQ(std::string("C:\\videos\\a file.mp4"), container.back());

    const auto packets = packetIndexArguments("C:\\videos\\a file.mp4");
    CHECK(std::find(packets.begin(), packets.end(), "-show_packets") <
          std::find(packets.begin(), packets.end(), "-show_entries"));
    CHECK(std::find(packets.begin(), packets.end(), "packet=stream_index,pts,dts,duration,size,pos,flags") !=
          packets.end());
    CHECK_EQ(std::string("C:\\videos\\a file.mp4"), packets.back());
    for (const std::string& argument : packets) {
        CHECK(argument.find(';') == std::string::npos);   // no shell metacharacters are needed
    }
}

MONOSECT_TEST(streamed_packet_json_handles_arbitrary_splits_nested_side_data_and_escaped_braces) {
    const auto source = makeSyntheticSource(3, 1, 25, 2);
    constexpr std::string_view text = R"({
        "packets": [
            {"flags":"K__","stream_index":1,"size":"13","dts":0,
             "side_data_list":[{"text":"escaped \" } ], { and \\"}]},
            {"stream_index":0,"size":71,"pts":512,"dts":-512,"flags":"K__"},
            {"stream_index":0,"pts":0,"size":33,"flags":"___"},
            {"stream_index":1,"size":8}
        ]
    })";
    for (const std::size_t step : {1u, 7u, 64u, 8192u}) {
        PacketStreamParser reader(source.model);
        for (std::size_t offset = 0; offset < text.size(); offset += step) {
            reader.feed(text.substr(offset, step));
        }
        const auto parsed = reader.finish();
        CHECK(parsed.has_value());
        CHECK_EQ(4u, parsed.value().totalPacketCount());
        CHECK_EQ(125, parsed.value().totalPayloadBytes());
        CHECK_EQ(1u, parsed.value().untimedPacketCount());
        CHECK(parsed.value().firstVideoPacketIsKeyframe().value_or(false));
        CHECK(parsed.value().track(0)->hasReordering());
        CHECK_EQ(33, parsed.value().track(0)->bytesBefore(Rational{1, 25}));
    }
}

MONOSECT_TEST(streamed_packet_json_rejects_missing_truncated_and_malformed_records) {
    const auto source = makeSyntheticSource(3, 1, 25, 2);
    for (const auto* text : {"", R"({"packets":[{"stream_index":0,"size":10})",
                             R"({"packets":[{"stream_index":0,"size":10}])",
                             R"({"packets":[{"stream_index":0,"size":10},]})",
                             R"({"packets":[{"stream_index":0,"size":10}{}]})",
                             R"({"packets":[{"stream_index":0,"size":10},null]})",
                             R"({"packets":[{"stream_index":0,"size":10,"flags":}]})",
                             R"({"packets":[]}junk)", R"({"other":[]})"}) {
        PacketStreamParser reader(source.model);
        reader.feed(text);
        CHECK(!reader.finish().has_value());
    }
}

namespace {

// Compare the compact writer shortcut with the general reader. One-byte feeds
// always exercise the latter, including when an object spans multiple chunks.
bool samePacketResults(const MediaModel& model, std::string_view document) {
    PacketStreamParser whole(model);
    whole.feed(document);
    PacketStreamParser split(model);
    for (const char& c : document) {
        split.feed(std::string_view(&c, 1));
    }
    const auto direct = whole.finish();
    const auto reference = split.finish();
    auto measuring = PacketStreamParser::forMeasurement(model);
    measuring.feed(document);
    const auto summary = measuring.finishSummary();
    if (!direct || !reference) {
        return !direct && !reference && !summary && direct.error().code == reference.error().code &&
               direct.error().message == reference.error().message && summary.error().code == reference.error().code &&
               summary.error().message == reference.error().message;
    }
    if (!summary || summary.value().packetCount != reference.value().totalPacketCount() ||
        summary.value().payloadBytes != reference.value().totalPayloadBytes() ||
        summary.value().firstVideoPacketIsKeyframe != reference.value().firstVideoPacketIsKeyframe()) {
        return false;
    }
    const auto fields = [](const PacketRecord& p) {
        return std::tie(p.streamIndex, p.ptsTicks, p.dtsTicks, p.durationTicks, p.sizeBytes, p.filePosition,
                        p.flags, p.hasPts, p.hasDts, p.hasDuration,
                        p.presentationSeconds.numerator, p.presentationSeconds.denominator,
                        p.endSeconds.numerator, p.endSeconds.denominator);
    };
    for (const auto& track : reference.value().tracks()) {
        const auto* actual = direct.value().track(track.streamIndex());
        if (!actual || actual->size() != track.size()) {
            return false;
        }
        for (std::size_t i = 0; i < track.size(); ++i) {
            if (fields(track.packets()[i]) != fields(actual->packets()[i])) {
                return false;
            }
        }
    }
    return direct.value().firstVideoPacketIsKeyframe() == reference.value().firstVideoPacketIsKeyframe() &&
           direct.value().untimedPacketCount() == reference.value().untimedPacketCount();
}

} // namespace

MONOSECT_TEST(compact_packet_rows_match_general_json_for_optional_fields_and_mutations) {
    auto source = makeSyntheticSource(3, 1, 25, 2);
    source.model.streams[0].index = 7;
    CHECK(samePacketResults(source.model, R"({"packets":[
        { "stream_index": 7, "pts": 9007199254740993, "dts": -512, "duration": 512, "size": "71", "pos": "9223372036854775807", "flags": "KCD" },
        { "stream_index": 1, "dts": -1024, "size": "5", "flags": "__D" },
        { "stream_index": 7, "pts": 0, "size": "4", "flags": "___" },
        { "stream_index": 1, "size": "0", "flags": "K__" },
        { "stream_index": 7, "pts": "N/A", "size": "8", "flags": "\u004b__" }
    ]})"));
    std::string row = R"({"packets":[{ "stream_index": 7, "pts": 10, "dts": -12, "duration": 2, "size": "37", "pos": "42", "flags": "K__" }]})";
    for (std::size_t i = row.find('[') + 1; i < row.size() - 2; ++i) {
        const char original = row[i];
        for (const char c : std::string_view(R"("0-}{,\Kx)")) {
            row[i] = c;
            CHECK(samePacketResults(source.model, row));
        }
        row[i] = original;
    }
}

MONOSECT_TEST(compact_packet_rows_preserve_index_and_object_limits) {
    const auto source = makeSyntheticSource(3, 1, 25, 2);
    for (const std::string_view text : {
             R"({"packets":[{ "stream_index": 3, "size": "0", "flags": "K__" }]})",
             R"({"packets":[{ "stream_index": 2147483648, "size": "0", "flags": "K__" }]})",
             R"({"packets":[{ "stream_index": 1, "size": "-1", "flags": "K__" }]})",
             R"({"packets":[{ "stream_index": 0, "size": "9223372036854775808", "flags": "K__" }]})",
             R"({"packets":[{ "stream_index": 0, "size": "9223372036854775807", "flags": "K__" },
                            { "stream_index": 1, "size": "1", "flags": "___" }]})"}) {
        PacketStreamParser reader(source.model);
        reader.feed(text);
        CHECK(!reader.finish());
        auto measuring = PacketStreamParser::forMeasurement(source.model);
        measuring.feed(text);
        CHECK(!measuring.finishSummary());
    }
    PacketStreamParser oversized(source.model);
    oversized.feed(R"({"packets":[{ "stream_index": 0, "size": "0", "flags": ")");
    oversized.feed(std::string(1024 * 1024, '_'));
    oversized.feed(R"(" }]})");
    CHECK(!oversized.finish());
}

MONOSECT_TEST(packet_hashes_are_checked_per_stream_in_demux_order_without_buffering_the_list) {
    const auto source = makeSyntheticSource(3, 1, 25, 2);
    const std::string a(64, 'a'), b(64, 'b');
    const std::string document =
        R"({"packets":[{ "stream_index": 1, "size": "8", "flags": "K__", "data_hash": "SHA256:)" + a +
        R"(" },{"side_data_list":[{}],"data_hash":"SHA256:)" + b + R"(","stream_index":0,"size":7}]})";
    for (const std::size_t step : {1u, 13u, 8192u}) {
        std::vector<std::pair<int, std::string>> hashes;
        PacketStreamParser reader(source.model, [&](int stream, std::string_view hash) {
            hashes.emplace_back(stream, hash);
            return Status::success();
        });
        for (std::size_t i = 0; i < document.size(); i += step) {
            reader.feed(std::string_view(document).substr(i, step));
        }
        const auto parsed = reader.finish();
        CHECK(parsed && parsed.value().totalPayloadBytes() == 15);
        CHECK((hashes == std::vector<std::pair<int, std::string>>{{1, a}, {0, b}}));
    }

    int calls = 0;
    const auto reject = [&](int, std::string_view) {
        ++calls;
        return makeError(ErrorCode::VerificationFailed, "packet mismatch");
    };
    for (const auto& hash : {std::string(), "SHA256:" + a.substr(1), "SHA256:" + a.substr(1) + "z", "SHA512:" + a}) {
        PacketStreamParser reader(source.model, reject);
        reader.feed(R"({"packets":[{ "stream_index": 0, "size": "8", "flags": "___", "data_hash": ")" + hash + R"(" }]})");
        CHECK(!reader.finish());
    }
    CHECK_EQ(0, calls);
    PacketStreamParser reader(source.model, reject);
    reader.feed(document);
    const auto result = reader.finish();
    CHECK(!result && result.error().message == "packet mismatch");
    CHECK_EQ(1, calls);
}

MONOSECT_TEST(verification_streams_hashes_only_when_requested_and_reuses_the_completed_index) {
    struct ProbeRunner final : IProcessRunner {
        bool cancelScan = false;
        bool includeHash = true;
        int hashRequests = 0;

        ProcessResult run(const ProcessSpec& spec, const ProcessCallbacks&) override {
            ProcessResult result;
            result.launched = true;
            result.exitCode = 0;
            const auto has = [&](const std::string& arg) {
                return std::find(spec.arguments.begin(), spec.arguments.end(), arg) != spec.arguments.end();
            };
            const bool hash = has("-show_data_hash") && has("sha256");
            hashRequests += hash;
            const std::string digest = "SHA256:" + std::string(64, 'a');
            if (has("-show_streams")) {
                result.stdoutText = R"({"streams":[{"index":5,"codec_type":"video","time_base":"1/25")";
                if (hash) {
                    result.stdoutText += R"(,"extradata_hash":")" + digest + "\"";
                }
                result.stdoutText += "}]}";
            } else {
                CHECK(has("-show_packets") && spec.onStdoutBytes && !spec.captureStdout);
                CHECK_EQ(hash, has("packet=stream_index,pts,dts,duration,size,pos,flags,data_hash"));
                std::string text = R"({"packets":[{ "stream_index": 5, "pts": 0, "size": "8", "flags": "K__")";
                if (hash && includeHash) {
                    text += R"(, "data_hash": ")" + digest + "\"";
                }
                text += " }]}";
                spec.onStdoutBytes(text.data(), text.size());
                result.canceled = cancelScan;
            }
            return result;
        }
        void terminateAll() override {}
    } runner;
    // Only file metadata is used. All ffprobe output comes from the runner.
    const std::filesystem::path file(__FILE__);
    FFprobeService service(runner, "ffprobe");
    VerificationEngine verifier(service, runner, "ffmpeg", {});
    const auto ordinary = service.probeAll(file);
    CHECK(ordinary && ordinary.value().container.isStillImage);
    CHECK_EQ(0, runner.hashRequests);
    const auto hashed = service.probe(file, {}, true);
    CHECK(hashed && hashed.value().streams.front().extradataHash == "SHA256:" + std::string(64, 'a'));
    CHECK(service.probe(file, {}, true));
    CHECK_EQ(1, runner.hashRequests);

    int calls = 0;
    const auto capture = [&](int stream, std::string_view hash) {
        CHECK_EQ(5, stream);
        CHECK_EQ(std::string(64, 'a'), hash);
        ++calls;
        return Status::success();
    };
    runner.cancelScan = true;
    const auto cancelled = verifier.measure(file, {}, capture);
    CHECK(!cancelled && cancelled.error().code == ErrorCode::ProcessCanceled);
    runner.cancelScan = false;
    runner.includeHash = false;
    const auto missing = verifier.measure(file, {}, capture);
    CHECK(!missing && missing.error().code == ErrorCode::VerificationFailed);
    runner.includeHash = true;
    CHECK(verifier.measure(file, {}, capture));
    CHECK(service.packetIndex(file));
    CHECK_EQ(4, service.stats().packetProbes);
    CHECK_EQ(2, calls);
    CHECK(verifier.measure(file, {}, capture)); // A cached index cannot supply hashes.
    CHECK_EQ(3, calls);
    CHECK_EQ(5, runner.hashRequests);
}
