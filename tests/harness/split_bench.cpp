// Windows-only process-tree meter for a duration split, including FFmpeg,
// FFprobe and their children. Run each sample in an empty output directory.
// g++ -std=c++23 -O2 -municode tests/harness/split_bench.cpp -o build/split_bench.exe
#define NOMINMAX
#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>

namespace fs = std::filesystem;

namespace {
struct Handle {
    HANDLE value;
    explicit Handle(HANDLE h) : value(h) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (value) { CloseHandle(value); } }
};

std::wstring quote(const fs::path& path) {
    return L"\"" + path.native() + L"\"";
}
} // namespace

int wmain(int argc, wchar_t** argv) try {
    if (argc != 6) {
        std::fprintf(stderr, "split_bench CLI input duration_seconds empty_directory tools_directory\n");
        return 1;
    }
    const auto cli = fs::canonical(argv[1]);
    const auto source = fs::canonical(argv[2]);
    const std::wstring seconds(argv[3]);
    const auto out = fs::canonical(argv[4]);
    const auto tools = fs::canonical(argv[5]);
    if (seconds.empty() || seconds.find_first_not_of(L"0123456789") != std::wstring::npos ||
        !fs::is_directory(out) || !fs::is_empty(out) || !fs::is_regular_file(source) ||
        !fs::is_regular_file(tools / "ffmpeg.exe") || !fs::is_regular_file(tools / "ffprobe.exe")) {
        std::fprintf(stderr, "Use whole seconds, an empty directory and valid media and tool paths.\n");
        return 1;
    }
    std::wstring command = quote(cli) + L" split " + quote(source) + L" --duration " + seconds +
        L" --out " + quote(out) + L" --quiet --db " + quote(out / "history.jsonl") +
        L" --ffmpeg " + quote(tools / "ffmpeg.exe") + L" --ffprobe " + quote(tools / "ffprobe.exe");
    Handle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION memory{};
    memory.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job.value || !SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &memory, sizeof(memory))) {
        return 2;
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(cli.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                        nullptr, nullptr, &startup, &child)) { return 3; }
    Handle process(child.hProcess);
    Handle thread(child.hThread);
    if (!AssignProcessToJobObject(job.value, process.value)) {
        TerminateProcess(process.value, 4);
        return 4;
    }
    const auto start = GetTickCount64();
    if (ResumeThread(thread.value) == static_cast<DWORD>(-1) ||
        WaitForSingleObject(process.value, 120000) != WAIT_OBJECT_0) { return 5; }
    DWORD status = 0;
    if (!GetExitCodeProcess(process.value, &status) || status) {
        std::fprintf(stderr, "CLI exited with %lu\n", status);
        return 6;
    }
    const auto elapsed = GetTickCount64() - start;
    JOBOBJECT_BASIC_AND_IO_ACCOUNTING_INFORMATION stats{};
    if (!QueryInformationJobObject(job.value, JobObjectBasicAndIoAccountingInformation, &stats, sizeof(stats), nullptr) ||
        !QueryInformationJobObject(job.value, JobObjectExtendedLimitInformation, &memory, sizeof(memory), nullptr)) {
        return 7;
    }
    const auto& cpu = stats.BasicInfo;
    std::printf("{\"processes\":%lu,\"wall_ms\":%llu,\"cpu_ms\":%.2f,\"read\":%llu,\"write\":%llu,\"commit\":%llu}\n",
                cpu.TotalProcesses, elapsed, (cpu.TotalKernelTime.QuadPart + cpu.TotalUserTime.QuadPart) / 1.e4,
                stats.IoInfo.ReadTransferCount, stats.IoInfo.WriteTransferCount,
                static_cast<unsigned long long>(memory.PeakJobMemoryUsed));
    return 0;
} catch (const fs::filesystem_error& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 8;
}
