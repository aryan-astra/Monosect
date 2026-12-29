#include "TestSupport.hpp"
#include "engine/JobRunner.hpp"
#include "engine/JobStore.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>

using namespace monosect::core;

namespace {

using Arguments = std::vector<std::string>;

std::string option(const Arguments& args, const std::string& name) {
    const auto found = std::find(args.begin(), args.end(), name);
    return found != args.end() && found + 1 != args.end() ? *(found + 1) : "";
}

// Two one-second audio packets, optionally with an attachment or video.
// Only the process boundary is simulated.
enum class Source { Audio, WithAttachment, WithVideo, PairedMp4 };
enum class CopyFault { None, BFrames, DroppedAudio, ShiftedAudio, ChangedSize, DiskFull, Denied, Cancel };

class SplitProcesses final : public IProcessRunner {
public:
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / makeJobId();
    JobRequest request;
    std::vector<Arguments> writes;
    bool overLimit = false;
    bool prioritiesMatch = true;
    CopyFault fault = CopyFault::None;
    int combinedWrites = 0;
    bool secondPart = false;
    const Source media;

    explicit SplitProcesses(Source type = Source::Audio) : media(type) {
        if (!std::filesystem::create_directory(directory)) {
            throw std::runtime_error("Could not create a private split test folder");
        }
        const auto file = media == Source::Audio ? "source.m4a" :
                          media == Source::WithAttachment ? "source.mkv" : "source.mp4";
        request.sourcePath = (directory / file).string();
        std::ofstream(request.sourcePath, std::ios::binary) << "ab";
        request.outputDirectory = directory.string();
        request.recordHistory = false;
        // The last AAC frame of the first part runs to 1.024 seconds.
        request.constraint.duration = DurationLimit{media == Source::PairedMp4 ? Rational{21, 20} : Rational{1}};
    }

    ~SplitProcesses() override {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }

    // 2 fps video with a one-second GOP and 8 kHz AAC. The second
    // part's first audio packet starts 192 samples after its keyframe.
    std::string pairedProbe(bool source, bool packets) const {
        std::ostringstream json;
        if (!packets) {
            json << R"({"format":{"format_name":"mov,mp4,m4a","start_time":"0","duration":")"
                 << (source ? 2 : 1) << R"("},"streams":[
                {"index":0,"codec_type":"video","codec_name":"h264","start_pts":0,"time_base":"1/2","has_b_frames":)"
                 << (fault == CopyFault::BFrames ? 2 : 0) << R"(},
                {"index":1,"codec_type":"audio","codec_name":"aac","start_pts":0,"time_base":"1/8000","sample_rate":"8000"}]})";
            return json.str();
        }
        const bool combined = !source && !option(writes.back(), "-movie_timescale").empty();
        json << R"({"packets":[)";
        for (int i = 0; i < (source ? 4 : 2); ++i) {
            if (i) { json << ','; }
            json << R"({"stream_index":0,"pts":)" << i << R"(,"dts":)" << i
                 << R"(,"duration":1,"size":1,"flags":")" << (i % 2 ? "___" : "K__") << R"("})";
        }
        const int origin = !source && secondPart ? 8000 : 0;
        for (int i = source ? -1 : (secondPart ? 8 : 0); i < (source || secondPart ? 16 : 8); ++i) {
            if (combined && fault == CopyFault::DroppedAudio && i == 7) { continue; }
            const int pts = i * 1024 - origin + (combined && fault == CopyFault::ShiftedAudio ? 1 : 0);
            json << R"(,{"stream_index":1,"pts":)" << pts << R"(,"dts":)" << pts
                 << R"(,"duration":)" << (i == 15 ? 640 : 1024)
                 << R"(,"size":)" << (combined && fault == CopyFault::ChangedSize ? 2 : 1)
                 << R"(,"flags":")" << (i < 0 ? "KD_" : "K__") << R"("})";
        }
        return json.str() + "]}";
    }

    ProcessResult run(const ProcessSpec& spec, const ProcessCallbacks&) override {
        ProcessResult result;
        result.launched = true;
        result.exitCode = 0;
        const auto& args = spec.arguments;
        if (spec.program == "ffmpeg") {
            writes.push_back(args);
            prioritiesMatch = prioritiesMatch && spec.lowPriority == request.lowPriority;
            if (const auto seek = option(args, "-ss"); !seek.empty()) {
                secondPart = seek == "1";
            }
            if (!option(args, "-movie_timescale").empty()) {
                ++combinedWrites;
                result.canceled = fault == CopyFault::Cancel;
                if (fault == CopyFault::DiskFull || fault == CopyFault::Denied) {
                    result.exitCode = 1;
                    result.stderrTail = {fault == CopyFault::DiskFull ? "No space left on device" : "Permission denied"};
                }
            }
            std::ofstream(args.back(), std::ios::binary).put('a');
            return result;
        }
        const bool source = args.back() == request.sourcePath;
        const bool packets = std::find(args.begin(), args.end(), "-show_packets") != args.end();
        if (media == Source::PairedMp4) {
            result.stdoutText = pairedProbe(source, packets);
        } else if (packets) {
            result.stdoutText = R"({"packets":[{"stream_index":0,"pts":0,"duration":48000,"size":1})";
            if (source) {
                result.stdoutText += R"(,{"stream_index":0,"pts":48000,"duration":48000,"size":1})";
            }
            if (media == Source::WithVideo) {
                result.stdoutText += R"(,{"stream_index":1,"pts":0,"duration":1,"size":1,"flags":"K__"},
                                         {"stream_index":1,"pts":1,"duration":1,"size":1})";
                if (source) {
                    result.stdoutText += R"(,{"stream_index":1,"pts":2,"duration":1,"size":1},
                                             {"stream_index":1,"pts":3,"duration":1,"size":1,"flags":"K__"})";
                }
            }
            result.stdoutText += "]}";
        } else {
            const std::string format = media == Source::WithAttachment ? "matroska" : "mov,mp4,m4a,3gp,3g2,mj2";
            result.stdoutText = R"({"format":{"format_name":")" + format + R"(","duration":")" +
                                (source || overLimit ? "2" : "1") + R"("},"streams":[
                {"index":0,"codec_type":"audio","codec_name":"aac","time_base":"1/48000"})";
            if (media == Source::WithAttachment) {
                result.stdoutText += R"(,{"index":1,"codec_type":"attachment","codec_name":"ttf"})";
            } else if (media == Source::WithVideo) {
                result.stdoutText += R"(,{"index":1,"codec_type":"video","codec_name":"h264","time_base":"1/2"})";
            }
            result.stdoutText += "]}";
        }
        return result;
    }
    void terminateAll() override {}
};

} // namespace

MONOSECT_TEST(paired_mp4_copy_checks_each_packet_in_the_normal_verification_scan) {
    SplitProcesses runner(Source::PairedMp4);
    runner.request.lowPriority = true;
    FFprobeService probe(runner, "ffprobe");
    JobRunner split(probe, runner, "ffmpeg");
    const auto result = split.run(runner.request, {});
    CHECK(result && result.value().succeeded && result.value().parts.size() == 2);
    CHECK_EQ(3, probe.stats().packetProbes);
    CHECK_EQ(2u, runner.writes.size());
    CHECK_EQ(2, runner.combinedWrites);
    CHECK(runner.prioritiesMatch);
    for (const auto& args : runner.writes) {
        CHECK_EQ("8000", option(args, "-movie_timescale"));
        CHECK_EQ("0", option(args, "-copypriorss:a"));
        CHECK_EQ("0", option(args, "-map_metadata"));
        CHECK_EQ("copy", option(args, "-c"));
        CHECK_EQ("1", option(args, "-t"));
        CHECK(option(args, "-frames:0").empty());
        CHECK(option(args, "-frames:1").empty());
    }
}

MONOSECT_TEST(paired_mp4_copy_falls_back_before_publishing_on_any_packet_mismatch) {
    for (auto fault : {CopyFault::DroppedAudio, CopyFault::ShiftedAudio, CopyFault::ChangedSize}) {
        SplitProcesses runner(Source::PairedMp4);
        runner.fault = fault;
        runner.request.maximumAttemptsPerPart = 1;
        FFprobeService probe(runner, "ffprobe");
        JobRunner split(probe, runner, "ffmpeg");
        const auto result = split.run(runner.request, {});
        CHECK(result && result.value().succeeded && result.value().parts.size() == 2);
        CHECK_EQ(1, runner.combinedWrites);
        CHECK_EQ(7u, runner.writes.size());  // rejected combined copy + two separate trim/trim/mux passes
        CHECK_EQ(4, probe.stats().packetProbes);
        CHECK(result && result.value().partsRewrittenAfterFailure == 0);
    }
}

MONOSECT_TEST(paired_mp4_keeps_separate_trims_for_reordered_video) {
    SplitProcesses runner(Source::PairedMp4);
    runner.fault = CopyFault::BFrames;
    FFprobeService probe(runner, "ffprobe");
    JobRunner split(probe, runner, "ffmpeg");
    const auto result = split.run(runner.request, {});
    CHECK(result && result.value().succeeded);
    CHECK_EQ(0, runner.combinedWrites);
    CHECK_EQ(6u, runner.writes.size());
}

MONOSECT_TEST(paired_mp4_copy_never_retries_cancellation_or_storage_errors) {
    for (auto fault : {CopyFault::DiskFull, CopyFault::Denied, CopyFault::Cancel}) {
        SplitProcesses runner(Source::PairedMp4);
        runner.fault = fault;
        FFprobeService probe(runner, "ffprobe");
        JobRunner split(probe, runner, "ffmpeg");
        const auto result = split.run(runner.request, {});
        CHECK(result && !result.value().succeeded && result.value().publishedFiles.empty());
        CHECK(result && result.value().canceled == (fault == CopyFault::Cancel));
        CHECK_EQ(1, runner.combinedWrites);
        CHECK_EQ(1u, runner.writes.size());
    }
}

MONOSECT_TEST(single_stream_copy_trims_directly_into_each_verified_m4a_part) {
    SplitProcesses runner;
    FFprobeService probe(runner, "ffprobe");
    JobRunner split(probe, runner, "ffmpeg");
    const auto result = split.run(runner.request, {});
    CHECK(result && result.value().succeeded);
    CHECK(result && result.value().publishedFiles.size() == 2);
    CHECK_EQ(3, probe.stats().packetProbes);
    CHECK_EQ(2u, runner.writes.size());
    for (std::size_t i = 0; i < runner.writes.size(); ++i) {
        const auto& args = runner.writes[i];
        CHECK_EQ("ipod", option(args, "-f"));
        CHECK_EQ(runner.request.sourcePath, option(args, "-i"));
        CHECK(std::find(args.begin(), args.end(), "-i") < std::find(args.begin(), args.end(), "-ss"));
        CHECK_EQ(std::to_string(i), option(args, "-ss"));
        CHECK_EQ("1", option(args, "-frames:0"));
        CHECK_EQ("copy", option(args, "-c"));
        CHECK(args.back().ends_with(".m4a.partial"));
        CHECK(!std::filesystem::exists(args.back()));
    }
}

MONOSECT_TEST(direct_copy_still_discards_a_part_over_the_duration_limit) {
    SplitProcesses runner;
    runner.overLimit = true;
    FFprobeService probe(runner, "ffprobe");
    JobRunner split(probe, runner, "ffmpeg");
    const auto result = split.run(runner.request, {});
    CHECK(result && !result.value().succeeded);
    CHECK(result && result.value().publishedFiles.empty());
    CHECK_EQ(2, probe.stats().packetProbes);
    CHECK_EQ(1u, runner.writes.size());
    CHECK(std::filesystem::exists(runner.request.sourcePath));
    CHECK_EQ(1, std::distance(std::filesystem::directory_iterator(runner.directory),
                              std::filesystem::directory_iterator{}));
}

MONOSECT_TEST(a_single_timed_stream_with_an_attachment_still_needs_the_mux) {
    SplitProcesses runner(Source::WithAttachment);
    FFprobeService probe(runner, "ffprobe");
    JobRunner split(probe, runner, "ffmpeg");
    const auto result = split.run(runner.request, {});
    CHECK(result && result.value().succeeded);
    CHECK_EQ(4u, runner.writes.size());
    for (std::size_t i = 1; i < runner.writes.size(); i += 2) {
        const auto& mux = runner.writes[i];
        CHECK_EQ(runner.writes[i - 1].back(), option(mux, "-i"));
        CHECK(std::find(mux.begin(), mux.end(), "1:1") != mux.end());
        CHECK(mux.back().ends_with(".mkv.partial"));
    }
}

MONOSECT_TEST(smart_cut_resumes_the_video_after_the_head_and_honors_process_priority) {
    // The second part starts at 1 s between keyframes. Encode the first
    // half-second of video and copy it from the next keyframe at 1.5 s.
    SplitProcesses runner(Source::WithVideo);
    runner.request.constraint.preservation = PreservationMode::SmartCut;
    runner.request.plannerSettings.subtractFrameDurationFromDurationLimit = false;
    runner.request.lowPriority = true;
    FFprobeService probe(runner, "ffprobe");
    JobRunner split(probe, runner, "ffmpeg");
    const auto result = split.run(runner.request, {});
    CHECK(result && result.value().succeeded);
    CHECK(result && result.value().parts.size() == 2 && result.value().parts.back().method == SegmentMethod::SmartCut);
    CHECK(runner.prioritiesMatch);
    CHECK_EQ(6u, runner.writes.size());
    if (runner.writes.size() != 6) { return; }

    const auto& head = runner.writes[3];
    const auto& body = runner.writes[4];
    const auto& concat = runner.writes[5];
    const Arguments maps{"-map", "0:0", "-map", "0:1"};
    for (const auto* args : {&head, &body}) {
        CHECK(std::search(args->begin(), args->end(), maps.begin(), maps.end()) != args->end());
        CHECK_EQ(2, std::count(args->begin(), args->end(), "-map"));
        CHECK_EQ("0", option(*args, "-copypriorss:a"));
        CHECK_EQ(1, std::count(args->begin(), args->end(), "-ss"));
    }
    CHECK_EQ("1", option(head, "-ss"));
    CHECK_EQ("libx264", option(head, "-c:1"));
    CHECK_EQ("1.500000", option(body, "-ss"));
    CHECK_EQ("copy", option(body, "-c"));
    CHECK(option(body, "-c:1").empty());
    CHECK_EQ("concat", option(concat, "-f"));
    CHECK_EQ("0", option(concat, "-map"));
}
