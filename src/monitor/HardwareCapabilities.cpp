#include "monitor/HardwareCapabilities.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <sstream>
#include <string_view>

namespace monosect::core {
namespace {

/// The hardware encoders MonoSect knows how to probe, with the vendor and the
/// codec each one produces.  A build that lists anything outside this table is
/// still described in the log; it is simply not offered, because MonoSect has no
/// mapping from it to a preservation decision.
struct EncoderCandidate {
    const char* encoder;
    const char* vendor;
    const char* codec;
};

constexpr EncoderCandidate kCandidates[] = {
    {"h264_nvenc", "NVIDIA", "h264"},
    {"hevc_nvenc", "NVIDIA", "hevc"},
    {"h264_qsv", "Intel", "h264"},
    {"hevc_qsv", "Intel", "hevc"},
    {"h264_amf", "AMD", "h264"},
    {"hevc_amf", "AMD", "hevc"},
    {"h264_videotoolbox", "Apple", "h264"},
    {"hevc_videotoolbox", "Apple", "hevc"},
};

// Both the listing and the test encode run below normal priority. A hung
// listing must also release the background worker when the window closes.
ProcessResult runProbe(IProcessRunner& runner, ProcessSpec& spec, double timeoutSeconds, std::stop_token stop) {
    spec.lowPriority = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(timeoutSeconds);
    ProcessCallbacks callbacks;
    callbacks.shouldCancel = [deadline, stop] { return stop.stop_requested() || std::chrono::steady_clock::now() >= deadline; };
    return runner.run(spec, callbacks);
}

/// True when FFmpeg's `-encoders` flag column looks like one.  The column is six
/// characters drawn from `-.AVSDFTXBOLmisl8I`; anything else is a banner or a
/// blank line and must not be mistaken for a row.
bool looksLikeFlagColumn(std::string_view column) {
    return column.size() == 6 && column.front() == 'V' &&
           column.find_first_not_of("-.AVSDFTXBOLmisl8I") == std::string_view::npos;
}

// A listing contains hundreds of descriptions. Read only flags and name until
// a row matches one of our vendor encoders.
std::string_view takeColumn(std::string_view& line) {
    const auto first = line.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
        line = {};
        return {};
    }
    line.remove_prefix(first);
    const auto token = line.substr(0, line.find_first_of(" \t"));
    line.remove_prefix(token.size());
    return token;
}

} // namespace

const std::vector<std::string>& HardwareCapabilityProbe::vendorPreferenceOrder() {
    // NVENC first: it is the most widely available and the most predictable in
    // its rate control.  The order only decides which encoder is picked when a
    // machine has more than one usable; the user is told which one was chosen.
    static const std::vector<std::string> order{"NVIDIA", "Intel", "AMD", "Apple"};
    return order;
}

HardwareCapabilityProbe::HardwareCapabilityProbe(IProcessRunner& runner, std::string ffmpegPath,
                                                 double perEncoderTimeoutSeconds)
    : runner_(runner), ffmpegPath_(std::move(ffmpegPath)),
      perEncoderTimeoutSeconds_(std::isfinite(perEncoderTimeoutSeconds) && perEncoderTimeoutSeconds > 0.5
                                    ? perEncoderTimeoutSeconds : 8.0) {}

std::vector<EncoderProbe> HardwareCapabilityProbe::listEncoders(std::string& error, std::stop_token stop) {
    ProcessSpec spec;
    spec.program = ffmpegPath_;
    spec.arguments = {"-hide_banner", "-nostdin", "-loglevel", "error", "-encoders"};
    spec.captureStdout = true;
    spec.maxCapturedBytes = 1024 * 1024;
    const ProcessResult result = runProbe(runner_, spec, perEncoderTimeoutSeconds_, stop);
    if (result.canceled) {
        error = "FFmpeg did not finish listing encoders before the deadline.";
        return {};
    }
    if (!result.launched) {
        error = "FFmpeg could not be started, so no encoder could be checked: " + result.launchError;
        return {};
    }
    if (result.exitCode != 0) {
        error = "FFmpeg could not list the encoders (exit code " + std::to_string(result.exitCode) + ").";
        return {};
    }

    std::vector<EncoderProbe> out;
    std::string_view listing(result.stdoutText);
    while (!listing.empty()) {
        const auto end = listing.find_first_of("\r\n");
        auto line = listing.substr(0, end);
        listing = end == std::string_view::npos ? std::string_view{} : listing.substr(end + 1);
        if (!looksLikeFlagColumn(takeColumn(line))) {
            continue;
        }
        const auto name = takeColumn(line);
        for (const EncoderCandidate& candidate : kCandidates) {
            if (name != candidate.encoder) {
                continue;
            }
            if (std::any_of(out.begin(), out.end(), [name](const auto& row) { return row.encoder == name; })) {
                break;
            }
            EncoderProbe probe;
            probe.encoder = name;
            probe.vendor = candidate.vendor;
            probe.codecName = candidate.codec;
            probe.listed = true;
            const auto first = line.find_first_not_of(" \t");
            if (first != std::string_view::npos) {
                probe.description = line.substr(first);
            }
            out.push_back(std::move(probe));
            break;
        }
    }
    if (out.empty()) {
        error = "This FFmpeg build lists none of the hardware encoders MonoSect knows how to test.";
    }
    return out;
}

bool HardwareCapabilityProbe::testEncoder(const std::string& encoder, std::string& detail, std::stop_token stop) {
    // Let FFmpeg negotiate the pixel format in the same process. Forcing
    // yuv420p first used to repeat every failed probe, including missing drivers.
    ProcessSpec spec;
    spec.program = ffmpegPath_;
    spec.arguments = {"-hide_banner", "-nostdin", "-loglevel", "error",
                      "-abort_on", "empty_output", "-filter_threads", "1",
                      "-f", "lavfi", "-i", "color=c=black:s=320x240:r=25",
                      "-frames:v", "1", "-threads", "1", "-c:v", encoder, "-f", "null", "-"};
    spec.maxCapturedBytes = 16 * 1024;
    const ProcessResult result = runProbe(runner_, spec, perEncoderTimeoutSeconds_, stop);
    if (result.canceled) {
        detail = "the one-frame test encode did not finish before the deadline";
    } else if (!result.launched) {
        detail = "FFmpeg could not be started for the probe: " + result.launchError;
    } else if (result.exitCode != 0) {
        const std::string message = joinForDisplay(result.stderrTail, 400);
        detail = message.empty() ? "the one-frame test encode failed without a message"
                                 : "the one-frame test encode failed: " + message;
    } else {
        return true;
    }
    return false;
}

HardwareCapabilities HardwareCapabilityProbe::probe(std::stop_token stop) {
    if (stop.stop_requested()) { return {}; }
    HardwareCapabilities capabilities;
    const auto started = std::chrono::steady_clock::now();
    capabilities.encoders = listEncoders(capabilities.probeError, stop);

    for (EncoderProbe& probe : capabilities.encoders) {
        std::string detail;
        if (stop.stop_requested()) { return {}; }
        probe.usable = testEncoder(probe.encoder, detail, stop);
        probe.detail = probe.usable ? "a one-frame test encode succeeded on this machine" : detail;
        if (probe.usable &&
            std::find(capabilities.usableVendors.begin(), capabilities.usableVendors.end(), probe.vendor) ==
                capabilities.usableVendors.end()) {
            capabilities.usableVendors.push_back(probe.vendor);
        }
    }

    if (stop.stop_requested()) { return {}; }
    capabilities.probed = true;
    capabilities.probeSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    return capabilities;
}

std::string HardwareCapabilities::anyUsableEncoderFor(const std::string& codecName) const {
    for (const EncoderProbe& probe : encoders) {
        if (probe.usable && probe.codecName == codecName) {
            return probe.encoder;
        }
    }
    return {};
}

std::string HardwareCapabilities::usableEncoderFor(const std::string& codecName) const {
    for (const std::string& vendor : HardwareCapabilityProbe::vendorPreferenceOrder()) {
        for (const EncoderProbe& probe : encoders) {
            if (probe.usable && probe.codecName == codecName && probe.vendor == vendor) {
                return probe.encoder;
            }
        }
    }
    return anyUsableEncoderFor(codecName);
}

GpuCapability HardwareCapabilities::toGpuCapability(bool userEnabledGpu, bool jobWillEncode) const {
    GpuCapability gpu;
    gpu.telemetryAvailable = telemetryAvailable;
    if (!probed) {
        gpu.vendor = "none";
        gpu.name = "not probed yet";
        gpu.probeDetail = "the hardware encoder probe has not run on this machine yet";
        return gpu;
    }
    if (!probeError.empty() && encoders.empty()) {
        gpu.vendor = "none";
        gpu.name = "no hardware encoder was verified";
        gpu.probeDetail = probeError;
        return gpu;
    }
    // `encoderPresent` means "listed", `encoderUsable` means "a real encode
    // worked".  ResourcePolicy only picks a GPU encoder when both are true, so a
    // listed-but-broken encoder can never be selected.
    bool anyListed = false;
    for (const EncoderProbe& probe : encoders) {
        anyListed = anyListed || probe.listed;
        if (!probe.usable && !probe.detail.empty() &&
            gpu.probeDetail.find(probe.encoder) == std::string::npos) {
            gpu.probeDetail += (gpu.probeDetail.empty() ? "" : "; ");
            gpu.probeDetail += probe.encoder + ": " + probe.detail;
        }
    }
    gpu.encoderPresent = anyListed;
    const std::string encoder = userEnabledGpu && jobWillEncode ? usableEncoderFor("h264") : std::string{};
    if (!encoder.empty()) {
        gpu.encoderUsable = true;
        gpu.usableEncoder = encoder;
        for (const EncoderProbe& probe : encoders) {
            if (probe.encoder == encoder) {
                gpu.vendor = probe.vendor;
                gpu.name = probe.description;
                break;
            }
        }
    } else if (jobWillEncode) {
        gpu.vendor = usableVendors.empty() ? "none" : usableVendors.front();
        gpu.name = userEnabledGpu ? "no usable H.264 hardware encoder was verified"
                                  : "hardware encoding is disabled";
    } else {
        gpu.vendor = "none";
        gpu.name = "no hardware encoder is needed by this job (it copies packets)";
    }
    return gpu;
}

std::string HardwareCapabilities::describe() const {
    std::ostringstream text;
    if (!probed) {
        text << "The hardware encoder probe has not run yet, so MonoSect cannot say what this machine can "
                "accelerate. Until it has, the software encoders are used.";
        return text.str();
    }
    if (encoders.empty()) {
        text << (probeError.empty() ? "No hardware video encoder was verified." : probeError)
             << " MonoSect will use software encoders when re-encoding is required.";
        return text.str();
    }
    int usable = 0;
    for (const EncoderProbe& probe : encoders) {
        if (probe.usable) {
            ++usable;
        }
    }
    text << "Checked " << encoders.size() << " hardware encoder(s) with a real one-frame test encode: " << usable
         << " usable, " << (encoders.size() - static_cast<std::size_t>(usable)) << " refused. ";
    for (const EncoderProbe& probe : encoders) {
        text << (probe.usable ? "  " : "  ") << probe.encoder << ": " << (probe.usable ? "usable" : "not usable")
             << (probe.usable ? std::string() : " (" + probe.detail + ")") << "\n";
    }
    // Encoder support and utilization come from independent sources.
    if (!telemetryDetail.empty()) {
        text << "  GPU utilization telemetry: " << (telemetryAvailable ? "" : "not available - ")
             << telemetryDetail << ".";
    }
    return text.str();
}

} // namespace monosect::core
