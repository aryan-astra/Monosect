#include "updates/UpdateSession.hpp"

#include <chrono>
#include <fstream>
#include <thread>

namespace monosect::updates {
namespace fs = std::filesystem;

namespace {
// Shared readers represent open copies. Only one writer may stage an update.
// Applying requires an exclusive handle, so other copies can finish their jobs.
HANDLE lockSession(const fs::path& file, DWORD access, DWORD sharing) {
    return CreateFileW(file.c_str(), access, sharing, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}
} // namespace

UpdateSession::UpdateSession(const fs::path& directory, std::string version, const fs::path& data)
    : lockFile_(directory.parent_path() / ".sessions"), disabledFile_(data / "disable-updates"),
      update_(directory.parent_path(), std::move(version)) {
    std::error_code error;
    automatic_ = !fs::exists(disabledFile_, error) && !error;
    session_ = lockSession(lockFile_, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE);
    applyingElsewhere_ = session_ == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION;
    if (automatic_) { check(); }
    else { status_ = "Automatic updates are off."; }
}

UpdateSession::~UpdateSession() {
    closing_.request_stop();
    if (task_.valid()) { task_.wait(); }
    if (session_ != INVALID_HANDLE_VALUE) { CloseHandle(session_); }
}

void UpdateSession::check() {
    if (busy() || ready()) { return; }
    if (session_ == INVALID_HANDLE_VALUE) {
        status_ = "Close other copies and reopen MonoSect to check for updates.";
        return;
    }
    status_ = "Checking GitHub for updates...";
    try {
        task_ = std::async(std::launch::async, [this]() -> std::string {
            // A peer may exit first. Recheck its cached package against the
            // feed so the last open window can safely apply it.
            HANDLE writer;
            while ((writer = lockSession(lockFile_, GENERIC_WRITE, FILE_SHARE_READ)) == INVALID_HANDLE_VALUE) {
                if (GetLastError() != ERROR_SHARING_VIOLATION) { return "Update cache unavailable."; }
                if (closing_.stop_requested()) { return {}; }
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
            struct Unlock {
                HANDLE handle;
                ~Unlock() { CloseHandle(handle); }
            } unlock{writer};
            // GitHub redirects both feed and full package to the latest public
            // stable release. Velopack adds package ID, version and staging ID.
            if (closing_.stop_requested()) { return {}; }
            constexpr auto feed = "https://github.com/aryan-astra/Monosect/releases/latest/download/";
            vpkc_http_options_t options{nullptr, 0, 15000};
            if (!update_.open(vpkc_new_source_http_url_with_options(feed, &options))) {
                return "Updates require a working MonoSect installation.";
            }
            return update_.checkAndDownload(closing_.get_token());
        });
    } catch (...) {
        status_ = "Could not start the update check.";
    }
}

const std::string& UpdateSession::status() {
    if (busy() && task_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try { status_ = task_.get(); }
        catch (...) { status_ = "Update failed. Check your connection and try again."; }
    }
    return status_;
}

void UpdateSession::setAutomatic(bool enabled) {
    std::error_code error;
    if (enabled) {
        fs::remove(disabledFile_, error);
    } else {
        fs::create_directories(disabledFile_.parent_path(), error);
        if (!error && !std::ofstream(disabledFile_)) { error = std::make_error_code(std::errc::io_error); }
    }
    if (error) { status_ = "Could not save your update preference."; return; }
    automatic_ = enabled;
    if (enabled) { check(); }
    else { status_ = "Automatic updates are off."; }
}

void UpdateSession::finish() noexcept {
    try {
        closing_.request_stop();
        if (busy()) { task_.get(); }
        if (!ready()) { return; }
        CloseHandle(session_);
        session_ = lockSession(lockFile_, GENERIC_WRITE, 0);
        if (session_ != INVALID_HANDLE_VALUE) { update_.applyOnExit(); }
    } catch (...) {
        // Offline, missing or modified files must never interrupt shutdown.
    }
}

} // namespace monosect::updates
