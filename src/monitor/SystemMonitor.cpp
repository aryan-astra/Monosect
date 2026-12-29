#include "monitor/SystemMonitor.hpp"

#include <cmath>
#include <cwchar>
#include <iterator>
#include <string_view>

#if defined(_WIN32)
#include <unordered_map>
#include <windows.h>
// IDXGIFactory1 / IDXGIAdapter1 / DXGI_ADAPTER_DESC1.  DXGI is how Windows itself
// names every display adapter from every vendor, which is what replaced the
// NVML-only enumeration.
#include <dxgi.h>
#include <pdh.h>
#include <pdhmsg.h>
#else
#include <fstream>
#include <sstream>
#include <sys/resource.h>
#include <thread>
#endif

namespace monosect::core {
namespace {

/// One number, rounded where rounding is honest and left alone where it is not.
double ratio(double numerator, double denominator) {
    return denominator > 0.0 ? numerator / denominator : 0.0;
}

#if defined(_WIN32)
bool validCounter(const PDH_FMT_COUNTERVALUE& value) {
    // Both statuses describe measurements. On errors the union is undefined.
    return (value.CStatus == PDH_CSTATUS_VALID_DATA || value.CStatus == PDH_CSTATUS_NEW_DATA) &&
           std::isfinite(value.doubleValue) && value.doubleValue >= 0.0;
}
#endif

} // namespace

const char* metricSourceName(MetricSource source) noexcept {
    switch (source) {
        case MetricSource::OperatingSystemApi: return "operating system counters";
        case MetricSource::WindowsPerformanceCounters: return "Windows performance counters";
        case MetricSource::MonoSectItself: return "measured by MonoSect";
        case MetricSource::Unavailable: return "not available on this machine";
    }
    return "unknown";
}

SystemMonitor::SystemMonitor() {
#if defined(_WIN32)
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    logicalCores_ = static_cast<int>(info.dwNumberOfProcessors);
    if (logicalCores_ < 1) {
        logicalCores_ = 1;
    }
    // Physical cores: count the processor cores the OS reports.  On hybrid CPUs
    // (Intel 12th gen and later) the efficiency class distinguishes P and E
    // cores; both are counted here, and ResourcePolicy decides how to use them.
    physicalCores_ = 0;
    DWORD length = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
    if (length > 0) {
        std::vector<unsigned char> buffer(length);
        if (GetLogicalProcessorInformationEx(RelationProcessorCore,
                                             reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                                                 buffer.data()),
                                             &length)) {
            std::size_t offset = 0;
            while (offset < length) {
                const auto* entry = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                    buffer.data() + offset);
                ++physicalCores_;
                // Defensive only: the OS contract guarantees Size >= sizeof(...), but a zero
    // would make this loop spin forever on a kernel that returned a record it had
    // also said had no size.
    if (entry->Size == 0) {
        break;
    }
    offset += entry->Size;
            }
        }
    }
    if (physicalCores_ < 1) {
        physicalCores_ = logicalCores_;
    }
#else
    unsigned int cores = std::thread::hardware_concurrency();
    logicalCores_ = cores == 0 ? 1 : static_cast<int>(cores);
    physicalCores_ = logicalCores_;
#endif
    availabilityNote_ = "CPU and memory are system-wide readings from the operating system. "
                        "Media written is the job's average output rate.";
#if defined(_WIN32)
    availabilityNote_.append(" Windows performance counters measure disk activity across all drives.");
#endif
}

SystemMonitor::~SystemMonitor() {
    shutdownGpuTelemetry();
#if defined(_WIN32)
    if (diskQuery_ != nullptr) {
        PdhCloseQuery(reinterpret_cast<PDH_HQUERY>(diskQuery_));
    }
#endif
    diskQuery_ = nullptr;
}

MeasuredValue SystemMonitor::cpuPercent() {
#if defined(_WIN32)
    FILETIME idle{};
    FILETIME kernel{};
    FILETIME user{};
    if (!GetSystemTimes(&idle, &kernel, &user)) {
        return MeasuredValue::unknown(std::string("GetSystemTimes failed (error ") +
                                      std::to_string(GetLastError()) + ")");
    }
    const auto toUint64 = [](const FILETIME& time) {
        ULARGE_INTEGER value{};
        value.LowPart = time.dwLowDateTime;
        value.HighPart = time.dwHighDateTime;
        return static_cast<std::uint64_t>(value.QuadPart);
    };
    const std::uint64_t idleTicks = toUint64(idle);
    // Kernel time includes idle time; busy is kernel + user - idle.
    const std::uint64_t busyTicks = toUint64(kernel) + toUint64(user) - idleTicks;
    if (!cpuBaseline_) {
        previousIdle_ = idleTicks;
        previousBusy_ = busyTicks;
        cpuBaseline_ = true;
        return MeasuredValue::unknown("the first sample establishes the baseline");
    }
    const std::uint64_t idleDelta = idleTicks >= previousIdle_ ? idleTicks - previousIdle_ : 0;
    const std::uint64_t busyDelta = busyTicks >= previousBusy_ ? busyTicks - previousBusy_ : 0;
    previousIdle_ = idleTicks;
    previousBusy_ = busyTicks;
    if (idleDelta + busyDelta == 0) {
        return MeasuredValue::unknown("no CPU time elapsed between the two samples");
    }
    return MeasuredValue::of(100.0 * ratio(static_cast<double>(busyDelta),
                                           static_cast<double>(idleDelta + busyDelta)));
#elif defined(__linux__)
    std::ifstream stat("/proc/stat");
    std::string line;
    if (!std::getline(stat, line)) {
        return MeasuredValue::unknown(" /proc/stat could not be read");
    }
    std::istringstream stream(line);
    std::string label;
    std::uint64_t user = 0;
    std::uint64_t nice = 0;
    std::uint64_t system = 0;
    std::uint64_t idle = 0;
    std::uint64_t iowait = 0;
    std::uint64_t irq = 0;
    std::uint64_t softirq = 0;
    if (!(stream >> label >> user >> nice >> system >> idle >> iowait >> irq >> softirq) || label != "cpu") {
        return MeasuredValue::unknown("/proc/stat did not report CPU times");
    }
    const std::uint64_t idleTicks = idle + iowait;
    const std::uint64_t busyTicks = user + nice + system + irq + softirq;
    if (!cpuBaseline_) {
        previousIdle_ = idleTicks;
        previousBusy_ = busyTicks;
        cpuBaseline_ = true;
        return MeasuredValue::unknown("the first sample establishes the baseline");
    }
    const std::uint64_t idleDelta = idleTicks >= previousIdle_ ? idleTicks - previousIdle_ : 0;
    const std::uint64_t busyDelta = busyTicks >= previousBusy_ ? busyTicks - previousBusy_ : 0;
    previousIdle_ = idleTicks;
    previousBusy_ = busyTicks;
    if (idleDelta + busyDelta == 0) {
        return MeasuredValue::unknown("no CPU time elapsed between the two samples");
    }
    return MeasuredValue::of(100.0 * ratio(static_cast<double>(busyDelta),
                                           static_cast<double>(idleDelta + busyDelta)));
#else
    return MeasuredValue::unknown("CPU counters are not implemented on this platform");
#endif
}

MeasuredValue SystemMonitor::memoryPercent() {
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status)) {
        return MeasuredValue::unknown(std::string("GlobalMemoryStatusEx failed (error ") +
                                      std::to_string(GetLastError()) + ")");
    }
    return MeasuredValue::of(static_cast<double>(status.dwMemoryLoad));
#elif defined(__linux__)
    std::ifstream info("/proc/meminfo");
    std::string line;
    double total = 0.0;
    double available = -1.0;
    while (std::getline(info, line)) {
        if (!line.starts_with("MemTotal:") && !line.starts_with("MemAvailable:")) {
            continue;
        }
        std::istringstream stream(line);
        std::string key;
        double value = 0.0;
        if (stream >> key >> value) {
            (key == "MemTotal:" ? total : available) = value;
        }
        if (total > 0.0 && available >= 0.0) {
            break;
        }
    }
    if (total <= 0.0) {
        return MeasuredValue::unknown("/proc/meminfo did not report MemTotal");
    }
    if (available < 0.0 || available > total) {
        return MeasuredValue::unknown("/proc/meminfo did not report a valid MemAvailable");
    }
    return MeasuredValue::of(100.0 * ratio(total - available, total));
#else
    return MeasuredValue::unknown("memory counters are not implemented on this platform");
#endif
}

void SystemMonitor::discoverGpuAdapters() const {
    if (gpuAdaptersTried_) {
        return;
    }
    gpuAdaptersTried_ = true;

#if defined(_WIN32)
    // DXGI, not a vendor SDK.  The old code asked NVML for a device, which is a
    // reasonable thing to do on an NVIDIA machine and reports nothing whatsoever on
    // every other vendor - so a laptop with an Intel integrated GPU was shown as
    // having no GPU at all.  DXGI is the interface Windows itself uses and names
    // every adapter from every vendor.
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || factory == nullptr) {
        gpuAdapterSummary_ = "DXGI is unavailable, so no adapter could be named";
        return;
    }

    for (UINT index = 0;; ++index) {
        IDXGIAdapter1* adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(index, &adapter)) || adapter == nullptr) {
            break;
        }
        DXGI_ADAPTER_DESC1 description{};
        const HRESULT described = adapter->GetDesc1(&description);
        adapter->Release();
        if (FAILED(described)) {
            continue;
        }
        // The software fallback adapter and the Microsoft Basic Display Adapter are
        // what DXGI reports for "no real GPU"; listing them would put a fake card in
        // front of the user and is exactly the kind of invented answer this file
        // exists to avoid.
        if ((description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
            description.VendorId == 0x1414 /* Microsoft */) {
            continue;
        }

        if (!gpuAdapterSummary_.empty()) {
            gpuAdapterSummary_.append(", ");
        }
        // DXGI's fixed-size field may fill all 128 UTF-16 units.
        const std::wstring_view name(description.Description, std::size(description.Description));
        const auto length = name.substr(0, name.find(L'\0')).size();
        char utf8[4 * std::size(description.Description)];
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, name.data(), static_cast<int>(length), utf8,
                                               static_cast<int>(sizeof(utf8)), nullptr, nullptr);
        if (bytes > 0) {
            gpuAdapterSummary_.append(utf8, static_cast<std::size_t>(bytes));
        } else {
            gpuAdapterSummary_.append("unnamed adapter");
        }
        wchar_t token[64]{};
        std::swprintf(token, std::size(token), L"luid_0x%08x_0x%08x",
                      static_cast<unsigned>(description.AdapterLuid.HighPart),
                      static_cast<unsigned>(description.AdapterLuid.LowPart));
        gpuLuidTokens_.emplace_back(token);
    }
    factory->Release();

    if (gpuLuidTokens_.empty()) {
        gpuAdapterSummary_ = "Windows reports no display adapter through DXGI";
    }
#else
    gpuAdapterSummary_ = "display adapter enumeration is only implemented on Windows";
#endif
}

std::string SystemMonitor::gpuDescription() const {
    discoverGpuAdapters();
    return gpuAdapterSummary_;
}

void SystemMonitor::initGpuTelemetry() {
    discoverGpuAdapters();
    if (gpuTried_) {
        return;
    }
    gpuTried_ = true;
#if defined(_WIN32)
    if (gpuLuidTokens_.empty()) {
        // Already explained by discoverGpuAdapters; gpuAdapterSummary_ says why.
        return;
    }
    // "\GPU Engine(*)\Utilization Percentage" is published by Windows for every
    // vendor and is what Task Manager itself reads; it is derived from the same
    // vendor interfaces the vendor SDKs wrap.  That makes it the right source here,
    // where the vendor SDK for one particular vendor was never going to be.
    //
    // PdhAddEnglishCounterW, not PdhAddCounterW: the literal English path does not
    // exist on a localised Windows, and the disk counters further down this file
    // already make this point.
    PDH_HQUERY query = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS || query == nullptr) {
        availabilityNote_.append(" Windows GPU Engine counters are unavailable.");
        return;
    }
    gpuQuery_ = query;

    // One *wildcard* counter, added once.  It re-expands on every collect, so engine
    // instances that appear and disappear as processes come and go are picked up
    // without any add/remove churn - which also means the handle set cannot drift out
    // of step with reality, the way a hand-maintained list would.
    PDH_HCOUNTER counter = nullptr;
    if (PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0,
                              &counter) != ERROR_SUCCESS ||
        counter == nullptr) {
        PdhCloseQuery(query);
        gpuQuery_ = nullptr;
        availabilityNote_.append(" The Windows GPU Engine counter could not be opened.");
        return;
    }
    gpuCounter_ = counter;
    availabilityNote_.append(" GPU names come from DXGI. GPU usage is the busiest engine "
                             "across all processes, measured by Windows performance counters.");
#else
    availabilityNote_.append(" GPU telemetry is only implemented on Windows.");
#endif
}

void SystemMonitor::shutdownGpuTelemetry() {
#if defined(_WIN32)
    if (gpuQuery_ != nullptr) {
        // Closing the query closes its counters; gpuCounter_ must not be removed
        // separately or it would be released twice.
        PdhCloseQuery(reinterpret_cast<PDH_HQUERY>(gpuQuery_));
    }
#endif
    gpuCounter_ = nullptr;
    gpuQuery_ = nullptr;
    gpuTried_ = true;
    // The adapter list is deliberately kept: the adapters in a machine are a
    // permanent fact, and a shutdown must not make the next sample re-enumerate them.
}

MeasuredValue SystemMonitor::gpuPercent() {
    initGpuTelemetry();
    if (gpuLuidTokens_.empty()) {
        return MeasuredValue::unknown(gpuAdapterSummary_);
    }
#if defined(_WIN32)
    if (gpuQuery_ == nullptr || gpuCounter_ == nullptr) {
        return MeasuredValue::unknown("Windows reports " + gpuDescription() +
                                      ", but exposes no GPU Engine counter for it");
    }
    auto* query = reinterpret_cast<PDH_HQUERY>(gpuQuery_);
    auto* counter = reinterpret_cast<PDH_HCOUNTER>(gpuCounter_);
    if (PdhCollectQueryData(query) != ERROR_SUCCESS) {
        return MeasuredValue::unknown("the GPU Engine counters could not be sampled");
    }

    // PDH returns an array followed by its instance names. Keep that byte buffer
    // between samples. Only a zero-length request gives a reliable required size.
    DWORD itemCount = 0;
    auto readItems = [&]() {
        DWORD bytes = gpuBufferBytes_;
        return PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &bytes, &itemCount,
                                             reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(gpuBuffer_.get()));
    };
    PDH_STATUS read = gpuBuffer_ ? readItems() : static_cast<PDH_STATUS>(PDH_MORE_DATA);
    if (read == static_cast<PDH_STATUS>(PDH_MORE_DATA)) {
        DWORD required = 0;
        constexpr DWORD maxBytes = 8 * 1024 * 1024;
        if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &required, &itemCount, nullptr) !=
                static_cast<PDH_STATUS>(PDH_MORE_DATA) || required == 0 || required > maxBytes) {
            return MeasuredValue::unknown("the GPU Engine counters could not be buffered");
        }
        // Leave room for new processes. A second overflow waits for the next sample.
        DWORD bytes = required + required / 4;
        if (bytes > maxBytes) {
            bytes = maxBytes;
        }
        gpuBuffer_ = std::make_unique_for_overwrite<std::byte[]>(bytes);
        gpuBufferBytes_ = bytes;
        read = readItems();
    }
    if (read != ERROR_SUCCESS || itemCount > gpuBufferBytes_ / sizeof(PDH_FMT_COUNTERVALUE_ITEM_W)) {
        return MeasuredValue::unknown("the GPU Engine counters have no value yet");
    }

    // Instances are per process. Strip pid_* and group by adapter, physical
    // device and engine. Parallel engines can overlap, so report the busiest.
    const auto* items = reinterpret_cast<const PDH_FMT_COUNTERVALUE_ITEM_W*>(gpuBuffer_.get());
    std::unordered_map<std::wstring_view, double> usage;
    double busiest = -1.0;
    for (DWORD index = 0; index < itemCount; ++index) {
        const PDH_FMT_COUNTERVALUE_ITEM_W& item = items[index];
        if (!item.szName || !validCounter(item.FmtValue) ||
            (busiest >= 0.0 && item.FmtValue.doubleValue == 0.0)) {
            continue;
        }
        const std::wstring_view instance(item.szName);
        const auto start = instance.find(L"luid_");
        if (start == std::wstring_view::npos) {
            continue;
        }
        const auto key = instance.substr(start);
        for (const auto& token : gpuLuidTokens_) {
            if (key.size() < token.size() || _wcsnicmp(key.data(), token.c_str(), token.size()) != 0) {
                continue;
            }
            if (busiest < 0.0) {
                busiest = 0.0;
            }
            if (item.FmtValue.doubleValue > 0.0) {
                const auto engine = key.substr(0, key.find(L"_engtype_"));
                const double total = (usage[engine] += item.FmtValue.doubleValue);
                if (total > busiest) {
                    busiest = total;
                }
            }
            break;
        }
    }
    if (busiest < 0.0) {
        return MeasuredValue::unknown("no valid GPU Engine sample is available for " + gpuAdapterSummary_);
    }
    if (busiest > 100.0) {
        busiest = 100.0;
    }
    return MeasuredValue::of(busiest);
#else
    return MeasuredValue::unknown("GPU utilization is only implemented on Windows");
#endif
}

void SystemMonitor::initDiskCounters() {
#if defined(_WIN32)
    if (diskQuery_ != nullptr || diskTried_) {
        return;
    }
    diskTried_ = true;
    PDH_HQUERY query = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) {
        return;
    }
    if (PdhAddEnglishCounterW(query, L"\\PhysicalDisk(_Total)\\Disk Read Bytes/sec", 0, &diskReadCounter_) !=
            ERROR_SUCCESS ||
        PdhAddEnglishCounterW(query, L"\\PhysicalDisk(_Total)\\Disk Write Bytes/sec", 0, &diskWriteCounter_) !=
            ERROR_SUCCESS) {
        PdhCloseQuery(query);
        return;
    }
    diskQuery_ = query;
#endif
}

MeasuredValue SystemMonitor::diskBytesPerSecond(bool read) {
#if defined(_WIN32)
    if (diskQuery_ == nullptr) {
        return MeasuredValue::unknown("the disk throughput counters are not present on this system");
    }
    // PdhGetFormattedCounterValue can return ERROR_SUCCESS while the value it filled in
    // carries CStatus PDH_CSTATUS_INVALID_DATA, which is exactly what the first sample
    // after a query is opened produces.  doubleValue is undefined then, so it is not
    // read - and a zero is never shown in its place, which would read as "idle disk".
    PDH_FMT_COUNTERVALUE value{};
    if (PdhGetFormattedCounterValue(read ? diskReadCounter_ : diskWriteCounter_, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100,
                                    nullptr, &value) != ERROR_SUCCESS || !validCounter(value)) {
        return MeasuredValue::unknown("the disk counter value is not available yet");
    }
    return MeasuredValue::of(value.doubleValue);
#else
    (void)read;
    return MeasuredValue::unknown("system-wide disk counters are not implemented on this platform");
#endif
}
ResourceSample SystemMonitor::sample(std::int64_t mediaBytesWritten, double elapsedSeconds,
                                    double cpuSecondsUsedByJob) {
    (void)cpuSecondsUsedByJob;
    ResourceSample sample;
    sample.cpuPercent = cpuPercent();
    sample.memoryPercent = memoryPercent();
    sample.gpuPercent = gpuPercent();
    // Both rates must use the same collection. A failed collection would
    // otherwise leave the previous sample readable.
    bool diskCollectionFailed = false;
#if defined(_WIN32)
    initDiskCounters();
    diskCollectionFailed = diskQuery_ != nullptr && PdhCollectQueryData(diskQuery_) != ERROR_SUCCESS;
#endif
    if (diskCollectionFailed) {
        sample.diskReadBytesPerSecond = MeasuredValue::unknown("the disk counters could not be sampled");
        sample.diskWriteBytesPerSecond = sample.diskReadBytesPerSecond;
    } else {
        sample.diskReadBytesPerSecond = diskBytesPerSecond(true);
        sample.diskWriteBytesPerSecond = diskBytesPerSecond(false);
    }
    if (std::isfinite(elapsedSeconds) && elapsedSeconds > 0.5 && mediaBytesWritten >= 0) {
        // MonoSect's own number: bytes of published media per second.  It counts
        // only verified output, which is what makes it useful next to the disk
        // counters (the rest of the disk traffic is the source being read).
        sample.mediaThroughputBytesPerSecond =
            MeasuredValue::of(static_cast<double>(mediaBytesWritten) / elapsedSeconds);
    } else {
        sample.mediaThroughputBytesPerSecond =
            MeasuredValue::unknown("no media has been published yet in this sample window");
    }
    sample.sourceDescription = availabilityNote_;
    return sample;
}

} // namespace monosect::core
