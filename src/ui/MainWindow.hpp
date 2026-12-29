// MonoSect — the application window (Windows only).
//
// This file draws.  Every decision it makes is a call into UiController, which is
// platform-neutral and unit-tested on the development machine
// (tests/core/UiControllerTests.cpp).  The rule that keeps the interface honest is
// that no string is composed here: status text, limit explanations, progress and
// verification wording all come from UiModel, and the tooltips come from
// HelpContent.  A drawing bug can look wrong; it cannot claim that a part was
// verified when it was not.
//
// Windows-only: this translation unit uses GLFW + OpenGL 3.3 + ImGui and the
// Win32 common dialogs.  It is built only by the `MonoSect` target, which the
// CMake configuration refuses to configure on a compiler that is not MinGW-w64
// g++ or MSVC.  It cannot be compiled or tested in a Linux environment; see
// the Windows build, which is the only configuration that compiles it.
#pragma once

#include <string>

namespace monosect::ui {

/// Both test modes render the home, Technical, merge and About views in a hidden
/// window. Only FirstRunTest allows setup to install missing tools.
enum class LaunchMode { Interactive, OfflineTest, FirstRunTest };

[[nodiscard]] int runApplicationWindow(std::string appVersion, LaunchMode mode);

} // namespace monosect::ui
