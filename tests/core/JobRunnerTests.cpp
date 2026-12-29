#include "TestSupport.hpp"
#include "engine/JobRunner.hpp"
#include "engine/JobStore.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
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
enum class Source { Audio, WithAttachment, WithVideo };

class SplitProcesses final : public IProcessRunner {
public:
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / makeJobId();
    JobRequest request;
    std::vector<Arguments> writes;
    bool overLimit = false;
    bool prioritiesMatch = true;
    const Source media;

    explicit SplitProcesses(Source type = Source::Audio) : media(type) {
        if (!std::filesystem::create_directory(directory)) {
            throw std::runtime_error("Could not create a private split test folder");
        }
        const auto file = media == Source::WithVideo ? "source.mp4" :
                          media == Source::WithAttachment ? "source.mkv" : "source.m4a";
        request.sourcePath = (directory / file).string();
        std::ofstream(request.sourcePath, std::ios::binary) << "ab";
        request.outputDirectory = directory.string();
        request.recordHistory = false;
        request.constraint.duration = DurationLimit{Rational{1, 1}};
    }

    ~SplitProcesses() override {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }

    ProcessResult run(const ProcessSpec& spec, const ProcessCallbacks&) override {
        ProcessResult result;
        result.launched = true;
        result.exitCode = 0;
        const auto& args = spec.arguments;
        if (spec.program == "ffmpeg") {
            writes.push_back(args);
            prioritiesMatch = prioritiesMatch && spec.lowPriority == request.lowPriority;
            std::ofstream(args.back(), std::ios::binary).put('a');
            return result;
        }
        const bool source = args.back() == request.sourcePath;
        if (std::find(args.begin(), args.end(), "-show_packets") != args.end()) {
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
