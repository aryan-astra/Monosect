#pragma once

#include <Velopack.h>

#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <utility>

namespace monosect::updates {

enum class UpdatePhase { Disabled, Checking, UpToDate, Downloading, Verifying, Ready, Error, Unavailable };

struct UpdateSnapshot {
    UpdatePhase phase = UpdatePhase::Unavailable;
    std::string version;
    int progress = -1; // -1 while the server has not supplied a length, otherwise 0..100
    std::string message;
    bool automatic = false;
    bool busy = false;
};

// The session worker owns this object until shutdown. Only a verified
// package may be handed to the updater after all media jobs have finished.
class Update {
public:
    Update(std::filesystem::path root, std::string currentVersion)
        : root_(std::move(root)), current_(std::move(currentVersion)) {}

    using Report = std::function<void(const UpdateSnapshot&)>;
    static bool recognized(const std::filesystem::path& directory);
    static bool managed(const std::filesystem::path& directory);
    bool open(vpkc_update_source_t* source, vpkc_locator_config_t* locator = nullptr);
    UpdateSnapshot prepare(std::stop_token closing, const Report& report,
                           const std::function<bool()>& allowDownload = {});
    std::string checkAndDownload(std::stop_token closing = {}) { return prepare(closing, {}).message; }
    bool ready() const { return !updaterHash_.empty(); }
    bool applyOnExit();

private:
    bool verifiedPackage() const;

    std::filesystem::path root_;
    std::string current_;
    bool portable_ = false;
    std::string updaterHash_;
    std::unique_ptr<vpkc_update_manager_t, decltype(&vpkc_free_update_manager)> manager_{nullptr, vpkc_free_update_manager};
    std::unique_ptr<vpkc_update_info_t, decltype(&vpkc_free_update_info)> info_{nullptr, vpkc_free_update_info};
};

} // namespace monosect::updates
