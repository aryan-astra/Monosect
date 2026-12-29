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

// Two one-second audio packets. Only the process boundary is simulated.
class AudioSplit final : public IProcessRunner {
public:
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / makeJobId();
    JobRequest request;
    std::vector<Arguments> writes;
    bool overLimit = false;
    const bool attachment;

    explicit AudioSplit(bool withAttachment = false) : attachment(withAttachment) {
        if (!std::filesystem::create_directory(directory)) {
            throw std::runtime_error("Could not create a private split test folder");
        }
        request.sourcePath = (directory / (attachment ? "source.mkv" : "source.m4a")).string();
        std::ofstream(request.sourcePath, std::ios::binary) << "ab";
        request.outputDirectory = directory.string();
        request.recordHistory = false;
        request.constraint.duration = DurationLimit{Rational{1, 1}};
    }

    ~AudioSplit() override {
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
            std::ofstream(args.back(), std::ios::binary).put('a');
            return result;
        }
        const bool source = args.back() == request.sourcePath;
        if (std::find(args.begin(), args.end(), "-show_packets") != args.end()) {
            result.stdoutText = R"({"packets":[{"stream_index":0,"pts":0,"duration":48000,"size":1})";
            if (source) {
                result.stdoutText += R"(,{"stream_index":0,"pts":48000,"duration":48000,"size":1})";
            }
            result.stdoutText += "]}";
        } else {
            const std::string format = attachment ? "matroska" : "mov,mp4,m4a,3gp,3g2,mj2";
            result.stdoutText = R"({"format":{"format_name":")" + format + R"(","duration":")" +
                                (source || overLimit ? "2" : "1") + R"("},"streams":[
                {"index":0,"codec_type":"audio","codec_name":"aac","time_base":"1/48000"})";
            if (attachment) {
                result.stdoutText += R"(,{"index":1,"codec_type":"attachment","codec_name":"ttf"})";
            }
            result.stdoutText += "]}";
        }
        return result;
    }
    void terminateAll() override {}
};

} // namespace

MONOSECT_TEST(single_stream_copy_trims_directly_into_each_verified_m4a_part) {
    AudioSplit runner;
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
    AudioSplit runner;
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
    AudioSplit runner(true);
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
