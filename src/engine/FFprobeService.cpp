#include "engine/FFprobeService.hpp"

#include <chrono>
#include <exception>
#include <limits>
#include <system_error>

namespace monosect::core {
namespace {

Error noPacketsError(const std::string& path) {
    return Error{ErrorCode::ProbeFailed,
                 "ffprobe reported no packets for this file, so its exact sizes cannot be planned.",
                 "path: " + path,
                 "The file may use a format MonoSect cannot index packet by packet; try re-muxing it to MKV or "
                 "MP4 first."};
}

} // namespace

bool FFprobeService::CacheKey::operator<(const CacheKey& other) const {
    if (path != other.path) {
        return path < other.path;
    }
    if (size != other.size) {
        return size < other.size;
    }
    return writeTimeTicks < other.writeTimeTicks;
}

FFprobeService::FFprobeService(IProcessRunner& runner, std::string ffprobePath)
    : runner_(runner), ffprobePath_(std::move(ffprobePath)) {}

Result<FFprobeService::CacheKey> FFprobeService::keyFor(const std::filesystem::path& path) const {
    std::error_code error;
    if (!std::filesystem::exists(path, error) || error) {
        return Error{ErrorCode::FileNotFound, "That file does not exist (or cannot be reached).",
                     "path: " + path.string(), "Check the path and try again."};
    }
    CacheKey key;
    key.path = path.string();
    key.size = std::filesystem::file_size(path, error);
    if (error) {
        key.size = 0;
    }
    const auto writeTime = std::filesystem::last_write_time(path, error);
    if (!error) {
        key.writeTimeTicks = static_cast<std::int64_t>(writeTime.time_since_epoch().count());
    }
    return key;
}

Error FFprobeService::interpretProbeFailure(const ProcessResult& result, const std::filesystem::path& path) {
    if (!result.launched) {
        return Error{ErrorCode::ProbeBinaryMissing,
                     "ffprobe could not be started.",
                     result.launchError.empty() ? std::string() : result.launchError,
                     "Install the FFmpeg runtime from Settings, or point MonoSect at an existing ffprobe.exe."};
    }
    std::string detail;
    for (const std::string& line : result.stderrTail) {
        if (detail.size() > 600) {
            break;
        }
        detail += line;
        detail += ' ';
    }
    if (detail.empty()) {
        detail = "ffprobe exited with code " + std::to_string(result.exitCode);
    }
    if (detail.find("No such file or directory") != std::string::npos) {
        return Error{ErrorCode::FileNotFound, "That file could not be opened.", detail,
                     "Check that the file still exists and that no other program has locked it."};
    }
    if (detail.find("Permission denied") != std::string::npos) {
        return Error{ErrorCode::FileAccessDenied, "That file could not be opened because access was denied.", detail,
                     "Close the program that is holding the file, or copy it to a folder you own."};
    }
    if (detail.find("Invalid data found") != std::string::npos ||
        detail.find("moov atom not found") != std::string::npos ||
        detail.find("End of file") != std::string::npos) {
        return Error{ErrorCode::UnsupportedInputFormat,
                     "That file is not a complete media file MonoSect can read.",
                     detail + " path: " + path.string(),
                     "Check that the file is not still being downloaded or copied."};
    }
    return Error{ErrorCode::ProbeFailed, "Reading the file's structure failed.", detail,
                 "The file may be damaged; try another file to confirm."};
}

Result<std::string> FFprobeService::version() {
    ProcessSpec spec;
    spec.program = ffprobePath_;
    spec.arguments = {"-hide_banner", "-v", "error", "-version"};
    spec.captureStdout = true;
    spec.captureStderr = true;
    const ProcessResult result = runner_.run(spec, ProcessCallbacks{});
    if (!result.launched || result.exitCode != 0) {
        return failure<std::string>(interpretProbeFailure(result, {}));
    }
    const std::vector<std::string> lines = splitLines(result.stdoutText);
    if (lines.empty()) {
        return Error{ErrorCode::ProbeBinaryMissing, "ffprobe did not report its version.", ffprobePath_,
                     "Reinstall the FFmpeg runtime from Settings."};
    }
    return lines.front();
}

Result<MediaModel> FFprobeService::probe(const std::filesystem::path& path, const CancelCheck& shouldCancel) {
    return probe(path, shouldCancel, false);
}

Result<MediaModel> FFprobeService::probe(const std::filesystem::path& path, const CancelCheck& shouldCancel,
                                        bool hashExtradata) {
    if (shouldCancel && shouldCancel()) {
        return Error{ErrorCode::ProcessCanceled, "The container probe was cancelled."};
    }
    auto key = keyFor(path);
    if (!key.has_value()) {
        return failure<MediaModel>(key.error());
    }
    if (const auto found = cache_.find(key.value());
        found != cache_.end() && (!hashExtradata || found->second.hashedExtradata)) {
        ++stats_.cacheHits;
        return found->second.model;
    }
    auto entry = readContainer(path, key.value(), shouldCancel, hashExtradata);
    if (!entry) {
        return entry.error();
    }
    return entry.value()->model;
}

Result<FFprobeService::CacheEntry*> FFprobeService::readContainer(const std::filesystem::path& path,
                                                                  const CacheKey& key,
                                                                  const CancelCheck& shouldCancel,
                                                                  bool hashExtradata) {
    ProcessSpec spec;
    spec.program = ffprobePath_;
    spec.arguments = probeArguments(key.path, /*wantChapters=*/true, hashExtradata);
    spec.captureStdout = true;
    ProcessCallbacks callbacks;
    callbacks.shouldCancel = shouldCancel;
    const auto start = std::chrono::steady_clock::now();
    const ProcessResult result = runner_.run(spec, callbacks);
    stats_.probeSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    ++stats_.containerProbes;
    if (result.canceled || (shouldCancel && shouldCancel())) {
        return Error{ErrorCode::ProcessCanceled, "The container probe was cancelled."};
    }
    if (!result.launched || result.exitCode != 0) {
        return interpretProbeFailure(result, path);
    }

    auto document = parseJson(result.stdoutText);
    if (!document.has_value()) {
        return document.error();
    }

    auto model = parseContainerModel(document.value(), key.path, static_cast<ByteCount>(key.size));
    if (!model.has_value()) {
        return model.error();
    }
    // Replaced files must not retain their old, potentially large packet tables.
    forget(path);
    auto entry = cache_.emplace(key, CacheEntry{std::move(model.value()), std::nullopt, hashExtradata});
    return &entry.first->second;
}

Result<PacketIndex> FFprobeService::packetIndex(const std::filesystem::path& path, const CancelCheck& shouldCancel) {
    return packetIndex(path, shouldCancel, {});
}

Result<PacketIndex> FFprobeService::packetIndex(const std::filesystem::path& path, const CancelCheck& shouldCancel,
                                               const PacketHashCallback& onHash) {
    if (shouldCancel && shouldCancel()) {
        return Error{ErrorCode::ProcessCanceled, "The packet scan was cancelled."};
    }
    auto key = keyFor(path);
    if (!key.has_value()) {
        return failure<PacketIndex>(key.error());
    }
    CacheEntry* entry;
    if (const auto found = cache_.find(key.value()); found != cache_.end()) {
        entry = &found->second;
        if (!onHash && entry->index) {
            ++stats_.cacheHits;
            return *entry->index;
        }
    } else {
        auto probed = readContainer(path, key.value(), shouldCancel, false);
        if (!probed.has_value()) {
            return failure<PacketIndex>(probed.error());
        }
        entry = probed.value();
    }

    auto& model = entry->model;
    PacketStreamParser parser(model, onHash);
    if (auto status = runPacketScan(key.value().path, parser, shouldCancel, static_cast<bool>(onHash)); !status.ok()) {
        return status.error;
    }
    auto index = parser.finish();
    if (shouldCancel && shouldCancel()) {
        return Error{ErrorCode::ProcessCanceled, "The packet scan was cancelled."};
    }
    if (!index.has_value()) {
        return index;
    }
    if (index.value().totalPacketCount() == 0) {
        return noPacketsError(key.value().path);
    }
    const std::size_t untimed = index.value().untimedPacketCount();
    if (untimed > 0 && !entry->index) {
        // Recorded in the model's warnings so the plan can say it.
        model.warnings.push_back(std::to_string(untimed) +
                                 " packet(s) carry no usable timestamp; they are counted in the file size but not "
                                 "in any time range");
    }

    // Bare still images often have no frame count in the container metadata.
    if (!model.isStillImage && index.value().totalPacketCount() == 1 && model.streams.size() == 1 &&
        model.streams.front().kind == StreamKind::Video) {
        model.isStillImage = true;
    }

    entry->index = index.value();
    return index;
}

Result<PacketSummary> FFprobeService::packetSummary(const std::filesystem::path& path, const CancelCheck& shouldCancel,
                                                    const PacketObserver& onPacket) {
    if (shouldCancel && shouldCancel()) {
        return Error{ErrorCode::ProcessCanceled, "The packet scan was cancelled."};
    }
    const auto key = keyFor(path);
    if (!key) {
        return key.error();
    }
    const auto entry = cache_.find(key.value());
    if (entry == cache_.end()) {
        return Error{ErrorCode::ProbeFailed, "The written part changed before its packets could be checked.",
                     key.value().path, "The part was not published."};
    }
    auto parser = PacketStreamParser::forMeasurement(entry->second.model, onPacket);
    if (auto status = runPacketScan(key.value().path, parser, shouldCancel, false); !status.ok()) {
        return status.error;
    }
    auto summary = parser.finishSummary();
    if (shouldCancel && shouldCancel()) {
        return Error{ErrorCode::ProcessCanceled, "The packet scan was cancelled."};
    }
    if (summary && summary.value().packetCount == 0) {
        return noPacketsError(key.value().path);
    }
    return summary;
}

Status FFprobeService::runPacketScan(const std::string& path, PacketStreamParser& parser,
                                    const CancelCheck& shouldCancel, bool hashPayloads) {
    bool streamed = false;
    bool parseFailed = false;
    ProcessSpec spec;
    spec.program = ffprobePath_;
    spec.arguments = packetIndexArguments(path, -1, hashPayloads);
    // The stdout reader runs on its own thread. Drain it even on failure and
    // inspect the parser only after run() has joined that thread.
    spec.onStdoutBytes = [&](const char* data, std::size_t count) {
        streamed = true;
        if (!parseFailed) {
            try {
                parser.feed(std::string_view(data, count));
            } catch (const std::exception&) {
                parseFailed = true;
            }
        }
    };
    ProcessCallbacks callbacks;
    callbacks.shouldCancel = shouldCancel;
    const auto start = std::chrono::steady_clock::now();
    const ProcessResult result = runner_.run(spec, callbacks);
    stats_.probeSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    ++stats_.packetProbes;
    if (result.canceled || (shouldCancel && shouldCancel())) {
        return makeError(ErrorCode::ProcessCanceled, "The packet scan was cancelled.");
    }
    if (!result.launched || result.exitCode != 0) {
        return Status::failure(interpretProbeFailure(result, path));
    }

    if (!streamed) {
        spec.onStdoutBytes(result.stdoutText.data(), result.stdoutText.size());
    }
    if (parseFailed) {
        return makeError(ErrorCode::ProbeFailed, "The packet index could not be built in memory.");
    }
    return Status::success();
}

Result<ProbeSnapshot> FFprobeService::probeAll(const std::filesystem::path& path, const CancelCheck& shouldCancel) {
    ProbeSnapshot snapshot;
    auto index = packetIndex(path, shouldCancel);
    if (!index.has_value()) {
        return failure<ProbeSnapshot>(index.error());
    }
    // Read the model back out of the cache rather than calling probe() first:
    // packetIndex() re-probes and may have refined it - it is what recognises a
    // still image from the packet count - and reading the cached copy is what makes
    // that refinement visible to the caller.  Calling probe() here instead returned
    // the pre-refinement model, so the caller planned a file it had already been
    // told it must refuse.
    const auto key = keyFor(path);
    if (!key.has_value()) {
        return failure<ProbeSnapshot>(key.error());
    }
    const auto found = cache_.find(key.value());
    if (found == cache_.end()) {
        return Error{ErrorCode::ProbeFailed, "The probe result went missing while it was being read.",
                     "path: " + path.string(), "Try again."};
    }
    snapshot.container = found->second.model;
    snapshot.packets = std::move(index.value());
    snapshot.hasPacketIndex = true;
    snapshot.packetsWithoutTimestamp = snapshot.packets.untimedPacketCount();
    snapshot.packetsRejected = 0;
    return snapshot;
}

void FFprobeService::clearCache() {
    cache_.clear();
}

void FFprobeService::forget(const std::filesystem::path& path) {
    const CacheKey first{path.string(), 0, std::numeric_limits<std::int64_t>::min()};
    auto entry = cache_.lower_bound(first);
    while (entry != cache_.end() && entry->first.path == first.path) {
        entry = cache_.erase(entry);
    }
}

} // namespace monosect::core
