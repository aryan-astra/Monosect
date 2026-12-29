#include "updates/UpdateSession.hpp"

#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <iterator>

namespace monosect::updates {
namespace fs = std::filesystem;

namespace {
using namespace std::chrono_literals;

vpkc_update_source_t* github() {
    // Both the win-x64 feed and full package resolve to the latest published
    // stable release. Velopack adds package ID, version and staging ID.
    constexpr auto feed = "https://github.com/aryan-astra/Monosect/releases/latest/download/";
    vpkc_http_options_t options{nullptr, 0, 15000};
    return vpkc_new_source_http_url_with_options(feed, &options);
}

bool automaticAllowed(const fs::path& disabledFile) {
    if (GetFileAttributesW(disabledFile.c_str()) != INVALID_FILE_ATTRIBUTES) { return false; }
    const auto error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

bool savePreference(const fs::path& file, bool enabled) {
    const auto attributes = GetFileAttributesW(file.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        if (attributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) { return false; }
        return !enabled || DeleteFileW(file.c_str());
    }
    if (enabled) { return automaticAllowed(file); }
    std::error_code error;
    fs::create_directories(file.parent_path(), error);
    if (error) { return false; }
    const auto marker = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (marker == INVALID_HANDLE_VALUE) { return false; }
    CloseHandle(marker);
    return true;
}

UpdateSnapshot disabled() {
    return {UpdatePhase::Disabled, {}, -1, "Automatic updates are off."};
}

UpdateSnapshot errorState(std::string message) {
    return {UpdatePhase::Error, {}, -1, std::move(message)};
}

// Shared readers represent open copies. Only one writer may stage an update.
// Applying requires an exclusive handle, so other copies can finish their jobs.
HANDLE lockSession(const fs::path& file, DWORD access, DWORD sharing) {
    const auto handle = CreateFileW(file.c_str(), access, sharing, nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) { return handle; }
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(handle, &info) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        return handle;
    }
    CloseHandle(handle);
    SetLastError(ERROR_INVALID_DATA);
    return INVALID_HANDLE_VALUE;
}

// Update.exe waits for the old process to exit, outliving its exclusive
// session handle. Only the updater in this installation can replace our files.
bool updaterRunning(const fs::path& updater) {
    const HANDLE processes = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (processes == INVALID_HANDLE_VALUE) { return false; }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    for (BOOL ok = Process32FirstW(processes, &entry); ok; ok = Process32NextW(processes, &entry)) {
        if (CompareStringOrdinal(entry.szExeFile, -1, L"Update.exe", -1, TRUE) != CSTR_EQUAL) { continue; }
        const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, entry.th32ProcessID);
        if (!process) { continue; }
        wchar_t path[32768];
        DWORD length = std::size(path);
        const BOOL queried = QueryFullProcessImageNameW(process, 0, path, &length);
        if (queried && CompareStringOrdinal(path, -1, updater.c_str(), -1, TRUE) == CSTR_EQUAL) {
            // The portable launcher also uses "Update.exe start". Give that
            // short-lived parent a chance to exit before classifying it as apply.
            found = WaitForSingleObject(process, 250) != WAIT_OBJECT_0;
        }
        CloseHandle(process);
        if (found) { break; }
    }
    CloseHandle(processes);
    return found;
}
} // namespace

UpdateSession::UpdateSession(const fs::path& directory, std::string version, const fs::path& data, Source source,
                             UpdateSchedule schedule)
    : lockFile_(directory.parent_path() / ".sessions"), disabledFile_(data / "disable-updates"),
      source_(source ? std::move(source) : Source(github)), update_(directory.parent_path(), std::move(version)) {
    if (!managed(directory)) {
        state_.message = "Open MonoSect from its installed or extracted folder to check for updates.";
        return;
    }
    session_ = lockSession(lockFile_, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE);
    // Check after taking the reader lock so a peer cannot hand off between the two checks.
    applyingElsewhere_ = (session_ == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION) ||
                         updaterRunning(directory.parent_path() / "Update.exe");
    if (applyingElsewhere_) { state_.message = "Another copy is installing an update."; return; }
    if (session_ == INVALID_HANDLE_VALUE) {
        state_.message = "Updates need a writable MonoSect folder.";
        return;
    }
    state_ = disabled();
    if (automaticAllowed(disabledFile_)) {
        state_.automatic = true;
        queueCheck();
    }
    try {
        worker_ = std::jthread([this, schedule] { run(schedule); });
    } catch (...) {
        state_ = errorState("Could not start the update check. Reopen MonoSect and try again.");
    }
}

UpdateSession::~UpdateSession() {
    stop();
    if (session_ != INVALID_HANDLE_VALUE) { CloseHandle(session_); }
}

UpdateSnapshot UpdateSession::snapshot() const {
    std::lock_guard lock(mutex_);
    return state_;
}

void UpdateSession::queueCheck() {
    queued_ = true;
    state_ = {UpdatePhase::Checking, {}, -1, "Checking GitHub for updates...", state_.automatic, true};
    wake_.notify_one();
}

void UpdateSession::check() {
    std::lock_guard lock(mutex_);
    if (!worker_.joinable() || stopping_ || state_.busy || state_.phase == UpdatePhase::Ready) { return; }
    queueCheck();
}

void UpdateSession::run(UpdateSchedule schedule) {
    if (schedule.firstRetry <= 0ms || schedule.firstRetry > schedule.interval) { schedule = {}; }
    auto backoff = schedule.firstRetry;
    auto delay = schedule.interval;
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        if (!queued_) {
            if (!state_.automatic || state_.phase == UpdatePhase::Ready) {
                wake_.wait(lock, [this] { return stopping_ || queued_; });
                continue;
            }
            if (wake_.wait_for(lock, delay, [this] { return stopping_ || queued_ || !state_.automatic; })) { continue; }
            queueCheck();
        }
        queued_ = false;
        operation_ = std::stop_source{};
        const auto stop = operation_.get_token();
        const bool automatic = state_.automatic;
        lock.unlock();

        UpdateSnapshot result;
        try { result = performCheck(stop, automatic); }
        catch (...) { result = errorState("Update failed. Check your connection and try again."); }

        lock.lock();
        if (stop.stop_requested()) {
            // Opt-out and shutdown supersede every result, including a
            // completed SDK download that could not be interrupted in flight.
            state_.busy = queued_;
            continue;
        }
        result.automatic = state_.automatic && result.phase != UpdatePhase::Disabled;
        state_ = std::move(result);
        const bool failed = state_.phase == UpdatePhase::Error;
        delay = failed ? backoff : schedule.interval;
        backoff = failed ? (std::min)(backoff * 2, schedule.interval) : schedule.firstRetry;
    }
}

UpdateSnapshot UpdateSession::performCheck(std::stop_token stop, bool automatic) {
    // Wait interruptibly for a peer to finish staging. The last open copy
    // independently checks the feed and the bytes already present on disk.
    HANDLE writer;
    while ((writer = lockSession(lockFile_, GENERIC_WRITE, FILE_SHARE_READ)) == INVALID_HANDLE_VALUE) {
        if (GetLastError() != ERROR_SHARING_VIOLATION) { return errorState("Update cache unavailable."); }
        std::unique_lock lock(mutex_);
        if (wake_.wait_for(lock, 500ms, [&] { return stop.stop_requested(); })) { return {}; }
    }
    struct Unlock {
        HANDLE handle;
        ~Unlock() { CloseHandle(handle); }
    } unlock{writer};
    if (stop.stop_requested()) { return {}; }
    if (automatic && !automaticAllowed(disabledFile_)) { return disabled(); }
    if (!update_.open(source_())) {
        return errorState("Could not open the updater. Check the MonoSect folder and try again.");
    }
    auto result = update_.prepare(stop, [&](const UpdateSnapshot& progress) {
        std::lock_guard lock(mutex_);
        if (stop.stop_requested()) { return; }
        const bool enabled = state_.automatic;
        state_ = progress;
        state_.automatic = enabled;
        state_.busy = true;
    });
    if (automatic && !automaticAllowed(disabledFile_)) { return disabled(); }
    return result;
}

void UpdateSession::setAutomatic(bool enabled) {
    if (!worker_.joinable()) { return; }
    const bool saved = savePreference(disabledFile_, enabled);
    std::lock_guard lock(mutex_);
    if (stopping_) { return; }
    if (!enabled) {
        const bool draining = state_.busy && !queued_;
        operation_.request_stop();
        queued_ = false;
        state_ = disabled();
        state_.busy = draining;
        wake_.notify_one();
    }
    if (!saved) {
        state_.message = "Could not save your update preference. Check the settings folder.";
        if (!state_.busy && state_.phase != UpdatePhase::Ready) { state_.phase = UpdatePhase::Error; }
        return;
    }
    if (enabled) {
        state_.automatic = true;
        if (state_.phase != UpdatePhase::Ready && (!state_.busy || operation_.stop_requested())) { queueCheck(); }
    }
}

void UpdateSession::stop() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        queued_ = false;
        operation_.request_stop();
        if (state_.busy) { state_ = {}; }
    }
    wake_.notify_one();
    if (worker_.joinable()) { worker_.join(); }
}

void UpdateSession::finish() noexcept {
    try {
        if (!worker_.joinable()) { return; }
        stop();
        bool automatic;
        {
            std::lock_guard lock(mutex_);
            if (state_.phase != UpdatePhase::Ready || !update_.ready()) { return; }
            automatic = state_.automatic;
            state_ = {};
        }
        // A second copy can turn off automatic updates after this one staged
        // a package. Respect that opt-out even if this is the last window.
        if (automatic && !automaticAllowed(disabledFile_)) { return; }
        CloseHandle(session_);
        session_ = lockSession(lockFile_, GENERIC_WRITE, 0);
        if (session_ != INVALID_HANDLE_VALUE) { update_.applyOnExit(); }
    } catch (...) {
        // Offline, missing or modified files must never interrupt shutdown.
    }
}

} // namespace monosect::updates
