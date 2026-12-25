#include "TestSupport.hpp"
#include "engine/FFmpegBootstrap.hpp"
#include "engine/JobStore.hpp"
#include "engine/ProcessRunners.hpp"
#include "core/Utf8Path.hpp"

#include <windows.h>
#include <chrono>
#include <future>
#include <cstdlib>
#include <fstream>

MONOSECT_TEST(cancelled_bootstrap_never_downloads_or_creates_files) {
    const auto directory = std::filesystem::temp_directory_path() / monosect::core::makeJobId();
    std::stop_source stop;
    stop.request_stop();
    CHECK(!vsm::ensureFFmpeg(directory, {}, stop.get_token()));
    CHECK(!std::filesystem::exists(directory));
}

MONOSECT_TEST(bootstrap_creates_a_missing_tools_folder_and_cleans_up_on_cancel) {
    const auto root = std::filesystem::temp_directory_path() / monosect::core::makeJobId();
    const auto directory = root / "media tools";
    std::stop_source stop;
    bool started = false;
    CHECK(!vsm::ensureFFmpeg(directory, [&](const std::string& line) {
        started = line.starts_with("Downloading");
        stop.request_stop();
    }, stop.get_token()));
    CHECK(started);
    CHECK(std::filesystem::is_directory(directory) && std::filesystem::is_empty(directory));
    std::filesystem::remove_all(root);
}

MONOSECT_TEST(bootstrap_preserves_existing_tools_and_unrelated_downloads_on_cancel) {
    const auto directory = std::filesystem::temp_directory_path() / monosect::core::makeJobId();
    std::filesystem::create_directories(directory / "ffmpeg_extract_tmp");
    std::ofstream(directory / "ffmpeg.exe") << "old";
    std::ofstream(directory / "ffmpeg_download.zip") << "other";
    std::stop_source stop;
    CHECK(!vsm::ensureFFmpeg(directory, [&](const std::string& line) {
        if (line.starts_with("Downloading")) {
            stop.request_stop();
        }
    }, stop.get_token()));
    CHECK(stop.stop_requested());
    CHECK_EQ(3u, std::filesystem::file_size(directory / "ffmpeg.exe"));
    CHECK_EQ(5u, std::filesystem::file_size(directory / "ffmpeg_download.zip"));
    CHECK(std::filesystem::is_directory(directory / "ffmpeg_extract_tmp"));
    std::filesystem::remove_all(directory);
}

MONOSECT_TEST(bootstrap_rejects_a_file_in_place_of_the_tools_folder_before_download) {
    const auto file = std::filesystem::temp_directory_path() / monosect::core::makeJobId();
    std::ofstream(file) << "keep";
    std::string status;
    CHECK(!vsm::ensureFFmpeg(file, [&](const std::string& line) { status = line; }));
    CHECK(status.find("folder") != std::string::npos);
    CHECK_EQ(4u, std::filesystem::file_size(file));
    std::filesystem::remove(file);
}

MONOSECT_TEST(windows_process_keeps_recent_diagnostics_after_text_capture_fills) {
    const char* shell = std::getenv("ComSpec");
    CHECK(shell != nullptr);
    if (!shell) { return; }
    monosect::core::ProcessSpec spec;
    spec.program = shell;
    spec.arguments = {"/d", "/q", "/c", "echo ready& (for /l %i in (1,1,35) do @echo line-%i) 1>&2"};
    spec.captureStdout = true;
    spec.captureStderr = true;
    spec.maxCapturedBytes = 7; // Only the first stderr line fits.
    int lines = 0;
    monosect::core::ProcessCallbacks callbacks;
    callbacks.onStderrLine = [&](const std::string&) { ++lines; };
    const auto result = monosect::core::windowsProcessRunner().run(spec, callbacks);
    CHECK(result.launched && result.exitCode == 0);
    CHECK_EQ("ready\n", result.stdoutText);
    CHECK_EQ("line-1\n", result.stderrText);
    CHECK_EQ(35, lines);
    CHECK_EQ(16u, result.stderrTail.size());
    for (std::size_t i = 0; i < result.stderrTail.size(); ++i) {
        CHECK_EQ("line-" + std::to_string(i + 20), result.stderrTail[i]);
    }
}

MONOSECT_TEST(cancelling_a_windows_process_keeps_its_peer_alive) {
    using namespace monosect::core;
    wchar_t executable[32768];
    const DWORD length = GetModuleFileNameW(nullptr, executable, 32768);
    CHECK(length > 0 && length < 32768);
    if (!length || length >= 32768) { return; }
    const auto folder = std::filesystem::temp_directory_path() / makeJobId();
    std::filesystem::create_directory(folder);
    ProcessSpec spec;
    spec.program = utf8FromWide(executable);
    spec.arguments = {"--wait-for-release"};
    spec.workingDirectory = utf8FromPath(folder);
    auto& runner = windowsProcessRunner();
    std::promise<void> ready;
    auto started = ready.get_future();
    ProcessCallbacks peer;
    peer.onStdoutLine = [&](const std::string& line) {
        if (line == "ready") { ready.set_value(); }
    };
    auto surviving = std::async(std::launch::async, [&] { return runner.run(spec, peer); });
    CHECK(started.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    ProcessCallbacks cancel;
    cancel.shouldCancel = [] { return true; };
    const auto stopped = runner.run(spec, cancel);
    CHECK(stopped.launched && stopped.canceled);
    std::ofstream(folder / "release").put('1');
    const auto result = surviving.get();
    CHECK(result.launched && !result.canceled && result.exitCode == 0);
    std::filesystem::remove(folder / "release");
    std::filesystem::remove(folder);
}
