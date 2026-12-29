// Synthetic core benchmark. Compile against matching headers and release library:
// g++ -std=c++23 -O3 -Isrc tests/harness/media_bench.cpp build/libmonosect_core.a -o media_bench.exe
// Run one case per fresh process, e.g. media_bench.exe reordered_video 300000
// Compare digests first, then median timings across multiple runs of each case.
#include "core/ProbeParsing.hpp"
#include "core/Sha256.hpp"
#include "core/SplitPlanner.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace {
using namespace monosect::core;
using Clock = std::chrono::steady_clock;

double milliseconds(Clock::duration elapsed) {
    return std::chrono::duration<double, std::milli>(elapsed).count();
}

struct WorkingSet {
    std::string current = "null";
    std::string peak = "null";
};

WorkingSet workingSet() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS counters{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) {
        throw std::runtime_error("GetProcessMemoryInfo failed");
    }
    return {std::to_string(counters.WorkingSetSize), std::to_string(counters.PeakWorkingSetSize)};
#else
    return {};
#endif
}

// Closed 50-frame GOPs, sent as I0 P3 B1 B2 P6 B4 B5 ... . Leave incomplete
// groups at the end of each GOP or the source in presentation order.
int presentationFrame(int frame, int videoCount) {
    const int offset = frame % 50;
    if (offset == 0 || offset == 49) {
        return frame;
    }
    const int slot = (offset - 1) % 3;
    if (frame - slot + 2 >= videoCount) {
        return frame;
    }
    return slot == 0 ? frame + 2 : frame - 1;
}

MediaModel makeModel(int videoCount, int audioCount) {
    MediaModel model;
    model.path = videoCount ? "capture.mp4" : "capture.m4a";
    model.formatNames = "mov,mp4,m4a,3gp,3g2,mj2";
    if (videoCount) {
        auto& video = model.streams.emplace_back();
        video.index = 0;
        video.kind = StreamKind::Video;
        video.codecName = "h264";
        video.width = 1920;
        video.height = 1080;
        video.hasBFrames = 2;
        video.timebase = Rational{1, 12800};
        video.timebaseKnown = true;
        video.averageFrameRate = video.baseFrameRate = Rational{25, 1};
    }
    auto& audio = model.streams.emplace_back();
    audio.index = videoCount ? 1 : 0;
    audio.kind = StreamKind::Audio;
    audio.codecName = "aac";
    audio.sampleRate = 48000;
    audio.channels = 2;
    audio.timebase = Rational{1, 48000};
    audio.timebaseKnown = true;
    model.duration = std::max(Rational{videoCount, 25}, Rational{audioCount * 1024, 48000});
    model.durationResolved = model.durationTruth();
    return model;
}

// Keep the input buffer bounded independently of packet count. Feed the same
// 8 KiB reads as the Windows pipe reader, including splits inside JSON rows.
struct Input {
    static constexpr std::size_t chunkSize = 8192;
    Clock::duration ingest{};
    std::size_t jsonBytes = 0;
    ByteCount payload = 0;
    std::string buffer = "{\n    \"packets\": [\n";

    void send(PacketStreamParser& parser, std::size_t length) {
        const auto bytes = std::string_view(buffer).substr(0, length);
        const auto start = Clock::now();
        parser.feed(bytes);
        ingest += Clock::now() - start;
        jsonBytes += length;
        buffer.erase(0, length);
    }

    void generate(PacketStreamParser& parser, int videoCount, int audioCount, ByteCount header) {
        buffer.reserve(chunkSize + 256);
        int video = 0, audio = 0;
        // At 25 fps and 48 kHz AAC (1024 samples), 8 video frames last as
        // long as 15 audio packets. Interleave by DTS, including video preroll.
        while (video < videoCount || audio < audioCount) {
            const bool picture = video < videoCount && (audio == audioCount || (video - 2) * 15 <= audio * 8);
            const int stream = picture || !videoCount ? 0 : 1;
            const int pts = picture ? presentationFrame(video, videoCount) * 512 : audio * 1024;
            const int dts = picture ? (video - 2) * 512 : pts;
            const bool key = !picture || video % 50 == 0;
            int size = 400 + (audio * 71) % 225;
            if (picture) {
                const int base = key ? 110000 : (pts > video * 512 ? 40000 : 12000);
                size = base + static_cast<int>((video * 7919LL) % 22001);
            }
            if (audio + video) {
                buffer += ",\n";
            }
            buffer += "        { \"stream_index\": " + std::to_string(stream) + ", \"pts\": " + std::to_string(pts);
            buffer += ", \"dts\": " + std::to_string(dts) + ", \"duration\": " + (picture ? "512" : "1024");
            buffer += ", \"size\": \"" + std::to_string(size) + "\", \"pos\": \"" + std::to_string(header + payload);
            buffer += key ? "\", \"flags\": \"K__\" }" : "\", \"flags\": \"___\" }";
            payload += size;
            picture ? ++video : ++audio;
            if (buffer.size() >= chunkSize) {
                send(parser, chunkSize);
            }
        }
        buffer += "\n    ]\n}\n";
        if (buffer.size() > chunkSize) {
            send(parser, chunkSize);
        }
        send(parser, buffer.size());
    }
};

// Validation and serialization happen after both the timers and peak sample.
std::string checkPlan(const SplitPlan& plan, const PacketIndex& index, const Rational& duration) {
    if (!plan.planned || !plan.respectsHardSizeLimit() || !plan.respectsHardDurationLimit()) {
        throw std::runtime_error("Planning failed: " + plan.failureExplanation);
    }
    auto summary = plan.toJson();
    Rational start{0, 1};
    ByteCount payload = 0;
    std::int64_t covered = 0;
    for (const auto& part : plan.segments) {
        if (part.startSeconds != start || part.endSeconds <= start ||
            part.predictedPayloadBytes != index.totalPayloadBytesInRange(start, part.endSeconds)) {
            throw std::runtime_error("Inconsistent part boundary or byte count");
        }
        for (const auto& track : index.tracks()) {
            const auto count = track.packetsInRange(start, part.endSeconds);
            summary += "," + std::to_string(count);
            covered += count;
        }
        start = part.endSeconds;
        payload += part.predictedPayloadBytes;
    }
    if (start != duration || payload != index.totalPayloadBytes() ||
        covered != static_cast<std::int64_t>(index.totalPacketCount())) {
        throw std::runtime_error("Plan does not cover every packet");
    }
    return sha256Hex(summary);
}

void run(std::string_view scenario, int packets) {
    const int videoCount = scenario == "ordered_audio" ? 0 : (packets * 8 + 11) / 23;
    const int audioCount = packets - videoCount;
    auto model = makeModel(videoCount, audioCount);
    const ByteCount header = 4096 + packets * (videoCount ? 12 : 4);
    PacketStreamParser parser(model);
    Input input;
    input.generate(parser, videoCount, audioCount, header);
    const auto finishStart = Clock::now();
    const auto result = parser.finish();
    const auto finish = Clock::now() - finishStart;
    const auto indexed = workingSet();
    if (!result) {
        throw std::runtime_error(result.error().message);
    }
    const auto& index = result.value();
    const auto* audio = index.track(videoCount ? 1 : 0);
    const auto* video = videoCount ? index.track(0) : nullptr;
    if (index.totalPacketCount() != static_cast<std::size_t>(packets) ||
        index.totalPayloadBytes() != input.payload || index.untimedPacketCount() ||
        !audio || audio->size() != static_cast<std::size_t>(audioCount) ||
        audio->hasReordering() || audio->keyframeCount() != audio->size() ||
        (videoCount && (!video || !video->hasReordering() ||
                        video->keyframeCount() != static_cast<std::size_t>((videoCount + 49) / 50)))) {
        throw std::runtime_error("Packet index differs from generated source");
    }
    model.fileSize = header + input.payload;
    SizeModel sizes;
    sizes.seedFromSource(model.formatNames, model.fileSize, input.payload);
    UserConstraint constraint;
    if (scenario == "smart_cut") {
        constraint.preservation = PreservationMode::SmartCut;
        constraint.duration = DurationLimit{Rational{30, 1}};
    } else if (scenario == "long_many_parts") {
        constraint.size = SizeLimit{16 * kMiB, {}};
        constraint.duration = DurationLimit{Rational{10, 1}};
    } else {
        constraint.size = SizeLimit{(videoCount ? 100 : 25) * kMiB, {}};
    }
    const auto planStart = Clock::now();
    SplitPlanner planner(model, index, constraint, NamingPolicy{}, sizes);
    const auto planned = planner.plan("output");
    const auto planning = Clock::now() - planStart;
    const auto memory = workingSet();
    if (!planned) {
        throw std::runtime_error(planned.error().message);
    }
    const auto& plan = planned.value();
    const auto digest = checkPlan(plan, index, *model.duration);
    std::cout << std::fixed << std::setprecision(3)
              << "{\"scenario\":\"" << scenario << "\",\"packets\":" << index.totalPacketCount()
              << ",\"video_packets\":" << videoCount << ",\"audio_packets\":" << audioCount
              << ",\"json_bytes\":" << input.jsonBytes << ",\"payload_bytes\":" << index.totalPayloadBytes()
              << ",\"parts\":" << plan.partCount() << ",\"digest\":\"" << digest << "\""
              << ",\"ingest_ms\":" << milliseconds(input.ingest) << ",\"finish_ms\":" << milliseconds(finish)
              << ",\"plan_ms\":" << milliseconds(planning)
              << ",\"index_working_set_bytes\":" << indexed.current
              << ",\"peak_working_set_bytes\":" << memory.peak << "}\n";
}
} // namespace

int main(int argc, char** argv) {
    const std::string_view scenario = argc > 1 ? argv[1] : "";
    if (argc > 3 || (scenario != "ordered_audio" && scenario != "reordered_video" &&
                     scenario != "long_many_parts" && scenario != "smart_cut")) {
        std::cerr << "Usage: media_bench ordered_audio|reordered_video|long_many_parts|smart_cut [packets]\n";
        return 2;
    }
    int packets = scenario == "long_many_parts" ? 500000 : 300000;
    if (argc == 3) {
        const std::string_view count = argv[2];
        const auto parsed = std::from_chars(count.data(), count.data() + count.size(), packets);
        if (parsed.ec != std::errc{} || parsed.ptr != count.data() + count.size() ||
            packets < 1000 || packets > 1000000) {
            std::cerr << "Expected an integer packet count from 1000 to 1000000.\n";
            return 2;
        }
    }
    try {
        run(scenario, packets);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
