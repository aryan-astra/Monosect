#include "updates/Update.hpp"

#include "core/DependencyPin.hpp"
#include "core/Utf8Path.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <optional>
#include <string_view>

namespace monosect::updates {
namespace {
namespace fs = std::filesystem;
constexpr std::string_view packageId = "MonoSect.Desktop";
using Version = std::array<unsigned, 3>;

std::optional<Version> stableVersion(std::string_view text) {
    Version version{};
    for (std::size_t i = 0; i < version.size(); ++i) {
        if (text.empty() || (text.size() > 1 && text[0] == '0' && text[1] != '.')) {
            return {};
        }
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), version[i]);
        if (error != std::errc{}) { return {}; }
        text.remove_prefix(end - text.data());
        if (i + 1 < version.size()) {
            if (!text.starts_with('.')) { return {}; }
            text.remove_prefix(1);
        }
    }
    if (!text.empty()) { return {}; }
    return version;
}

bool compatible(const vpkc_asset_t* asset, const std::string& current) {
    if (!asset || !asset->PackageId || packageId != asset->PackageId ||
        !asset->Type || std::string_view(asset->Type) != "Full" || !asset->Version ||
        !asset->FileName || !asset->SHA256 || !core::isSha256Hex(asset->SHA256) ||
        asset->Size == 0 || asset->Size > 128 * 1024 * 1024) {
        return false;
    }
    const auto installed = stableVersion(current);
    const auto next = stableVersion(asset->Version);
    return installed && next && *next > *installed &&
           std::string(packageId) + "-" + asset->Version + "-win-x64-full.nupkg" == asset->FileName;
}

bool plainFile(const fs::path& path) {
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}

bool plainDirectory(const fs::path& path) {
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) &&
           !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

bool absent(const fs::path& path) {
    return GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND;
}

// The SDK may overwrite its updater, lock and staging ID. A hard link to
// another file would also change the contents at the other end.
bool privateFile(const fs::path& path) {
    std::error_code error;
    return plainFile(path) && fs::hard_link_count(path, error) == 1 && !error;
}

bool safeCache(const fs::path& packages) {
    if (!plainDirectory(packages)) { return false; }
    const auto id = packages / ".betaId";
    const auto lock = packages / ".velopack_lock";
    return (absent(id) || privateFile(id)) && (absent(lock) || privateFile(lock));
}

bool clearStaleFile(const fs::path& file) {
    return absent(file) || (plainFile(file) && DeleteFileW(file.c_str()));
}

bool writableRoot(const fs::path& root) {
    // Velopack can redirect writes to LocalAppData for a read-only root.
    // Keep the manager and our verification bound to the same directory.
    const HANDLE probe = CreateFileW((root / ".velopack_dir_test").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                     FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (probe == INVALID_HANDLE_VALUE) { return false; }
    CloseHandle(probe);
    return true;
}

std::string updaterDigest(const fs::path& root) {
    const auto file = root / "Update.exe";
    if (!plainFile(file)) { return {}; }
    const auto size = fs::file_size(file);
    if (!size || size > 32 * 1024 * 1024) {
        return {};
    }
    return core::sha256HexOfFile(file);
}

UpdateSnapshot failure(std::string message) {
    return {UpdatePhase::Error, {}, -1, std::move(message)};
}

struct DownloadProgress {
    const Update::Report& report;
    UpdateSnapshot state;

    static void onProgress(void* context, std::size_t percent) noexcept {
        auto& download = *static_cast<DownloadProgress*>(context);
        if (!download.report || percent > 100 || static_cast<int>(percent) <= download.state.progress) { return; }
        download.state.progress = static_cast<int>(percent);
        try { download.report(download.state); }
        catch (...) { /* No exceptions across the C callback boundary. */ }
    }
};
} // namespace

bool Update::recognized(const fs::path& directory) {
    const auto root = directory.parent_path();
    return directory.filename() == "current" && root.has_filename() && plainDirectory(root) &&
           plainDirectory(directory) && plainFile(directory / "Monosect.exe") && plainFile(directory / "sq.version");
}

bool Update::managed(const fs::path& directory) {
    const auto root = directory.parent_path();
    if (!recognized(directory) || !privateFile(root / "Update.exe")) { return false; }
    // Startup can prune old packages and creates a temporary writability
    // probe. Neither path may redirect SDK writes outside this folder.
    const auto packages = root / "packages";
    if ((!absent(packages) && !plainDirectory(packages)) || !absent(root / ".velopack_dir_test")) { return false; }
    const auto marker = root / ".portable";
    std::error_code error;
    return absent(marker) || (plainFile(marker) && fs::file_size(marker, error) == 0 && !error);
}

bool Update::open(vpkc_update_source_t* source, vpkc_locator_config_t* locator) {
    info_.reset();
    manager_.reset();
    updaterHash_.clear();
    if (!source) { return false; }
    std::unique_ptr<vpkc_update_source_t, decltype(&vpkc_free_source)> owned(source, vpkc_free_source);
    if (!managed(root_ / "current") || !stableVersion(current_)) { return false; }
    portable_ = plainFile(root_ / ".portable");
    auto root = core::utf8FromPath(root_);
    auto updater = core::utf8FromPath(root_ / "Update.exe");
    auto packages = core::utf8FromPath(root_ / "packages");
    auto manifest = core::utf8FromPath(root_ / "current/sq.version");
    auto current = core::utf8FromPath(root_ / "current");
    if (locator && (locator->IsPortable != portable_ || !locator->RootAppDir || root != locator->RootAppDir ||
                    !locator->UpdateExePath || updater != locator->UpdateExePath ||
                    !locator->PackagesDir || packages != locator->PackagesDir ||
                    !locator->ManifestPath || manifest != locator->ManifestPath ||
                    !locator->CurrentBinaryDir || current != locator->CurrentBinaryDir)) {
        return false;
    }
    vpkc_locator_config_t layout{root.data(), updater.data(), packages.data(), manifest.data(), current.data(), portable_};
    if (!writableRoot(root_)) { return false; }
    char channel[] = "win-x64";
    vpkc_update_options_t options{false, channel, -1};
    vpkc_update_manager_t* raw = nullptr;
    const bool opened = vpkc_new_update_manager_with_source(owned.get(), &options, &layout, &raw);
    decltype(manager_) candidate(raw, vpkc_free_update_manager);
    if (!opened || !raw || vpkc_is_portable(raw) != portable_) { return false; }
    char id[128]{}, version[128]{};
    vpkc_get_app_id(raw, id, sizeof(id) - 1);
    vpkc_get_current_version(raw, version, sizeof(version) - 1);
    if (id != packageId || version != current_) { return false; }
    manager_ = std::move(candidate);
    return true;
}

bool Update::verifiedPackage() const {
    const auto& asset = *info_->TargetFullRelease;
    const auto file = root_ / "packages" / asset.FileName;
    if (!plainFile(file) || fs::file_size(file) != asset.Size) { return false; }
    std::string expected(asset.SHA256);
    std::transform(expected.begin(), expected.end(), expected.begin(), [](char c) {
        return c >= 'A' && c <= 'F' ? char(c + ('a' - 'A')) : c;
    });
    return core::sha256HexOfFile(file) == expected;
}

UpdateSnapshot Update::prepare(std::stop_token closing, const Report& report,
                               const std::function<bool()>& allowDownload) {
    updaterHash_.clear();
    if (!manager_) { return failure("Open MonoSect from its installed or extracted folder."); }
    if (closing.stop_requested()) { return {}; }
    // A freshly extracted portable has no packages directory. The SDK can
    // write .betaId during the feed check, before the first download.
    const auto packages = root_ / "packages";
    std::error_code error;
    if (absent(packages)) { fs::create_directory(packages, error); }
    if (error || !safeCache(packages)) { return failure("Update cache unavailable."); }
    vpkc_update_info_t* update = nullptr;
    const auto result = vpkc_check_for_updates(manager_.get(), &update);
    info_.reset(update);
    if (closing.stop_requested()) { return {}; }
    if (result == NO_UPDATE_AVAILABLE) { return {UpdatePhase::UpToDate, {}, -1, "MonoSect is up to date."}; }
    if (result == REMOTE_IS_EMPTY) {
        return {UpdatePhase::UpToDate, {}, -1, "No stable update has been published."};
    }
    if (result != UPDATE_AVAILABLE || !update) { return failure("Could not check GitHub. Try again later."); }
    const auto asset = update->TargetFullRelease;
    if (update->IsDowngrade || !compatible(asset, current_)) {
        return failure("The release did not match this copy of MonoSect. Update skipped.");
    }

    // Velopack skips the download when a cached file exists. Only accept the
    // published full archive and never follow a link when replacing a stale one.
    if (!safeCache(packages) || !managed(root_ / "current") || portable_ != plainFile(root_ / ".portable")) {
        return failure("The update folder changed. Reopen MonoSect and try again.");
    }
    const std::string version(asset->Version);
    const UpdateSnapshot verifying{UpdatePhase::Verifying, version, -1, "Verifying MonoSect " + version + "..."};
    const auto cached = packages / asset->FileName;
    if (report && plainFile(cached)) { report(verifying); }
    if (!verifiedPackage()) {
        if (closing.stop_requested()) { return {}; }
        auto partial = cached;
        partial.replace_extension(".partial");
        if (!clearStaleFile(cached) || !clearStaleFile(partial)) {
            return failure("Could not replace the cached update.");
        }
        DownloadProgress download{report, {UpdatePhase::Downloading, version, -1, "Downloading MonoSect " + version + "..."}};
        if (report) { report(download.state); }
        if (closing.stop_requested()) { return {}; }
        vpkc_update_info_t full{asset, nullptr, nullptr, 0, false};
        // A peer may have opted out during the feed check. The SDK cannot
        // interrupt a download once it has started.
        if (allowDownload && !allowDownload()) {
            return {UpdatePhase::Disabled, {}, -1, "Automatic updates are off."};
        }
        if (!vpkc_download_updates(manager_.get(), &full, DownloadProgress::onProgress, &download)) {
            return failure("Update download failed. Try again later.");
        }
        if (closing.stop_requested()) { return {}; }
        if (report) { report(verifying); }
        if (!safeCache(packages) || !verifiedPackage()) {
            return failure("Update verification failed. Installation blocked.");
        }
    }
    // Velopack may replace Update.exe from the verified full archive.
    auto digest = updaterDigest(root_);
    if (closing.stop_requested()) { return {}; }
    if (digest.empty()) { return failure("Could not verify the Windows updater."); }
    updaterHash_ = std::move(digest);
    return {UpdatePhase::Ready, version, 100, "MonoSect " + version + " will install when you close the app."};
}

bool Update::applyOnExit() {
    if (!ready()) { return false; }
    const auto digest = std::exchange(updaterHash_, {});
    return managed(root_ / "current") && portable_ == plainFile(root_ / ".portable") &&
           safeCache(root_ / "packages") && verifiedPackage() && digest == updaterDigest(root_) &&
           vpkc_wait_exit_then_apply_updates(manager_.get(), info_->TargetFullRelease, true, false, nullptr, 0);
}

} // namespace monosect::updates
