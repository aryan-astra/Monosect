#include "TestSupport.hpp"

#include "monitor/HardwareCapabilities.hpp"

#include <algorithm>

using namespace monosect::core;

namespace {

struct ProbeRunner final : IProcessRunner {
    ProcessResult listing;
    std::stop_source* stopOnEncode = nullptr;
    std::vector<ProcessSpec> calls;

    ProcessResult run(const ProcessSpec& spec, const ProcessCallbacks& callbacks) override {
        calls.push_back(spec);
        CHECK(spec.lowPriority);
        CHECK(callbacks.shouldCancel != nullptr);
        if (spec.arguments.back() == "-encoders") {
            return listing;
        }
        ProcessResult result;
        if (stopOnEncode) {
            stopOnEncode->request_stop();
            CHECK(callbacks.shouldCancel());
            return result;
        }
        result.launched = true;
        if (std::find(spec.arguments.begin(), spec.arguments.end(), "h264_qsv") != spec.arguments.end()) {
            result.exitCode = 0;
        } else {
            result.exitCode = 1;
            result.stderrTail.emplace_back("device unavailable");
        }
        return result;
    }

    void terminateAll() override {}
};

} // namespace

MONOSECT_TEST(hardware_probe_cancels_the_active_encoder_and_skips_the_remaining_list) {
    ProbeRunner runner;
    runner.listing.launched = true;
    runner.listing.exitCode = 0;
    runner.listing.stdoutText = " V....D h264_nvenc  NVIDIA\n V..... h264_qsv  Intel\n";
    std::stop_source stop;
    runner.stopOnEncode = &stop;
    HardwareCapabilityProbe probe(runner, "ffmpeg");
    CHECK(!probe.probe(stop.get_token()).probed);
    CHECK_EQ(2u, runner.calls.size());
    CHECK(!probe.probe(stop.get_token()).probed);
    CHECK_EQ(2u, runner.calls.size());
}

MONOSECT_TEST(hardware_probe_checks_each_supported_video_encoder_once) {
    ProbeRunner runner;
    runner.listing.launched = true;
    runner.listing.exitCode = 0;
    runner.listing.stdoutText =
        "Encoders:\r\n"
        " A..... hevc_amf    wrong media type\r\n"
        " V....D libx264     software encoder\r\n"
        " V....D h264_nvenc  NVIDIA NVENC H.264 encoder\r\n"
        " V....D h264_nvenc  duplicate\r\n"
        "\tV.....\th264_qsv\tIntel encoder";

    const auto answer = HardwareCapabilityProbe(runner, "ffmpeg").probe();
    CHECK(answer.probed);
    CHECK(answer.probeError.empty());
    CHECK_EQ(std::size_t{3}, runner.calls.size());
    CHECK_EQ(std::size_t{2}, answer.encoders.size());
    CHECK_EQ(std::string("h264_qsv"), answer.usableEncoderFor("h264"));
    CHECK(answer.usableEncoderFor("hevc").empty());
    CHECK(answer.describe().find("NVML") == std::string::npos);
    const auto disabled = answer.toGpuCapability(false, true);
    CHECK(!disabled.encoderUsable);
    CHECK(disabled.name.find("disabled") != std::string::npos);
    if (answer.encoders.size() == 2) {
        CHECK(!answer.encoders[0].usable);
        CHECK(answer.encoders[0].detail.find("device unavailable") != std::string::npos);
        CHECK_EQ(std::string("Intel encoder"), answer.encoders[1].description);
    }
}

MONOSECT_TEST(hardware_probe_never_relaunches_an_empty_or_failed_listing) {
    ProbeRunner runner;
    HardwareCapabilityProbe probe(runner, "ffmpeg");
    runner.listing.launchError = "missing executable";
    CHECK(probe.probe().probeError.find("missing executable") != std::string::npos);
    CHECK_EQ(std::size_t{1}, runner.calls.size());

    runner.listing.launched = true;
    runner.listing.exitCode = 0;
    runner.listing.stdoutText = " V....D libx264  software encoder\n";
    CHECK(!probe.probe().probeError.empty());
    CHECK_EQ(std::size_t{2}, runner.calls.size());

    // Failed or canceled listings can contain partial output.
    runner.listing.stdoutText = " V..... h264_qsv  Intel encoder\n";
    runner.listing.exitCode = 1;
    CHECK(probe.probe().encoders.empty());
    CHECK_EQ(std::size_t{3}, runner.calls.size());
    runner.listing.exitCode = 0;
    runner.listing.canceled = true;
    CHECK(probe.probe().probeError.find("deadline") != std::string::npos);
    CHECK_EQ(std::size_t{4}, runner.calls.size());
}
