#include "engine/WatchFolder.hpp"
#include "core/Utf8Path.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#else
// The watcher is a Windows feature.  On other platforms the class still exists so
// that the code that drives it compiles, but it reports that it cannot start
// rather than pretending to watch something.
#endif

namespace monosect::core {
namespace {

/// How often pending files are re-examined regardless of notifications.
constexpr std::uint64_t kTickIntervalMillis = 500;
/// Full directory rescan interval: the safety net for a lost notification.
constexpr std::uint64_t kRescanIntervalMillis = 30000;

#if defined(_WIN32)
// The buffer and OVERLAPPED must outlive cancellation, including when a
// filesystem operation or the consumer callback throws.
struct DirectoryNotifications {
    HANDLE directory = INVALID_HANDLE_VALUE;
    HANDLE changed = nullptr;
    HANDLE stopped = nullptr;
    OVERLAPPED read{};
    alignas(DWORD) std::array<unsigned char, 64 * 1024> buffer{};
    bool pending = false;

    bool arm() {
        ::ResetEvent(changed);
        read = {};
        read.hEvent = changed;
        pending = ::ReadDirectoryChangesW(directory, buffer.data(), static_cast<DWORD>(buffer.size()), TRUE,
                                          FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE |
                                              FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION,
                                          nullptr, &read, nullptr) != FALSE;
        return pending;
    }

    ~DirectoryNotifications() {
        if (pending) {
            ::CancelIoEx(directory, &read);
            DWORD ignored = 0;
            ::GetOverlappedResult(directory, &read, &ignored, TRUE);
        }
        if (directory != INVALID_HANDLE_VALUE) { ::CloseHandle(directory); }
        if (changed) { ::CloseHandle(changed); }
        if (stopped) { ::CloseHandle(stopped); }
    }
};
#endif

std::uint64_t monotonicMillis() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

} // namespace

WatchFolder::~WatchFolder() {
    stop();
}

std::string WatchFolder::start(const std::filesystem::path& folder, Callback callback,
                               ReadinessSettings settings) {
    stop();
    if (!callback) {
        return "The watch folder needs a callback to deliver files to.";
    }
    std::error_code error;
    if (!std::filesystem::is_directory(folder, error) || error) {
        return "The watch folder does not exist or is not a folder: " + utf8FromPath(folder);
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        callback_ = std::move(callback);
        folder_ = folder;
        settings_ = settings;
        pending_.clear();
        stats_ = WatchFolderStats{};
        stats_.folder = utf8FromPath(folder);
    }
    running_.store(true);
    worker_ = std::jthread([this](std::stop_token stop) {
        try {
            run(stop);
        } catch (const std::exception& error) {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.lastError = error.what();
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            stats_.lastError = "The folder watch failed unexpectedly.";
        }
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.running = false;
        running_.store(false);
    });
    return {};
}

void WatchFolder::stop() {
    if (!worker_.joinable()) {
        running_.store(false);
        return;
    }
    worker_.request_stop();
    worker_.join();
    running_.store(false);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_.clear();
        stats_.running = false;
    }
}

WatchFolderStats WatchFolder::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void WatchFolder::setSettlingSeconds(double seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    settings_.settlingSeconds = seconds > 0.0 ? seconds : 1.0;
}

std::vector<std::pair<std::string, std::string>> WatchFolder::pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(pending_.size());
    for (const auto& entry : pending_) {
        if (entry.second.history.announced) {
            continue;
        }
        out.emplace_back(utf8FromPath(entry.first), entry.second.reason);
    }
    return out;
}

WatchCandidate WatchFolder::observe(const std::filesystem::path& path) const {
    WatchCandidate candidate;
    candidate.path = path;
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error) || error) {
        return candidate;
    }
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error) {
        return candidate;
    }
    candidate.size = size;

#if defined(_WIN32)
    // Exclusivity: dwShareMode == 0 means "no other process may have this file
    // open at all".  A writer that is still copying holds a handle, so this
    // fails with ERROR_SHARING_VIOLATION - which is the single most reliable
    // "still being written" signal available on Windows, and far better than a
    // size comparison against a clock.
    HANDLE handle = ::CreateFileW(path.wstring().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
        candidate.exclusiveOpenSucceeded = true;
        // Readability: the handle being open is not enough, the payload has to be
        // there.  One byte is enough to prove the container has been written to.
        unsigned char probe = 0;
        DWORD read = 0;
        candidate.readable = ::ReadFile(handle, &probe, 1, &read, nullptr) && read == 1;
        ::CloseHandle(handle);
    } else {
        const DWORD code = ::GetLastError();
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "Windows error %lu", static_cast<unsigned long>(code));
        candidate.openFailureReason = buffer;
        if (code == ERROR_SHARING_VIOLATION) {
            candidate.openFailureReason = "in use by another program";
        } else if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            candidate.openFailureReason = "it disappeared";
        } else if (code == ERROR_ACCESS_DENIED) {
            candidate.openFailureReason = "access denied";
        }
    }
#else
    std::ifstream stream(path, std::ios::binary);
    candidate.readable = stream.good();
    // No exclusive-open primitive without platform code; a successful read is
    // the strongest signal this platform offers.
    candidate.exclusiveOpenSucceeded = candidate.readable;
#endif
    return candidate;
}

void WatchFolder::evaluate(std::stop_token stop) {
    std::vector<std::filesystem::path> candidates;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        candidates.reserve(pending_.size());
        for (const auto& entry : pending_) {
            if (!entry.second.history.announced) { candidates.push_back(entry.first); }
        }
    }

    for (const std::filesystem::path& path : candidates) {
        if (stop.stop_requested()) { return; }
        const WatchCandidate candidate = observe(path);
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.readinessChecks;
            PendingEntry& entry = pending_.at(path);
            const ReadinessDecision decision =
                decideReadiness(candidate, entry.history, monotonicMillis(), settings_);
            entry.reason = decision.reason;
            if (decision.verdict == ReadinessVerdict::Rejected) {
                ++stats_.rejected;
                pending_.erase(path);
            } else if (decision.verdict == ReadinessVerdict::Ready && decision.newlyReady) {
                ++stats_.filesAccepted;
                accepted = true;
            }
        }
        // start() always joins this worker before replacing the callback.
        if (accepted && !stop.stop_requested()) { callback_(path); }
    }
}

void WatchFolder::rescanDirectory(std::stop_token stop) {
    std::error_code error;
    std::filesystem::directory_iterator it(folder_, std::filesystem::directory_options::skip_permission_denied,
                                           error);
    while (!error && it != std::filesystem::directory_iterator{}) {
        if (stop.stop_requested()) { return; }
        addCandidate(it->path());
        it.increment(error);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (error) { stats_.lastError = "the watch folder could not be read: " + error.message(); }
    else { ++stats_.rescans; }
}

void WatchFolder::addCandidate(const std::filesystem::path& path) {
    if (!isWatchableMediaExtension(path)) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    pending_.try_emplace(path);
    ++stats_.candidatesSeen;
}

#if defined(_WIN32)

void WatchFolder::run(std::stop_token stop) {
    auto reportError = [this](const char* message, DWORD code) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.lastError = std::string(message) + " (Windows error " + std::to_string(code) + ")";
    };

    DirectoryNotifications watch;
    watch.directory = ::CreateFileW(folder_.c_str(), FILE_LIST_DIRECTORY,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    if (watch.directory == INVALID_HANDLE_VALUE) {
        return reportError("The folder could not be opened for watching", ::GetLastError());
    }
    watch.changed = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    watch.stopped = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!watch.changed || !watch.stopped) {
        return reportError("The watch folder could not create its wait handles", ::GetLastError());
    }

    // The callback is unregistered before the worker closes the handles. A
    // stop requested before registration also signals the event immediately.
    std::stop_callback wake(stop, [event = watch.stopped] { ::SetEvent(event); });
    if (!watch.arm()) {
        return reportError("The folder could not be watched", ::GetLastError());
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.running = true;
    }

    const HANDLE handles[] = {watch.stopped, watch.changed};
    std::uint64_t lastRescan = monotonicMillis();
    std::uint64_t nextCheck = lastRescan + kTickIntervalMillis;
    while (!stop.stop_requested()) {
        // Bound readiness I/O even during a burst of notifications. A fixed
        // deadline keeps unrelated activity from postponing checks forever.
        const auto beforeWait = monotonicMillis();
        const DWORD timeout = beforeWait < nextCheck ? static_cast<DWORD>(nextCheck - beforeWait) : 0;
        const DWORD waited = ::WaitForMultipleObjects(2, handles, FALSE, timeout);
        if (waited == WAIT_OBJECT_0 || stop.stop_requested()) { break; }
        if (waited == WAIT_FAILED) {
            return reportError("Waiting for folder changes failed", ::GetLastError());
        }
        if (waited == WAIT_OBJECT_0 + 1) {
            DWORD transferred = 0;
            if (!::GetOverlappedResult(watch.directory, &watch.read, &transferred, FALSE)) {
                const DWORD code = ::GetLastError();
                if (code != ERROR_NOTIFY_ENUM_DIR) {
                    return reportError("Reading folder changes failed", code);
                }
                transferred = 0;
            }
            watch.pending = false;
            if (transferred == 0) {
                // A zero-length batch means the kernel dropped notifications.
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    ++stats_.bufferOverflows;
                }
                rescanDirectory(stop);
                lastRescan = monotonicMillis();
            } else {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    ++stats_.notifications;
                }
                DWORD offset = 0;
                while (offset < transferred && !stop.stop_requested()) {
                    const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(watch.buffer.data() + offset);
                    const std::wstring relative(info->FileName, info->FileNameLength / sizeof(WCHAR));
                    if (!relative.empty()) {
                        const auto path = folder_ / relative;
                        if (info->Action == FILE_ACTION_REMOVED || info->Action == FILE_ACTION_RENAMED_OLD_NAME) {
                            std::lock_guard<std::mutex> lock(mutex_);
                            pending_.erase(path);
                        } else {
                            addCandidate(path);
                        }
                    }
                    if (info->NextEntryOffset == 0) { break; }
                    offset += info->NextEntryOffset;
                }
            }
            if (stop.stop_requested()) { break; }
            if (!watch.arm()) {
                return reportError("The watch subscription was lost", ::GetLastError());
            }
        }

        const auto now = monotonicMillis();
        if (now - lastRescan >= kRescanIntervalMillis) {
            lastRescan = now;
            rescanDirectory(stop);
        }
        if (now >= nextCheck) {
            evaluate(stop);
            nextCheck = monotonicMillis() + kTickIntervalMillis;
        }
    }
}

#else // !_WIN32

void WatchFolder::run(std::stop_token) {
    // The watcher needs ReadDirectoryChangesW, which is Windows-only.  MonoSect
    // is a Windows product, so this is the only path that matters; the class is
    // still compiled elsewhere so that code driving it links, and it reports the
    // limitation instead of silently watching nothing.
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.running = false;
    stats_.lastError = "The watch folder needs Windows' directory notifications; this build is not a Windows build.";
    running_.store(false);
}

#endif

} // namespace monosect::core
