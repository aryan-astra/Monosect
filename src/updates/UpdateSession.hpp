#pragma once

#include "updates/Update.hpp"

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace monosect::updates {

struct UpdateSchedule {
    std::chrono::milliseconds interval = std::chrono::hours(6);
    std::chrono::milliseconds firstRetry = std::chrono::minutes(15);
    std::chrono::milliseconds writerTimeout = std::chrono::seconds(35);
};

// The window owns the controls and the exit handoff. Snapshots can be read
// from any thread, including while the single worker is blocked on a request.
class UpdateSession {
public:
    using Source = std::function<vpkc_update_source_t*()>;
    UpdateSession(const std::filesystem::path& directory, std::string version,
                  const std::filesystem::path& data, Source source = {}, UpdateSchedule schedule = {});
    ~UpdateSession();

    static bool recognized(const std::filesystem::path& directory) { return Update::recognized(directory); }
    static bool managed(const std::filesystem::path& directory) { return Update::managed(directory); }
    UpdateSnapshot snapshot() const;
    // An explicit check can stage a one-off update when automatic checks are off.
    void check();
    // Window thread only. On success close immediately and call finish().
    bool reserveForExit();
    void finish() noexcept;
    bool applyingElsewhere() const { return applyingElsewhere_; }
    bool busy() const { return snapshot().busy; }
    bool ready() const { return snapshot().phase == UpdatePhase::Ready; }
    bool automatic() const { return snapshot().automatic; }
    void setAutomatic(bool enabled);
    std::string status() const { return snapshot().message; }

private:
    void queueCheck();
    void run(UpdateSchedule schedule);
    UpdateSnapshot performCheck(std::stop_token stop, bool automatic, std::chrono::milliseconds writerTimeout);
    void stop();

    std::filesystem::path lockFile_;
    std::filesystem::path disabledFile_;
    HANDLE session_ = INVALID_HANDLE_VALUE;
    bool applyingElsewhere_ = false;
    bool reserved_ = false;
    Source source_;
    Update update_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    UpdateSnapshot state_;
    bool queued_ = false;
    bool stopping_ = false;
    std::stop_source operation_;
    std::jthread worker_;
};

} // namespace monosect::updates
