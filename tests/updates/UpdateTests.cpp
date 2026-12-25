#include "updates/Update.hpp"
#include "updates/UpdateSession.hpp"
#include "core/DependencyPin.hpp"
#include "core/Utf8Path.hpp"
#include "engine/JobStore.hpp"

#include <Velopack.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
namespace fs = std::filesystem;
using monosect::core::sha256HexOfFile;
using monosect::core::utf8FromPath;
using monosect::updates::Update;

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
    reject(changed("2.1.1", "2.0.9"), "older release");
    reject(changed(name, "../" + name), "unsafe file name");
    reject(changed(hash, "invalid"), "malformed checksum");
    writeFile(source, "other package");
    reject(valid, "corrupt download");
    writeFile(source, "inert package");

    Update portable(root, "2.1.0");
    layout.IsPortable = true;
    require(!open(portable), "Portable copy accepted the updater");
    layout.IsPortable = false;
    Update mismatched(root, "2.0.9");
    require(!open(mismatched), "Accepted a mismatched installed version");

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

    Update first(root, "2.1.0");
    download(first);
    writeFile(cached, "other package");
    require(!first.applyOnExit(), "Accepted a modified package");

    // Velopack skips downloads when the target already exists, even if its hash is wrong.
    writeFile(cached, "stale package");
    Update retry(root, "2.1.0");
    download(retry);
    writeFile(root / "Update.exe", "other updater");
    require(!retry.applyOnExit(), "Accepted a modified updater");
}
// Use a disabled preference and simulated handles so these checks never
// contact the live feed or actually apply an update.
void testSessions(const fs::path& root) {
    using monosect::updates::UpdateSession;
    writeFile(root / "disable-updates", "");
    const auto lock = root / ".sessions";
    auto exclusive = [&] {
        return CreateFileW(lock.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    };
    {
        UpdateSession first(root / "current", "2.1.0", root);
        require(!first.automatic() && !first.busy(), "Ignored the saved update preference");
        UpdateSession second(root / "current", "2.1.0", root);
        require(!second.applyingElsewhere(), "Blocked a second ordinary session");
        require(exclusive() == INVALID_HANDLE_VALUE, "Could apply with other copies open");
        const auto peer = CreateFileW(lock.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
        require(peer != INVALID_HANDLE_VALUE, "Could not lock the download slot");
        second.check();
        second.finish();
        CloseHandle(peer);
        require(!second.ready() && !second.busy(), "Closing did not release a queued update check");
    }
    const auto applying = exclusive();
    require(applying != INVALID_HANDLE_VALUE, "Shutdown leaked a session lock");
    UpdateSession late(root / "current", "2.1.0", root);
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
    testSessions(root);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
