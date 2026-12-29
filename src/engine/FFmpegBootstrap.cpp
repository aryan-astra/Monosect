#include "engine/FFmpegBootstrap.hpp"

#include "core/DependencyPin.hpp"
#include "core/Utf8Path.hpp"
#include "engine/JobStore.hpp"
#include "engine/ProcessRunners.hpp"

#include <windows.h>
#ifdef MONOSECT_OFFLINE
#include "engine/win/EmbeddedFile.hpp"
#else
#include <winhttp.h>
#endif

#include <array>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace vsm {

namespace {

// Each launch owns its staging area. Failed setup never removes other files.
struct StagingDirectory {
    std::filesystem::path path;

    ~StagingDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

#ifdef MONOSECT_OFFLINE
bool stageEmbeddedFile(const std::filesystem::path& destination) {
    const auto bytes = embeddedFile(destination.filename() == L"ffmpeg.exe" ? L"FFMPEG_BIN" : L"FFPROBE_BIN");
    if (bytes.empty()) { return false; }
    std::ofstream out(destination, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.close();
    return out.good();
}
#else
// Splits the pinned https:// URL into the host and the path the downloader
// takes.  The URL is a compile-time constant so a malformed one is a build
// error in the release process, not something a user can influence.
bool splitPinnedUrl(const std::string& url, std::wstring& host, std::wstring& path) {
    const std::string prefix = "https://";
    if (url.rfind(prefix, 0) != 0) {
        return false;
    }
    const std::size_t slash = url.find('/', prefix.size());
    if (slash == std::string::npos) {
        return false;
    }
    const std::string hostPart = url.substr(prefix.size(), slash - prefix.size());
    const std::string pathPart = url.substr(slash);
    if (hostPart.empty() || pathPart.size() < 2) {
        return false;
    }
    host.assign(hostPart.begin(), hostPart.end());
    path.assign(pathPart.begin(), pathPart.end());
    return true;
}

// Earlier Windows 10 installations may not include the system curl client.
bool downloadWithWinHttp(const std::wstring& host, const std::wstring& path,
                         const std::filesystem::path& outputPath,
                         const std::function<void(const std::string&)>& onStatus,
                         std::string& failureReason, std::stop_token stop) {
    const auto networkError = [&failureReason]() {
        const DWORD code = GetLastError();
        failureReason = "FFmpeg download failed (WinHTTP error " + std::to_string(code) +
                        "). Check your connection and retry.";
        return false;
    };
    using HttpHandle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;
    const HttpHandle session(WinHttpOpen(L"MonoSect", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                         WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0),
                             WinHttpCloseHandle);
    if (!session || !WinHttpSetTimeouts(session.get(), 5000, 10000, 10000, 5000)) {
        return networkError();
    }
    const HttpHandle connection(WinHttpConnect(session.get(), host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0),
                                WinHttpCloseHandle);
    if (!connection) {
        return networkError();
    }
    const HttpHandle request(WinHttpOpenRequest(connection.get(), L"GET", path.c_str(), nullptr,
                                                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                WINHTTP_FLAG_SECURE), WinHttpCloseHandle);
    if (!request || !WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                        WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.get(), nullptr)) {
        return networkError();
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX)) {
        return networkError();
    }
    if (statusCode != 200) {
        failureReason = "The FFmpeg download server returned HTTP " + std::to_string(statusCode) + ".";
        return false;
    }

    DWORD contentLength = 0;
    DWORD lengthSize = sizeof(contentLength);
    const bool hasLength = WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                               WINHTTP_HEADER_NAME_BY_INDEX, &contentLength, &lengthSize,
                                               WINHTTP_NO_HEADER_INDEX);
    std::ofstream out(outputPath, std::ios::binary);
    if (!out) {
        failureReason = "Cannot create the FFmpeg archive. Check write access to the tools folder.";
        return false;
    }

    constexpr std::uint64_t megabyte = 1024 * 1024;
    std::uint64_t totalRead = 0;
    std::vector<char> buffer(65536);
    while (!stop.stop_requested()) {
        DWORD read = 0;
        if (!WinHttpReadData(request.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &read)) {
            return networkError();
        }
        if (read == 0) {
            break;
        }
        if (!out.write(buffer.data(), read)) {
            failureReason = "Cannot write the FFmpeg archive. Check free disk space.";
            return false;
        }
        totalRead += read;
        if (onStatus && totalRead % megabyte < read) {
            onStatus("Downloading FFmpeg... " + std::to_string(totalRead / megabyte) + " MB");
        }
    }
    out.close();
    if (stop.stop_requested()) {
        return false;
    }
    if (!out) {
        failureReason = "Cannot save the FFmpeg archive. Check free disk space.";
        return false;
    }
    if (totalRead == 0 || (hasLength && totalRead != contentLength)) {
        failureReason = "The FFmpeg download was incomplete. Check your connection and retry.";
        return false;
    }
    return true;
}

bool downloadFile(const std::string& url, const std::filesystem::path& outputPath,
                  const std::function<void(const std::string&)>& onStatus,
                  std::string& failureReason, std::stop_token stop) {
    std::wstring host;
    std::wstring path;
    if (!splitPinnedUrl(url, host, path)) {
        failureReason = "The FFmpeg download address in this build is invalid.";
        return false;
    }

    // WinHTTP can time out before receiving the first byte from GitHub.
    // Call the Windows client directly, ignoring PATH and local curl config.
    wchar_t systemDirectory[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(systemDirectory, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return downloadWithWinHttp(host, path, outputPath, onStatus, failureReason, stop);
    }
    monosect::core::ProcessSpec spec;
    spec.program = monosect::core::utf8FromPath(std::filesystem::path(systemDirectory) / L"curl.exe");
    spec.workingDirectory = monosect::core::utf8FromPath(outputPath.parent_path());
    spec.arguments = {"--disable", "--fail", "--silent", "--location", "--proto", "=https",
                      "--proto-redir", "=https", "--connect-timeout", "15", "--max-time", "600",
                      "--speed-limit", "1024", "--speed-time", "30", "--max-filesize", "268435456",
                      "--output", monosect::core::utf8FromPath(outputPath.filename()), "--url", url};
    monosect::core::ProcessCallbacks callbacks;
    std::uintmax_t lastMiB = 0;
    callbacks.shouldCancel = [&] {
        std::error_code error;
        const auto bytes = std::filesystem::file_size(outputPath, error);
        if (!error && onStatus && bytes / (1024 * 1024) > lastMiB) {
            lastMiB = bytes / (1024 * 1024);
            onStatus("Downloading FFmpeg... " + std::to_string(lastMiB) + " MiB");
        }
        return stop.stop_requested();
    };
    const auto result = monosect::core::windowsProcessRunner().run(spec, callbacks);
    if (result.canceled || stop.stop_requested()) { return false; }
    if (!result.launched) {
        return downloadWithWinHttp(host, path, outputPath, onStatus, failureReason, stop);
    }
    if (result.exitCode == 0) { return true; }
    if (result.exitCode == 23) {
        failureReason = "Cannot save FFmpeg. Check free disk space and write access to the tools folder.";
    } else if (result.exitCode == 28) {
        failureReason = "The FFmpeg download timed out. Retry or locate the matching FFmpeg and FFprobe files.";
    } else {
        failureReason = "FFmpeg download failed (curl error " + std::to_string(result.exitCode) +
                        "). Check your connection or locate the matching files.";
    }
    return false;
}

bool extractFFmpegFromZip(const std::filesystem::path& staging, std::string& failureReason,
                          std::stop_token stop) {
    wchar_t systemDirectory[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(systemDirectory, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        failureReason = "Windows PowerShell could not be located.";
        return false;
    }
    const auto powershell = std::filesystem::path(systemDirectory) / L"WindowsPowerShell\\v1.0\\powershell.exe";

    // Run in the private staging directory. No user path is PowerShell source,
    // and no archive entry gets to choose a destination path.
    std::wstring command =
        L"powershell.exe -NoLogo -NoProfile -NonInteractive -Command \""
        L"$ErrorActionPreference='Stop'; "
        L"Add-Type -AssemblyName System.IO.Compression.FileSystem; "
        L"$zip=[IO.Compression.ZipFile]::OpenRead('ffmpeg.zip'); "
        L"try { foreach ($name in 'ffmpeg.exe','ffprobe.exe') { "
        L"$entries=@($zip.Entries | Where-Object { $_.Name -eq $name }); "
        L"if ($entries.Count -ne 1) { throw 'Missing or duplicate tool' }; "
        L"[IO.Compression.ZipFileExtensions]::ExtractToFile($entries[0], $name) "
        L"} } finally { $zip.Dispose() }\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(powershell.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, staging.c_str(), &si, &pi)) {
        failureReason = "Windows PowerShell could not be started (Windows error " +
                        std::to_string(GetLastError()) + ").";
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    DWORD waited = WAIT_TIMEOUT;
    while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
        waited = WaitForSingleObject(pi.hProcess, 100);
        if (waited != WAIT_TIMEOUT) {
            break;
        }
    }
    if (waited != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 10000);
    }
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (waited != WAIT_OBJECT_0) {
        failureReason = stop.stop_requested() ? "Extraction was cancelled." : "FFmpeg extraction timed out or stopped.";
        return false;
    }
    if (exitCode != 0) {
        failureReason = "FFmpeg extraction failed (PowerShell exit code " + std::to_string(exitCode) +
                        "). Check free disk space and access to Windows PowerShell.";
        return false;
    }
    return true;
}

#endif
} // namespace

bool ensureFFmpeg(const std::filesystem::path& toolsDirectory,
                  const std::function<void(const std::string&)>& onStatus, std::stop_token stop) {
    const auto report = [&onStatus](const std::string& line) {
        if (onStatus) {
            onStatus(line);
        }
    };
    if (stop.stop_requested()) {
        return false;
    }
    if (toolsDirectory.empty() || toolsDirectory.native().find(L'\0') != std::wstring::npos) {
        report("The FFmpeg tools folder is invalid.");
        return false;
    }

    std::error_code error;
    std::filesystem::create_directories(toolsDirectory, error);
    if (error) {
        report("The FFmpeg tools folder could not be created. Check folder permissions (error " +
               std::to_string(error.value()) + ").");
        return false;
    }

    struct Tool {
        monosect::core::DependencyPin pin;
        bool ready = false;
    };
    std::array tools{Tool{monosect::core::pinnedFfmpeg()}, Tool{monosect::core::pinnedFfprobe()}};
    bool needsSetup = false;
    for (auto& tool : tools) {
        if (stop.stop_requested()) {
            return false;
        }
        const auto file = toolsDirectory / tool.pin.name;
        if (std::filesystem::exists(file, error)) {
            if (!std::filesystem::is_regular_file(file, error)) {
                report("The FFmpeg tools folder contains an invalid file named " + tool.pin.name + ".");
                return false;
            }
            const auto check = monosect::core::verifyToolFile(file, tool.pin);
            report(check.message);
            tool.ready = check.ok();
        } else if (error) {
            report("Could not check " + tool.pin.name + " in the FFmpeg tools folder (error " +
                   std::to_string(error.value()) + ").");
            return false;
        }
        needsSetup |= !tool.ready;
    }
    if (stop.stop_requested()) {
        return false;
    }
    if (!needsSetup) {
        report("FFmpeg and FFprobe are ready.");
        return true;
    }

    const auto archivePin = monosect::core::pinnedArchive();
    const auto stagingPath = toolsDirectory / (".ffmpeg-" + monosect::core::makeJobId());
    if (!std::filesystem::create_directory(stagingPath, error)) {
        report("Cannot prepare FFmpeg. Check write access to the tools folder (error " +
               std::to_string(error.value()) + ").");
        return false;
    }
    const StagingDirectory staging{stagingPath};
#ifdef MONOSECT_OFFLINE
    report("Preparing the included FFmpeg and FFprobe files...");
    for (const auto& [pin, ready] : tools) {
        if (stop.stop_requested()) { return false; }
        if (!ready && !stageEmbeddedFile(staging.path / pin.name)) {
            report("Could not unpack " + pin.name + ". Check free disk space and folder permissions.");
            return false;
        }
    }
#else
    const auto zipPath = staging.path / "ffmpeg.zip";
    report("Downloading the pinned FFmpeg build: " + archivePin.version);
    if (stop.stop_requested()) {
        return false;
    }
    std::string downloadFailure;
    if (!downloadFile(archivePin.url, zipPath, onStatus, downloadFailure, stop)) {
        report(stop.stop_requested() ? "FFmpeg download cancelled." : downloadFailure);
        return false;
    }

    report("Download complete. Verifying the archive...");
    if (stop.stop_requested()) {
        return false;
    }
    const auto archiveCheck = monosect::core::verifyToolFile(zipPath, archivePin, /*recordWhenUnpinned=*/false);
    report(archiveCheck.message);
    if (!archiveCheck.ok() || stop.stop_requested()) {
        return false;
    }

    report("Extracting FFmpeg and FFprobe...");
    if (stop.stop_requested()) {
        return false;
    }
    std::string extractionFailure;
    if (!extractFFmpegFromZip(staging.path, extractionFailure, stop)) {
        report(extractionFailure);
        return false;
    }
#endif

    // Check every replacement before modifying either destination.
    for (const auto& tool : tools) {
        if (tool.ready) { continue; }
        if (stop.stop_requested()) {
            return false;
        }
        const auto check = monosect::core::verifyToolFile(staging.path / tool.pin.name, tool.pin,
                                                         /*recordWhenUnpinned=*/false);
        report(check.message);
        if (!check.ok()) {
            return false;
        }
    }
    if (stop.stop_requested()) {
        return false;
    }

    // Each replacement is atomic on this volume. Leave a successfully installed
    // file in place if the companion is locked. The next retry can reuse it.
    for (const auto& [pin, ready] : tools) {
        if (ready) {
            continue;
        }
        const auto source = staging.path / pin.name;
        const auto destination = toolsDirectory / pin.name;
        if (!MoveFileExW(source.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            const DWORD code = GetLastError();
            report("Could not install " + pin.name + " (Windows error " + std::to_string(code) +
                   "). Close programs using the file and check write access to the tools folder.");
            return false;
        }
    }
    for (const auto& tool : tools) {
        const auto check = monosect::core::verifyToolFile(toolsDirectory / tool.pin.name, tool.pin);
        report(check.message);
        if (!check.ok()) {
            return false;
        }
    }
    report("FFmpeg ready: " + archivePin.version);
    return true;
}

} // namespace vsm
