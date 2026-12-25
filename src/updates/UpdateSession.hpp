#pragma once

#include "updates/Update.hpp"

#include <windows.h>

#include <future>
#include <stop_token>

namespace monosect::updates {

// The window owns the session. Only the worker accesses update_ until its
// future has been consumed on the window thread.
class UpdateSession {
public:
    UpdateSession(const std::filesystem::path& directory, std::string version,
                  const std::filesystem::path& data);
    ~UpdateSession();

    void check();
    void finish() noexcept;
    bool applyingElsewhere() const { return applyingElsewhere_; }
    bool busy() const { return task_.valid(); }
    bool ready() const { return !busy() && update_.ready(); }
    bool automatic() const { return automatic_; }
    void setAutomatic(bool enabled);
    const std::string& status();

private:
    std::filesystem::path lockFile_;
    std::filesystem::path disabledFile_;
    HANDLE session_ = INVALID_HANDLE_VALUE;
    bool automatic_ = false;
    bool applyingElsewhere_ = false;
    std::stop_source closing_;
    std::string status_;
    Update update_;
    std::future<std::string> task_;
};

} // namespace monosect::updates
