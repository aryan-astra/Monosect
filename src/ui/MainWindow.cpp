// MonoSect — the application window (Windows only; see MainWindow.hpp).
#include "ui/MainWindow.hpp"

#include "core/Bytes.hpp"
#include "core/OutputNaming.hpp"
#include "core/DependencyPin.hpp"
#include "core/Utf8Path.hpp"
#include "engine/FFmpegBootstrap.hpp"
#include "engine/ProcessRunners.hpp"
#include "engine/WatchFolder.hpp"
#include "ui/Appearance.hpp"
#include "ui/Branding.hpp"
#include "ui/Interaction.hpp"
#include "ui/UiController.hpp"
#include "ui/Workspace.hpp"
#ifdef MONOSECT_VELOPACK
#include "updates/UpdateSession.hpp"
#endif

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"

#include <GLFW/glfw3.h>

#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <objbase.h>
#include <shlobj.h>

// glfwGetWin32Window is the only way to get the real HWND, which the shell folder
// dialogs need as their owner: GLFW focuses with SetForegroundWindow, so
// GetActiveWindow() returns NULL and the dialog has no owner.  Declared after
// windows.h deliberately - glfw3native.h would include it itself, and having the GL
// headers see windows.h first is the arrangement that avoids the classic
// wingdi/GL header clash.
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

#include <algorithm>
#include <exception>
#include <functional>
#include <initializer_list>
#include <utility>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace monosect::ui {

using namespace monosect::core;

namespace {

#ifndef MONOSECT_VERSION_STR
#define MONOSECT_VERSION_STR "dev"
#endif

/// A line the toolchain thread uses to report its own failure; drained by the UI
/// thread, so no string crosses the thread boundary outside the queue's mutex.
constexpr const char* kBootstrapFailureMark = "!error!";


ImVec4 toneColor(StatusTone tone) {
    switch (tone) {
        case StatusTone::Good: return ImVec4(0.45f, 0.80f, 0.50f, 1.0f);
        case StatusTone::Warning: return ImVec4(0.90f, 0.75f, 0.35f, 1.0f);
        case StatusTone::Bad: return ImVec4(0.90f, 0.45f, 0.45f, 1.0f);
        case StatusTone::Working: return ImVec4(0.55f, 0.72f, 0.90f, 1.0f);
        case StatusTone::Neutral: break;
    }
    return ImVec4(0.85f, 0.85f, 0.85f, 1.0f);
}

void helpMarker(const HelpTopic* topic, const std::function<void(HelpTopicId)>& open) {
    if (topic == nullptr) {
        return;
    }
    ImGui::SameLine();
    ImGui::PushID(static_cast<int>(topic->id));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ImGui::GetFontSize());
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));
    const float diameter = ImGui::GetFontSize() * 1.13f;
    const bool clicked = ImGui::Button("?", {diameter, diameter});
    ImGui::PopStyleVar(2);
    ImGui::PopID();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.0f);
        ImGui::TextUnformatted(topic->title.c_str());
        ImGui::Separator();
        ImGui::TextUnformatted(topic->oneLine.c_str());
        ImGui::TextDisabled("Click to open the full topic.");
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    if (clicked && open) {
        open(topic->id);
    }
}

void clearDialogInput() {
    // Native modal loops can consume releases before GLFW/ImGui sees them.
    ImGui::GetIO().ClearEventsQueue();
    ImGui::GetIO().ClearInputKeys();
    ImGui::GetIO().ClearInputMouse();
}

std::string genericFilePathDialog(const wchar_t* title, bool save, const wchar_t* filter, HWND owner) {
    std::vector<wchar_t> buffer(32768, L'\0');
    OPENFILENAMEW info{};
    info.lStructSize = sizeof(info);
    info.hwndOwner = owner;
    info.lpstrFile = buffer.data();
    info.nMaxFile = static_cast<DWORD>(buffer.size());
    info.lpstrTitle = title;
    info.lpstrFilter = filter;
    info.Flags = save ? (OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST)
                      : (OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER);
    info.Flags |= OFN_NOCHANGEDIR;
    const BOOL ok = save ? GetSaveFileNameW(&info) : GetOpenFileNameW(&info);
    clearDialogInput();
    if (!ok) {
        return {};
    }
    const int wideLength = static_cast<int>(std::wcslen(buffer.data()));
    if (wideLength <= 0) {
        return {};
    }
    const int utf8Length = WideCharToMultiByte(CP_UTF8, 0, buffer.data(), wideLength, nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<std::size_t>(utf8Length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, buffer.data(), wideLength, result.data(), utf8Length, nullptr, nullptr);
    return result;
}

std::string chooseFolderDialog(const wchar_t* title, HWND owner) {
    // SHBrowseForFolderW is a COM call and returns S_OK-less failure on a thread that
    // never called CoInitializeEx - which is not an error the caller can distinguish
    // from the user cancelling.  The folder pickers therefore did nothing at all, and
    // silently, on a process that initialised COM nowhere.  COM is initialised once on
    // the window thread in MainWindow::initialize() and released in its destructor;
    // this only re-checks, because a dialog invoked before initialization would
    // otherwise fail in exactly the same invisible way.
    HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool mustUninitialize = SUCCEEDED(com);

    BROWSEINFOW info{};
    // GetActiveWindow() is nearly always NULL for a GLFW window - GLFW focuses with
    // SetForegroundWindow, which does not make a window "active" in that sense - so
    // the dialog had no owner and could open behind the application.  The real HWND
    // is passed in instead.
    info.hwndOwner = owner != nullptr ? owner : GetActiveWindow();
    info.lpszTitle = title;
    info.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE items = SHBrowseForFolderW(&info);
    clearDialogInput();

    std::string result;
    if (items != nullptr) {
        // MAX_PATH is what SHGetPathFromIDListW documents; the deep-path limit is
        // handled by asking the shell for the path instead.
        std::vector<wchar_t> path(32768, L'\0');
        if (SHGetPathFromIDListW(items, path.data()) == TRUE) {
            result = utf8FromWide(path.data());
        }
        CoTaskMemFree(items);
    }
    if (mustUninitialize) {
        CoUninitialize();
    }
    return result;
}

std::vector<std::string> openFileDialogMulti(const wchar_t* title, HWND owner) {
    std::vector<std::string> paths;
    std::vector<wchar_t> buffer(65536, L'\0');
    OPENFILENAMEW info{};
    info.lStructSize = sizeof(info);
    info.hwndOwner = owner;
    info.lpstrFile = buffer.data();
    info.nMaxFile = static_cast<DWORD>(buffer.size());
    info.lpstrTitle = title;
    info.lpstrFilter = L"Media files\0*.mkv;*.mp4;*.mov;*.m4v;*.ts;*.m2ts;*.webm;*.avi;*.flv;*.wmv;*.mpg;*.mpeg;*.m4a;*.mp3;*.opus;*.ogg;*.wav;*.flac;*.aac\0"
                       L"All files\0*.*\0";
    info.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_NOCHANGEDIR;
    const BOOL ok = GetOpenFileNameW(&info);
    clearDialogInput();
    if (!ok) {
        return paths;
    }
    const std::wstring first(buffer.data());
    const wchar_t* cursor = buffer.data() + first.size() + 1;
    if (!*cursor) { return {utf8FromWide(first)}; }
    while (*cursor) {
        const std::wstring name(cursor);
        paths.push_back(utf8FromWide(first + L"\\" + name));
        cursor += name.size() + 1;
    }
    return paths;
}

} // namespace

/// The window itself.  Declared here rather than in the header because the rest of
/// the application only needs `runApplicationWindow`.
class MainWindow {
public:
    explicit MainWindow(std::string version) : version_(std::move(version)) {}

    ~MainWindow() {
        // Every worker this object owns has to be stopped and joined *before* the
        // members that hold them are destroyed.  A std::thread that is still joinable
        // when its object is destroyed calls std::terminate, so a window closed during
        // a merge - or while the hardware probe is still running - used to take the
        // process down on the way out rather than closing.
        if (bootstrapThread_.joinable()) {
            bootstrapThread_.request_stop();
            bootstrapThread_.join();
        }
        if (controller_) {
            controller_->requestMergeCancel();
            controller_->waitForMerge();
            controller_->requestCancel();
            controller_->waitForJob();
        }
        // Stopping the watch is what stops the watcher's thread from pushing into
        // watchedFiles_, which is a member that would already be destroyed by then.
        if (watchSource_) {
            watchSource_->stopWatch();
        }
        // The probe outlives this body unless it is reaped here: its worker captures
        // `this` and touches the mutex and result, and its thread object is a member.
        controller_.reset();
        hardware_.reset();
        engine_.reset();
        prober_.reset();
        vsm::releaseTexture(logoTexture_);
        if (imguiReady_) {
            ImGui_ImplOpenGL3_Shutdown();
            ImGui_ImplGlfw_Shutdown();
            ImGui::DestroyContext();
        }
        if (window_ != nullptr) {
            glfwDestroyWindow(window_);
        }
        glfwTerminate();
#ifdef MONOSECT_VELOPACK
        if (updates_ && !std::uncaught_exceptions()) { updates_->finish(); }
#endif
        if (comInitialized_) {
            CoUninitialize();
            comInitialized_ = false;
        }
    }

    /// Makes the process per-monitor DPI aware, before any window exists.
    ///
    /// DPI awareness is a process-wide property that can only be set before the first
    /// window is created, and getting it wrong is invisible in code and obvious on
    /// screen.  Without it the window is handed to MonoSect in virtualised 96 dpi units
    /// while the pixels it actually receives are physical: on a 125 % display the
    /// window MonoSect asked for as 1500x900 was really 1517x947, the framebuffer and
    /// the window disagreed, and the columns were laid out across a surface wider than
    /// the window.  The right-hand column - the machine readings and the job history -
    /// was drawn past the right edge and could not be seen or reached at all.
    ///
    /// The newest API is tried first and the older ones are kept as fallbacks, so this
    /// still works on a pre-1703 Windows 10.  Each is resolved dynamically rather than
    /// linked, because SetProcessDpiAwarenessContext does not exist before Windows 10
    /// 1703 and a static import would refuse to load there.
    using SetContext = BOOL(WINAPI*)(HANDLE);
    using SetAware = BOOL(WINAPI*)();

    static void makeDpiAware() {
        // GetProcAddress returns FARPROC, which is not the same type as the function
        // pointer being cast to; casting between them directly is a warning under
        // -Wcast-function-type and is exactly the kind of cast that is not guaranteed
        // to work.  Copying the representation is the portable way to do it, and the
        // sizes are asserted rather than assumed.
        const auto resolve = [](HMODULE module, const char* name) -> void* {
            if (module == nullptr) {
                return nullptr;
            }
            FARPROC address = GetProcAddress(module, name);
            void* callable = nullptr;
            static_assert(sizeof(callable) == sizeof(address), "unexpected FARPROC size");
            std::memcpy(&callable, &address, sizeof(callable));
            return callable;
        };

        // Windows 10 1703+: per-monitor v2, which rescales when the window moves
        // between monitors of different scale.
        if (const auto perMonitorV2 = reinterpret_cast<SetContext>(
                resolve(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"))) {
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 is the pseudo-handle -4.
            if (perMonitorV2(reinterpret_cast<HANDLE>(-4))) {
                return;
            }
        }
        // Windows 8.1: system aware, which is enough to stop the virtualisation that
        // puts the columns outside the window.
        if (const auto systemAware =
                reinterpret_cast<SetAware>(resolve(GetModuleHandleW(L"user32.dll"), "SetProcessDPIAware"))) {
            if (systemAware()) {
                return;
            }
        }
    }

    /// The native HWND behind the GLFW window, for the shell dialogs.
    ///
    /// GLFW focuses with SetForegroundWindow, so GetActiveWindow() returns NULL here
    /// and an ownerless dialog can open behind the application.  Null before the
    /// window exists, which the folder dialog handles.
    HWND nativeWindow() const {
        return window_ != nullptr ? glfwGetWin32Window(window_) : nullptr;
    }

    static bool windowsAnimationsEnabled() {
        BOOL enabled = FALSE;
        return SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) && enabled;
    }

    void updateAppearance() {
        float xscale = 1, yscale = 1;
        glfwGetWindowContentScale(window_, &xscale, &yscale);
        xscale = std::clamp(xscale, 1.0f, 4.0f);
        if (std::abs(xscale - appearance_.scale) < 0.01f) { return; }
        glfwSetWindowSizeLimits(window_, std::max(460, static_cast<int>(350 * xscale)),
                                 std::max(400, static_cast<int>(310 * xscale)), GLFW_DONT_CARE, GLFW_DONT_CARE);
        const float ratio = xscale / std::max(1.0f, appearance_.scale);
        leftWidth_ *= ratio;
        rightWidth_ *= ratio;
        wchar_t windows[32768];
        const auto n = GetWindowsDirectoryW(windows, 32768);
        const auto fonts = n && n < 32768 ? std::filesystem::path(windows) / "Fonts" : std::filesystem::path{};
        if (imguiReady_) { ImGui_ImplOpenGL3_DestroyFontsTexture(); }
        appearance_.reset(xscale, fonts);
        if (imguiReady_) { ImGui_ImplOpenGL3_CreateFontsTexture(); }
    }

    bool initialize(LaunchMode mode) {
        const bool smokeTest = mode != LaunchMode::Interactive;
        // Before glfwInit: DPI awareness is set once per process and must be in place
        // before a window exists, so it cannot be left to whoever creates one.
        makeDpiAware();
        glfwSetErrorCallback([](int code, const char* description) {
            std::fprintf(stderr, "GLFW error %d: %s\n", code, description);
        });
        if (glfwInit() == 0) {
            return false;
        }
        // The shell folder and file dialogs are COM clients, and a thread that has not
        // initialised COM makes them fail in a way indistinguishable from the user
        // cancelling.  Done here, on the one thread that owns the window, and undone in
        // the destructor.  S_FALSE means COM was already up on this thread, which is
        // also success and must not be undone here.
        comInitialized_ = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE));
        if (smokeTest) { glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE); }
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        const std::string title = "MonoSect " + version_;
        int width = 1280, height = 850;
        if (auto* monitor = glfwGetPrimaryMonitor()) {
            int w, h;
            glfwGetMonitorWorkarea(monitor, nullptr, nullptr, &w, &h);
            width = std::clamp(w - 80, 460, width);
            height = std::clamp(h - 96, 400, height);
        }
        window_ = glfwCreateWindow(width, height, title.c_str(), nullptr, nullptr);
        if (window_ == nullptr) {
            return false;
        }
        glfwMakeContextCurrent(window_);
        glfwSwapInterval(1);

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr; // Do not litter the launch folder with imgui.ini.
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        updateAppearance();
        ImGui_ImplGlfw_InitForOpenGL(window_, true);
        ImGui_ImplOpenGL3_Init("#version 330");
        imguiReady_ = true;

        glfwSetWindowUserPointer(window_, this);
        glfwSetWindowCloseCallback(window_, [](GLFWwindow* window) {
            static_cast<MainWindow*>(glfwGetWindowUserPointer(window))->requestClose();
        });
        glfwSetDropCallback(window_, [](GLFWwindow* window, int count, const char** paths) {
            auto* self = static_cast<MainWindow*>(glfwGetWindowUserPointer(window));
            self->addFiles(std::vector<std::string>(paths, paths + count));
        });

        std::wstring exe(32768, L'\0');
        const DWORD length = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
        if (!length || length >= exe.size()) { return false; }
        exe.resize(length);
        executableDirectory_ = std::filesystem::path(exe).parent_path();
        const bool branded = loadLogo();
        if (smokeTest && !branded) { return false; }
        toolsDirectory_ = executableDirectory_;
        auto output = executableDirectory_ / "output";
#if defined(MONOSECT_VELOPACK) || defined(MONOSECT_OFFLINE)
        // Installed and standalone copies share the verified per-user tools.
        // Keep outputs outside the app folder, even when Videos is redirected.
        if (mode != LaunchMode::OfflineTest) {
            const auto data = JobStore::defaultStore().path().parent_path();
            toolsDirectory_ = data / "tools";
            PWSTR videos = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_DONT_VERIFY, nullptr, &videos))) {
                output = std::filesystem::path(videos) / "MonoSect";
            } else {
                output = data / "output";
            }
            CoTaskMemFree(videos);
#ifdef MONOSECT_VELOPACK
            if (!smokeTest && updates::UpdateSession::recognized(executableDirectory_)) {
                updates_ = std::make_unique<updates::UpdateSession>(executableDirectory_, version_, data);
                if (updates_->applyingElsewhere()) {
                    // Another copy has already handed off to Update.exe.
                    glfwSetWindowShouldClose(window_, GLFW_TRUE);
                    return true;
                }
            }
#endif
        }
#endif
        std::snprintf(outputDirectoryBuffer_, sizeof(outputDirectoryBuffer_), "%s", utf8FromPath(output).c_str());
        std::snprintf(namingBuffer_, sizeof(namingBuffer_), "%s", "{name} - part {index:03}");
        std::snprintf(sizeValueBuffer_, sizeof(sizeValueBuffer_), "%s", "700");
        std::snprintf(durationValueBuffer_, sizeof(durationValueBuffer_), "%s", "00:10:00");
        std::snprintf(databaseBuffer_, sizeof(databaseBuffer_), "%s",
                      utf8FromPath(JobStore::defaultStore().path()).c_str());
        if (mode == LaunchMode::OfflineTest) {
            // Check the pins compiled into this executable, not only the packaging script's JSON.
            if (!verifyToolFile(toolsDirectory_ / "ffmpeg.exe", pinnedFfmpeg(), false).ok() ||
                !verifyToolFile(toolsDirectory_ / "ffprobe.exe", pinnedFfprobe(), false).ok()) {
                return false;
            }
            ffmpegPath_ = utf8FromPath(toolsDirectory_ / "ffmpeg.exe");
            ffprobePath_ = utf8FromPath(toolsDirectory_ / "ffprobe.exe");
            toolsReady_ = true;
        } else {
            startToolBootstrap();
        }
        return true;
    }

    int run(bool smokeTest = false) {
        // Wake on input immediately. A bounded wait keeps worker progress and
        // tooltips live without continuously redrawing an idle window.
        bool first = true;
        double lastFrame = 0;
        double nextPreferenceCheck = 0;
        double interactiveUntil = 0;
        bool animate = false;
        while (!glfwWindowShouldClose(window_)) {
            const bool active = controller_ ? controller_->jobRunning() || controller_->mergeRunning()
                                            : bootstrapRunning_.load();
            if (first || (smokeTest && controller_)) {
                glfwPollEvents();
            } else {
                // Bound refresh even when a driver ignores the swap interval.
                // Input wakes the wait immediately. A settled hover needs no extra frames.
                const bool drag = ImGui::IsMouseDragging(ImGuiMouseButton_Left);
                const bool typing = ImGui::GetIO().WantTextInput;
                bool progress = active || typing;
#ifdef MONOSECT_VELOPACK
                progress = progress || updateState_.busy;
#endif
                // A short burst handles delayed tooltips and popup layout.
                // Established idle views need only a heartbeat for the watcher.
                const double interval = motion_.moving() || drag ? 1.0 / 60.0 :
                    progress || lastFrame < interactiveUntil ? 0.05 : showResources_ ? 0.25 : 1.0;
                const double wait = lastFrame + interval - glfwGetTime();
                if (wait > 0) {
                    glfwWaitEventsTimeout(wait);
                    const double now = glfwGetTime();
                    if (now < lastFrame + interval - 0.001) { interactiveUntil = now + 0.4; }
                } else { glfwPollEvents(); }
            }
            first = false;
            if (glfwWindowShouldClose(window_)) { break; }
            if (glfwGetWindowAttrib(window_, GLFW_ICONIFIED)) {
                if (controller_) { controller_->poll(); }
                glfwWaitEventsTimeout(active ? 0.25 : 1.0);
                continue;
            }
            lastFrame = glfwGetTime();
            if (lastFrame >= nextPreferenceCheck) {
                animate = !smokeTest && windowsAnimationsEnabled();
                nextPreferenceCheck = lastFrame + 2.0;
            }
            motion_.begin(lastFrame, animate && glfwGetWindowAttrib(window_, GLFW_FOCUSED));
            updateAppearance();
            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplGlfw_NewFrame();
            ImGui::NewFrame();

            if (!controller_) {
                pumpBootstrapLog();
                createControllerIfReady();
            }
            if (controller_) {
                controller_->poll();
                if (showResources_) { sampleResources(); }
                if (!smokeTest) { handleShortcuts(); }
            }
            if (!controller_ || !controller_->jobRunning() || controller_->preparing()) { motion_.resetProgress(); }
#ifdef MONOSECT_VELOPACK
            if (updates_) { updateState_ = updates_->snapshot(); }
#endif
            drawMenuBar();
            drawDockspace();
            drawStatusBar();
            drawHelpWindow();
            drawAboutWindow();
            popupWasOpen_ = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);

            ImGui::Render();
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            glfwSwapBuffers(window_);
            if (smokeTest) {
                if (!controller_) {
                    if (bootstrapError_.empty()) { continue; }
                    std::fprintf(stderr, "FFmpeg setup failed: %s\n", bootstrapError_.c_str());
                    return 1;
                }
                if (ImGui::GetDrawData()->TotalVtxCount == 0 || glGetError() != GL_NO_ERROR) {
                    std::fprintf(stderr, "Failed to render MonoSect smoke test frame %d.\n", ImGui::GetFrameCount());
                    return 1;
                }
                if (showAbout_) { return 0; }
                if (controller_->mergeVisible()) { showAbout_ = true; }
                else if (technical_) { controller_->showMerge(); }
                technical_ = true;
            }
        }

        return smokeTest ? 1 : 0;
    }

    void addFiles(const std::vector<std::string>& paths) {
        if (!controller_ || paths.empty() || controller_->jobRunning() || controller_->mergeRunning()) {
            return;
        }
        if (controller_->mergeVisible()) {
            for (const auto& path : paths) { controller_->addMergeInput(path); }
            suggestMergeName();
        } else {
            int last = 0;
            for (const auto& path : paths) { last = controller_->addSource(path, false); }
            if (last) { controller_->select(last); }
            controller_->probeSelectedAsync();
        }
    }

private:
    // ---- startup --------------------------------------------------------------------

    void startToolBootstrap() {
        bootstrapError_.clear();
        bootstrapStatus_.clear();
        bootstrapRunning_ = true;
        bootstrapThread_ = std::jthread([this](std::stop_token stop) {
            const bool ok = vsm::ensureFFmpeg(toolsDirectory_, [this](const std::string& line) {
                std::lock_guard<std::mutex> lock(bootstrapMutex_);
                bootstrapLog_.push_back(line);
            }, stop);
            if (!ok) {
                std::lock_guard<std::mutex> lock(bootstrapMutex_);
                bootstrapLog_.push_back(kBootstrapFailureMark);
                return;
            }
            // The lock is held across the assignment and the log line, not just around
            // the log line.  These two strings are also written by the "Locate
            // ffmpeg.exe..." button on the UI thread, and a std::string written from two
            // threads at once can be left with a dangling pointer inside itself - a
            // crash far away from here, or a filename built from freed memory.
            {
                std::lock_guard<std::mutex> lock(bootstrapMutex_);
                // Only if the user has not already pointed MonoSect somewhere else.  A
                // download that finishes after an explicit choice must not silently
                // replace the choice the user made.
                if (ffmpegPath_.empty()) {
                    ffmpegPath_ = utf8FromPath(toolsDirectory_ / "ffmpeg.exe");
                }
                if (ffprobePath_.empty()) {
                    ffprobePath_ = utf8FromPath(toolsDirectory_ / "ffprobe.exe");
                }
                bootstrapLog_.push_back("FFmpeg ready: " + ffmpegPath_);
            }
            toolsReady_ = true;
            bootstrapRunning_ = false;
        });
    }

    /// The controller needs the tools and is therefore created on the UI thread
    /// once they exist.
    void createControllerIfReady() {
        if (controller_ || !toolsReady_) {
            return;
        }
        // Copied under the lock rather than read straight: toolsReady_ being true means
        // the writer published the paths before the flag, but reading them without the
        // lock still races the write of the std::string itself.
        std::string ffmpeg;
        std::string ffprobe;
        {
            std::lock_guard<std::mutex> lock(bootstrapMutex_);
            ffmpeg = ffmpegPath_;
            ffprobe = ffprobePath_;
        }
        if (ffmpeg.empty() || ffprobe.empty()) {
            return;   // flagged ready with nothing to run; nothing sensible to build
        }
        prober_ = std::make_unique<FFprobeService>(windowsProcessRunner(), ffprobe);
        engine_ = std::make_unique<EngineUiEngine>(*prober_, windowsProcessRunner(), ffmpeg);
        hardware_ = std::make_unique<BackgroundHardwareProbe>(windowsProcessRunner(), ffmpeg);
        watcher_ = std::make_unique<WatchFolder>();
        watchSource_ = std::make_unique<EngineWatchFolder>(*watcher_, watchQueueMutex_, watchedFiles_);
        controller_ = std::make_unique<UiController>(*engine_, hardware_.get());
        applySettingsToController();
        controller_->setOutputDirectory(outputDirectoryBuffer_);
    }

    void pumpBootstrapLog() {
        std::vector<std::string> drained;
        {
            std::lock_guard<std::mutex> lock(bootstrapMutex_);
            drained.swap(bootstrapLog_);
        }
        for (std::string& line : drained) {
            if (line == kBootstrapFailureMark) {
                // The last status contains the specific setup error, even if
                // it was already displayed during an earlier frame.
                bootstrapError_ = bootstrapStatus_.empty() ? "FFmpeg and FFprobe could not be prepared."
                                                           : bootstrapStatus_;
                bootstrapRunning_ = false;
                continue;
            }
            bootstrapStatus_ = std::move(line);
        }
    }

    // ---- settings -------------------------------------------------------------------

    void applySettingsToController() {
        if (!controller_) {
            return;
        }
        controller_->setNamingPattern(namingBuffer_);
        if (sizeLimitEnabled_) {
            controller_->setSizeLimitBytes(parseSizeBytes(sizeValueBuffer_, sizeUnitIndex_));
        } else {
            controller_->clearSizeLimit();
        }
        if (durationLimitEnabled_) {
            controller_->setDurationLimit(parseDurationSeconds(durationValueBuffer_));
        } else {
            controller_->clearDurationLimit();
        }
        controller_->setPreservation(static_cast<PreservationMode>(preservationIndex_));
        controller_->constraint().maxParts = maxPartsEnabled_ ? std::optional<int>(maxParts_) : std::nullopt;
        VerificationPolicy policy;
        policy.enforceSizeLimit = true;         // not switchable: an oversized part is a defect
        policy.enforceDurationLimit = true;
        policy.decodeCheck = verifyDecode_;
        controller_->setVerificationPolicy(policy);
        controller_->setLowPriority(lowPriority_);
        controller_->setFfmpegThreads(threadOverride_ ? threads_ : 0);
    }

    static constexpr const char* sizeUnits[] = {"GiB", "MiB", "KiB", "GB", "MB", "KB", "B"};

    static ByteCount parseSizeBytes(const char* text, int unitIndex) {
        const auto parsed = parseByteSize(std::string(text) + " " + sizeUnits[unitIndex]);
        return parsed.has_value() ? parsed.value().bytes : 0;
    }

    static Rational parseDurationSeconds(const char* text) {
        return parseDuration(text).value_or(Rational{0, 1});
    }

    void chooseFiles() {
        if (!controller_ || controller_->jobRunning() || controller_->mergeRunning()) {
            return;
        }
        addFiles(openFileDialogMulti(controller_->mergeVisible() ? L"Choose files to merge" : L"Add source files",
                                     nativeWindow()));
    }

    bool idle() const {
        return controller_ && !controller_->jobRunning() && !controller_->mergeRunning();
    }

    bool canRun(bool preview) const {
        if (!idle()) { return false; }
        if (controller_->mergeVisible()) {
            const auto& merge = controller_->merge();
            return merge.inputs.size() >= 2 && mergeOutputBuffer_[0] && mergeNameBuffer_[0] &&
                   !merge.succeeded && (preview || merge.planned);
        }
        return controller_->selected() && controller_->validate().valid;
    }

    void runAction(bool preview) {
        if (!canRun(preview)) { return; }
        if (controller_->mergeVisible()) {
            if (preview) { controller_->previewMergeAsync(mergeOutputBuffer_, mergeNameBuffer_); }
            else { controller_->startMerge(); }
        } else {
            if (preview) { controller_->previewPlanAsync(controller_->outputDirectory()); }
            else { controller_->start(controller_->outputDirectory()); }
        }
    }

    void requestClose() {
        if (controller_ && !idle()) {
            glfwSetWindowShouldClose(window_, GLFW_FALSE);
            confirmExit_ = true;
        } else {
            glfwSetWindowShouldClose(window_, GLFW_TRUE);
        }
    }

    void drawExitDialog() {
        constexpr auto title = "Close MonoSect?";
        if (confirmExit_) {
            confirmExit_ = false;
            if (!ImGui::IsPopupOpen(title)) { ImGui::OpenPopup(title); }
        }
        if (!ImGui::IsPopupOpen(title)) { return; }
        const auto* viewport = ImGui::GetMainViewport();
        const float width = std::min(25.0f * ImGui::GetFontSize(), viewport->WorkSize.x - 20.0f);
        ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Appearing, {0.5f, 0.5f});
        ImGui::SetNextWindowSize({width, 0});
        if (ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize |
                                                    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove)) {
            const bool busy = !idle();
            if (busy) {
                ImGui::TextWrapped("A task is running. Closing now will cancel it. Files already saved will stay in your output folder.");
            } else {
                ImGui::TextWrapped("The task has finished. You can review the result or close MonoSect.");
            }
            ImGui::Spacing();
            if (primaryButton(motion_, "Keep open", {-1, 0}, appearance_.strong) ||
                ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::SetItemDefaultFocus();
            if (motion_.button(busy ? "Cancel task and exit" : "Exit", {-1, 0})) {
                ImGui::CloseCurrentPopup();
                // The destructor cancels workers and waits for their cleanup
                // before handing a verified update to the installer.
                glfwSetWindowShouldClose(window_, GLFW_TRUE);
            }
            ImGui::EndPopup();
        }
    }

    void handleShortcuts() {
        if (confirmExit_ || ImGui::GetIO().WantTextInput || popupWasOpen_ ||
            ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)) { return; }
        const bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        if (showAbout_ || controller_->helpVisible()) {
            if (escape) {
                if (showAbout_) { showAbout_ = false; }
                else { controller_->closeHelp(); }
            }
            return;
        }
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_O)) { chooseFiles(); }
        else if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Enter)) { runAction(true); }
        else if (ImGui::IsKeyPressed(ImGuiKey_F5, false)) { runAction(false); }
        else if (escape && !controller_->cancelling()) {
            controller_->requestCancel();
            controller_->requestMergeCancel();
        } else if (ImGui::IsKeyPressed(ImGuiKey_F1, false)) {
            controller_->showHelp(HelpTopicId::FirstRun);
        }
    }

    float headerHeight() const {
        return std::round(appearance_.scale * (ImGui::GetMainViewport()->Size.y / appearance_.scale < 610 ? 60 : 76));
    }

    void enterMerge() {
        controller_->showMerge();
        if (!mergeOutputBuffer_[0]) {
            std::snprintf(mergeOutputBuffer_, sizeof(mergeOutputBuffer_), "%s", controller_->outputDirectory().c_str());
            controller_->setMergeDestination(mergeOutputBuffer_, mergeNameBuffer_);
        }
    }

    void drawMenuBar() {
        const auto* view = ImGui::GetMainViewport();
        const float s = appearance_.scale;
        const float height = headerHeight();
        const float width = view->WorkSize.x;
        const float gutter = width < 560 * s ? 12 * s : 22 * s;
        const bool compact = width < 650 * s;
        const bool small = width < 422 * s;
        ImGui::SetNextWindowPos(view->WorkPos);
        ImGui::SetNextWindowSize({width, height});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        ImGui::Begin("##topbar", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBringToFrontOnFocus);
        ImGui::PopStyleVar(3);
        const auto p = ImGui::GetWindowPos();
        auto* draw = ImGui::GetWindowDrawList();
        const float mid = p.y + height * 0.5f;
        if (!small) {
            drawSymbol(Symbol::Mark, {p.x + gutter + 12 * s, mid}, 24 * s, ImGui::GetColorU32(ImGuiCol_Text));
            if (!compact) {
                ImGui::PushFont(appearance_.heading);
                draw->AddText({p.x + gutter + 36 * s, mid - ImGui::GetFontSize() * 0.5f - s},
                              ImGui::GetColorU32(ImGuiCol_Text), "MonoSect");
                ImGui::PopFont();
            }
        }

        const float square = 36 * s;
        const float tech = compact ? square : 114 * s;
        const float menuX = p.x + width - gutter - square;
        const float techX = menuX - 8 * s - tech;
        if (controller_) {
            ImGui::PushFont(appearance_.strong);
            const float h = std::min(height - 16 * s, 46 * s);
            const float center = small ? (p.x + gutter + techX - 6 * s) * 0.5f : p.x + width * 0.5f;
            const float w = std::min(238 * s, std::max(117 * s, 2 * (techX - center - 9 * s)));
            ImGui::SetCursorScreenPos({center - w * 0.5f, mid - h * 0.5f});
            ImGui::BeginDisabled(!idle());
            const bool mode = modeSwitch(motion_, modeSlide_, controller_->mergeVisible(), w, h);
            if (mode != controller_->mergeVisible()) {
                if (mode) { enterMerge(); }
                else { controller_->hideMerge(); }
            }
            ImGui::EndDisabled();
            ImGui::PopFont();
            ImGui::SetCursorScreenPos({techX, mid - square * 0.5f});
            if (iconButton(motion_, "##technical", compact ? nullptr : "Technical", Symbol::Sliders,
                           {tech, square}, technical_, "Technical details and log")) { technical_ = !technical_; }
        }
        ImGui::SetCursorScreenPos({menuX, mid - square * 0.5f});
        if (iconButton(motion_, "##menu", nullptr, Symbol::Menu, {square, square}, false,
                       "File, job, view and help")) { ImGui::OpenPopup("##commands"); }
        if (ImGui::BeginPopup("##commands")) {
            if (ImGui::BeginMenu("File")) {
                const bool idle = controller_ && !controller_->jobRunning() && !controller_->mergeRunning();
                if (ImGui::MenuItem("Add files...", "Ctrl+O", false, idle)) {
                    chooseFiles();
                }
                if (ImGui::MenuItem("Choose output folder...", nullptr, false, idle && !controller_->mergeVisible())) {
                    const std::string folder = chooseFolderDialog(L"Output folder for the parts", nativeWindow());
                    if (!folder.empty()) {
                        std::snprintf(outputDirectoryBuffer_, sizeof(outputDirectoryBuffer_), "%s", folder.c_str());
                        if (controller_) {
                            controller_->setOutputDirectory(folder);
                        }
                    }
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Exit")) {
                    requestClose();
                }
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Job")) {
                const bool running = controller_ && controller_->jobRunning();
                const bool pausable = running && !controller_->preparing() && !controller_->cancelling();
                const auto phase = running ? controller_->snapshot().phase : SessionPhase::Empty;
                const bool resume = phase == SessionPhase::Paused || phase == SessionPhase::Pausing;
                const bool canSplit = controller_ && controller_->selected() && !running && !controller_->mergeRunning() && !controller_->mergeVisible();
                if (ImGui::MenuItem("Read the selected source", nullptr, false, canSplit)) {
                    controller_->probeSelectedAsync();
                }
                if (ImGui::MenuItem("Preview plan", "Ctrl+Enter", false, canRun(true))) { runAction(true); }
                if (ImGui::MenuItem("Start", "F5", false, canRun(false))) { runAction(false); }
                ImGui::Separator();
                if (ImGui::MenuItem("Pause after this part", nullptr, false, pausable && !resume)) {
                    controller_->requestPause();
                }
                if (ImGui::MenuItem("Resume", nullptr, false, pausable && resume)) {
                    controller_->requestResume();
                }
                if (ImGui::MenuItem("Cancel", "Esc", false, controller_ && !idle() && !controller_->cancelling())) {
                    controller_->requestCancel();
                    controller_->requestMergeCancel();
                }
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("View", controller_ != nullptr)) {
                ImGui::MenuItem("Resources and watch folder", nullptr, &showResources_);
                if (ImGui::MenuItem("Job history", nullptr, &showHistory_) && showHistory_ && controller_) {
                    controller_->refreshHistory();
                }
                ImGui::MenuItem("Log", nullptr, &showLog_);
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Help")) {
                if (controller_ != nullptr) {
                    if (ImGui::MenuItem("Overview", "F1")) {
                        controller_->showHelp(HelpTopicId::FirstRun);
                    }
                    if (ImGui::MenuItem("All topics...")) {
                        controller_->showHelp(HelpTopicId::SizeLimit);
                    }
                }

                ImGui::EndMenu();
            }
            ImGui::Separator();
            ImGui::MenuItem("About and updates", nullptr, &showAbout_);
            ImGui::EndPopup();
        }
        ImGui::End();
    }

    bool loadLogo() {
        vsm::ImageRgba square;
        const bool iconReady = vsm::loadPngAsRgba(executableDirectory_ / "Monosect-icon-square.png", square);
        if (iconReady) {
            const GLFWimage icon{square.width, square.height, square.pixels.data()};
            glfwSetWindowIcon(window_, 1, &icon);
        }
        return vsm::loadMarkAsTexture(executableDirectory_ / "Monosect-full-logo.png",
                                      logoTexture_, 0xEC, 0xEC, 0xEF) && iconReady;
    }

    void drawLogo() {
        if (!logoTexture_.valid()) {
            return;
        }
        const float available = ImGui::GetContentRegionAvail().x;
        const float ratio = static_cast<float>(logoTexture_.width) / logoTexture_.height;
        const float width = std::min(available, ratio * ImGui::GetFontSize() * 10.0f);
        if (width <= 0.0f) { return; }
        const float height = width / ratio;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (available - width) * 0.5f);
        ImGui::Image(static_cast<ImTextureID>(static_cast<intptr_t>(logoTexture_.id)), ImVec2(width, height));
        ImGui::Spacing();
    }

    float splitterWidth() const { return 14 * appearance_.scale; }

    void dragColumnSplitter(const char* id, float& width, float direction) {
        ImGui::SameLine(0.0f, 0.0f);
        ImGui::InvisibleButton(id, ImVec2(splitterWidth(), ImGui::GetContentRegionAvail().y));
        const bool active = ImGui::IsItemActive();
        const bool highlighted = active || ImGui::IsItemHovered();
        if (highlighted) { ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW); }
        if (active) { width += direction * ImGui::GetIO().MouseDelta.x; }
        const ImVec2 a = ImGui::GetItemRectMin();
        const ImVec2 b = ImGui::GetItemRectMax();
        const float x = (a.x + b.x) * 0.5f;
        const float y = (a.y + b.y) * 0.5f;
        const float r = std::min((b.y - a.y) * 0.35f, 18 * appearance_.scale);
        ImGui::GetWindowDrawList()->AddLine({x, y - r}, {x, y + r},
            motion_.splitter(active, highlighted), 3 * appearance_.scale);
        ImGui::SameLine(0.0f, 0.0f);
    }

    // Key the fade by the last frame in which a panel was visible. A new
    // layout, scroll position or job event never replays an open animation.
    struct Panel {
        Transition fade;
        int lastFrame = -1;
    };

    template<class Draw>
    void reveal(Panel& panel, Draw draw) {
        const int frame = ImGui::GetFrameCount();
        const bool entering = panel.lastFrame != frame - 1;
        panel.lastFrame = frame;
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, motion_.reveal(panel.fade, entering));
        draw();
        ImGui::PopStyleVar();
    }

    void drawDockspace() {
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        const float statusBarHeight = ImGui::GetTextLineHeight() + 2 * ImGui::GetStyle().WindowPadding.y;
        const float header = headerHeight();
        ImGui::SetNextWindowPos({viewport->WorkPos.x, viewport->WorkPos.y + header});
        ImGui::SetNextWindowSize({viewport->WorkSize.x, std::max(1.f, viewport->WorkSize.y - header - statusBarHeight)});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18 * appearance_.scale, 1));
        ImGui::Begin("##workspace", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBringToFrontOnFocus);
        ImGui::PopStyleVar(3);

        if (!controller_) {
            drawLogo();
            drawFirstRunPanel();
            ImGui::End();
            return;
        }

        const bool merging = controller_->mergeVisible();
        if (!merging && !controller_->jobRunning()) { drainWatchedFiles(); }
        const bool home = merging ? controller_->merge().inputs.empty() && !controller_->mergeRunning()
                                  : !controller_->selected() && !controller_->jobRunning();
        const float total = ImGui::GetContentRegionAvail().x;
        const float kSplitterWidth = splitterWidth();
        const float kMinLeftWidth = 346 * appearance_.scale;
        const float kMinMiddleWidth = 367 * appearance_.scale;
        const float kMinRightWidth = 316 * appearance_.scale;
        const float minLeft = merging || home ? 0.0f : kMinLeftWidth + kSplitterWidth;
        const bool sidebar = (technical_ || showResources_ || showHistory_) &&
                             total >= minLeft + kMinMiddleWidth + kMinRightWidth + kSplitterWidth;
        const float reserve = sidebar ? kMinRightWidth + kSplitterWidth : 0.0f;
        const bool stacked = !merging && !home && total < minLeft + kMinMiddleWidth;
        float remaining = total;
        if (!merging && !home) {
            if (!stacked) {
                leftWidth_ = std::clamp(leftWidth_, kMinLeftWidth,
                    total - reserve - kMinMiddleWidth - kSplitterWidth);
                remaining -= leftWidth_ + kSplitterWidth;
                ImGui::BeginChild("##left", ImVec2(leftWidth_, 0), ImGuiChildFlags_Border);
            }
            reveal(sourcePanel_, [this] {
                drawSourcePanel();
                drawConstraintPanel();
            });
            if (!stacked) {
                ImGui::EndChild();
                dragColumnSplitter("##splitterLeft", leftWidth_, 1.0f);
            }
        }
        if (sidebar) {
            rightWidth_ = std::clamp(rightWidth_, kMinRightWidth, remaining - kMinMiddleWidth - kSplitterWidth);
            remaining -= rightWidth_ + kSplitterWidth;
        }
        if (!stacked) {
            ImGui::BeginChild(home ? "##home" : "##task", {remaining, 0}, ImGuiChildFlags_Borders);
        }
        if (home) {
            drawHome(merging);
        } else if (merging) {
            reveal(mergePanel_, [this] { drawMergePanel(); });
        } else {
            reveal(runPanel_, [this] { drawRunPanel(); });
            if (controller_->preview() && controller_->snapshot().parts.empty()) {
                reveal(planPanel_, [this] { drawPlanPanel(); });
            } else { timelineFocus_ = -1; }
            if (!controller_->snapshot().parts.empty() || !controller_->snapshot().warnings.empty()) {
                reveal(resultsPanel_, [this] { drawResultsPanel(); });
            }
        }
        if (showLog_ && !technical_) { reveal(logPanel_, [this] { drawLogPanel(); }); }
        if (!stacked && sidebar) { ImGui::EndChild(); }
        if (sidebar) {
            dragColumnSplitter("##splitterRight", rightWidth_, -1.0f);
            ImGui::BeginChild("##right", ImVec2(0, 0), ImGuiChildFlags_Border);
        }
        if (technical_) { reveal(technicalPanel_, [this] { drawTechnicalPanel(); }); }
        if (showResources_) { reveal(resourcesPanel_, [this] { drawResourcesPanel(); }); }
        if (showHistory_) { reveal(historyPanel_, [this] { drawHistoryPanel(); }); }
        if (!stacked) { ImGui::EndChild(); }
        drawExitDialog();
        ImGui::End();
    }

    void drawStatusBar() {
        const auto* viewport = ImGui::GetMainViewport();
        const float font = ImGui::GetFontSize();
        const float height = font + 2 * ImGui::GetStyle().WindowPadding.y;
        ImGui::SetNextWindowPos({viewport->WorkPos.x, viewport->WorkPos.y + viewport->WorkSize.y - height});
        ImGui::SetNextWindowSize({viewport->WorkSize.x, height});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
        ImGui::Begin("##status", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                          ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBringToFrontOnFocus);
        ImGui::PopStyleVar(2);
        const bool wide = ImGui::GetContentRegionAvail().x > font * 35;
        std::string action = wide ? "MonoSect " + version_ : "v" + version_;
        StatusTone accent = StatusTone::Neutral;
#ifdef MONOSECT_VELOPACK
        if (updates_) {
            using updates::UpdatePhase;
            const auto& update = updateState_;
            switch (update.phase) {
                case UpdatePhase::Downloading:
                    action = wide ? "Downloading " + update.version : "Update";
                    if (update.progress >= 0) { action += "  " + std::to_string(update.progress) + "%"; }
                    accent = StatusTone::Working;
                    break;
                case UpdatePhase::Verifying:
                    action = wide ? "Verifying update" : "Verifying";
                    accent = StatusTone::Working;
                    break;
                case UpdatePhase::Ready:
                    action = wide ? update.version + " ready  /  Installs on exit" : "Update ready";
                    accent = StatusTone::Good;
                    break;
                case UpdatePhase::Error:
                    action = wide ? "Update failed  /  Retry" : "Update failed";
                    accent = StatusTone::Warning;
                    break;
                default: break;
            }
        }
#endif
        JobStatusLine line;
        if (!controller_) {
            line.headline = bootstrapError_.empty() ? "Preparing media tools" : "Media setup failed";
            line.tone = bootstrapError_.empty() ? StatusTone::Working : StatusTone::Bad;
        } else if (controller_->mergeVisible()) {
            const auto& merge = controller_->merge();
            const auto count = merge.inputs.size();
            line.headline = merge.running ? merge.headline : merge.succeeded ? "Merged" : "Merge";
            line.tone = merge.running ? StatusTone::Working : merge.succeeded ? StatusTone::Good : StatusTone::Neutral;
            line.detail = std::to_string(count) + (count == 1 ? " file" : " files");
        } else if (!controller_->selected() && !controller_->jobRunning()) {
            line.headline = "Ready";
            line.tone = StatusTone::Good;
            line.detail = "Media stays on this computer";
        } else {
            line = controller_->statusLine();
            if (controller_->snapshot().phase == SessionPhase::Planned) { line.detail = "Preview only"; }
        }
        const auto start = ImGui::GetCursorScreenPos();
        const float actionWidth = ImGui::CalcTextSize(action.c_str()).x + 1.35f * font;
        const float left = std::max(1.0f, ImGui::GetContentRegionAvail().x - actionWidth - font * 0.6f);
        auto* draw = ImGui::GetWindowDrawList();
        draw->AddCircleFilled({start.x + 0.3f * font, start.y + font * 0.52f}, font * 0.22f,
                              ImGui::GetColorU32(toneColor(line.tone)));
        const auto titleWidth = ImGui::CalcTextSize(line.headline.c_str()).x;
        const float detailStart = font * 1.7f + titleWidth;
        const bool fits = detailStart + ImGui::CalcTextSize(line.detail.c_str()).x <= left;
        ImGui::PushClipRect(start, {start.x + left, start.y + font + 2}, true);
        draw->AddText({start.x + font, start.y}, ImGui::GetColorU32(ImGuiCol_Text), line.headline.c_str());
        if (fits) {
            draw->AddText({start.x + detailStart, start.y}, ImGui::GetColorU32(ImGuiCol_TextDisabled), line.detail.c_str());
        }
        ImGui::PopClipRect();
        ImGui::Dummy({left, font});
        if (!fits && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(28 * font);
            ImGui::TextUnformatted(line.headline.c_str());
            ImGui::TextUnformatted(line.detail.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
        ImGui::SameLine(0, font * 0.6f);
        ImGui::SetCursorScreenPos({start.x + left + font * 0.6f, start.y - font * 0.28f});
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));
        ImGui::PushStyleColor(ImGuiCol_Text, accent == StatusTone::Neutral
            ? ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled) : toneColor(accent));
        ImGui::PushStyleColor(ImGuiCol_Button, accent == StatusTone::Neutral
            ? ImVec4(0, 0, 0, 0) : ImVec4(0.15f, 0.17f, 0.20f, 1));
        if (motion_.button((action + "###version").c_str(), {actionWidth, font * 1.56f})) { showAbout_ = true; }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
            ImGui::SetTooltip("About MonoSect and updates");
        }
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar();
        ImGui::End();
    }

    // ---- panels ---------------------------------------------------------------------

    void drawFirstRunPanel() {
        ImGui::SeparatorText("First run");
        if (bootstrapRunning_) {
            ImGui::TextWrapped("%s", bootstrapStatus_.empty() ? "Checking for FFmpeg and FFprobe..." : bootstrapStatus_.c_str());
            motion_.busy("Preparing media tools");
        } else if (!bootstrapError_.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, toneColor(StatusTone::Bad));
            ImGui::TextWrapped("%s", bootstrapError_.c_str());
            ImGui::PopStyleColor();
            if (motion_.button("Retry")) {
                startToolBootstrap();
                return;
            }
            ImGui::SameLine();
            if (motion_.button("Locate ffmpeg.exe...")) {
                const std::string path = genericFilePathDialog(L"Select ffmpeg.exe", false,
                                                               L"ffmpeg\0ffmpeg.exe\0All files\0*.*\0", nativeWindow());
                if (!path.empty()) {
                    // Under the lock, because the bootstrap thread writes these same
                    // two strings; see startToolBootstrap().
                    std::lock_guard<std::mutex> lock(bootstrapMutex_);
                    const std::filesystem::path folder = std::filesystem::path(wideFromUtf8(path)).parent_path();
                    const auto ffmpegCheck = verifyToolFile(std::filesystem::path(wideFromUtf8(path)), pinnedFfmpeg());
                    const auto ffprobeCheck = verifyToolFile(folder / "ffprobe.exe", pinnedFfprobe());
                    if (!ffmpegCheck.ok() || !ffprobeCheck.ok()) {
                        bootstrapError_ = !ffmpegCheck.ok() ? ffmpegCheck.message : ffprobeCheck.message;
                        return;
                    }
                    ffmpegPath_ = path;
                    ffprobePath_ = utf8FromPath(folder / "ffprobe.exe");
                    toolsReady_ = true;
                    // The explicit choice ends the "still working" state, which
                    // otherwise only the failure path ever cleared - leaving a progress
                    // bar animating forever next to a working toolchain.
                    bootstrapRunning_ = false;
                    bootstrapError_.clear();
                }
            }
        }
#ifdef MONOSECT_OFFLINE
        ImGui::TextWrapped("FFmpeg and FFprobe are included. Setup works offline.");
#else
        ImGui::TextWrapped("Media stays on your computer. MonoSect downloads missing tools and checks them before use.");
#endif
        return;
    }

    void heading(const char* title) const {
        ImGui::PushFont(appearance_.heading);
        ImGui::TextWrapped("%s", title);
        ImGui::PopFont();
    }

    void section(const char* title) const {
        ImGui::PushFont(appearance_.strong);
        ImGui::SeparatorText(title);
        ImGui::PopFont();
    }

    static void hint(const char* text) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", text);
        ImGui::PopStyleColor();
    }

    static void tooltip(const std::string& text) {
        if (!ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled)) { return; }
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(30 * ImGui::GetFontSize());
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }

    void drawSourcePanel() {
        const auto& queue = controller_->queue();
        const float font = ImGui::GetFontSize();
        ImGui::BeginDisabled(!idle());
        ImGui::PushFont(appearance_.strong);
        ImGui::AlignTextToFramePadding();
        ImGui::Text("Source%s", queue.size() > 1 ? "s" : "");
        ImGui::PopFont();
        const float square = ImGui::GetFrameHeight();
        const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        ImGui::SameLine(right - 5.4f * font);
        if (iconButton(motion_, "##add-source", "Add", Symbol::Plus, {5.4f * font, square}, false,
                       "Add files   Ctrl+O")) { chooseFiles(); }

        if (queue.size() > 1) {
            const float row = font * 1.75f;
            const auto height = std::min<std::size_t>(queue.size(), 4) * row + 4;
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
            ImGui::BeginChild("##queue", {0, height});
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(queue.size()), row);
            int selected = 0;
            const int active = controller_->selectedId();
            if (queueFocus_ != active) {
                const auto it = std::ranges::lower_bound(queue, active, {}, &QueueItem::id);
                if (it != queue.end()) { clipper.IncludeItemByIndex(static_cast<int>(it - queue.begin())); }
            }
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const QueueItem& item = queue[static_cast<std::size_t>(i)];
                    ImGui::PushID(item.id);
                    const auto p = ImGui::GetCursorScreenPos();
                    if (ImGui::Selectable("##file", item.id == active, 0, {0, row})) { selected = item.id; }
                    ImGui::GetWindowDrawList()->AddText({p.x + font * 0.4f, p.y + (row - font) * 0.5f},
                        ImGui::GetColorU32(item.id == active ? ImGuiCol_Text : ImGuiCol_TextDisabled),
                        item.displayName.c_str());
                    tooltip(item.path);
                    if (item.id == active && queueFocus_ != active) { ImGui::SetScrollHereY(0.5f); }
                    ImGui::PopID();
                }
            }
            queueFocus_ = active;
            ImGui::EndChild();
            ImGui::PopStyleVar();
            if (selected && selected != active) {
                controller_->select(selected);
                controller_->probeSelectedAsync();
            }
        } else if (const auto* item = controller_->selected()) {
            ImGui::TextWrapped("%s", item->displayName.c_str());
            tooltip(item->path);
        }
        const auto* source = controller_->selected();
        if (source) {
            if (source->probed) {
                const auto info = formatBytesShort(source->sizeBytes) + "   ·   " +
                    (source->duration.isPositive() ? formatDuration(source->duration) : "Unknown duration") +
                    "   ·   " + std::to_string(source->streamCount) + (source->streamCount == 1 ? " track" : " tracks");
                hint(info.c_str());
            } else if (!source->problem.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, toneColor(StatusTone::Bad));
                ImGui::TextWrapped("%s", source->problem.c_str());
                ImGui::PopStyleColor();
            }
            const float width = std::floor((ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) / 2);
            if (motion_.button(source->probed ? "Read again" : "Read", {width, 0})) {
                controller_->probeSelectedAsync();
            }
            tooltip("Read the container and index its packets without writing files.");
            ImGui::SameLine();
            if (motion_.button("Remove", {width, 0})) {
                controller_->removeSource(controller_->selectedId());
                if (controller_->selected()) { controller_->probeSelectedAsync(); }
            }
            tooltip("Remove the selection from the queue. The original file stays on disk.");
        }
        ImGui::EndDisabled();
    }

    void drawConstraintPanel() {
        if (!controller_->selected()) { return; }
        section("Limits per part");
        UserConstraint& constraint = controller_->constraint();
        ImGui::BeginDisabled(controller_->jobRunning() || controller_->mergeRunning());

        const auto font = ImGui::GetFontSize();
        const auto width = ImGui::GetContentRegionAvail().x;
        const auto input = std::min(width * 0.46f, font * 8);
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        if (motion_.checkbox("Maximum size", &sizeLimitEnabled_)) { applySettingsToController(); }
        helpMarker(HelpContent::find(HelpTopicId::SizeLimit), [this](HelpTopicId id) { controller_->showHelp(id); });
        if (sizeLimitEnabled_) {
            ImGui::SetNextItemWidth(width - input - gap);
            if (ImGui::InputText("##sizevalue", sizeValueBuffer_, sizeof(sizeValueBuffer_),
                                 ImGuiInputTextFlags_CharsDecimal)) { applySettingsToController(); }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(input);
            if (ImGui::Combo("##sizeunit", &sizeUnitIndex_, sizeUnits, IM_ARRAYSIZE(sizeUnits))) {
                applySettingsToController();
            }
            if (constraint.hasSizeLimit()) {
                tooltip(formatBytesExact(constraint.size->maxBytes));
                if (technical_) { hint(formatBytesExact(constraint.size->maxBytes).c_str()); }
            }
        }

        if (motion_.checkbox("Maximum duration", &durationLimitEnabled_)) { applySettingsToController(); }
        helpMarker(HelpContent::find(HelpTopicId::DurationLimit), [this](HelpTopicId id) { controller_->showHelp(id); });
        if (durationLimitEnabled_) {
            ImGui::SetNextItemWidth(input);
            if (ImGui::InputText("##duration", durationValueBuffer_, sizeof(durationValueBuffer_))) {
                applySettingsToController();
            }
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            hint("hh:mm:ss or seconds");
        }
        if (sizeLimitEnabled_ && durationLimitEnabled_) { hint("The first limit reached determines the cut."); }

        const char* modes[] = {"Stream copy", "Keyframe-aligned copy", "Smart Cut", "Full re-encode"};
        ImGui::TextUnformatted("Cut method");
        helpMarker(HelpContent::find(HelpTopicId::PreservationModes), [this](HelpTopicId id) { controller_->showHelp(id); });
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##mode", &preservationIndex_, modes, IM_ARRAYSIZE(modes))) { applySettingsToController(); }
        const char* descriptions[] = {
            "Copy compressed packets without re-encoding.",
            "Keep original quality. Cuts can move to earlier keyframes.",
            "Re-encode around cuts to reach more precise times.",
            "Re-encode the entire file. Quality and processing time can change."
        };
        hint(technical_ ? preservationModeGuarantee(constraint.preservation) : descriptions[preservationIndex_]);

        section("Destination");
        ImGui::SetNextItemWidth(-ImGui::GetFrameHeight() - gap);
        ImGui::InputText("##outdir", outputDirectoryBuffer_, sizeof(outputDirectoryBuffer_), ImGuiInputTextFlags_ReadOnly);
        tooltip(outputDirectoryBuffer_);
        ImGui::SameLine();
        const ImVec2 folderButton(ImGui::GetFrameHeight(), ImGui::GetFrameHeight());
        if (iconButton(motion_, "##select-folder", nullptr, Symbol::Folder, folderButton, false, "Choose output folder")) {
            const std::string folder = chooseFolderDialog(L"Output folder for the parts", nativeWindow());
            if (!folder.empty()) {
                std::snprintf(outputDirectoryBuffer_, sizeof(outputDirectoryBuffer_), "%s", folder.c_str());
                controller_->setOutputDirectory(folder);
            }
        }
        ImGui::Spacing();
        if (ImGui::CollapsingHeader("Advanced settings")) {
            ImGui::TextUnformatted("File name pattern");
            helpMarker(HelpContent::find(HelpTopicId::OutputNaming), [this](HelpTopicId id) { controller_->showHelp(id); });
            ImGui::SetNextItemWidth(-1);
            if (ImGui::InputText("##pattern", namingBuffer_, sizeof(namingBuffer_))) { applySettingsToController(); }
            if (motion_.checkbox("Limit number of parts", &maxPartsEnabled_)) { applySettingsToController(); }
            if (maxPartsEnabled_) {
                ImGui::SetNextItemWidth(-1);
                if (ImGui::InputInt("##maxparts", &maxParts_, 1, 10)) {
                    maxParts_ = std::max(1, maxParts_);
                    applySettingsToController();
                }
                hint("A plan that needs more parts will stop before writing.");
            }
            if (motion_.checkbox("Full decode check", &verifyDecode_)) { applySettingsToController(); }
            hint("Adds a slower playback check to the standard size, duration, stream and keyframe checks.");
        } else if (verifyDecode_ || maxPartsEnabled_) {
            if (maxPartsEnabled_) { ImGui::TextDisabled("Up to %d parts", maxParts_); }
            if (verifyDecode_) { ImGui::TextDisabled("Full decode check enabled"); }
        }

        // The constraint report is the engine's verdict, shown as is.
        const ConstraintReport report = controller_->validate();
        if (controller_->probedSource() && !report.valid) {
            for (const ConstraintIssue& issue : report.issues) {
                if (issue.severity == ConstraintIssue::Severity::Error) {
                    ImGui::PushStyleColor(ImGuiCol_Text, toneColor(StatusTone::Bad));
                    ImGui::TextWrapped("%s", issue.message.c_str());
                    ImGui::PopStyleColor();
                }
                if (!issue.remedy.empty()) {
                    ImGui::TextWrapped("%s", issue.remedy.c_str());
                }
            }
        }
        ImGui::EndDisabled();
    }

    void drawHome(bool merging) {
        const auto room = ImGui::GetContentRegionAvail();
        const float s = appearance_.scale;
        const float x = ImGui::GetCursorPosX() + room.x * 0.5f;
        const float y = ImGui::GetCursorPosY();
        const int frame = ImGui::GetFrameCount();
        if (homeFrame_ != frame - 1) { intro_.reset(0); }
        homeFrame_ = frame;
        const float reveal = motion_.move(intro_, 1, 0.355);
        const auto waveWidth = std::max(1.f, std::min(740 * s, room.x * 0.86f));
        const bool compact = room.y < 380 * s;
        const bool tiny = room.x < 345 * s || room.y < 200 * s;
        const float waveHeight = tiny ? 0.f : std::min(waveWidth * 0.23f, room.y * 0.245f);
        const auto title = compact || tiny ? appearance_.heading : appearance_.title;
        const auto textHeight = ImGui::GetFontSize();
        const float gap = (compact ? 12 : 25) * s;
        const float buttonHeight = (compact ? 40 : 48) * s;
        const float content = waveHeight + (waveHeight > 0 ? gap : 0) + title->FontSize +
                              2 * textHeight + gap + buttonHeight + 24 * s;
        float line = y + std::max(0.f, (room.y - content) * 0.46f);
        const auto start = ImGui::GetCursorScreenPos();
        if (waveHeight > 0) {
            drawWaveform({start.x + room.x * 0.5f, start.y + line - y + waveHeight * 0.5f + (1 - reveal) * 8 * s},
                         waveWidth, waveHeight, modeSlide_.value(glfwGetTime()), reveal);
            line += waveHeight + gap;
        }
        const auto centered = [&](const char* label, ImFont* font, bool muted) {
            ImGui::PushFont(font);
            const auto w = ImGui::CalcTextSize(label).x;
            ImGui::SetCursorPos({std::max(start.x - ImGui::GetWindowPos().x, x - w * 0.5f), line});
            if (muted) { ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)); }
            ImGui::TextWrapped("%s", label);
            if (muted) { ImGui::PopStyleColor(); }
            ImGui::PopFont();
            line += ImGui::GetItemRectSize().y;
        };
        centered(merging ? "Merge files" : "Split a file", title, false);
        line += 8 * s;
        if (tiny) {
            centered(merging ? "Join compatible clips." : "Cut by size or time.", appearance_.body, true);
        } else {
            centered(merging ? "Join compatible clips in the order you choose."
                             : "Divide video or audio by file size or duration.", appearance_.body, true);
        }
        line += gap;
        const float w = std::min(room.x, 204 * s);
        ImGui::SetCursorPos({x - w * 0.5f, line});
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 11 * s);
        if (primaryButton(motion_, merging ? "Choose files" : "Choose file", {w, buttonHeight}, appearance_.strong)) {
            chooseFiles();
        }
        ImGui::PopStyleVar();
        line += buttonHeight + 13 * s;
        centered(tiny ? "Ctrl + O" : merging ? "Or drop files here   ·   Ctrl + O" : "Or drop a file here   ·   Ctrl + O",
                 appearance_.body, true);
    }

    void drawRunPanel() {
        const auto* file = controller_->selected();
        if (!file) { return; }
        const bool running = controller_->jobRunning();
        const auto& state = controller_->snapshot();
        const bool stopping = controller_->cancelling();
        const float font = ImGui::GetFontSize();
        const float width = std::floor((ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f);
        const ImVec2 button{width, font * 2.22f};
        heading(file->displayName.c_str());
        tooltip(file->path);
        if (file->probed && !file->summary.empty()) {
            hint(file->summary == "no video stream" ? "Audio only" : file->summary.c_str());
        }
        ImGui::Spacing();
        if (controller_->preparing()) {
            motion_.busy(stopping ? "Cancelling" : state.statusHeadline.c_str());
            ImGui::BeginDisabled(stopping);
            if (motion_.button("Cancel", button)) { controller_->requestCancel(); }
            ImGui::EndDisabled();
            return;
        }
        if (!running) {
            const bool valid = canRun(true);
            const bool stale = controller_->previewIsStale();
            const bool previewFirst = !controller_->preview() || stale;
            ImGui::BeginDisabled(!valid);
            const bool preview = previewFirst ? primaryButton(motion_, "Preview plan", button, appearance_.strong)
                                              : motion_.button("Preview plan", button);
            tooltip("Inspect times and estimated sizes without writing files.   Ctrl+Enter");
            ImGui::SameLine();
            const bool start = previewFirst ? motion_.button("Start split", button)
                                            : primaryButton(motion_, "Start split", button, appearance_.strong);
            tooltip("Write and verify parts using the current settings.   F5");
            ImGui::EndDisabled();
            if (preview || start) { runAction(preview); return; }
            if (state.phase == SessionPhase::Failed || state.canceled) {
                ImGui::PushStyleColor(ImGuiCol_Text, toneColor(state.tone));
                ImGui::TextWrapped("%s", state.statusDetail.c_str());
                ImGui::PopStyleColor();
            } else if (!controller_->preview() && state.parts.empty()) {
                ImGui::Spacing();
                section("Before you split");
                if (!valid) {
                    hint(file->probed ? "Check the limits and file name settings." : "Read the selected file first.");
                } else {
                    ImGui::TextWrapped("%s", UiModel::constraintHeadline(controller_->constraint()).c_str());
                    hint("Preview the cuts or start immediately. Each part is checked before it appears in the destination folder.");
                }
            }
            return;
        }

        ImGui::BeginDisabled(stopping);
        if (motion_.button(stopping ? "Cancelling..." : "Cancel", button)) { controller_->requestCancel(); }
        ImGui::SameLine();
        if (state.phase == SessionPhase::Paused || state.phase == SessionPhase::Pausing) {
            if (motion_.button(state.phase == SessionPhase::Paused ? "Resume" : "Undo pause", button)) {
                controller_->requestResume();
            }
        } else if (motion_.button("Pause", button)) { controller_->requestPause(); }
        tooltip("Pause after the current part finishes.");
        ImGui::EndDisabled();

        const auto progress = controller_->progressView();
        if (progress.partsTotal > 0) {
            ImGui::ProgressBar(motion_.progress(static_cast<float>(progress.fraction)), {-1, font * 0.55f}, "");
            ImGui::TextWrapped("%s", progress.describe().c_str());
        } else {
            motion_.busy(stopping ? "Cancelling" : "Preparing split");
        }
        if (!state.stage.empty()) { hint(state.stage.c_str()); }
    }

    // Keep column widths and scroll positions stable as rows enter the viewport.
    template <typename Rows, typename Render>
    static void drawPartTable(const char* id, const Rows& rows, std::initializer_list<std::pair<const char*, float>> columns,
                              Render render, int focus = -1, bool scrollToFocus = false) {
        const auto& style = ImGui::GetStyle();
        const float rowHeight = ImGui::GetTextLineHeight() + 2 * style.CellPadding.y;
        const float available = ImGui::GetContentRegionAvail().x - style.ScrollbarSize - 4;
        const auto columnWidth = [&](float width) { return ImGui::GetFontSize() * width + 2 * style.CellPadding.x; };
        int visible = 0;
        float needed = 0;
        for (const auto& column : columns) {
            const float width = columnWidth(column.second);
            if (visible >= 3 && needed + width > available) { break; }
            ++visible;
            needed += width;
        }
        const bool scroll = needed > available;
        const float height = (std::min<std::size_t>(rows.size(), 10) + 1) * rowHeight +
                             (scroll ? style.ScrollbarSize : 0) + 4;
        const auto flags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
                           (scroll ? ImGuiTableFlags_ScrollX | ImGuiTableFlags_SizingFixedFit
                                   : ImGuiTableFlags_SizingStretchProp);
        ImGui::PushID(visible);
        const bool table = ImGui::BeginTable(id, visible, flags, ImVec2(0, height));
        if (!table) { ImGui::PopID(); return; }
        ImGui::TableSetupScrollFreeze(scroll ? 1 : 0, 1);
        int index = 0;
        for (const auto& [label, width] : columns) {
            if (index++ == visible) { break; }
            ImGui::TableSetupColumn(label, scroll ? ImGuiTableColumnFlags_WidthFixed : ImGuiTableColumnFlags_WidthStretch,
                                    scroll ? ImGui::GetFontSize() * width : width);
        }
        ImGui::TableHeadersRow();
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(rows.size()));
        if (scrollToFocus && focus >= 0 && static_cast<std::size_t>(focus) < rows.size()) { clipper.IncludeItemByIndex(focus); }
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                ImGui::TableNextRow();
                if (focus == i) {
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(Appearance::rgb(0x354660)));
                }
                render(rows[static_cast<std::size_t>(i)], visible);
                if (scrollToFocus && focus == i) { ImGui::SetScrollHereY(0.5f); }
            }
        }
        ImGui::EndTable();
        ImGui::PopID();
    }

    // Actual boundary times determine the widths, including nonzero origins.
    // Coalesce dense plans rather than submitting a widget for every part.
    int drawTimeline(const SplitPlan& plan) {
        if (plan.segments.empty() || !UiModel::timelinePart(plan, 0)) { return -1; }
        const float font = ImGui::GetFontSize();
        const auto p = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        if (width < font) { return -1; }
        const float height = font * 1.85f;
        const auto& parts = plan.segments;
        const double first = parts.front().startSeconds.toDouble();
        const double span = parts.back().endSeconds.toDouble() - first;
        const auto edge = [&](Rational time) {
            return p.x + std::round(width * std::clamp((time.toDouble() - first) / span, 0.0, 1.0));
        };
        const bool activated = ImGui::InvisibleButton("##timeline", {width, height}, ImGuiButtonFlags_EnableNav);
        const bool hovered = ImGui::IsItemHovered();
        const bool focused = ImGui::IsItemFocused() && ImGui::GetIO().NavVisible;
        if (hovered) {
            timelineIndex_ = UiModel::timelinePart(plan, (ImGui::GetIO().MousePos.x - p.x) / width).value_or(0);
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        }
        timelineIndex_ = std::min(timelineIndex_, parts.size() - 1);
        if (focused) {
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) && timelineIndex_ > 0) { --timelineIndex_; }
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow) && timelineIndex_ + 1 < parts.size()) { ++timelineIndex_; }
        }
        const bool inspect = hovered || focused;
        const auto& part = parts[timelineIndex_];
        auto* draw = ImGui::GetWindowDrawList();
        const auto block = [&](float x1, float x2, int color) {
            draw->AddRectFilled({x1, p.y}, {std::max(x1 + 1, x2), p.y + height},
                                ImGui::GetColorU32(Appearance::rgb(color)), std::min(font * 0.26f, (x2 - x1) * 0.3f));
        };
        if (parts.size() > std::min(512.f, width / 3)) {
            block(p.x, p.x + width, 0x354966);
            if (inspect) { block(edge(part.startSeconds), edge(part.endSeconds), 0x719EF1); }
        } else {
            for (std::size_t i = 0; i < parts.size(); ++i) {
                const auto& segment = parts[i];
                const float a = edge(segment.startSeconds);
                const float b = edge(segment.endSeconds) - (i + 1 == parts.size() ? 0 : 2);
                if (b <= a) { continue; }
                const bool highlight = inspect && timelineIndex_ == i;
                block(a, b, highlight ? 0x4B6FAF : i % 2 ? 0x293E5E : 0x374E70);
                if (b - a >= 2.8f * font) {
                    const auto number = std::to_string(segment.index);
                    draw->AddText({(a + b - ImGui::CalcTextSize(number.c_str()).x) * 0.5f, p.y + (height - font) * 0.5f},
                                  ImGui::GetColorU32(ImGuiCol_Text), number.c_str());
                }
            }
        }
        if (inspect) {
            const auto info = UiModel::partLine(part);
            ImGui::BeginTooltip();
            ImGui::Text("Part %d    %s", info.index, info.method.c_str());
            ImGui::TextUnformatted(info.range.c_str());
            ImGui::TextUnformatted(info.size.c_str());
            ImGui::TextDisabled("Select to show in the table");
            ImGui::EndTooltip();
        }
        return activated ? static_cast<int>(timelineIndex_) : -1;
    }

    void drawPlanPanel() {
        section("Cut preview");
        const auto& plan = controller_->preview();
        const auto& state = controller_->snapshot();
        ImGui::TextWrapped("%s", state.planSummary.c_str());
        bool scrollToFocus = false;
        if (!controller_->previewIsStale() && plan->planned) {
            const int selected = drawTimeline(*plan);
            if (selected >= 0) { timelineFocus_ = selected; scrollToFocus = true; }
            if (timelineFocus_ >= 0 && static_cast<std::size_t>(timelineFocus_) < plan->segments.size()) {
                const auto line = UiModel::partLine(plan->segments[static_cast<std::size_t>(timelineFocus_)]);
                ImGui::TextWrapped("Part %d   ·   %s   ·   %s", line.index, line.method.c_str(), line.boundary.c_str());
            }
        } else {
            timelineFocus_ = -1;
        }
        if (controller_->previewIsStale()) {
            ImGui::PushStyleColor(ImGuiCol_Text, toneColor(StatusTone::Warning));
            ImGui::TextWrapped("The split settings changed. Preview again to see the updated plan.");
            ImGui::PopStyleColor();
        }
        if (!state.planNotes.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, toneColor(StatusTone::Warning));
            const bool open = ImGui::TreeNodeEx("Cut and encoding notes", state.planNotes.size() <= 3
                                                     ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None,
                                                "Cut and encoding notes (%zu)", state.planNotes.size());
            ImGui::PopStyleColor();
            if (open) {
                for (const auto& note : state.planNotes) {
                    ImGui::Bullet();
                    ImGui::TextWrapped("%s", note.c_str());
                }
                ImGui::TreePop();
            }
        }
        for (const auto& warning : plan->warnings) {
            ImGui::TextWrapped("%s", warning.c_str());
        }
        if (plan->segments.empty()) { return; }
        drawPartTable("##parts", plan->segments,
                      {{"Part", 2}, {"Time range", 10}, {"Estimate", 5.5f}, {"Method", 5}, {"Start cut", 9}},
                      [](const SegmentPlan& segment, int visible) {
            const auto line = UiModel::partLine(segment);
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%d", line.index);
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(line.range.c_str());
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s\n%s   ·   %s", line.range.c_str(), line.method.c_str(), line.boundary.c_str());
            }
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(formatBytesShort(segment.predictedFileBytes).c_str());
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%s", line.size.c_str()); }
            if (visible < 4) { return; }
            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(line.method.c_str());
            if (visible < 5) { return; }
            ImGui::TableSetColumnIndex(4);
            if (line.exactBoundary) {
                ImGui::TextColored(toneColor(StatusTone::Good), "%s", line.cut.c_str());
            } else {
                ImGui::TextUnformatted(line.cut.c_str());
            }
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%s", line.boundary.c_str()); }
        }, timelineFocus_, scrollToFocus);
        hint("Estimates can change. MonoSect checks each written file against your limits.");
    }

    void drawResultsPanel() {
        section("Results");
        if (!controller_) {
            return;
        }
        const JobStatusLine& verification = controller_->verificationLine();
        ImGui::TextColored(toneColor(verification.tone), "%s", verification.headline.c_str());
        if (!verification.detail.empty()) {
            ImGui::TextWrapped("%s", verification.detail.c_str());
        }
        const SessionSnapshot& snapshot = controller_->snapshot();
        for (const auto& warning : snapshot.warnings) {
            ImGui::PushStyleColor(ImGuiCol_Text, toneColor(StatusTone::Warning));
            ImGui::TextWrapped("%s", warning.c_str());
            ImGui::PopStyleColor();
        }
        if (snapshot.parts.empty()) { return; }
        drawPartTable("##results", snapshot.parts,
                      {{"Part", 2}, {"Status", 5}, {"Size", 6}, {"File", 11}, {"Time range", 10}, {"Checks", 18}},
                      [](const SegmentOutcome& part, int visible) {
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%d", part.index);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s\n%s - %s", part.path.c_str(), formatDuration(part.startSeconds).c_str(),
                                  formatDuration(part.endSeconds).c_str());
            }
            ImGui::TableSetColumnIndex(1);
            if (part.verified && part.committed) {
                ImGui::TextColored(toneColor(StatusTone::Good), "verified");
            } else if (part.wrote) {
                ImGui::TextColored(toneColor(StatusTone::Bad), "%s", part.committed ? "unverified" : "not saved");
            } else {
                ImGui::TextDisabled("planned");
            }
            if (ImGui::IsItemHovered() && !part.verificationSummary.empty()) {
                ImGui::SetTooltip("%s", part.verificationSummary.c_str());
            }
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(formatBytesShort(part.fileSizeBytes).c_str());
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%s", formatBytesExact(part.fileSizeBytes).c_str()); }
            if (visible < 4) { return; }
            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(utf8FromPath(std::filesystem::path(wideFromUtf8(part.path)).filename()).c_str());
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%s", part.path.c_str()); }
            if (visible < 5) { return; }
            ImGui::TableSetColumnIndex(4);
            const std::string range =
                formatDuration(part.startSeconds) + " - " + formatDuration(part.endSeconds);
            ImGui::TextUnformatted(range.c_str());
            tooltip(range);
            if (visible < 6) { return; }
            ImGui::TableSetColumnIndex(5);
            ImGui::TextUnformatted(part.verificationSummary.c_str());
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%s", part.verificationSummary.c_str()); }
        });
        if (motion_.button("Open folder")) {
            // The destination field may already point at the next split.
            const auto& folder = snapshot.plan && !snapshot.plan->outputDirectory.empty()
                                     ? snapshot.plan->outputDirectory : controller_->outputDirectory();
            if (!folder.empty()) {
                // The output folder is a UTF-8 std::string, and ShellExecuteW
                // needs UTF-16.  Widening it one byte at a time - which is what
                // std::wstring(begin, end) does - is not a conversion: each byte
                // becomes one wchar_t, so "é" (0xC3 0xA9) becomes two CJK-looking
                // characters.  Explorer then opens a folder that does not exist,
                // and the user is told nothing.  See core/Utf8Path.hpp.
                ::ShellExecuteW(nullptr, L"open", wideFromUtf8(folder).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }
        if (idle() && snapshot.verified && snapshot.parts.size() > 1) {
            if (ImGui::GetContentRegionAvail().x > ImGui::GetFontSize() * 18) { ImGui::SameLine(); }
            ImGui::BeginDisabled(!controller_->merge().inputs.empty());
            if (motion_.button("Merge these parts") && controller_->queueVerifiedPartsForMerge()) {
                enterMerge();
                suggestMergeName();
            }
            tooltip(controller_->merge().inputs.empty() ? "Load the verified parts in sequence"
                                                        : "Clear the existing Merge queue first");
            ImGui::EndDisabled();
        }
    }

    /// Starts watching a folder and feeds whatever it finds into the normal pipeline.
///
/// The point of the abstraction is that the folder watcher is platform code with
/// real Win32 in it, while the window must be testable.  The application implements
/// this with engine/WatchFolder.hpp, which already handles the two things that make
/// this hard: a notification buffer that can overflow (so a periodic rescan covers
/// what was missed) and a synchronous system call that would otherwise hang
/// shutdown.  Neither the controller nor this file knows how any of that works.
class WatchFolderSource {
public:
    virtual ~WatchFolderSource() = default;
    /// Starts watching.  Returns a message saying why it could not, or empty on
    /// success.  Safe to call while already watching: the previous watch is
    /// replaced.
    [[nodiscard]] virtual std::string startWatch(const std::string& folder, double settlingSeconds) = 0;
    virtual void stopWatch() = 0;
    [[nodiscard]] virtual bool watching() const = 0;
    /// Files seen and not yet accepted, each with the reason it is waiting.  This
    /// is what makes the watcher explainable: a user who asks why their file has
    /// not been picked up gets the actual reason, not silence.
    [[nodiscard]] virtual std::vector<std::pair<std::string, std::string>> pending() const = 0;
};

/// Drives engine/WatchFolder for the window.
///
/// The callback runs on the watcher's thread, so it does the least possible: push
/// the path and return.  Probing or running a job there would block the watcher
/// from noticing the next arrival for as long as the job takes, which is exactly
/// the case a watch folder exists to handle - a folder being filled faster than
/// the work can be done.  The UI thread drains the queue each frame, which also
/// means a burst of arrivals stays visible instead of being silently absorbed.
class EngineWatchFolder final : public WatchFolderSource {
public:
    EngineWatchFolder(WatchFolder& watcher, std::mutex& queueMutex, std::vector<std::string>& accepted)
        : watcher_(watcher), queueMutex_(queueMutex), accepted_(accepted) {}

    std::string startWatch(const std::string& folder, double settlingSeconds) override {
        ReadinessSettings settings;
        settings.settlingSeconds = settlingSeconds;
        return watcher_.start(std::filesystem::path(wideFromUtf8(folder)), [this](const std::filesystem::path& file) {
            std::lock_guard<std::mutex> guard(queueMutex_);
            accepted_.push_back(utf8FromPath(file));
        }, settings);
    }

    void stopWatch() override { watcher_.stop(); }
    bool watching() const override { return watcher_.running(); }
    std::vector<std::pair<std::string, std::string>> pending() const override { return watcher_.pending(); }

private:
    WatchFolder& watcher_;
    std::mutex& queueMutex_;
    std::vector<std::string>& accepted_;
};

/// Runs HardwareCapabilityProbe on a worker thread and publishes the answer.
///
/// The probe is real work: `ffmpeg -encoders` plus one single-frame encode per
/// listed hardware encoder, each with its own deadline.  A machine with a slow or
/// wedged driver can take several seconds, and the window must stay responsive
/// throughout - a freeze on startup would be indistinguishable from a hang.
///
/// The result is immutable once published and written under a lock, so the UI thread
/// reads a consistent answer while the worker replaces it exactly once.
class BackgroundHardwareProbe final : public HardwareCapabilitySource {
public:
    BackgroundHardwareProbe(IProcessRunner& runner, std::string ffmpegPath)
        : runner_(runner), ffmpegPath_(std::move(ffmpegPath)) {}

    ~BackgroundHardwareProbe() override {
        worker_.request_stop();
        if (worker_.joinable()) { worker_.join(); }
    }

    void startProbe() override {
        // Only the window thread owns the worker. Never hold the publication
        // mutex while waiting for a completed probe to return.
        if (!workerFinished_.exchange(false)) { return; }
        if (worker_.joinable()) { worker_.join(); }
        worker_ = std::jthread([this](std::stop_token stop) {
            HardwareCapabilityProbe probe(runner_, ffmpegPath_);
            HardwareCapabilities answer;
            try {
                answer = probe.probe(stop);
            } catch (...) {
                // A probe that throws has told us it cannot answer.  Recording that
                // is the honest outcome; propagating it would take the window down
                // over a question about the graphics card.
                answer.probed = true;
                answer.probeError = "the hardware encoder probe did not finish";
            }
            {
                std::lock_guard<std::mutex> guard2(mutex_);
                result_ = std::move(answer);
            }
            workerFinished_ = true;
        });
    }

    bool probeRunning() const override { return !workerFinished_.load(); }

    HardwareCapabilities capabilities() const override {
        std::lock_guard<std::mutex> guard(mutex_);
        return result_;
    }

private:
    mutable std::mutex mutex_;
    IProcessRunner& runner_;
    std::string ffmpegPath_;
    HardwareCapabilities result_;
    std::jthread worker_;
    std::atomic<bool> workerFinished_{true};
};

    // Keep a file name chosen by the user. Update the suggestion only when
    // the first input changes, including when an item is moved or removed.
    void suggestMergeName() {
        const auto& paths = controller_->merge().inputs;
        if (paths.empty()) { mergeIndex_ = 0; }
        else { mergeIndex_ = std::min(mergeIndex_, paths.size() - 1); }
        if (mergeNameEdited_) { return; }
        const auto name = paths.empty() ? std::string{} : "joined." + suggestedMergeExtension(paths.front());
        std::snprintf(mergeNameBuffer_, sizeof(mergeNameBuffer_), "%s", name.c_str());
        controller_->setMergeDestination(mergeOutputBuffer_, mergeNameBuffer_);
    }

    void drawMergeQueue() {
        const auto& paths = controller_->merge().inputs;
        const auto count = paths.size();
        const float font = ImGui::GetFontSize();
        const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        const float h = ImGui::GetFrameHeight();
        ImGui::PushFont(appearance_.strong);
        ImGui::AlignTextToFramePadding();
        ImGui::Text("Merge queue   ·   %zu", count);
        ImGui::PopFont();
        ImGui::SameLine(right - 5.4f * font);
        if (iconButton(motion_, "##merge-add", "Add", Symbol::Plus, {5.4f * font, h}, false, "Add files   Ctrl+O")) {
            chooseFiles();
        }
        hint("Select a file to change the order.");
        const float row = std::round(font * 2.2f);
        const float height = std::min<std::size_t>(paths.size(), 9) * row + 4;
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        ImGui::BeginChild("##sequence", {0, height});
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(paths.size()), row);
        if (scrollMerge_) { clipper.IncludeItemByIndex(static_cast<int>(mergeIndex_)); }
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const auto index = static_cast<std::size_t>(i);
                const auto& path = paths[index];
                const auto pos = ImGui::GetCursorScreenPos();
                ImGui::PushID(i);
                if (ImGui::Selectable("##clip", mergeIndex_ == index, 0, {0, row})) { mergeIndex_ = index; }
                const float y = pos.y + (row - font) * 0.5f;
                auto* draw = ImGui::GetWindowDrawList();
                const auto number = std::to_string(i + 1);
                draw->AddText({pos.x + 0.55f * font, y}, ImGui::GetColorU32(ImGuiCol_TextDisabled), number.c_str());
                const auto file = path.c_str() + (path.find_last_of("\\/") + 1);
                draw->AddText({pos.x + 3.3f * font, y}, ImGui::GetColorU32(ImGuiCol_Text), file);
                tooltip(path);
                if (scrollMerge_ && index == mergeIndex_) { ImGui::SetScrollHereY(0.5f); }
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        scrollMerge_ = false;

        int move = 0;
        ImGui::BeginDisabled(mergeIndex_ == 0);
        if (motion_.button("Up")) { move = -1; }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(mergeIndex_ + 1 >= paths.size());
        if (motion_.button("Down")) { move = 1; }
        ImGui::EndDisabled();
        ImGui::SameLine();
        const bool remove = motion_.button("Remove");
        if (ImGui::GetContentRegionAvail().x > font * 5.4f) { ImGui::SameLine(right - 5 * font); }
        const bool clear = motion_.button("Clear", {5 * font, h});
        if (move) {
            controller_->moveMergeInput(mergeIndex_, move);
            if (move < 0) { --mergeIndex_; } else { ++mergeIndex_; }
        } else if (remove) {
            controller_->removeMergeInput(mergeIndex_);
        } else if (clear) {
            controller_->clearMergeInputs();
        }
        if (move || remove || clear) {
            suggestMergeName();
            scrollMerge_ = !paths.empty();
        }
    }

    void drawMergeDestination() {
        const MergeSession& merge = controller_->merge();
        const float h = ImGui::GetFrameHeight();
        section("Destination");
        ImGui::BeginDisabled(!idle());
        ImGui::TextUnformatted("File name");
        ImGui::SetNextItemWidth(-1);
        bool changed = ImGui::InputText("##mergename", mergeNameBuffer_, sizeof(mergeNameBuffer_));
        if (changed) { mergeNameEdited_ = mergeNameBuffer_[0] != 0; }
        ImGui::TextUnformatted("Folder");
        ImGui::SetNextItemWidth(-h - ImGui::GetStyle().ItemSpacing.x);
        changed |= ImGui::InputText("##mergeout", mergeOutputBuffer_, sizeof(mergeOutputBuffer_));
        tooltip(mergeOutputBuffer_);
        ImGui::SameLine();
        if (iconButton(motion_, "##merge-folder", nullptr, Symbol::Folder, {h, h}, false, "Choose output folder")) {
            const auto folder = chooseFolderDialog(L"Choose a folder for the merged file", nativeWindow());
            if (!folder.empty()) {
                std::snprintf(mergeOutputBuffer_, sizeof(mergeOutputBuffer_), "%s", folder.c_str());
                changed = true;
            }
        }
        if (changed) { controller_->setMergeDestination(mergeOutputBuffer_, mergeNameBuffer_); }
        ImGui::Spacing();
        if (motion_.checkbox("Full decode check", &verifyDecode_)) { applySettingsToController(); }
        tooltip("Also decode the output and compare video frames with the inputs. This takes longer and applies to future jobs.");
        ImGui::EndDisabled();

        ImGui::Spacing();
        if (controller_->mergeRunning()) {
            motion_.busy(merge.headline.c_str());
            ImGui::BeginDisabled(controller_->cancelling());
            if (motion_.button(controller_->preparing() ? "Cancel check" : "Cancel merge")) {
                controller_->requestMergeCancel();
            }
            ImGui::EndDisabled();
        } else if (merge.succeeded) {
            ImGui::TextColored(toneColor(merge.verified ? StatusTone::Good : StatusTone::Warning),
                               "%s", merge.verified ? "Merged and verified" : "Merged without verification");
            auto detail = formatBytesShort(merge.fileSizeBytes);
            if (merge.durationKnown) { detail += "   ·   " + formatDuration(merge.duration); }
            ImGui::TextUnformatted(detail.c_str());
            tooltip(merge.path);
            if (primaryButton(motion_, "Open output folder", {-1, h * 1.25f}, appearance_.strong)) {
                const auto folder = std::filesystem::path(wideFromUtf8(merge.path)).parent_path();
                if (!folder.empty()) { ::ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }
            }
        } else {
            if (merge.inputs.size() < 2) { hint("Add at least two files to merge."); }
            else if (merge.planned) {
                ImGui::TextColored(toneColor(StatusTone::Good), "Compatible   ·   Stream copy");
            } else {
                hint("Check the streams and timing before saving.");
            }
            const bool preview = !merge.planned;
            ImGui::BeginDisabled(!canRun(preview));
            if (primaryButton(motion_, preview ? "Check compatibility" : "Merge files",
                              {-1, h * 1.25f}, appearance_.strong)) { runAction(preview); }
            tooltip(preview ? "Check without writing files   Ctrl+Enter" : "Merge and verify   F5");
            ImGui::EndDisabled();
        }
        if (!merge.planProblem.empty() || (!merge.succeeded && !merge.message.empty())) {
            ImGui::PushStyleColor(ImGuiCol_Text, toneColor(StatusTone::Warning));
            ImGui::TextWrapped("%s", merge.planProblem.empty() ? merge.message.c_str() : merge.planProblem.c_str());
            ImGui::PopStyleColor();
        }
        for (const auto& warning : merge.warnings) {
            ImGui::PushStyleColor(ImGuiCol_Text, toneColor(StatusTone::Warning));
            ImGui::TextWrapped("%s", warning.c_str());
            ImGui::PopStyleColor();
        }
    }

    void drawMergePanel() {
        const bool wide = ImGui::GetContentRegionAvail().x >= 45 * ImGui::GetFontSize();
        const bool columns = wide && ImGui::BeginTable("##merge-layout", 2,
            ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV);
        if (columns) {
            ImGui::TableSetupColumn("Queue", ImGuiTableColumnFlags_WidthStretch, 1.1f);
            ImGui::TableSetupColumn("Destination", ImGuiTableColumnFlags_WidthStretch, 1);
            ImGui::TableNextColumn();
        }
        ImGui::BeginDisabled(!idle());
        drawMergeQueue();
        ImGui::EndDisabled();
        if (columns) { ImGui::TableNextColumn(); }
        else { ImGui::Spacing(); }
        drawMergeDestination();
        if (columns) { ImGui::EndTable(); }
    }

    /// Watch a folder and ingest whatever lands in it.
    ///
    /// Two things this panel is careful not to do.  It does not claim a file is
    /// being watched before the watcher is running, and it never shows a file as
    /// "waiting" without saying why - the readiness rules can hold a file for a
    /// long time, and silence there reads as a broken product.
    ///
    /// Files are queued by the watcher thread and drained here, so a folder being
    /// filled faster than the work can be done stays visible instead of stalling.
    void drawWatchPanel() {
        ImGui::TextUnformatted("Watch a folder");
        helpMarker(HelpContent::find(HelpTopicId::WatchFolder), [this](HelpTopicId id) { controller_->showHelp(id); });

        if (motion_.button("Choose a folder to watch...")) {
            const std::string folder = chooseFolderDialog(L"Watch this folder for media files", nativeWindow());
            if (!folder.empty()) {
                watchFolder_ = folder;
                // The buffer is the widget's own storage, so the visible field has to be
                // updated here or the next frame's write-back would overwrite the choice
                // with the old text.
                std::snprintf(watchFolderBuffer_, sizeof(watchFolderBuffer_), "%s", folder.c_str());
                if (watchEnabled_) {
                    applyWatchSettings();
                }
            }
        }
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##watchfolder", "Folder path", watchFolderBuffer_, sizeof(watchFolderBuffer_));
        // Switching a directory restarts the subscription. Do it once per edit.
        if (ImGui::IsItemDeactivatedAfterEdit() && watchFolder_ != watchFolderBuffer_) {
            watchFolder_ = watchFolderBuffer_;
            if (watchEnabled_) { applyWatchSettings(); }
        }

        if (motion_.checkbox("Queue new files from this folder", &watchEnabled_)) {
            applyWatchSettings();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.0f);
            ImGui::TextUnformatted(
                "Each file is added to the queue once it is finished being written. MonoSect decides that from "
                "three independent signals - the file can be opened exclusively, its size has stopped changing, "
                "and its first bytes are readable - so a slow copy is waited for rather than split in half.");
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }

        bool changed = motion_.checkbox("Custom settling time", &watchSettling_);
        if (watchSettling_) {
            ImGui::SetNextItemWidth(-1.0f);
            changed |= ImGui::SliderFloat("##settling", &watchSettlingSlider_, 0.5f, 30.0f, "%.1f s",
                                          ImGuiSliderFlags_AlwaysClamp);
        }
        if (changed && watcher_) { watcher_->setSettlingSeconds(settlingTime()); }
        if (watchEnabled_ && watcher_ && !watcher_->running() && watchProblem_.empty()) {
            watchProblem_ = watcher_->stats().lastError;
        }
        if (!watchProblem_.empty()) {
            ImGui::TextColored(toneColor(StatusTone::Warning), "%s", watchProblem_.c_str());
        }
        if (watchSource_ == nullptr || !watchSource_->watching()) {
            if (!watchProblem_.empty() || !watchFolder_.empty()) {
                ImGui::TextDisabled("Not watching.");
            }
            return;
        }

        ImGui::TextWrapped("Watching %s", watchFolder_.c_str());
        // The pending list is the answer to "why has my file not been picked up
        // yet", so it is shown rather than summarised away.
        const std::vector<std::pair<std::string, std::string>> pending = watchSource_->pending();
        if (pending.empty()) {
            ImGui::TextDisabled("Nothing waiting.");
        }
        for (const auto& [name, reason] : pending) {
            ImGui::Text("%s", name.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("%s", reason.c_str());
        }
    }

    double settlingTime() const {
        return watchSettling_ ? static_cast<double>(watchSettlingSlider_) : ReadinessSettings{}.settlingSeconds;
    }

    void applyWatchSettings() {
        if (watchSource_ == nullptr) {
            return;
        }
        if (!watchEnabled_ || watchFolder_.empty()) {
            watchSource_->stopWatch();
            watchProblem_.clear();
            return;
        }
        watchProblem_ = watchSource_->startWatch(watchFolder_, settlingTime());
    }

    /// Moves files the watcher accepted into the queue, on the UI thread.
    ///
    /// Called once per frame.  The swap under the lock is what keeps the watcher's
    /// callback short: it only ever appends, and this takes the whole list at once.
    void drainWatchedFiles() {
        std::vector<std::string> arrived;
        {
            std::lock_guard<std::mutex> guard(watchQueueMutex_);
            arrived.swap(watchedFiles_);
        }
        for (const std::string& path : arrived) {
            controller_->addSource(path, /*selectNew=*/false);
        }
    }

    /// What this machine can actually encode on, and why.
    ///
    /// The distinction this panel exists to make is between an encoder FFmpeg
    /// *lists* and one that *works*.  A static FFmpeg build lists h264_nvenc,
    /// hevc_nvenc, h264_qsv and h264_amf whether or not the machine has the
    /// hardware, so a panel that reported the listing as availability would offer
    /// the user an encode that fails at run time - and, worse, would turn a
    /// requested stream copy into a re-encode without saying so.  So each listed
    /// encoder is shown with the result of actually asking it to encode a frame,
    /// and a failure names its own reason.
    void drawHardwarePanel() {
        if (!controller_) {
            return;
        }
        ImGui::TextUnformatted("Hardware encoders");

        if (controller_->hardwareProbeRunning()) {
            ImGui::TextWrapped("Testing each encoder with one frame...");
            return;
        }
        if (!controller_->hardwareProbed()) {
            ImGui::TextWrapped("Test each available encoder with one frame. Stream copying needs no encoder.");
            if (hardware_ && motion_.button("Test hardware encoders")) { hardware_->startProbe(); }
            return;
        }

        if (hardware_ && motion_.button("Test encoders again")) { hardware_->startProbe(); }
        const auto encoders = controller_->hardwareEncoders();
        for (const EncoderProbe& encoder : encoders) {
            const char* icon = encoder.usable ? "[+]" : "[-]";
            ImGui::Text("%s %s  %s", icon, encoder.encoder.c_str(), encoder.vendor.c_str());
            if (!ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                continue;
            }
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 40.0f);
            if (encoder.usable) {
                ImGui::TextUnformatted("A one-frame encode succeeded on this machine.");
            } else {
                ImGui::TextUnformatted(encoder.detail.empty() ? "Not usable on this machine." : encoder.detail.c_str());
            }
            if (!encoder.description.empty()) {
                ImGui::Separator();
                ImGui::TextDisabled("%s", encoder.description.c_str());
            }
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
        // The list, then a verdict, then - only if asked - the full paragraph.
        //
        // The verdict is on one line because that is the only part anyone acts on: the
        // panel used to end in describe(), which is a paragraph naming every encoder
        // that failed and why, in full, unprompted, above two checkboxes.  The detail
        // is not deleted - it is one click away, and each encoder's own failure reason
        // was always a hover away.
        std::size_t usable = 0;
        std::string usableNames;
        for (const EncoderProbe& encoder : encoders) {
            if (!encoder.usable) {
                continue;
            }
            ++usable;
            if (!usableNames.empty()) {
                usableNames.append(", ");
            }
            usableNames.append(encoder.encoder);
        }
        const std::size_t tested = encoders.size();
        if (usable == 0) {
            ImGui::TextDisabled("%zu tested - none work on this machine", tested);
        } else {
            ImGui::Text("%zu of %zu usable: %s", usable, tested, usableNames.c_str());
        }

        if (ImGui::CollapsingHeader("Why")) {
            ImGui::TextWrapped("%s", controller_->hardwareSummary().c_str());
        }
        helpMarker(HelpContent::find(HelpTopicId::GpuEncoders), [this](HelpTopicId id) { controller_->showHelp(id); });

        ImGui::TextWrapped("Hardware probes are informational. Splitting uses stream copy or software encoders; GPU acceleration is not enabled for jobs.");
    }

    void drawResourcesPanel() {
        ImGui::SeparatorText("Machine");
        if (!controller_) {
            return;
        }
        const ResourceSample& sample = controller_->resourceSnapshot();
        auto meter = [&](const char* label, const MeasuredValue& value, const std::vector<float>& history,
                         const char* unit) {
            const std::string text = value.known ? UiModel::meterText(value, unit, 0) : std::string("n/a");
            ImGui::Text("%s: %s", label, text.c_str());
            if (!value.known && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                ImGui::SetTooltip("%s", value.unavailableReason.c_str());
            }
            if (!history.empty()) {
                ImGui::PlotLines(std::string("##").append(label).c_str(), history.data(),
                                 static_cast<int>(history.size()), 0, nullptr, 0.0f, 100.0f, ImVec2(-1.0f, 42.0f));
            }
        };
        meter("CPU", sample.cpuPercent, cpuHistory_, "%");
        meter("Memory", sample.memoryPercent, memoryHistory_, "%");

        // The GPU gets the adapter's name on the same line as the figure, because the
        // question this panel gets asked is "what GPU has this machine got" and the
        // answer used to be "none" on a machine that had one.  When the percentage
        // cannot be read the name still stands, and the reason is on hover - an
        // unmeasurable figure and an absent device are different facts.
        {
            const std::string gpuName = controller_->gpuAdapterDescription();
            const std::string gpuValue = sample.gpuPercent.known
                                             ? UiModel::meterText(sample.gpuPercent, "%", 0)
                                             : std::string("n/a");
            ImGui::Text("GPU: %s - %s", gpuName.c_str(), gpuValue.c_str());
            if (!sample.gpuPercent.known && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                ImGui::SetTooltip("%s", sample.gpuPercent.unavailableReason.c_str());
            }
            if (!gpuHistory_.empty()) {
                ImGui::PlotLines("##GPU", gpuHistory_.data(), static_cast<int>(gpuHistory_.size()), 0,
                                 nullptr, 0.0f, 100.0f, ImVec2(-1.0f, 42.0f));
            }
        }

        ImGui::Text("Disk read: %s", bytesPerSecondText(sample.diskReadBytesPerSecond).c_str());
        ImGui::Text("Disk write: %s", bytesPerSecondText(sample.diskWriteBytesPerSecond).c_str());
        ImGui::Text("Media written: %s", bytesPerSecondText(sample.mediaThroughputBytesPerSecond).c_str());
        // Closed by default.  It is two sentences of provenance, which is worth having
        // and is not worth two lines of panel for something nobody reads while working.
        if (ImGui::CollapsingHeader("Where these numbers come from")) {
            ImGui::TextWrapped("%s", sample.sourceDescription.c_str());
        }
        ImGui::Separator();

        drawWatchPanel();
        ImGui::Separator();

        drawHardwarePanel();

        ImGui::Separator();
        ImGui::TextUnformatted("Processing");
        helpMarker(HelpContent::find(HelpTopicId::ResourceModes), [this](HelpTopicId id) { controller_->showHelp(id); });
        ImGui::BeginDisabled(controller_->jobRunning() || controller_->mergeRunning());
        if (motion_.checkbox("Low priority", &lowPriority_)) {
            applySettingsToController();
        }
        if (motion_.checkbox("Limit encoder threads", &threadOverride_)) {
            applySettingsToController();
        }
        if (threadOverride_) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(90.0f);
            if (ImGui::InputInt("##threads", &threads_, 1, 2)) {
                threads_ = std::max(1, threads_);
                applySettingsToController();
            }
        }
        ImGui::EndDisabled();
    }

    /// "2026-10-04T09:18:32" -> "10-04 09:18".
    ///
    /// The stored form is a full ISO timestamp and the right-hand column has four of
    /// them competing for width, where every character spent on the year and the
    /// seconds is a character not spent on the filename - which is the column the user
    /// is actually reading.  A job history is a list of recent jobs, so the year is
    /// the part that carries the least; it stays in the tooltip and in the record.
    /// Anything that does not match the ISO shape is passed through untouched rather
    /// than mangled.
    static std::string compactTimestamp(const std::string& stamp) {
        if (stamp.size() < 16 || stamp[4] != '-' || stamp[7] != '-' || stamp[10] != 'T') {
            return stamp;
        }
        std::string out;
        out.reserve(11);
        out.append(stamp, 5, 5);   // MM-DD
        out.push_back(' ');
        out.append(stamp, 11, 5);  // HH:MM
        return out;
    }

    void drawHistoryPanel() {
        ImGui::SeparatorText("Job history");
        if (!controller_) {
            return;
        }
        if (motion_.button("Refresh")) {
            controller_->refreshHistory();
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##historyfilter", "filter by name or state", historyFilter_,
                                 sizeof(historyFilter_));
        if (!controller_->historyProblem().empty()) {
            ImGui::TextColored(toneColor(StatusTone::Warning), "%s", controller_->historyProblem().c_str());
        }
        const std::string filter = historyFilter_;

        // Proportional columns, and a header that says so.
        //
        // SizingStretchProp with four unweighted columns gave every column a quarter of
        // the width: a 19-character timestamp got the same space as a filename, and the
        // filename - the only column with information in it - was the one that ran out.
        // That is what "disconnected" looked like on screen: the source names were cut
        // mid-word while half the row sat empty.
        //
        // Weights are 3.2 for the name against 1.6 and 1.2 for the rest, so the name
        // gets the room.  SizingStretchSame would share the surplus evenly, which
        // reproduces the original problem in a narrower column.
        //
        // ScrollY needs a bounded height.  An unbounded ScrollY table takes everything
        // left in the column, which would push the "Stored at" footer off the bottom and
        // make the panel scroll as a whole - the panel is a child, and a child that
        // scrolls as a whole is the thing that was already annoying.
        const float footerHeight = ImGui::GetTextLineHeightWithSpacing();
        const float tableHeight = std::max(120.0f, ImGui::GetContentRegionAvail().y - footerHeight);
        // Weights are chosen so each column is wide enough for its own content at the
        // column's default width, because a stretch layout distributes slack
        // proportionally and will happily leave a column one character short:
        // "10-04 13:18" needs about 72 px, "Completed" about 70, the part count about
        // 46, and the filename - the column being read - takes everything left over.
        if (ImGui::BeginTable("##history", 4,
                              ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, tableHeight))) {
            ImGui::TableSetupColumn("finished", ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableSetupColumn("source", ImGuiTableColumnFlags_WidthStretch, 3.6f);
            ImGui::TableSetupColumn("parts", ImGuiTableColumnFlags_WidthStretch, 0.9f);
            ImGui::TableSetupColumn("state", ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableHeadersRow();
            for (const JobRecord& record : controller_->history()) {
                if (!filter.empty()) {
                    const bool matches = record.sourcePath.find(filter) != std::string::npos ||
                                         record.finalState.find(filter) != std::string::npos;
                    if (!matches) {
                        continue;
                    }
                }
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                const std::string when = compactTimestamp(record.finishedAt);
                ImGui::TextUnformatted(when.c_str());
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                    ImGui::SetTooltip("%s", record.finishedAt.c_str());
                }
                ImGui::TableSetColumnIndex(1);
                // Wide char -> path -> narrow char on a UTF-8 std::string: the path
                // constructor decodes those bytes as the ANSI code page, so a filename
                // with anything outside ASCII came back as mojibake in this column.
                // Utf8Path is the project's boundary for exactly this, and the row's
                // tooltip has always had the correct full path underneath.
                const std::string name =
                    utf8FromPath(std::filesystem::path(wideFromUtf8(record.sourcePath)).filename());
                ImGui::TextUnformatted(name.c_str());
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", record.sourcePath.c_str());
                }
                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(std::to_string(record.parts.size()).c_str());
                ImGui::TableSetColumnIndex(3);
                const bool good = record.finalState == "Completed";
                ImGui::TextColored(toneColor(good ? StatusTone::Good : StatusTone::Warning), "%s",
                                   record.finalState.c_str());
            }
            ImGui::EndTable();
        }
        ImGui::TextDisabled("Stored at %s", databaseBuffer_);
    }

    void drawTechnicalPanel() {
        ImGui::SeparatorText("Technical details");
        if (controller_->mergeVisible()) {
            const auto& merge = controller_->merge();
            ImGui::TextWrapped("Stream copy   ·   %zu inputs", merge.inputs.size());
            if (!merge.planSummary.empty() && ImGui::TreeNode("Compatibility report")) {
                ImGui::TextWrapped("%s", merge.planSummary.c_str());
                ImGui::TreePop();
            }
            for (const auto& finding : merge.findings) { ImGui::TextWrapped("%s", finding.c_str()); }
            if (merge.succeeded) {
                ImGui::TextWrapped("%s", formatBytesExact(merge.fileSizeBytes).c_str());
                if (merge.durationKnown) { ImGui::Text("Duration  %s s", rationalToString(merge.duration).c_str()); }
            }
        } else if (const auto* media = controller_->probedSource()) {
            ImGui::TextWrapped("%s", media->describe().c_str());
            if (media->durationResolved.known()) {
                ImGui::TextWrapped("Duration  %s s (%s)", rationalToString(*media->durationResolved.seconds).c_str(),
                                   durationSourceName(media->durationResolved.source));
            }
            if (media->bitRate) { ImGui::Text("Bit rate  %lld bit/s", static_cast<long long>(*media->bitRate)); }
            for (const auto& stream : media->streams) {
                ImGui::PushID(stream.index);
                ImGui::Separator();
                ImGui::TextWrapped("%s", stream.describe().c_str());
                if (stream.timebaseKnown) { ImGui::Text("Time base  %s", rationalToString(stream.timebase).c_str()); }
                if (stream.isVideo() && stream.averageFrameRate.isPositive()) {
                    ImGui::Text("Frame rate  %s fps", rationalToString(stream.averageFrameRate).c_str());
                }
                if (!stream.pixelFormat.empty()) { ImGui::Text("Pixels  %s", stream.pixelFormat.c_str()); }
                if (!stream.tags.empty() && ImGui::TreeNode("Metadata")) {
                    for (const auto& [name, value] : stream.tags) {
                        ImGui::TextWrapped("%s  %s", name.c_str(), value.c_str());
                    }
                    ImGui::TreePop();
                }
                ImGui::PopID();
            }
            for (const auto& warning : media->warnings) { ImGui::TextWrapped("%s", warning.c_str()); }
            if (const auto& plan = controller_->preview(); plan && !controller_->previewIsStale()) {
                ImGui::SeparatorText("Boundaries");
                if (!controller_->snapshot().parts.empty()) {
                    ImGui::TextWrapped("%s", controller_->snapshot().planSummary.c_str());
                }
                if (motion_.button("Copy plan as JSON")) { ImGui::SetClipboardText(plan->toJson().c_str()); }
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Includes local paths and stream details."); }
            }
        } else {
            ImGui::TextWrapped("Open a file to inspect its streams, time bases and metadata.");
        }
        if (ImGui::CollapsingHeader("Media tools")) {
            ImGui::TextWrapped("%s", pinnedFfmpeg().version.c_str());
            ImGui::TextWrapped("%s", ffmpegPath_.c_str());
            ImGui::TextWrapped("%s", ffprobePath_.c_str());
        }
        drawLogPanel();
    }

    void drawLogPanel() {
        ImGui::SeparatorText("Log");
        if (!controller_) {
            return;
        }
        if (motion_.button("Copy")) {
            std::string all;
            for (const std::string& line : controller_->snapshot().log) {
                all.append(line).append("\n");
            }
            ImGui::SetClipboardText(all.c_str());
        }
        ImGui::SameLine();
        const bool jumpToEnd = motion_.checkbox("Follow", &logFollow_) && logFollow_;
        if (ImGui::BeginChild("##loglines", ImVec2(0.0f, 150.0f), ImGuiChildFlags_Border)) {
            // The log is append-only between generation changes. Cache wrapped
            // heights so an animation never lays out two thousand hidden entries.
            const auto& lines = controller_->snapshot().log;
            const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
            const float spacing = ImGui::GetStyle().ItemSpacing.y;
            if (width != logWidth_ || logGeneration_ != controller_->logGeneration()) {
                logOffsets_.resize(1);
                logWidth_ = width;
                logGeneration_ = controller_->logGeneration();
            }
            for (std::size_t i = logOffsets_.size() - 1; i < lines.size(); ++i) {
                const float height = ImGui::CalcTextSize(lines[i].c_str(), nullptr, false, width).y;
                logOffsets_.push_back(logOffsets_.back() + height + spacing);
            }
            const float scroll = ImGui::GetScrollY();
            const float top = scroll - ImGui::GetStyle().WindowPadding.y;
            const auto first = std::upper_bound(logOffsets_.begin() + 1, logOffsets_.end(), top);
            std::size_t i = static_cast<std::size_t>(first - logOffsets_.begin() - 1);
            if (i) { ImGui::Dummy(ImVec2(0, logOffsets_[i] - spacing)); }
            const float bottom = scroll + ImGui::GetWindowHeight();
            ImGui::PushTextWrapPos(0);
            for (; i < lines.size() && logOffsets_[i] <= bottom; ++i) {
                ImGui::TextUnformatted(lines[i].c_str());
            }
            ImGui::PopTextWrapPos();
            if (i < lines.size()) { ImGui::Dummy(ImVec2(0, logOffsets_.back() - logOffsets_[i] - spacing)); }
            if (jumpToEnd || (logFollow_ && scroll >= ImGui::GetScrollMaxY() - 1.0f)) {
                ImGui::SetScrollY(logOffsets_.back());
            }
        }
        ImGui::EndChild();
    }

    void positionDialog(float width, float height) const {
        const auto* view = ImGui::GetMainViewport();
        const float margin = 12 * appearance_.scale;
        const ImVec2 limit{std::max(1.f, view->WorkSize.x - 2 * margin), std::max(1.f, view->WorkSize.y - 2 * margin)};
        ImGui::SetNextWindowPos(view->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize({std::min(width * appearance_.scale, limit.x),
                                  std::min(height * appearance_.scale, limit.y)});
    }

    static constexpr ImGuiWindowFlags dialogFlags =
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize;

    void drawHelpWindow() {
        if (!controller_ || !controller_->helpVisible()) {
            return;
        }
        positionDialog(890, 650);
        bool open = true;
        if (ImGui::Begin("Help##helpwindow", &open, dialogFlags)) {
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, motion_.reveal(helpFade_, ImGui::IsWindowAppearing()));
            const float font = ImGui::GetFontSize();
            const bool compact = ImGui::GetContentRegionAvail().x < font * 36;
            if (controller_->helpQuery().empty()) { helpQueryBuffer_[0] = '\0'; }
            ImGui::SetNextItemWidth(-font * 5.2f);
            if (ImGui::InputTextWithHint("##helpsearch", "Search help", helpQueryBuffer_, sizeof(helpQueryBuffer_))) {
                controller_->setHelpQuery(helpQueryBuffer_);
            }
            const auto& results = controller_->helpResults();
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%zu %s", results.size(), results.size() == 1 ? "topic" : "topics");
            if (results.empty()) {
                ImGui::Spacing();
                ImGui::TextWrapped("No matching topics. Try a shorter search or clear the search box.");
                if (motion_.button("Show all topics")) { controller_->setHelpQuery({}); }
                ImGui::PopStyleVar();
                ImGui::End();
                return;
            }
            const auto listHeight = compact ? std::min(6 * font, ImGui::GetContentRegionAvail().y * 0.34f) : 0.f;
            ImGui::BeginChild("##topics", {compact ? 0.f : 15 * font, listHeight}, ImGuiChildFlags_Borders);
            for (const HelpTopic* topic : results) {
                if (topic == nullptr) {
                    continue;
                }
                const bool selected = controller_->helpTopic() == topic;
                if (ImGui::Selectable(topic->title.c_str(), selected)) {
                    controller_->selectHelpTopic(topic->id);
                }
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                    ImGui::SetTooltip("%s", topic->oneLine.c_str());
                }
            }
            ImGui::EndChild();
            if (!compact) { ImGui::SameLine(); }
            ImGui::BeginChild("##topicbody", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);
            const HelpTopic* topic = controller_->helpTopic();
            if (topic != nullptr) {
                if (lastTopic_ != topic) { ImGui::SetScrollY(0); lastTopic_ = topic; }
                ImGui::PushFont(appearance_.heading);
                ImGui::TextWrapped("%s", topic->title.c_str());
                ImGui::PopFont();
                ImGui::TextWrapped("%s", topic->oneLine.c_str());
                ImGui::Separator();
                ImGui::TextWrapped("%s", topic->body.c_str());
                ImGui::Spacing();
                ImGui::SeparatorText("Example");
                ImGui::TextWrapped("%s", topic->example.c_str());
                if (!topic->seeAlso.empty()) {
                    ImGui::SeparatorText("See also");
                    for (const std::string& id : topic->seeAlso) {
                        const HelpTopic* other = HelpContent::findByText(id);
                        if (other == nullptr) {
                            continue;
                        }
                        if (motion_.button(other->title.c_str())) { controller_->showHelp(other->id); }
                    }
                    ImGui::NewLine();
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
        }
        ImGui::End();
        if (!open) {
            controller_->closeHelp();
        }
    }

    void drawAboutWindow() {
        if (!showAbout_) { return; }
        positionDialog(610, 530);
        if (ImGui::Begin("About and updates##about", &showAbout_, dialogFlags)) {
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, motion_.reveal(aboutFade_, ImGui::IsWindowAppearing()));
            heading(("MonoSect " + version_).c_str());
            hint("Split files by size or duration and join compatible clips. Media stays on this computer.");
#ifdef MONOSECT_VELOPACK
            if (updates_) {
                const auto& state = updateState_;
                const bool ready = state.phase == updates::UpdatePhase::Ready;
                const bool unavailable = state.phase == updates::UpdatePhase::Unavailable;
                section("Updates");
                ImGui::TextWrapped("%s", state.message.c_str());
                if (state.phase == updates::UpdatePhase::Downloading && state.progress >= 0) {
                    ImGui::ProgressBar(state.progress / 100.0f, ImVec2(-1, 0));
                } else if (state.busy) {
                    motion_.busy("Working");
                }
                bool automatic = state.automatic;
                ImGui::BeginDisabled(unavailable);
                if (motion_.checkbox("Download stable releases automatically", &automatic)) {
                    updates_->setAutomatic(automatic);
                }
                if (ready) {
                    const bool busy = !controller_ || controller_->jobRunning() || controller_->mergeRunning();
                    ImGui::BeginDisabled(busy);
                    if (primaryButton(motion_, "Close and install", {}, appearance_.strong)) {
                        updateBlocked_ = !updates_->reserveForExit();
                        if (!updateBlocked_) { glfwSetWindowShouldClose(window_, GLFW_TRUE); }
                    }
                    ImGui::EndDisabled();
                    if (busy) { hint("Finish your current task before closing to update."); }
                    else if (updateBlocked_) { hint("Close other MonoSect windows and try again. Check that this folder is writable."); }
                } else {
                    updateBlocked_ = false;
                    ImGui::BeginDisabled(state.busy);
                    if (motion_.button("Check for updates")) { updates_->check(); }
                    ImGui::EndDisabled();
                }
                ImGui::EndDisabled();
                ImGui::TextWrapped("Checks run at launch and every six hours when enabled. "
                                   "Manual checks also download available updates. Verified updates install on exit.");
                ImGui::TextWrapped("GitHub receives the app ID, version and a random installation ID.");
            } else {
                ImGui::TextWrapped("Open MonoSect from Setup or the complete portable folder to enable updates.");
            }
#elif defined(MONOSECT_OFFLINE)
            ImGui::TextWrapped("Offline edition. FFmpeg and FFprobe are included. Updates are manual.");
#else
            ImGui::TextWrapped("Portable edition. Download a new ZIP from GitHub to update, or use Setup for automatic updates.");
#endif
            section("Media tools");
            // Copied under the lock: these are written by the bootstrap thread and by
            // the manual locate handler, and an About panel is exactly the place a user
            // opens while the download is still running.
            std::string ffmpegShown;
            std::string ffprobeShown;
            {
                std::lock_guard<std::mutex> lock(bootstrapMutex_);
                ffmpegShown = ffmpegPath_;
                ffprobeShown = ffprobePath_;
            }
            ImGui::TextWrapped("FFmpeg: %s", ffmpegShown.empty() ? "not ready" : ffmpegShown.c_str());
            ImGui::TextWrapped("FFprobe: %s", ffprobeShown.empty() ? "not ready" : ffprobeShown.c_str());
            ImGui::TextWrapped("MonoSect verifies each tool before use and records its version in the job history.");
            ImGui::PopStyleVar();
        }
        ImGui::End();
    }

    void sampleResources() {
        const double now = ImGui::GetTime();
        if (now - lastResourceSample_ < 1.0) {
            return;
        }
        lastResourceSample_ = now;
        const ResourceSample& sample = controller_->sampleResources();
        pushHistory(cpuHistory_, sample.cpuPercent);
        pushHistory(memoryHistory_, sample.memoryPercent);
        pushHistory(gpuHistory_, sample.gpuPercent);
    }

    static void pushHistory(std::vector<float>& history, const MeasuredValue& value) {
        if (!value.known) {
            // An unavailable metric leaves a gap in the graph rather than a zero
            // that would read as "idle" (TODO 206/207).
            return;
        }
        history.push_back(static_cast<float>(value.value));
        if (history.size() > 180) {
            history.erase(history.begin(), history.begin() + 60);
        }
    }

    // ---- state ----------------------------------------------------------------------

#ifdef MONOSECT_VELOPACK
    std::unique_ptr<updates::UpdateSession> updates_;
    updates::UpdateSnapshot updateState_;
    bool updateBlocked_ = false;
#endif
    Interaction motion_;
    Transition modeSlide_;
    Transition intro_;
    int homeFrame_ = -1;
    int queueFocus_ = 0;
    std::size_t timelineIndex_ = 0;
    int timelineFocus_ = -1;
    bool popupWasOpen_ = false;
    bool confirmExit_ = false;
    Panel sourcePanel_, runPanel_, mergePanel_, planPanel_, resultsPanel_;
    Panel technicalPanel_, historyPanel_, resourcesPanel_, logPanel_;
    Transition aboutFade_, helpFade_;
    GLFWwindow* window_ = nullptr;
    bool comInitialized_ = false;

    float leftWidth_ = 398.0f;
    float rightWidth_ = 352.0f;
    Appearance appearance_;
    bool imguiReady_ = false;
    std::string version_;
    std::filesystem::path executableDirectory_;
    std::filesystem::path toolsDirectory_;

    std::unique_ptr<FFprobeService> prober_;
    std::unique_ptr<EngineUiEngine> engine_;
    std::unique_ptr<UiController> controller_;
    vsm::TextureHandle logoTexture_;
    std::unique_ptr<BackgroundHardwareProbe> hardware_;
    std::unique_ptr<WatchFolder> watcher_;
    std::unique_ptr<WatchFolderSource> watchSource_;
    /// Written on the watcher's thread, read on the UI thread.
    std::mutex watchQueueMutex_;
    std::vector<std::string> watchedFiles_;
    /// The watched folder as UTF-8, which is what the watcher takes.  The buffer
    /// beside it is what ImGui edits, so the conversion is explicit rather than
    /// implicit in a cast.
    std::string watchFolder_;
    bool watchEnabled_ = false;
    bool watchSettling_ = false;
    float watchSettlingSlider_ = static_cast<float>(ReadinessSettings{}.settlingSeconds);
    std::string watchProblem_;

    std::jthread bootstrapThread_;
    std::atomic<bool> toolsReady_{false};
    std::atomic<bool> bootstrapRunning_{false};
    std::string bootstrapError_;
    std::string bootstrapStatus_;
    std::vector<std::string> bootstrapLog_;
    std::mutex bootstrapMutex_;
    std::string ffmpegPath_;
    std::string ffprobePath_;

    // Paths are held in 32768-byte buffers, not 512.  A 512-byte buffer is enough for
    // MAX_PATH and the folder dialog will happily fill it - but every one of these is
    // written with snprintf whose return value nobody checked, so a deeper path was
    // silently truncated and the truncated string was then handed to setOutputDirectory
    // as a folder that does not exist.  The failure showed up much later, as parts that
    // could not be written, with the path in the message a prefix of the real one.
    // 32768 is what the Win32 extended-length limit allows and what executableDirectory()
    // already uses for the same reason.
    static constexpr std::size_t kPathBufferSize = 32768;
    char outputDirectoryBuffer_[kPathBufferSize] = {};
    char namingBuffer_[256] = {};
    char sizeValueBuffer_[64] = {};
    char durationValueBuffer_[64] = {};
    char databaseBuffer_[kPathBufferSize] = {};
    // Long enough for MAX_PATH, which is what the folder dialog fills it with.
    char watchFolderBuffer_[kPathBufferSize] = {};
    char mergeOutputBuffer_[kPathBufferSize] = {};
    char mergeNameBuffer_[256] = {};
    bool mergeNameEdited_ = false;
    bool scrollMerge_ = false;
    std::size_t mergeIndex_ = 0;
    char historyFilter_[64] = {};
    const HelpTopic* lastTopic_ = nullptr;
    char helpQueryBuffer_[128] = {};
    int sizeUnitIndex_ = 1;
    bool sizeLimitEnabled_ = true;
    bool durationLimitEnabled_ = false;
    int preservationIndex_ = 1;
    bool maxPartsEnabled_ = false;
    int maxParts_ = 10;
    bool verifyDecode_ = false;
    bool lowPriority_ = false;
    bool threadOverride_ = false;
    int threads_ = 4;
    bool technical_ = false;
    bool showResources_ = false;
    bool showHistory_ = false;
    bool showLog_ = false;
    bool showAbout_ = false;
    bool logFollow_ = true;
    std::size_t logGeneration_ = 0;
    float logWidth_ = 0;
    std::vector<float> logOffsets_{0.0f};
    double lastResourceSample_ = 0.0;
    std::vector<float> cpuHistory_;
    std::vector<float> memoryHistory_;
    std::vector<float> gpuHistory_;
};

int runApplicationWindow(std::string appVersion, LaunchMode mode) {
    MainWindow window(appVersion.empty() ? std::string(MONOSECT_VERSION_STR) : std::move(appVersion));
    if (!window.initialize(mode)) {
        if (mode == LaunchMode::Interactive) {
            MessageBoxW(nullptr, L"MonoSect could not open its window.", L"MonoSect", MB_ICONERROR | MB_OK);
        }
        return 1;
    }
    return window.run(mode != LaunchMode::Interactive);
}

} // namespace monosect::ui
