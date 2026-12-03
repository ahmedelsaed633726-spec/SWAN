#include "Swan3DRenderer.h"
#include "SwanAgent.h"
#include "SwanHUD.h"
#include "SwanLicense.h"
#include "SwanMemory.h"
#include "SwanSecurity.h"
#include "SwanSystemController.h"
#include "SwanVoice.h"
#include "SwanLocalEngine.h"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

namespace {

std::filesystem::path exeDir() {
    wchar_t buf[MAX_PATH * 2] = {};
    const DWORD n             = GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    return n ? std::filesystem::path(buf).parent_path() : std::filesystem::current_path();
}

const ImWchar* glyphRanges() {
    static const ImWchar ranges[] = {0x0020, 0x00FF, 0x2000, 0x206F, 0x0600, 0x06FF, 0x0750,
                                     0x077F, 0xFB50, 0xFDFF, 0xFE70, 0xFEFF, 0};
    return ranges;
}

bool loadFonts(ImGuiIO& io) {
    const float size                   = 17.0f;
    const std::filesystem::path assets = exeDir() / L"assets" / L"fonts";
    wchar_t winDir[MAX_PATH]           = {};
    GetWindowsDirectoryW(winDir, MAX_PATH);
    const std::filesystem::path fonts        = std::filesystem::path(winDir) / L"Fonts";
    const std::filesystem::path candidates[] = {assets / L"Cairo-Regular.ttf", fonts / L"tahoma.ttf",
                                                fonts / L"segoeui.ttf", fonts / L"arial.ttf"};
    for (const auto& c : candidates) {
        std::error_code ec;
        if (!std::filesystem::exists(c, ec))
            continue;
        const std::string path = swan::util::toUtf8(c.wstring());
        if (io.Fonts->AddFontFromFileTTF(path.c_str(), size, nullptr, glyphRanges()))
            return true;
    }
    io.Fonts->AddFontDefault();
    return false;
}

// ---------------------------------------------------------------------------------------------------------------
//  Alt + X  (global hotkey)
//
//  Primary path: SwanVoice.h registers Alt+X with RegisterHotKey on its OWN message thread and pumps WM_HOTKEY
//  with a PeekMessage loop there. That thread keeps working while the SWAN window is in the background or
//  minimized and while the UI thread is busy rendering. (RegisterHotKey fails if the same key is registered twice
//  in a process, so the hotkey is deliberately registered in exactly one place.)
//
//  Safety net (below): if Windows refuses the registration because ANOTHER application already owns Alt+X, the
//  main loop watches the keyboard state instead, so Alt+X still starts / stops listening.
// ---------------------------------------------------------------------------------------------------------------
struct AltXFallback {
    std::thread worker;
    std::atomic<bool> busy{false};
    bool wasDown        = false;
    ULONGLONG startedAt = GetTickCount64();

    void poll() {
        if (swan::voice::Voice().hotkeyActive())
            return; // RegisterHotKey is working: nothing to do
        if (GetTickCount64() - startedAt < 3000)
            return; // give the hotkey thread time to register first
        const bool down = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 && (GetAsyncKeyState('X') & 0x8000) != 0;
        if (down && !wasDown && !busy.exchange(true)) {
            if (worker.joinable())
                worker.join();
            worker = std::thread([this] { // starting the mic can take a moment: never on the UI thread
                try {
                    swan::voice::Voice().toggleCall();
                } catch (...) {
                }
                busy = false;
            });
        }
        wasDown = down;
    }
    void join() {
        if (worker.joinable())
            worker.join();
    }
};

// ---------------------------------------------------------------------------------------------------------------
//  Frame pacing: 60 FPS while the window is in use, 15 FPS when it is minimized / hidden / not focused.
//  Uses a high-resolution waitable timer (Windows 10 1803+), falling back to Sleep(), so the CPU idles between
//  frames.
// ---------------------------------------------------------------------------------------------------------------
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
class FramePacer {
  public:
    FramePacer() {
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    ~FramePacer() {
        if (timer_)
            CloseHandle(timer_);
    }
    FramePacer(const FramePacer&)            = delete;
    FramePacer& operator=(const FramePacer&) = delete;

    void wait(double seconds) const {
        if (seconds <= 0.0005)
            return;
        if (timer_) {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>(seconds * 1e7);
            if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer_, 100);
                return;
            }
        }
        Sleep(static_cast<DWORD>(seconds * 1000.0));
    }

  private:
    HANDLE timer_ = nullptr;
};

void shutdownServices() {
    swan::voice::Voice().shutdown();
    swan::agent::Agent().stop();
    swan::sys::System().stop();
    swan::mem::Memory().shutdown();
    swan::security::Security().shutdown();
    swan::Licenses().flush();
}

} // namespace

static void swanFixWorkingDirectory() {
    wchar_t exePath[MAX_PATH] = {0};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0)
        return;
    std::filesystem::path probe = std::filesystem::path(exePath).parent_path();
    for (int i = 0; i < 5; ++i) {
        if (std::filesystem::exists(probe / L"assets") && std::filesystem::exists(probe / L"src")) {
            SetCurrentDirectoryW(probe.c_str());
            return;
        }
        if (!probe.has_parent_path() || probe == probe.parent_path())
            break;
        probe = probe.parent_path();
    }
    if (std::filesystem::exists(L"D:\\swan\\assets")) {
        SetCurrentDirectoryW(L"D:\\swan");
    }
}

int main() {
    swanFixWorkingDirectory();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    swan::local_engine::forceVolume100();
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);

    swan::Licenses().initialize();
    if (swan::security::Security().initialize() != swan::security::SecError::None) {
        MessageBoxW(nullptr, L"SWAN's security module failed to start. SWAN will not run without it.", L"SWAN",
                    MB_ICONERROR);
        CoUninitialize();
        return 2;
    }
    swan::security::Security().startFreezeWatcher();
    swan::mem::Memory().initialize();
    swan::ai::Gemini().load();
    swan::voice::Voice().loadPreferences();   // also pre-loads the Whisper model and registers Alt+X
    swan::voice::Voice().startGlobalHotkey(); // idempotent: makes the hotkey registration explicit
    swan::sys::System().start();
    swan::agent::Agent().start();
    swan::agent::Agent().attachVoice();

    if (!glfwInit()) {
        MessageBoxW(nullptr, L"GLFW failed to initialise.", L"SWAN", MB_ICONERROR);
        shutdownServices();
        CoUninitialize();
        return 3;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
    glfwWindowHint(GLFW_SAMPLES, 2);
    glfwWindowHint(GLFW_DEPTH_BITS, 24);

    int wx = 0, wy = 0, ww = 1600, wh = 900;
    if (GLFWmonitor* mon = glfwGetPrimaryMonitor())
        glfwGetMonitorWorkarea(mon, &wx, &wy, &ww, &wh);
    GLFWwindow* window = glfwCreateWindow(ww, wh, "SWAN - Cygnus OS Copilot", nullptr, nullptr);
    if (!window) {
        MessageBoxW(nullptr, L"SWAN needs OpenGL 3.3. Please update your graphics driver.", L"SWAN", MB_ICONERROR);
        glfwTerminate();
        shutdownServices();
        CoUninitialize();
        return 4;
    }
    glfwSetWindowPos(window, wx, wy);
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    swan::gfx::Renderer renderer;
    if (!renderer.init()) {
        const std::wstring msg =
            L"The 3D renderer could not start:\n" + swan::util::fromUtf8(renderer.lastError());
        MessageBoxW(nullptr, msg.c_str(), L"SWAN", MB_ICONERROR);
        glfwDestroyWindow(window);
        glfwTerminate();
        shutdownServices();
        CoUninitialize();
        return 5;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io    = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    loadFonts(io);
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 330");

    swan::ui::SwanHudApp hud;
    hud.init(window, &renderer);

    AltXFallback altX;
    FramePacer pacer;
    double last = glfwGetTime();
    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();
        altX.poll(); // also runs while the window is minimized
        if (glfwGetWindowAttrib(window, GLFW_ICONIFIED)) {
            Sleep(50);
            continue;
        }
        const double now = glfwGetTime(); // start of this frame (also used for pacing below)
        const float dt   = static_cast<float>(std::min(0.1, now - last));
        last             = now;

        int fbW = 0, fbH = 0, winW = 0, winH = 0;
        glfwGetFramebufferSize(window, &fbW, &fbH);
        glfwGetWindowSize(window, &winW, &winH);
        if (fbW <= 0 || fbH <= 0 || winW <= 0 || winH <= 0) {
            Sleep(50); // zero-sized window: do not spin
            continue;
        }

        renderer.render(hud.sceneFrame(fbW, fbH, winW, winH, now, dt));

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        hud.drawUi(dt);
        ImGui::Render();
        glViewport(0, 0, fbW, fbH);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        glfwSwapBuffers(window);

        // GLFW_VISIBLE / GLFW_ICONIFIED / GLFW_FOCUSED are IsWindowVisible / IsIconic / the foreground-window
        // state.
        const bool inUse = glfwGetWindowAttrib(window, GLFW_VISIBLE) &&
                           !glfwGetWindowAttrib(window, GLFW_ICONIFIED) &&
                           glfwGetWindowAttrib(window, GLFW_FOCUSED);
        pacer.wait((inUse ? 1.0 / 60.0 : 1.0 / 10.0) - (glfwGetTime() - now));
    }

    altX.join();
    hud.shutdown(); // stops the live-graph sampler before the services it reads go away
    shutdownServices();
    renderer.shutdown();
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    CoUninitialize();
    return 0;
}
