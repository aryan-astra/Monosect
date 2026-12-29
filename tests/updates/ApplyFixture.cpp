// Run only through tools/test-upgrade.ps1. Keep the packaged Monosect.exe
// intact so Velopack calls the real obsolete and updated hooks.
#include "core/DependencyPin.hpp"
#include "core/Utf8Path.hpp"
#include "updates/UpdateSession.hpp"

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <thread>
#include <iostream>
#include <iterator>
#include <string_view>

namespace fs = std::filesystem;

int main(int argc, char** argv) try {
    using monosect::core::sha256HexOfFile;
    if (argc != 3 || std::string_view(argv[1]) != "--test-portable-upgrade" ||
        !monosect::core::isSha256Hex(argv[2])) {
        return 2;
    }

    // The script redirects TEMP and TMP for this process tree only. Accept
    // neither an installation path nor a feed URL from the command line.
    const auto work = fs::canonical(fs::temp_directory_path());
    const auto root = work / "MonoSect";
    const auto current = root / "current";
    wchar_t exe[32768]{};
    const auto length = GetModuleFileNameW(nullptr, exe, std::size(exe));
    if (!length || length >= std::size(exe) || !work.filename().native().starts_with(L"monosect-upgrade-") ||
        fs::canonical(root) != root || fs::canonical(current) != current ||
        !fs::equivalent(current, fs::current_path()) ||
        !fs::equivalent(exe, current / "monosect-apply-fixture.exe") ||
        !fs::is_regular_file(root / ".portable") || !fs::is_regular_file(root / "output/keep.txt") ||
        fs::exists(root / "packages")) {
        std::cerr << "Refusing to update outside a fresh portable fixture.\n";
        return 3;
    }

    vpkc_app_set_auto_apply_on_startup(false);
    vpkc_app_run(nullptr);
    // Use the same background startup check, progress state and exclusive
    // handoff as the GUI. The only substitute is a local release source.
    const auto feed = monosect::core::utf8FromPath(work / "feed");
    monosect::updates::UpdateSession update(current, "3.0.0", work / "profile",
        [&feed] { return vpkc_new_source_file(feed.c_str()); });
    using namespace std::chrono_literals;
    const auto timeout = std::chrono::steady_clock::now() + 60s;
    while (update.busy() && std::chrono::steady_clock::now() < timeout) {
        std::this_thread::sleep_for(20ms);
    }
    const auto state = update.snapshot();
    if (!state.automatic || !update.ready() || state.version != MONOSECT_VERSION_STR) {
        std::cerr << "Automatic staging failed. " << state.message << '\n';
        return 4;
    }
    const auto package = root / "packages" / ("MonoSect.Desktop-" MONOSECT_VERSION_STR "-win-x64-full.nupkg");
    if (sha256HexOfFile(package) != argv[2] ||
        sha256HexOfFile(root / "Update.exe") != "894a01813469d3d41f268d0b3fccdf8003079ae8a966dcc89a164b13135b86e1" ||
        !fs::is_regular_file(root / ".portable") || !update.reserveForExit()) {
        std::cerr << "Failed to stage or schedule the verified update. " << state.message << '\n';
        return 5;
    }
    update.finish();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
