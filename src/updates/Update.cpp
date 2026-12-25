#include "updates/Update.hpp"

#include "core/DependencyPin.hpp"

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

std::string updaterDigest(const fs::path& root) {
    const auto file = root / "Update.exe";
    if (!plainFile(file)) { return {}; }
    const auto size = fs::file_size(file);
    if (!size || size > 32 * 1024 * 1024) {
        return {};
    }
    return core::sha256HexOfFile(file);
}
} // namespace

bool Update::open(vpkc_update_source_t* source, vpkc_locator_config_t* locator) {
    info_.reset();
    manager_.reset();
    updaterHash_.clear();
    if (!source) { return false; }
    char channel[] = "win-x64";
    vpkc_update_options_t options{false, channel, -1};
    vpkc_update_manager_t* raw = nullptr;
    const bool opened = vpkc_new_update_manager_with_source(source, &options, locator, &raw);
    vpkc_free_source(source);
    decltype(manager_) candidate(raw, vpkc_free_update_manager);
    if (!opened || !raw || vpkc_is_portable(raw)) { return false; }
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

std::string Update::checkAndDownload(std::stop_token closing) {
    updaterHash_.clear();
    if (!manager_) { return "Updates require the Windows installer."; }
    vpkc_update_info_t* update = nullptr;
    const auto result = vpkc_check_for_updates(manager_.get(), &update);
    info_.reset(update);
    if (result == NO_UPDATE_AVAILABLE) { return "MonoSect is up to date."; }
    if (result == REMOTE_IS_EMPTY) { return "No stable update has been published."; }
    if (result != UPDATE_AVAILABLE || !update) { return "Could not check GitHub. Try again later."; }
    const auto asset = update->TargetFullRelease;
    if (update->IsDowngrade || !compatible(asset, current_)) {
        return "The release did not match this installation. Update skipped.";
    }

    // Velopack skips the download when a cached file exists. Only accept the
    // published full archive and never follow a link when replacing a stale one.
    const auto packages = root_ / "packages";
    if (GetFileAttributesW(packages.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) {
        return "Update cache unavailable.";
    }
    const auto cached = packages / asset->FileName;
    if (!verifiedPackage()) {
        if (closing.stop_requested()) { return {}; }
        if (fs::exists(fs::symlink_status(cached)) && (!plainFile(cached) || !fs::remove(cached))) {
            return "Could not replace the cached update.";
        }
        vpkc_update_info_t full{asset, nullptr, nullptr, 0, false};
        if (!vpkc_download_updates(manager_.get(), &full, nullptr, nullptr)) {
            return "Update download failed. Try again later.";
        }
        if (!verifiedPackage()) { return "Update verification failed. Installation blocked."; }
    }
    updaterHash_ = updaterDigest(root_);
    if (!ready()) { return "Could not verify the Windows updater."; }
    return "MonoSect " + std::string(asset->Version) + " will install when you close the app.";
}

bool Update::applyOnExit() {
    if (!ready()) { return false; }
    const auto digest = std::exchange(updaterHash_, {});
    return verifiedPackage() && digest == updaterDigest(root_) &&
           vpkc_wait_exit_then_apply_updates(manager_.get(), info_->TargetFullRelease, true, false, nullptr, 0);
}

} // namespace monosect::updates
