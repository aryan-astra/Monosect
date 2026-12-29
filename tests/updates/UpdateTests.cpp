#include "updates/Update.hpp"
#include "updates/UpdateSession.hpp"
#include "core/DependencyPin.hpp"
#include "core/Utf8Path.hpp"
#include "engine/JobStore.hpp"

#include <Velopack.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
namespace fs = std::filesystem;
using monosect::core::sha256HexOfFile;
using monosect::core::utf8FromPath;
using monosect::updates::Update;
using monosect::updates::UpdatePhase;
using monosect::updates::UpdateSession;
using monosect::updates::UpdateSnapshot;
using namespace std::chrono_literals;

void require(bool condition, const std::string& message) {
    if (!condition) { throw std::runtime_error(message); }
}

void writeFile(const fs::path& file, std::string_view bytes) {
    std::ofstream stream(file, std::ios::binary);
    stream.exceptions(std::ios::badbit | std::ios::failbit);
    stream << bytes;
    stream.close();
}

void testUpdates(const fs::path& root) {
    // The SDK uses real file I/O. Neither the package nor the updater contains executable code.
    fs::create_directory(root / "current");
    fs::create_directory(root / "packages");
    fs::create_directory(root / "feed");
    writeFile(root / "Update.exe", "inert updater");
    writeFile(root / "current/Monosect.exe", "inert application");
    writeFile(root / "current/sq.version",
              "<package><metadata><id>MonoSect.Desktop</id><version>2.1.0</version>"
              "<channel>win-x64</channel><mainExe>Monosect.exe</mainExe></metadata></package>");

    auto path = utf8FromPath(root);
    auto updater = utf8FromPath(root / "Update.exe");
    auto packages = utf8FromPath(root / "packages");
    auto manifest = utf8FromPath(root / "current/sq.version");
    auto current = utf8FromPath(root / "current");
    vpkc_locator_config_t layout{path.data(), updater.data(), packages.data(), manifest.data(), current.data(), false};
    auto open = [&](Update& update) {
        return update.open(vpkc_new_source_file(utf8FromPath(root / "feed").c_str()), &layout);
    };

    const std::string name = "MonoSect.Desktop-2.1.1-win-x64-full.nupkg";
    const auto source = root / "feed" / name;
    const auto cached = root / "packages" / name;
    const auto feed = root / "feed/releases.win-x64.json";
    writeFile(source, "inert package");
    const auto hash = sha256HexOfFile(source);
    require(hash.size() == 64, "Could not hash the test package");
    const std::string valid =
        R"({"Assets":[{"PackageId":"MonoSect.Desktop","Version":"2.1.1","Type":"Full","FileName":")" + name +
        R"(","Size":)" + std::to_string(fs::file_size(source)) +
        R"(,"SHA1":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","SHA256":")" + hash + R"("}]})";

    auto reject = [&](const std::string& index, const std::string& reason) {
        writeFile(feed, index);
        Update update(root, "2.1.0");
        require(open(update), "Could not open local feed");
        const auto status = update.checkAndDownload();
        require(!update.ready() && !fs::exists(cached), "Accepted " + reason + " (" + status + ")");
    };
    auto changed = [&](std::string_view from, std::string_view to) {
        return std::string(valid).replace(valid.find(from), from.size(), to);
    };
    reject("{", "malformed JSON");
    reject(changed("2.1.1", "2.1.0"), "current version");
    reject(changed("MonoSect.Desktop", "Other.Desktop"), "wrong package ID");
    reject(changed("win-x64-full", "win-arm64-full"), "wrong channel");
    reject(changed("2.1.1", "2.1.1-beta.1"), "prerelease");
    reject(changed("2.1.1", "2.1.1+build"), "build metadata");
    reject(changed("Full", "Delta"), "delta package");
    reject(changed("\"Size\":13", "\"Size\":134217729"), "oversized package");
    reject(changed("2.1.1", "2.0.9"), "older release");
    reject(changed(name, "../" + name), "unsafe file name");
    reject(changed(hash, "invalid"), "malformed checksum");
    writeFile(source, "other package");
    reject(valid, "corrupt download");
    writeFile(source, "inert package");

    Update portable(root, "2.1.0");
    layout.IsPortable = true;
    require(!open(portable), "Accepted a portable locator without its marker");
    fs::create_directory(root / ".portable");
    require(!open(portable), "Accepted a directory as the portable marker");
    fs::remove(root / ".portable");
    writeFile(root / ".portable", "");
    require(open(portable), "Rejected a managed portable copy");
    layout.IsPortable = false;
    require(!open(portable), "Treated a portable folder as an installation");
    fs::remove(root / ".portable");
    Update mismatched(root, "2.0.9");
    require(!open(mismatched), "Accepted a mismatched installed version");
    layout.PackagesDir = path.data();
    require(!open(portable), "Accepted a redirected package cache");
    layout.PackagesDir = packages.data();

    auto download = [&](Update& update) {
        require(open(update), "Could not open local feed");
        const auto status = update.checkAndDownload();
        require(update.ready() && sha256HexOfFile(cached) == hash, "Expected verified download (" + status + ")");
    };
    Update cancelled(root, "2.1.0");
    require(open(cancelled), "Could not open local feed");
    std::stop_source closing;
    closing.request_stop();
    cancelled.checkAndDownload(closing.get_token());
    require(!cancelled.ready() && !fs::exists(cached), "Started a download while exiting");

    auto partial = cached;
    partial.replace_extension(".partial");
    fs::remove(partial);
    fs::create_directory(partial);
    reject(valid, "unsafe partial file");
    require(fs::is_directory(partial), "Removed an unexpected directory from the cache");
    fs::remove(partial);
    fs::create_directory(cached);
    Update blocked(root, "2.1.0");
    require(open(blocked) && blocked.prepare({}, {}).phase == UpdatePhase::Error && fs::is_directory(cached),
            "Did not block an unexpected directory at the package path");
    fs::remove(cached);

    Update first(root, "2.1.0");
    require(open(first), "Could not open local feed for progress test");
    std::vector<UpdateSnapshot> events;
    auto result = first.prepare({}, [&](const UpdateSnapshot& event) { events.push_back(event); });
    require(events.size() >= 2 && events.front().phase == UpdatePhase::Downloading &&
            events.front().version == "2.1.1" && events.front().progress == -1 &&
            events.back().phase == UpdatePhase::Verifying && result.phase == UpdatePhase::Ready &&
            result.version == "2.1.1" && first.ready(), "Lost the download, verification or ready state");
    writeFile(cached, "other package");
    require(!first.applyOnExit(), "Accepted a modified package");

    // Velopack skips downloads when the target already exists, even if its hash is wrong.
    writeFile(cached, "stale package");
    Update retry(root, "2.1.0");
    download(retry);
    writeFile(root / "Update.exe", "other updater");
    require(!retry.applyOnExit(), "Accepted a modified updater");
    require(!retry.ready(), "A rejected package remained armed for exit");

    // The official portable ZIP has no package cache until the first check.
    fs::remove_all(root / "packages");
    writeFile(root / ".portable", "");
    writeFile(root / "packages", "unrelated file");
    require(!UpdateSession::managed(root / "current"), "Accepted a file as the update cache");
    fs::remove(root / "packages");
    writeFile(root / ".velopack_dir_test", "unrelated file");
    require(!UpdateSession::managed(root / "current"), "Accepted a conflicting SDK probe");
    fs::remove(root / ".velopack_dir_test");
    require(UpdateSession::managed(root / "current"), "Did not recognize a fresh portable layout");
    Update fresh(root, "2.1.0");
    require(fresh.open(vpkc_new_source_file(utf8FromPath(root / "feed").c_str())), "Could not infer portable layout");
    require(fresh.prepare({}, {}).phase == UpdatePhase::Ready && sha256HexOfFile(cached) == hash,
            "Could not stage an update in a fresh portable copy");
    fs::remove(root / ".portable");
    require(!fresh.applyOnExit(), "Applied after the portable marker disappeared");
    fs::remove(cached);
}

UpdateSnapshot waitUntil(UpdateSession& session, auto condition) {
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    for (;;) {
        const auto state = session.snapshot();
        if (condition(state)) { return state; }
        require(std::chrono::steady_clock::now() < deadline, "Timed out waiting for an update state (" + state.message + ")");
        std::this_thread::sleep_for(5ms);
    }
}

// Keep the actual SDK busy until the test opts out. Only the SDK's remote
// source is replaced. Its worker, progress callback and file writes are real.
struct PausedDownload {
    std::string feed;
    bool pauseFeed = false;
    std::promise<void> resume;
    std::future<void> gate = resume.get_future();
    std::atomic<int> checks = 0;
    std::atomic<int> downloads = 0;

    vpkc_update_source_t* source() {
        return vpkc_new_source_custom_callback(
            [](void* context, const char*) {
                auto& value = *static_cast<PausedDownload*>(context);
                ++value.checks;
                if (value.pauseFeed) { (void)value.gate.wait_for(5s); }
                return value.feed.data();
            },
            [](void*, char*) {}, // the feed buffer belongs to the fixture
            [](void* context, const vpkc_asset_t*, const char* local, std::size_t id) {
                try {
                    auto& value = *static_cast<PausedDownload*>(context);
                    ++value.downloads;
                    vpkc_source_report_progress(id, 47);
                    if (value.gate.wait_for(5s) != std::future_status::ready) { return false; }
                    writeFile(monosect::core::wideFromUtf8(local), "inert package");
                    return true;
                } catch (...) { return false; }
            }, this);
    }
};

void testNotifications(const fs::path& root) {
    PausedDownload fixture;
    std::ifstream feed(root / "feed/releases.win-x64.json");
    std::getline(feed, fixture.feed);
    require(!fixture.feed.empty(), "Missing fixture feed");
    UpdateSession session(root / "current", "2.1.0", root, [&] { return fixture.source(); });
    auto downloading = waitUntil(session, [](const auto& s) {
        return s.phase == UpdatePhase::Downloading && s.progress == 47;
    });
    require(downloading.automatic && downloading.busy && downloading.version == "2.1.1" &&
            !downloading.message.empty(), "Inconsistent background download notification");
    session.check();
    session.setAutomatic(false);
    require(!session.automatic() && !session.ready() && fs::exists(root / "disable-updates"),
            "Could not opt out during a download");
    fixture.resume.set_value();
    const auto settled = waitUntil(session, [](const auto& s) { return !s.busy; });
    require(settled.phase == UpdatePhase::Disabled && settled.version.empty() && settled.progress == -1 &&
            fixture.checks == 1 && fixture.downloads == 1, "A cancelled update became ready or ran twice");

    session.check();
    const auto manual = waitUntil(session, [](const auto& s) { return !s.busy; });
    require(manual.phase == UpdatePhase::Ready && manual.version == "2.1.1" && manual.progress == 100 &&
            !manual.automatic && fixture.checks == 2 && fixture.downloads == 1,
            "Explicit check did not independently verify the cached package with automatic checks off");
    session.setAutomatic(true);
    require(session.ready() && session.automatic() && !fs::exists(root / "disable-updates"),
            "Enabling updates discarded an already verified package");
    session.setAutomatic(false);
    session.finish();
    require(!session.ready() && !session.busy(), "Disabling updates left an installation armed");
}

void testPeerOptOutAndReservation(const fs::path& root) {
    const auto cached = root / "packages/MonoSect.Desktop-2.1.1-win-x64-full.nupkg";
    fs::remove(cached);
    fs::remove(root / "disable-updates");
    PausedDownload fixture;
    fixture.pauseFeed = true;
    std::ifstream feed(root / "feed/releases.win-x64.json");
    std::getline(feed, fixture.feed);
    auto source = [&] { return fixture.source(); };
    UpdateSession session(root / "current", "2.1.0", root, source);
    waitUntil(session, [&](const auto& s) { return s.phase == UpdatePhase::Checking && fixture.checks == 1; });
    writeFile(root / "disable-updates", "");
    fixture.resume.set_value();
    const auto optedOut = waitUntil(session, [](const auto& s) { return !s.busy; });
    require(optedOut.phase == UpdatePhase::Disabled && !optedOut.automatic &&
            fixture.downloads == 0 && !fs::exists(cached), "Started an automatic download after another copy opted out");
    require(!session.reserveForExit(), "Reserved a handoff without a verified package");

    session.check();
    const auto staged = waitUntil(session, [](const auto& s) { return !s.busy; });
    require(staged.phase == UpdatePhase::Ready && !staged.automatic && fixture.downloads == 1,
            "An explicit download was blocked by the saved automatic preference");
    const auto lock = root / ".sessions";
    {
        UpdateSession peer(root / "current", "2.1.0", root, source);
        require(!session.reserveForExit() && session.ready(), "Reserved an installation while a peer was open");
    }
    const auto writer = CreateFileW(lock.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    require(writer != INVALID_HANDLE_VALUE, "Could not simulate an active download");
    const bool reservedWhileWriting = session.reserveForExit();
    CloseHandle(writer);
    require(!reservedWhileWriting && session.ready(), "Reserved while a download was active");
    require(CreateFileW(lock.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr) ==
                INVALID_HANDLE_VALUE, "Reservation failure dropped the session reader");
    require(session.reserveForExit() && session.reserveForExit(), "Could not retain an exclusive reservation");
    UpdateSession late(root / "current", "2.1.0", root, source);
    require(late.applyingElsewhere(), "A new window entered during a reserved handoff");
    writeFile(cached, "modified package"); // force rejection before any updater process can be started
    session.finish();
    require(!session.ready() && !session.busy(), "A reserved handoff remained armed after shutdown");
}

void testSchedule(const fs::path& root) {
    const auto empty = root / "empty";
    fs::create_directory(empty);
    writeFile(empty / "releases.win-x64.json", R"({"Assets":[]})");
    std::atomic<int> checks = 0;
    auto source = [&]() -> vpkc_update_source_t* {
        const auto attempt = ++checks;
        if (attempt == 1) { return nullptr; }
        return vpkc_new_source_file(utf8FromPath(attempt == 2 ? empty : root / "feed").c_str());
    };
    // Simulate offline startup, an empty feed on retry, then a release
    // published while MonoSect is still running. No manual checks or UI tick.
    fs::remove(root / "disable-updates");
    UpdateSession session(root / "current", "2.1.0", root, source, {100ms, 25ms});
    const auto ready = waitUntil(session, [](const auto& s) { return s.phase == UpdatePhase::Ready; });
    require(checks == 3 && ready.automatic && ready.version == "2.1.1" && !ready.busy,
            "A background retry or periodic check failed to stage the new release");

    // Another window has opted out after this one completed its check.
    // A shared reader can still open the lock if the handoff was vetoed.
    writeFile(root / "disable-updates", "");
    session.finish();
    const auto reader = CreateFileW((root / ".sessions").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(reader != INVALID_HANDLE_VALUE, "Ignored another copy's opt-out at shutdown");
    CloseHandle(reader);
    require(!session.busy() && !session.ready(), "A stopped session still advertised an update");
}

void testSessions(const fs::path& root) {
    std::atomic<int> attempts = 0;
    auto offline = [&]() -> vpkc_update_source_t* { ++attempts; return nullptr; };
    const auto ordinary = root / "ordinary";
    fs::create_directory(ordinary);
    fs::create_directory(ordinary / "current");
    writeFile(ordinary / ".portable", "");
    {
        UpdateSession session(ordinary / "current", "2.1.0", root, offline);
        session.check();
        require(session.snapshot().phase == UpdatePhase::Unavailable && !session.busy() &&
                !fs::exists(ordinary / ".sessions") && !fs::exists(ordinary / "packages"),
                "Modified an unmanaged folder");
    }
    writeFile(root / "disable-updates", "");
    const auto lock = root / ".sessions";
    auto exclusive = [&] {
        return CreateFileW(lock.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    };
    writeFile(root / ".velopack_dir_test", "SDK probe");
    {
        UpdateSession unavailable(root / "current", "2.1.0", root, offline);
        require(UpdateSession::recognized(root / "current") && !UpdateSession::managed(root / "current") &&
                unavailable.snapshot().phase == UpdatePhase::Unavailable && exclusive() == INVALID_HANDLE_VALUE,
                "An unavailable updater left a running copy unprotected");
    }
    fs::remove(root / ".velopack_dir_test");
    {
        UpdateSession first(root / "current", "2.1.0", root, offline, {6h, 15min, 40ms});
        require(!first.automatic() && !first.busy(), "Ignored the saved update preference");
        UpdateSession second(root / "current", "2.1.0", root, offline);
        require(!second.applyingElsewhere(), "Blocked a second ordinary session");
        require(exclusive() == INVALID_HANDLE_VALUE, "Could apply with other copies open");
        const auto peer = CreateFileW(lock.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
        require(peer != INVALID_HANDLE_VALUE, "Could not lock the download slot");
        second.check();
        second.finish();
        first.check();
        const auto timedOut = waitUntil(first, [](const auto& s) { return !s.busy; });
        CloseHandle(peer);
        require(timedOut.phase == UpdatePhase::Error && timedOut.message.find("try again") != std::string::npos &&
                attempts == 0, "A stuck download slot did not produce a retryable timeout");
        require(!second.ready() && !second.busy() && attempts == 0, "Closing did not release a queued update check");
        first.setAutomatic(true);
        auto failed = waitUntil(first, [](const auto& s) { return !s.busy; });
        require(failed.phase == UpdatePhase::Error && failed.automatic && !failed.message.empty() &&
                failed.version.empty() && attempts == 1, "An offline check did not surface a clean error");
        first.check();
        waitUntil(first, [](const auto& s) { return !s.busy; });
        require(attempts == 2, "A manual retry could not bypass the automatic backoff");
        first.setAutomatic(false);
    }
    const auto applying = exclusive();
    require(applying != INVALID_HANDLE_VALUE, "Shutdown leaked a session lock");
    UpdateSession late(root / "current", "2.1.0", root, offline);
    require(late.applyingElsewhere(), "Started a new session during installation");
    CloseHandle(applying);
}
} // namespace

int main() try {
    const auto root = fs::temp_directory_path() / ("MonoSect updates " + monosect::core::makeJobId());
    require(fs::create_directory(root), "Could not create isolated test directory");
    struct Cleanup {
        fs::path root;
        ~Cleanup() {
            std::error_code ignored;
            fs::remove_all(root, ignored);
        }
    } cleanup{root};
    testUpdates(root);
    testNotifications(root);
    testPeerOptOutAndReservation(root);
    testSchedule(root);
    testSessions(root);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
