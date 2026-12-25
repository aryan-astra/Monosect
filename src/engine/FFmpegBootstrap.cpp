#include "engine/FFmpegBootstrap.hpp"

#include "core/DependencyPin.hpp"
#include "engine/JobStore.hpp"

#include <windows.h>
#include <winhttp.h>

#include <array>
#include <chrono>
#include <fstream>
#include <string>
#include <vector>

// winhttp.lib is linked via CMakeLists.txt

namespace vsm {

namespace {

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

// Download a URL to a local file using WinHTTP. Follows one redirect level.
bool downloadFile(const std::wstring& host, const std::wstring& path,
                  const std::filesystem::path& outputPath,
                  const std::function<void(const std::string&)>& onStatus, std::stop_token stop) {
    HINTERNET hSession = WinHttpOpen(L"Monosect/1.0",
                                     WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    WinHttpSetTimeouts(hSession, 5000, 10000, 10000, 5000);

    auto cleanup = [&](HINTERNET h) { if (h) WinHttpCloseHandle(h); };

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(),
                                        INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) { cleanup(hSession); return false; }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", path.c_str(),
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
    if (!hRequest) { cleanup(hConnect); cleanup(hSession); return false; }

    if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(hRequest, nullptr)) {
        cleanup(hRequest); cleanup(hConnect); cleanup(hSession);
        return false;
    }

    // Check for redirect (302/301)
    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(hRequest,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);

    if (statusCode >= 300 && statusCode < 400) {
        // Get redirect location
        DWORD locSize = 0;
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                            WINHTTP_NO_OUTPUT_BUFFER, &locSize, WINHTTP_NO_HEADER_INDEX);
        if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && locSize > 0) {
            std::wstring location(locSize / sizeof(wchar_t), L'\0');
            WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                location.data(), &locSize, WINHTTP_NO_HEADER_INDEX);
            location.resize(locSize / sizeof(wchar_t));

            cleanup(hRequest); cleanup(hConnect);

            // Parse the redirect URL
            URL_COMPONENTS urlComp{};
            urlComp.dwStructSize = sizeof(urlComp);
            wchar_t hostBuf[256]{};
            wchar_t pathBuf[2048]{};
            urlComp.lpszHostName = hostBuf;
            urlComp.dwHostNameLength = 256;
            urlComp.lpszUrlPath = pathBuf;
            urlComp.dwUrlPathLength = 2048;

            if (!WinHttpCrackUrl(location.c_str(), 0, 0, &urlComp)) {
                cleanup(hSession);
                return false;
            }

            hConnect = WinHttpConnect(hSession, hostBuf, urlComp.nPort, 0);
            if (!hConnect) { cleanup(hSession); return false; }

            // Combine path + extra info
            std::wstring fullPath = pathBuf;
            if (urlComp.lpszExtraInfo && urlComp.dwExtraInfoLength > 0) {
                fullPath += urlComp.lpszExtraInfo;
            }

            hRequest = WinHttpOpenRequest(hConnect, L"GET", fullPath.c_str(),
                                          nullptr, WINHTTP_NO_REFERER,
                                          WINHTTP_DEFAULT_ACCEPT_TYPES,
                                          WINHTTP_FLAG_SECURE);
            if (!hRequest) { cleanup(hConnect); cleanup(hSession); return false; }

            if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                    WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                !WinHttpReceiveResponse(hRequest, nullptr)) {
                cleanup(hRequest); cleanup(hConnect); cleanup(hSession);
                return false;
            }

            statusCode = 0;
            statusSize = sizeof(statusCode);
            WinHttpQueryHeaders(hRequest,
                                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize,
                                WINHTTP_NO_HEADER_INDEX);
        }
    }

    if (statusCode != 200) {
        cleanup(hRequest); cleanup(hConnect); cleanup(hSession);
        return false;
    }

    // Stream body to file
    std::ofstream out(outputPath, std::ios::binary);
    if (!out.is_open()) {
        cleanup(hRequest); cleanup(hConnect); cleanup(hSession);
        return false;
    }

    DWORD totalRead = 0;
    DWORD available = 0;
    std::vector<char> buffer(65536);
    while (!stop.stop_requested() && WinHttpQueryDataAvailable(hRequest, &available) && available > 0) {
        DWORD toRead = std::min(available, static_cast<DWORD>(buffer.size()));
        DWORD read = 0;
        if (WinHttpReadData(hRequest, buffer.data(), toRead, &read) && read > 0) {
            out.write(buffer.data(), read);
            totalRead += read;
            if (onStatus && (totalRead % (1024 * 1024) < read)) {
                onStatus("Downloading FFmpeg... " + std::to_string(totalRead / (1024 * 1024)) + " MB");
            }
        } else {
            break;
        }
    }

    out.close();
    cleanup(hRequest); cleanup(hConnect); cleanup(hSession);
    return !stop.stop_requested() && totalRead > 0 && out.good();
}

// Only clean a directory we just created. A concurrent launch has its own
// archive and staging area, and a failed install never deletes existing tools.
struct StagingDirectory {
    std::filesystem::path path;

    ~StagingDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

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
    bool needsDownload = false;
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
        needsDownload |= !tool.ready;
    }
    if (stop.stop_requested()) {
        return false;
    }
    if (!needsDownload) {
        report("FFmpeg and FFprobe are ready.");
        return true;
    }

    const auto archivePin = monosect::core::pinnedArchive();
    std::wstring host;
    std::wstring path;
    if (!splitPinnedUrl(archivePin.url, host, path)) {
        report("The FFmpeg download address in this build is invalid.");
        return false;
    }

    const auto stagingPath = toolsDirectory / (".ffmpeg-" + monosect::core::makeJobId());
    if (!std::filesystem::create_directory(stagingPath, error)) {
        report("Cannot prepare the FFmpeg download. Check write access to the tools folder (error " +
               std::to_string(error.value()) + ").");
        return false;
    }
    const StagingDirectory staging{stagingPath};
    const auto zipPath = staging.path / "ffmpeg.zip";
    report("Downloading the pinned FFmpeg build: " + archivePin.version);
    if (stop.stop_requested()) {
        return false;
    }
    if (!downloadFile(host, path, zipPath, onStatus, stop)) {
        report(stop.stop_requested() ? "FFmpeg download cancelled." : "The FFmpeg download failed.");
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

    // Check the entire pair before modifying either destination.
    for (const auto& tool : tools) {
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
