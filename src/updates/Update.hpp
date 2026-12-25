#pragma once

#include <Velopack.h>

#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <utility>

namespace monosect::updates {

// All network and filesystem work runs on a worker. Only applyOnExit runs on
// the window thread, after the worker and all media jobs have finished.
class Update {
public:
    Update(std::filesystem::path root, std::string currentVersion)
        : root_(std::move(root)), current_(std::move(currentVersion)) {}

    bool open(vpkc_update_source_t* source, vpkc_locator_config_t* locator = nullptr);
    std::string checkAndDownload(std::stop_token closing = {});
    bool ready() const { return !updaterHash_.empty(); }
    bool applyOnExit();

private:
    bool verifiedPackage() const;

    std::filesystem::path root_;
    std::string current_;
    std::string updaterHash_;
    std::unique_ptr<vpkc_update_manager_t, decltype(&vpkc_free_update_manager)> manager_{nullptr, vpkc_free_update_manager};
    std::unique_ptr<vpkc_update_info_t, decltype(&vpkc_free_update_info)> info_{nullptr, vpkc_free_update_info};
};

} // namespace monosect::updates
