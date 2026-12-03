// ============================================================================
//  SwanHUD.h  -  Project SWAN : frameless full-screen glassmorphism HUD (Dear ImGui)
//
//  Tabs   Command Center | Drives & Files | Monitor | Constellation | Protected Zones | Guide | Settings
//  Modes  Simple Mode (big friendly cards) / Tactical HUD (gauges, queues, data-structure views)
//  Voice  hands-free call button, live silence countdown ring + bar, mic level, LIVE SPEECH SUBTITLE bar, Alt+X
//  hint Live   Monitor tab + side-panel mini monitor: RAM graph (2 min), usage bar + graph for EVERY drive, top-3
//  memory programs First run: "Protected Zones" setup wizard (freeze in place - nothing is ever moved to a vault)
//
//  Threading: everything here runs on the UI thread and only READS cached/thread-safe state.
//  Long work (scans, cleanups, network) goes through SwanAgent / SwanSystemController workers.
//  Arabic: text is shaped per LINE after word-wrapping the logical string (SwanLocalization.h).
// ============================================================================
#pragma once

#include "Swan3DRenderer.h"
#include "SwanAgent.h"
#include "SwanGuide.h"
#include "SwanLicense.h"
#include "SwanLocalization.h"
#include "SwanMemory.h"
#include "SwanSecurity.h"
#include "SwanSystemController.h"
#include "SwanVoice.h"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <shobjidl.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace swan::ui {

namespace sec              = swan::security;
namespace mem              = swan::mem;
namespace sys              = swan::sys;
namespace ag               = swan::agent;
namespace vo               = swan::voice;

inline constexpr float kPi = 3.14159265358979f;

inline ImU32 col32(float r, float g, float b, float a = 1.0f) {
    return ImGui::ColorConvertFloat4ToU32(ImVec4(r, g, b, a));
}
inline ImU32 col32(const ImVec4& c, float a = -1.0f) {
    return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, a < 0 ? c.w : a));
}

inline std::string fmtBytes(uint64_t b) {
    char buf[48];
    if (b >= (1ull << 40))
        std::snprintf(buf, sizeof buf, "%.2f TB", static_cast<double>(b) / (1ull << 40));
    else if (b >= (1ull << 30))
        std::snprintf(buf, sizeof buf, "%.1f GB", static_cast<double>(b) / (1ull << 30));
    else if (b >= (1ull << 20))
        std::snprintf(buf, sizeof buf, "%.0f MB", static_cast<double>(b) / (1ull << 20));
    else
        std::snprintf(buf, sizeof buf, "%.0f KB", static_cast<double>(b) / 1024.0);
    return buf;
}

// Native Windows folder / file picker (blocks the UI thread while open - that is what a modal dialog is).
inline std::wstring pickPath(bool folder) {
    std::wstring out;
    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) &&
        dlg) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : 0));
        if (SUCCEEDED(dlg->Show(nullptr))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                PWSTR p = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                    out = p;
                    CoTaskMemFree(p);
                }
                item->Release();
            }
        }
        dlg->Release();
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------------------------
//  LiveMonitor: background sampler for the live graphs.
//   * RAM        every 500 ms  (GlobalMemoryStatusEx)                      -> 2 minutes of history
//   * ALL drives every 3 s     (C:, D:, USB, network ... via System().drives()) -> 6 minutes of history per drive
//   * top-3 memory programs every 3 s (same process-group logic the agent uses for "مستخدم كام رام")
//  Everything slow (network drives that sleep, process enumeration) happens here, never on the UI thread.
// ---------------------------------------------------------------------------------------------------------------------
class LiveMonitor {
  public:
    static constexpr size_t kRamPoints   = 240; // 240 x 0.5 s = 2 min
    static constexpr size_t kDrivePoints = 120; // 120 x 3 s  = 6 min

    struct DriveRow {
        sys::DriveInfo info;
        std::vector<float> usage; // 0..1 used fraction, oldest first
    };
    struct Snapshot {
        std::vector<DriveRow> drives;
        std::vector<float> ram; // 0..1, oldest first
        double ramUsedGB = 0, ramTotalGB = 0, ramAvailGB = 0;
        int ramPercent = 0;
        std::vector<ag::procs::Group> top;
        uint64_t version = 0;
    };

    LiveMonitor()                              = default;
    LiveMonitor(const LiveMonitor&)            = delete;
    LiveMonitor& operator=(const LiveMonitor&) = delete;
    ~LiveMonitor() { stop(); }

    void start() {
        std::lock_guard<std::mutex> lk(ctl_);
        if (th_.joinable())
            return;
        {
            std::lock_guard<std::mutex> lk2(m_);
            quit_ = false;
        }
        th_ = std::thread([this] { run(); });
    }
    void stop() {
        {
            std::lock_guard<std::mutex> lk(m_);
            quit_ = true;
        }
        cv_.notify_all();
        std::thread t;
        {
            std::lock_guard<std::mutex> lk(ctl_);
            t = std::move(th_);
        }
        if (t.joinable())
            t.join();
    }
    Snapshot snapshot() const {
        std::lock_guard<std::mutex> lk(m_);
        return snap_;
    }

  private:
    void run() {
        uint64_t tick    = 0;
        bool wasIndexing = false;
        std::unique_lock<std::mutex> lk(m_);
        while (!quit_) {
            lk.unlock();
            try {
                { // whole-PC index just finished (Running -> anything else): release the extra RAM immediately
                    const bool indexing =
                        sys::System().indexProgress().state == sys::IndexProgress::State::Running;
                    if (wasIndexing && !indexing)
                        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
                    wasIndexing = indexing;
                }
                sampleRam();
                if (tick % 6 == 0)
                    sampleDrives();
                if (tick % 6 == 3 || tick == 0)
                    sampleTop();
            } catch (...) {
            }
            ++tick;
            lk.lock();
            cv_.wait_for(lk, std::chrono::milliseconds(500), [this] { return quit_; });
        }
    }

    void sampleRam() {
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (!GlobalMemoryStatusEx(&ms) || ms.ullTotalPhys == 0)
            return;
        const double gb    = 1024.0 * 1024.0 * 1024.0;
        const double total = static_cast<double>(ms.ullTotalPhys) / gb,
                     avail = static_cast<double>(ms.ullAvailPhys) / gb;
        const float frac =
            static_cast<float>(1.0 - static_cast<double>(ms.ullAvailPhys) / static_cast<double>(ms.ullTotalPhys));
        std::lock_guard<std::mutex> lk(m_);
        snap_.ramTotalGB = total;
        snap_.ramAvailGB = avail;
        snap_.ramUsedGB  = total - avail;
        snap_.ramPercent = static_cast<int>(ms.dwMemoryLoad);
        snap_.ram.push_back(frac);
        if (snap_.ram.size() > kRamPoints)
            snap_.ram.erase(snap_.ram.begin(),
                            snap_.ram.begin() + static_cast<std::ptrdiff_t>(snap_.ram.size() - kRamPoints));
        ++snap_.version;
    }

    void sampleDrives() {
        const std::vector<sys::DriveInfo> now =
            sys::System().drives(); // may block on a sleeping network drive: fine, we are not the UI thread
        std::lock_guard<std::mutex> lk(m_);
        std::vector<DriveRow> rows;
        for (const auto& d : now) {
            DriveRow row;
            row.info = d;
            for (const auto& old : snap_.drives)
                if (old.info.letter == d.letter) {
                    row.usage = old.usage;
                    break;
                }
            const float used = d.totalBytes ? 1.0f - static_cast<float>(static_cast<double>(d.freeBytes) /
                                                                        static_cast<double>(d.totalBytes))
                                            : 0.0f;
            row.usage.push_back(used);
            if (row.usage.size() > kDrivePoints)
                row.usage.erase(row.usage.begin(),
                                row.usage.begin() + static_cast<std::ptrdiff_t>(row.usage.size() - kDrivePoints));
            rows.push_back(std::move(row));
        }
        snap_.drives = std::move(rows); // a drive that was unplugged simply disappears
        ++snap_.version;
    }

    void sampleTop() {
        std::vector<ag::procs::Group> t = ag::procs::topConsumers(3);
        std::lock_guard<std::mutex> lk(m_);
        snap_.top = std::move(t);
        ++snap_.version;
    }

    mutable std::mutex m_, ctl_;
    std::condition_variable cv_;
    std::thread th_;
    bool quit_ = false;
    Snapshot snap_;
};

class SwanHudApp {
  public:
    ~SwanHudApp() { monitor_.stop(); }

    // ------------------------------------------------------------------------
    //  Setup
    // ------------------------------------------------------------------------
    void init(GLFWwindow* window, gfx::Renderer* renderer) {
        window_   = window;
        renderer_ = renderer;
        applyTheme();
        std::memset(inputBuf_, 0, sizeof inputBuf_);
        std::memset(searchBuf_, 0, sizeof searchBuf_);
        std::memset(zonePathBuf_, 0, sizeof zonePathBuf_);
        std::memset(keyBuf_, 0, sizeof keyBuf_);
        std::memset(licBuf_, 0, sizeof licBuf_);
        showWizard_ = !sys::System().firstRunDone();
        if (!showWizard_)
            sys::System().startIndexing(); // never scan before the user chose Protected Zones
        banner_    = "SWAN online";
        autoMicUi_ = swan::local_engine::g_autoMicLevel.load();
        monitor_.start(); // RAM / all-drive / top-3 sampler (never blocks the UI thread)
    }

    // Call before the services shut down (the sampler uses System() and the process list).
    void shutdown() { monitor_.stop(); }

    // ------------------------------------------------------------------------
    //  Scene parameters for the 3D renderer (called BEFORE ImGui::NewFrame)
    // ------------------------------------------------------------------------
    gfx::Frame sceneFrame(int fbW, int fbH, int winW, int winH, double now, float dt) {
        winW_             = static_cast<float>(winW);
        winH_             = static_cast<float>(winH);
        const float scale = winW > 0 ? static_cast<float>(fbW) / static_cast<float>(winW) : 1.0f;
        const Layout L    = computeLayout(winW_, winH_);

        gfx::Frame f;
        f.fbWidth      = fbW;
        f.fbHeight     = fbH;
        f.contentScale = scale;
        f.time         = static_cast<float>(now);
        f.dt           = dt;

        float vx, vy, vw, vh;
        if (tab_ == 0) {
            vx = L.left;
            vy = L.top;
            vw = winW_ - L.left - L.right;
            vh = winH_ - L.top - L.bottom;
        } else {
            vx = 0;
            vy = L.top;
            vw = winW_;
            vh = winH_ - L.top;
        }
        f.view.x               = static_cast<int>(vx * scale);
        f.view.w               = std::max(1, static_cast<int>(vw * scale));
        f.view.h               = std::max(1, static_cast<int>(vh * scale));
        f.view.y               = static_cast<int>((winH_ - (vy + vh)) * scale); // OpenGL: origin bottom-left

        const vo::CallState st = vo::Voice().state();
        float audio            = std::min(1.0f, vo::Voice().level() * 5.0f);
        if (st == vo::CallState::Speaking || vo::Voice().speakingNow())
            audio = 0.35f + 0.25f * std::sin(static_cast<float>(now) * 9.0f);
        f.audio     = std::max(0.0f, audio);
        f.cpu       = static_cast<float>(tel_.cpuPercent / 100.0);
        f.ram       = static_cast<float>(tel_.ramPercent / 100.0);
        f.disk      = tel_.totalDiskGB
                          ? 1.0f - static_cast<float>(tel_.freeDiskGB) / static_cast<float>(tel_.totalDiskGB)
                          : 0.0f;
        f.countdown = vo::Voice().countdownFraction();
        f.scene     = (tab_ == 2) ? gfx::Scene::Constellation : gfx::Scene::Core;
        switch (st) {
        case vo::CallState::Listening:
            f.mood = gfx::Mood::Listening;
            break;
        case vo::CallState::Hearing:
            f.mood = gfx::Mood::Hearing;
            break;
        case vo::CallState::Transcribing:
        case vo::CallState::Thinking:
            f.mood = gfx::Mood::Thinking;
            break;
        case vo::CallState::Speaking:
            f.mood = gfx::Mood::Speaking;
            break;
        default:
            f.mood = gfx::Mood::Idle;
            break;
        }
        currentScene_ = f.scene;
        return f;
    }

    // ------------------------------------------------------------------------
    //  The UI (called between ImGui::NewFrame and ImGui::Render)
    // ------------------------------------------------------------------------
    void drawUi(float dt) {
        time_ += dt;
        swan::Licenses().tick();
        tel_ = sys::System().telemetry();
        mon_ = monitor_.snapshot(); // graphs: RAM history, every drive, top-3 memory programs
        if (time_ - drivesAt_ > 1.0) {
            drives_.clear();
            for (const auto& row : mon_.drives)
                drives_.push_back(row.info); // the Explorer tab reads this copy (no drive I/O on the UI thread)
            drivesAt_ = time_;
        }
        if (time_ - statsAt_ > 1.0) {
            stats_   = mem::Memory().stats();
            chain_   = mem::Memory().longestChain();
            statsAt_ = time_;
        }
        const Layout L = computeLayout(ImGui::GetIO().DisplaySize.x, ImGui::GetIO().DisplaySize.y);
        // Constellation stays accessible in both Simple and Tactical modes

        updateWindowDrag();
        handleSceneInput(L);

        drawTopBar(L);
        switch (tab_) {
        case 0:
            drawCommandCenter(L);
            break;
        case 1:
            drawExplorerTab(L);
            break;
        case 6:
            drawMonitorTab(L);
            break;
        case 2:
            drawConstellationTab(L);
            break;
        case 3:
            drawZonesTab(L);
            break;
        case 4:
            drawGuideTab(L);
            break;
        case 5:
            drawSettingsTab(L);
            break;
        default:
            break;
        }
        drawBottomBar(L);
        drawLiveSubtitle(L); // the live speech bar: visible on every tab while a call is on
        if (tab_ == 0)
            drawVoiceRing(L);
        drawModals(L);
    }

  private:
    struct Layout {
        float W = 0, H = 0, top = 60, bottom = 62, left = 350, right = 390;
    };
    Layout computeLayout(float W, float H) const {
        Layout L;
        L.W     = W;
        L.H     = H;
        L.left  = simple_ ? 330.0f : 360.0f;
        L.right = 390.0f;
        return L;
    }

    // ---- small helpers ---------------------------------------------------------------------------
    std::string T(const char* en, const char* ar) const { return loc::tr(en, ar, arabic_); }
    static std::string S(const std::string& logical) { return loc::shapeForImGui(logical); }
    std::string Lg(const char* en, const char* ar) const { return arabic_ ? ar : en; }

    static const ImVec4& cyan() {
        static const ImVec4 c(0.0f, 0.94f, 1.0f, 1.0f);
        return c;
    }
    static const ImVec4& crimson() {
        static const ImVec4 c(1.0f, 0.0f, 0.333f, 1.0f);
        return c;
    }
    static const ImVec4& violet() {
        static const ImVec4 c(0.55f, 0.45f, 1.0f, 1.0f);
        return c;
    }
    static const ImVec4& dimText() {
        static const ImVec4 c(0.66f, 0.76f, 0.86f, 1.0f);
        return c;
    }

    void applyTheme() {
        ImGuiStyle& st               = ImGui::GetStyle();
        st.WindowRounding            = 10.0f;
        st.FrameRounding             = 7.0f;
        st.GrabRounding              = 7.0f;
        st.ScrollbarRounding         = 8.0f;
        st.PopupRounding             = 10.0f;
        st.FrameBorderSize           = 0.0f;
        st.ItemSpacing               = ImVec2(8.0f, 7.0f);
        st.FramePadding              = ImVec2(10.0f, 6.0f);
        ImVec4* c                    = st.Colors;
        c[ImGuiCol_Text]             = ImVec4(0.90f, 0.96f, 1.0f, 1.0f);
        c[ImGuiCol_TextDisabled]     = ImVec4(0.50f, 0.58f, 0.66f, 1.0f);
        c[ImGuiCol_WindowBg]         = ImVec4(0.027f, 0.027f, 0.043f, 0.80f);
        c[ImGuiCol_PopupBg]          = ImVec4(0.035f, 0.040f, 0.060f, 0.97f);
        c[ImGuiCol_Border]           = ImVec4(0.0f, 0.94f, 1.0f, 0.28f);
        c[ImGuiCol_FrameBg]          = ImVec4(0.0f, 0.94f, 1.0f, 0.07f);
        c[ImGuiCol_FrameBgHovered]   = ImVec4(0.0f, 0.94f, 1.0f, 0.14f);
        c[ImGuiCol_FrameBgActive]    = ImVec4(0.0f, 0.94f, 1.0f, 0.20f);
        c[ImGuiCol_Button]           = ImVec4(0.0f, 0.94f, 1.0f, 0.12f);
        c[ImGuiCol_ButtonHovered]    = ImVec4(0.0f, 0.94f, 1.0f, 0.27f);
        c[ImGuiCol_ButtonActive]     = ImVec4(0.0f, 0.94f, 1.0f, 0.40f);
        c[ImGuiCol_Header]           = ImVec4(0.0f, 0.94f, 1.0f, 0.12f);
        c[ImGuiCol_HeaderHovered]    = ImVec4(0.0f, 0.94f, 1.0f, 0.24f);
        c[ImGuiCol_HeaderActive]     = ImVec4(0.0f, 0.94f, 1.0f, 0.34f);
        c[ImGuiCol_Separator]        = ImVec4(0.0f, 0.94f, 1.0f, 0.22f);
        c[ImGuiCol_ScrollbarBg]      = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
        c[ImGuiCol_ScrollbarGrab]    = ImVec4(0.0f, 0.94f, 1.0f, 0.30f);
        c[ImGuiCol_CheckMark]        = cyan();
        c[ImGuiCol_SliderGrab]       = cyan();
        c[ImGuiCol_PlotHistogram]    = cyan();
        c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.65f);
    }

    static constexpr ImGuiWindowFlags kPanelFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus;

    bool beginPanel(const char* name, ImVec2 pos, ImVec2 size, float alpha = 0.74f) {
        ImGui::SetNextWindowPos(pos);
        ImGui::SetNextWindowSize(size);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.024f, 0.027f, 0.048f, alpha));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
        const bool ok = ImGui::Begin(name, nullptr, kPanelFlags);
        if (ok) {
            ImDrawList* dl    = ImGui::GetWindowDrawList();
            const ImVec2 a    = pos, b(pos.x + size.x, pos.y + size.y);
            const float tk    = 11.0f;
            const ImU32 cTick = col32(cyan(), 0.78f);
            dl->AddLine(a, ImVec2(a.x + tk, a.y), cTick, 2.0f);
            dl->AddLine(a, ImVec2(a.x, a.y + tk), cTick, 2.0f);
            dl->AddLine(ImVec2(b.x, a.y), ImVec2(b.x - tk, a.y), cTick, 2.0f);
            dl->AddLine(ImVec2(b.x, a.y), ImVec2(b.x, a.y + tk), cTick, 2.0f);
            dl->AddLine(ImVec2(a.x, b.y), ImVec2(a.x + tk, b.y), cTick, 2.0f);
            dl->AddLine(ImVec2(a.x, b.y), ImVec2(a.x, b.y - tk), cTick, 2.0f);
            dl->AddLine(b, ImVec2(b.x - tk, b.y), cTick, 2.0f);
            dl->AddLine(b, ImVec2(b.x, b.y - tk), cTick, 2.0f);
        }
        return ok;
    }
    void endPanel() {
        ImGui::End();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(1);
    }

    void heading(const std::string& text) {
        ImGui::PushStyleColor(ImGuiCol_Text, cyan());
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopStyleColor();
        ImGui::Separator();
    }

    // Wrap the LOGICAL string by words, shape each line, right-align Arabic lines.
    void paragraph(const std::string& logical, const ImVec4& col, float widthOverride = 0.0f) {
        const float width = widthOverride > 0 ? widthOverride : ImGui::GetContentRegionAvail().x;
        bool rtl          = false;
        for (uint32_t cp : loc::utf8ToCodepoints(logical))
            if (loc::isArabicCp(cp)) {
                rtl = true;
                break;
            }
        std::vector<std::string> words;
        std::string cur;
        for (char c : logical) {
            if (c == ' ' || c == '\n') {
                if (!cur.empty())
                    words.push_back(cur);
                cur.clear();
            } else
                cur.push_back(c);
        }
        if (!cur.empty())
            words.push_back(cur);
        std::string line;
        auto flush = [&] {
            if (line.empty())
                return;
            const std::string s = S(line);
            if (rtl)
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                                     std::max(0.0f, width - ImGui::CalcTextSize(s.c_str()).x));
            ImGui::TextColored(col, "%s", s.c_str());
            line.clear();
        };
        for (const auto& w : words) {
            const std::string trial = line.empty() ? w : line + " " + w;
            if (!line.empty() && ImGui::CalcTextSize(S(trial).c_str()).x > width) {
                flush();
                line = w;
            } else
                line = trial;
        }
        flush();
    }

    bool bigCard(const char* id, const std::string& title, const std::string& sub, const ImVec4& accent, float h) {
        const ImVec2 p     = ImGui::GetCursorScreenPos();
        const float w      = ImGui::GetContentRegionAvail().x;
        const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
        const bool hov     = ImGui::IsItemHovered();
        ImDrawList* dl     = ImGui::GetWindowDrawList();
        const ImU32 cTop   = col32(accent, hov ? 0.26f : 0.14f);
        const ImU32 cBot   = col32(0.02f, 0.03f, 0.06f, hov ? 0.72f : 0.55f);
        dl->AddRectFilledMultiColor(p, ImVec2(p.x + w, p.y + h), cTop, cTop, cBot, cBot);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), col32(accent, hov ? 0.98f : 0.50f), 10.0f, 0, hov ? 1.8f : 1.2f);
        const float barX = arabic_ ? (p.x + w - 5.0f) : (p.x + 1.0f);
        dl->AddRectFilled(ImVec2(barX, p.y + 10.0f), ImVec2(barX + 4.0f, p.y + h - 10.0f),
                          col32(accent, hov ? 1.0f : 0.75f), 2.0f);
        const float fs = ImGui::GetFontSize();
        const float tw = ImGui::CalcTextSize(title.c_str()).x * 1.32f;
        const float tx = arabic_ ? p.x + w - 18.0f - tw : p.x + 18.0f;
        dl->AddText(ImGui::GetFont(), fs * 1.32f, ImVec2(tx, p.y + 13.0f), col32(1, 1, 1, 1), title.c_str());
        const float sw = ImGui::CalcTextSize(sub.c_str()).x;
        const float sx = arabic_ ? p.x + w - 18.0f - sw : p.x + 18.0f;
        dl->AddText(ImVec2(sx, p.y + h - fs - 13.0f), col32(0.75f, 0.85f, 0.95f, 0.95f), sub.c_str());
        return clicked;
    }

    static void drawPadlock(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
        dl->AddRectFilled(ImVec2(c.x - s * 0.5f, c.y - s * 0.05f), ImVec2(c.x + s * 0.5f, c.y + s * 0.5f), col,
                          2.0f);
        dl->PathArcTo(ImVec2(c.x, c.y - s * 0.05f), s * 0.32f, kPi, kPi * 2.0f, 12);
        dl->PathStroke(col, 0, 1.8f);
    }

    void arcGauge(ImDrawList* dl, ImVec2 c, float r, float frac, const ImVec4& col, const std::string& label,
                  const std::string& value) {
        const float a0 = kPi * 0.75f, a1 = kPi * 2.25f;
        frac = std::max(0.0f, std::min(1.0f, frac));
        dl->PathArcTo(c, r, a0, a1, 40);
        dl->PathStroke(col32(1, 1, 1, 0.10f), 0, 7.0f);
        if (frac > 0.003f) {
            dl->PathArcTo(c, r, a0, a0 + (a1 - a0) * frac, 40);
            dl->PathStroke(col32(col), 0, 7.0f);
        }
        for (int i = 0; i <= 10; ++i) {
            const float a = a0 + (a1 - a0) * static_cast<float>(i) / 10.0f;
            dl->AddLine(ImVec2(c.x + std::cos(a) * (r + 7.0f), c.y + std::sin(a) * (r + 7.0f)),
                        ImVec2(c.x + std::cos(a) * (r + 11.0f), c.y + std::sin(a) * (r + 11.0f)),
                        col32(col, 0.45f), 1.0f);
        }
        const ImVec2 vs = ImGui::CalcTextSize(value.c_str());
        dl->AddText(ImVec2(c.x - vs.x * 0.5f, c.y - vs.y * 0.6f), col32(1, 1, 1, 1), value.c_str());
        const ImVec2 ls = ImGui::CalcTextSize(label.c_str());
        dl->AddText(ImVec2(c.x - ls.x * 0.5f, c.y + r * 0.62f), col32(dimText()), label.c_str());
    }

    // ---- window chrome: drag + scene input ------------------------------------------------------------
    void updateWindowDrag() {
        if (!window_)
            return;
        if (dragging_) {
            if (!ImGui::IsMouseDown(0)) {
                dragging_ = false;
                return;
            }
            double cx = 0, cy = 0;
            glfwGetCursorPos(window_, &cx, &cy);
            int wx = 0, wy = 0;
            glfwGetWindowPos(window_, &wx, &wy);
            glfwSetWindowPos(window_, wx + static_cast<int>(cx - dragOffX_),
                             wy + static_cast<int>(cy - dragOffY_));
        }
    }
    void beginDragIfRequested() {
        if (ImGui::IsWindowHovered() && !ImGui::IsAnyItemHovered() && ImGui::IsMouseClicked(0) && window_) {
            glfwGetCursorPos(window_, &dragOffX_, &dragOffY_);
            dragging_ = true;
        }
    }

    void handleSceneInput(const Layout& L) {
        ImGuiIO& io = ImGui::GetIO();
        if (!renderer_ || io.WantCaptureMouse || showWizard_ || showPro_)
            return;
        const ImVec2 m = io.MousePos;
        bool inScene   = false;
        if (tab_ == 0)
            inScene = m.x > L.left && m.x < L.W - L.right && m.y > L.top && m.y < L.H - L.bottom;
        else if (tab_ == 2)
            inScene = m.y > L.top && m.y < L.H - L.bottom;
        if (!inScene)
            return;
        if (ImGui::IsMouseDragging(0, 2.0f))
            renderer_->orbit(currentScene_, io.MouseDelta.x, io.MouseDelta.y);
        if (io.MouseWheel != 0.0f)
            renderer_->zoom(currentScene_, io.MouseWheel);
        if (ImGui::IsMouseDoubleClicked(0))
            renderer_->resetCamera(currentScene_);
    }

    // ---- top bar -----------------------------------------------------------------------------------------------
    bool tabButton(const std::string& label, bool active) {
        ImGui::PushStyleColor(ImGuiCol_Button,
                              active ? ImVec4(0.0f, 0.94f, 1.0f, 0.26f) : ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, active ? ImVec4(1, 1, 1, 1) : dimText());
        const bool clicked = ImGui::Button(label.c_str());
        ImGui::PopStyleColor(2);
        if (active) {
            const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddLine(ImVec2(a.x + 6, b.y + 1), ImVec2(b.x - 6, b.y + 1), col32(cyan()),
                                                2.0f);
        }
        return clicked;
    }

    void drawTopBar(const Layout& L) {
        beginPanel("##swan_top", ImVec2(0, 0), ImVec2(L.W, L.top), 0.90f);
        ImGui::SetCursorPos(ImVec2(18, 16));
        ImGui::PushStyleColor(ImGuiCol_Text, cyan());
        ImGui::TextUnformatted("S W A N");
        ImGui::PopStyleColor();
        ImGui::SameLine(0, 22);
        struct Tab {
            int id;
            const char* en;
            const char* ar;
            bool tacticalOnly;
        };
        const Tab tabs[] = {{0, "Command", "الرئيسية", false},
                            {1, "Drives & Files", "الملفات والدرايفات", false},
                            {6, "Monitor", "المراقبة", false},
                            {2, "Constellation", "الكوكبة", false},
                            {3, "Protected Zones", "المناطق المحمية", false},
                            {4, "Guide", "الدليل", false},
                            {5, "Settings", "الإعدادات", false}};
        ImGui::SetCursorPosY(11);
        for (const auto& t : tabs) {
            if (t.tacticalOnly && simple_)
                continue;
            if (tabButton(T(t.en, t.ar) + "##tab" + std::to_string(t.id), tab_ == t.id))
                tab_ = t.id;
            ImGui::SameLine();
        }

        // right side (absolute positions)
        float x    = L.W - 14.0f;
        auto place = [&](float w) {
            x -= w;
            ImGui::SetCursorPos(ImVec2(x, 11));
            x -= 8.0f;
        };
        place(34);
        if (ImGui::Button("X##close", ImVec2(34, 0)) && window_)
            glfwSetWindowShouldClose(window_, GLFW_TRUE);
        place(34);
        if (ImGui::Button("[]##max", ImVec2(34, 0)) && window_) {
            if (glfwGetWindowAttrib(window_, GLFW_MAXIMIZED))
                glfwRestoreWindow(window_);
            else
                glfwMaximizeWindow(window_);
        }
        place(34);
        if (ImGui::Button("-##min", ImVec2(34, 0)) && window_)
            glfwIconifyWindow(window_);
        x -= 10.0f;
        place(100);
        if (ImGui::Button((arabic_ ? "EN" : S("عربي")).c_str(), ImVec2(100, 0)))
            arabic_ = !arabic_;
        place(170);
        if (ImGui::Button((simple_ ? T("Tactical HUD", "وضع المطورين") : T("Simple Mode", "الوضع البسيط")).c_str(),
                          ImVec2(170, 0)))
            simple_ = !simple_;
        const bool pro = swan::Licenses().tier() == swan::Tier::Pro;
        place(pro ? 60 : 210);
        if (pro) {
            ImGui::PushStyleColor(ImGuiCol_Text, cyan());
            ImGui::TextUnformatted("  PRO");
            ImGui::PopStyleColor();
        } else if (ImGui::Button((T("Upgrade to SWAN Pro", "ترقية للبريميوم") + "##up").c_str(), ImVec2(210, 0))) {
            showPro_          = true;
            proOpenRequested_ = true;
        }
        const auto prog = sys::System().indexProgress();
        if (prog.state == sys::IndexProgress::State::Running) {
            char b[96];
            std::snprintf(b, sizeof b, "%s %llu", T("Indexing", "فهرسة").c_str(),
                          static_cast<unsigned long long>(prog.files + prog.dirs));
            const float w = ImGui::CalcTextSize(b).x;
            x -= 6.0f;
            ImGui::SetCursorPos(ImVec2(x - w, 17));
            ImGui::TextColored(violet(), "%s", b);
        }
        beginDragIfRequested();
        endPanel();
    }

    // ---- bottom bar
    // --------------------------------------------------------------------------------------------------
    void drawBottomBar(const Layout& L) {
        beginPanel("##swan_bottom", ImVec2(0, L.H - L.bottom), ImVec2(L.W, L.bottom), 0.90f);
        const auto hist  = ag::Agent().history(2);
        std::string last = banner_;
        for (auto it = hist.rbegin(); it != hist.rend(); ++it)
            if (!it->fromUser) {
                last = it->text;
                break;
            }
        std::string shown = S(last);
        if (shown.size() > 150)
            shown.resize(150);
        ImGui::SetCursorPosY(10);
        ImGui::TextColored(ImVec4(0.0f, 0.94f, 1.0f, 0.95f), "%s", shown.c_str());
        char b[256];
        std::snprintf(
            b, sizeof b,
            "records %zu | buckets %zu (load %.2f, chain %zu) | trie %zu | graph %zu/%zu | heap %zu | undo %zu",
            stats_.records, stats_.buckets, stats_.loadFactor, chain_, stats_.trieNodes, stats_.vertices,
            stats_.edges, stats_.heapSize, stats_.stackSize);
        ImGui::SetCursorPosY(34);
        ImGui::TextColored(dimText(), "%s", b);
        endPanel();
    }

    // ---- Command Center
    // ------------------------------------------------------------------------------------------------
    void drawCommandCenter(const Layout& L) {
        const float ph = L.H - L.top - L.bottom - 8.0f;
        if (beginPanel("##swan_left", ImVec2(8, L.top + 4), ImVec2(L.left - 12, ph))) {
            if (simple_)
                drawSimpleCards();
            else
                drawTacticalLeft(L, ph);
        }
        endPanel();
        if (beginPanel("##swan_right", ImVec2(L.W - L.right + 4, L.top + 4), ImVec2(L.right - 12, ph)))
            drawVoiceAndChat(ph);
        endPanel();
    }

    void drawSimpleCards() {
        heading(T("What do you want to do?", "تحب تعمل إيه؟"));
        ImGui::Spacing();
        if (bigCard("##c1", T("Deep Clean", "تنظيف شامل"),
                    T("Clear junk safely - undo anytime", "نضّف الجهاز بأمان وتقدر تتراجع"), cyan(), 110))
            ag::Agent().submit(arabic_ ? "نضفلي الجهاز" : "clean my pc", false);
        ImGui::Spacing();
        if (bigCard("##c2", T("Organize My Files", "ترتيب ملفاتي"),
                    T("Sort Desktop, Downloads, Documents", "رتّب الديسكتوب والتنزيلات والمستندات"), violet(), 110))
            ag::Agent().submit(arabic_ ? "رتبلي ملفاتي" : "organize my files", false);
        ImGui::Spacing();
        if (bigCard("##c3", T("Protected Zones", "المناطق المحمية"),
                    T("Places SWAN may never touch", "أماكن سوان ممنوع يلمسها"), crimson(), 110))
            tab_ = 3;
        ImGui::Spacing();
        const bool inCall = vo::Voice().inCall();
        if (bigCard("##c4", inCall ? T("Stop Talking", "إنهاء المكالمة") : T("Talk to SWAN", "اتكلم مع سوان"),
                    inCall ? T("Hands-free call is on", "المكالمة شغالة")
                           : T("Hands-free voice, Arabic or English", "صوت من غير إيدين - عربي أو إنجليزي"),
                    cyan(), 110))
            toggleCall();
        ImGui::Spacing();
        drawMiniMonitor();
    }

    void drawTacticalLeft(const Layout& L, float ph) {
        (void)L;
        heading(T("TELEMETRY", "القياسات"));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w  = ImGui::GetContentRegionAvail().x;
        const float r = 34.0f, cy = p.y + 52.0f;
        char v1[24], v2[24], v3[24];
        std::snprintf(v1, sizeof v1, "%.0f%%", tel_.cpuPercent);
        std::snprintf(v2, sizeof v2, "%.0f%%", tel_.ramPercent);
        const double diskUsed =
            tel_.totalDiskGB
                ? 100.0 * (1.0 - static_cast<double>(tel_.freeDiskGB) / static_cast<double>(tel_.totalDiskGB))
                : 0.0;
        std::snprintf(v3, sizeof v3, "%.0f%%", diskUsed);
        arcGauge(dl, ImVec2(p.x + w * 0.17f, cy), r, static_cast<float>(tel_.cpuPercent / 100.0), cyan(), "CPU",
                 v1);
        arcGauge(dl, ImVec2(p.x + w * 0.50f, cy), r, static_cast<float>(tel_.ramPercent / 100.0), violet(), "RAM",
                 v2);
        arcGauge(dl, ImVec2(p.x + w * 0.83f, cy), r, static_cast<float>(diskUsed / 100.0),
                 tel_.freeDiskGB < 15 ? crimson() : cyan(), "DISK", v3);
        ImGui::Dummy(ImVec2(0, 112));

        drawMiniMonitor();
        ImGui::Spacing();

        heading(T("ACTIONS", "الأوامر"));
        const float bw = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
        if (ImGui::Button((T("Clean junk", "نضّف") + "##a1").c_str(), ImVec2(bw, 34)))
            ag::Agent().submit(arabic_ ? "نضفلي الجهاز" : "clean my pc", false);
        ImGui::SameLine();
        if (ImGui::Button((T("Organize", "رتّب") + "##a2").c_str(), ImVec2(bw, 34)))
            ag::Agent().submit(arabic_ ? "رتبلي ملفاتي" : "organize my files", false);
        if (ImGui::Button((T("Scan PC", "افحص") + "##a3").c_str(), ImVec2(bw, 34)))
            ag::Agent().submit(arabic_ ? "افحص الجهاز" : "scan my pc", false);
        ImGui::SameLine();
        if (ImGui::Button((T("Undo", "تراجع") + "##a4").c_str(), ImVec2(bw, 34)))
            ag::Agent().submit(arabic_ ? "تراجع" : "undo", false);
        bool ap = sys::System().autopilot();
        if (ImGui::Checkbox((T("Autopilot Guard (Pro)", "الحارس الآلي (Pro)") + "##ap").c_str(), &ap)) {
            if (!swan::Licenses().isEnabled(swan::Feature::AutopilotGuard)) {
                showPro_          = true;
                proOpenRequested_ = true;
            } else
                sys::System().setAutopilot(ap);
        }

        heading(T("CLEANUP QUEUE  (max-heap)", "قايمة التنظيف (الأثقل أولًا)"));
        const auto top = mem::Memory().topCleanup(5);
        if (top.empty())
            ImGui::TextColored(dimText(), "%s",
                               T("Queue empty - tap Clean junk to hunt.", "القايمة فاضية - دوس نضّف.").c_str());
        for (const auto& f : top) {
            std::string nm = f.name();
            if (nm.size() > 26)
                nm = nm.substr(0, 26) + "...";
            ImGui::TextColored(f.isOrphaned ? crimson() : ImVec4(0.9f, 0.95f, 1, 1), "%s", S(nm).c_str());
            ImGui::SameLine(ImGui::GetContentRegionAvail().x - 56.0f);
            ImGui::TextColored(dimText(), "%s", fmtBytes(f.sizeBytes).c_str());
        }

        heading(T("UNDO STACK  (LIFO)", "مكدس التراجع"));
        drawUndoTower(std::max(60.0f, ph - ImGui::GetCursorPosY() - 14.0f));
    }

    void drawUndoTower(float maxH) {
        const auto items     = mem::Memory().stackSnapshot(8);
        ImDrawList* dl       = ImGui::GetWindowDrawList();
        const ImVec2 p       = ImGui::GetCursorScreenPos();
        const float w        = ImGui::GetContentRegionAvail().x;
        const float rowH     = 24.0f;
        const size_t maxRows = static_cast<size_t>(std::max(1.0f, std::floor(maxH / (rowH + 3.0f))));
        if (items.empty()) {
            ImGui::TextColored(dimText(), "%s", T("Nothing to undo yet.", "مفيش حاجة للتراجع لسه.").c_str());
            return;
        }
        float y = p.y;
        for (size_t i = 0; i < items.size() && i < maxRows; ++i) {
            const auto& tx = items[i];
            const ImVec4 c = i == 0 ? crimson() : cyan();
            dl->AddRectFilled(ImVec2(p.x, y), ImVec2(p.x + w, y + rowH), col32(c, i == 0 ? 0.26f : 0.10f), 5.0f);
            dl->AddRect(ImVec2(p.x, y), ImVec2(p.x + w, y + rowH), col32(c, 0.7f), 5.0f);
            std::string nm = util::toUtf8(std::filesystem::path(tx.from).filename().wstring());
            if (nm.size() > 24)
                nm = nm.substr(0, 24) + "...";
            const std::string label =
                std::string(tx.kind == sec::MoveTransaction::Kind::Quarantine ? "QUAR  " : "MOVE  ") + S(nm);
            dl->AddText(ImVec2(p.x + 8, y + 4), col32(1, 1, 1, 1), label.c_str());
            y += rowH + 3.0f;
        }
        ImGui::Dummy(ImVec2(w, y - p.y));
    }

    void toggleCall() {
        if (vo::Voice().inCall()) {
            vo::Voice().stopCall();
            return;
        }
        std::string en, ar;
        if (!vo::Voice().startCall(&en, &ar)) {
            banner_ = arabic_ ? ar : en;
            if (swan::Licenses().voiceSecondsRemainingToday() == 0) {
                showPro_          = true;
                proOpenRequested_ = true;
            }
        }
    }

    std::string stateLabel(vo::CallState s) const {
        switch (s) {
        case vo::CallState::Off:
            return T("Voice off - tap the mic", "الصوت مقفول - دوس على الميكروفون");
        case vo::CallState::Listening:
            return T("Listening...", "بسمعك...");
        case vo::CallState::Hearing:
            return T("Hearing you...", "سامعك...");
        case vo::CallState::Transcribing:
            return T("Finalizing...", "بكتب كلامك...");
        case vo::CallState::Thinking:
            return T("Thinking...", "بفكر...");
        case vo::CallState::Speaking:
            return T("SWAN is speaking...", "سوان بيتكلم...");
        case vo::CallState::QuotaExhausted:
            return T("Daily free limit reached", "خلصت دقايق النهارده");
        }
        return "";
    }

    void drawVoiceAndChat(float ph) {
        heading(T("SWAN LINK", "خط سوان"));
        const vo::CallState st = vo::Voice().state();
        const bool inCall      = vo::Voice().inCall();
        const std::string micLabel =
            (inCall ? T("End call", "إنهاء") : T("Start hands-free", "ابدأ المكالمة")) + "##mic";
        if (ImGui::Button(micLabel.c_str(), ImVec2(142, 36)))
            toggleCall();
        ImGui::SameLine();
        {
            const bool isMale      = vo::Voice().voiceGender() == vo::VoiceGender::Male;
            const std::string vBtn = (isMale ? T("Shakir", "شاكر") : T("Salma", "سلمى")) + "##vquick";
            if (ImGui::Button(vBtn.c_str(), ImVec2(68, 36)))
                vo::Voice().setVoiceGender(isMale ? vo::VoiceGender::Female : vo::VoiceGender::Male);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", T("Switch voice gender", "تغيير نوع الصوت").c_str());
        }
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::TextColored(inCall ? cyan() : dimText(), "%s", stateLabel(st).c_str());
        const uint32_t rem = swan::Licenses().voiceSecondsRemainingToday();
        if (rem != std::numeric_limits<uint32_t>::max()) {
            char q[64];
            std::snprintf(q, sizeof q, "%u:%02u %s", rem / 60, rem % 60,
                          T("free today", "مجاني النهارده").c_str());
            ImGui::TextColored(dimText(), "%s", q);
        } else
            ImGui::TextColored(dimText(), "%s", T("Unlimited (Pro)", "بلا حدود (Pro)").c_str());
        ImGui::EndGroup();
        ImGui::TextColored(
            dimText(), "%s",
            T("Alt + X = start / stop voice from any window", "Alt + X = ابدأ / أوقف الصوت من أي نافذة").c_str());
        if (vo::Voice().geminiTtsQuotaExhausted()) {
            paragraph(Lg("Gemini voice quota ended - using Offline voice (add a new API key in Settings for "
                         "natural voice).",
                         "باقة صوت Gemini خلصت - شغال بالصوت الأوفلاين (حط API Key جديد في الإعدادات لرجوع الصوت "
                         "الطبيعي)."),
                      amber());
        } else {
            const std::string vu = vo::Voice().lastVoiceUsed();
            if (!vu.empty()) {
                ImGui::TextColored(cyan(), "%s: %s", T("Active voice", "الصوت النشط").c_str(), S(vu).c_str());
            }
        }

        if (inCall) {
            ImGui::ProgressBar(std::min(1.0f, vo::Voice().level() * 4.0f), ImVec2(-1, 8), "");
            const bool hearing = st == vo::CallState::Hearing;
            const float frac   = vo::Voice().countdownFraction();
            char ov[64];
            if (hearing && frac < 0.999f)
                std::snprintf(ov, sizeof ov, "%.1fs", vo::Voice().silenceRemainingSec());
            else
                std::snprintf(ov, sizeof ov, "%s", hearing ? "..." : "");
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, hearing && frac < 0.999f ? crimson() : cyan());
            ImGui::ProgressBar(hearing ? frac : 1.0f, ImVec2(-1, 14), ov);
            ImGui::PopStyleColor();
            {
                char hang[96];
                std::snprintf(hang, sizeof hang,
                              arabic_ ? "اسكت %.1f ثانية وسوان يرد عليك." : "Pause for %.1f s and SWAN answers.",
                              vo::Voice().silenceTimeoutSec());
                ImGui::TextColored(dimText(), "%s", hang);
            }
            const std::string lt = vo::Voice().lastTranscript();
            if (!lt.empty())
                paragraph(Lg("You said: ", "انت قلت: ") + lt, dimText());
        }
        const std::string err = vo::Voice().lastError();
        if (!err.empty())
            paragraph(err, crimson());

        ImGui::Spacing();
        heading(T("CHAT", "المحادثة"));
        const float inputH = 44.0f;
        const float chatH  = std::max(80.0f, ph - ImGui::GetCursorPosY() - inputH - 22.0f);
        ImGui::BeginChild("##chat", ImVec2(0, chatH), 0, ImGuiWindowFlags_None);
        const auto hist = ag::Agent().history(60);
        for (const auto& m : hist) {
            ImGui::TextColored(m.fromUser ? cyan() : violet(), "%s",
                               m.fromUser ? (m.viaVoice ? "YOU (voice)" : "YOU") : "SWAN");
            paragraph(m.text, m.fromUser ? ImVec4(0.9f, 0.95f, 1, 1) : ImVec4(0.8f, 0.9f, 1.0f, 1.0f));
            ImGui::Spacing();
        }
        if (ag::Agent().busy()) {
            const int dots = static_cast<int>(time_ * 3.0) % 4;
            ImGui::TextColored(violet(), "SWAN %.*s", dots, "...");
        }
        const uint64_t ver = ag::Agent().historyVersion();
        if (ver != lastHistVer_) {
            lastHistVer_ = ver;
            ImGui::SetScrollHereY(1.0f);
        }
        ImGui::EndChild();

        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 74.0f);
        const bool enter =
            ImGui::InputTextWithHint("##input", T("Type a command...", "اكتب أمر...").c_str(), inputBuf_,
                                     sizeof inputBuf_, ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        const bool send = ImGui::Button((T("Send", "ارسل") + "##send").c_str(), ImVec2(64, 0));
        if ((enter || send) && inputBuf_[0]) {
            ag::Agent().submit(inputBuf_, speakTyped_);
            inputBuf_[0] = 0;
            ImGui::SetKeyboardFocusHere(-1);
        }
    }

    // 4.0 s countdown ring around the 3D core
    void drawVoiceRing(const Layout& L) {
        if (!vo::Voice().inCall())
            return;
        const float cx         = L.left + (L.W - L.left - L.right) * 0.5f;
        const float cy         = L.top + (L.H - L.top - L.bottom) * 0.5f;
        const float R          = std::min(L.W - L.left - L.right, L.H - L.top - L.bottom) * 0.43f;
        ImDrawList* dl         = ImGui::GetForegroundDrawList();
        const vo::CallState st = vo::Voice().state();
        const bool counting    = st == vo::CallState::Hearing && vo::Voice().countdownFraction() < 0.999f;
        const float frac       = counting ? vo::Voice().countdownFraction() : 1.0f;
        dl->AddCircle(ImVec2(cx, cy), R, col32(1, 1, 1, 0.10f), 96, 3.0f);
        const ImVec4 c = counting ? crimson() : (st == vo::CallState::Speaking ? violet() : cyan());
        dl->PathArcTo(ImVec2(cx, cy), R, -kPi * 0.5f, -kPi * 0.5f + kPi * 2.0f * frac, 96);
        dl->PathStroke(col32(c, counting ? 0.95f : 0.45f + 0.2f * std::sin(static_cast<float>(time_) * 3.0f)), 0,
                       4.0f);
        if (counting) {
            char b[32];
            std::snprintf(b, sizeof b, "%.1fs", vo::Voice().silenceRemainingSec());
            const ImVec2 sz = ImGui::CalcTextSize(b);
            dl->AddText(ImGui::GetFont(), ImGui::GetFontSize() * 1.6f, ImVec2(cx - sz.x * 0.8f, cy + R + 6.0f),
                        col32(crimson()), b);
        } else {
            const std::string s = stateLabel(st);
            const ImVec2 sz     = ImGui::CalcTextSize(s.c_str());
            dl->AddText(ImVec2(cx - sz.x * 0.5f, cy + R + 8.0f), col32(cyan(), 0.9f), s.c_str());
        }
    }

    // ---- Drives & Files
    // ---------------------------------------------------------------------------------------------------
    const std::vector<sys::DirEntryView>& childrenOf(const std::wstring& dir) {
        auto it = treeCache_.find(dir);
        if (it != treeCache_.end())
            return it->second;
        return treeCache_[dir] = sys::System().listChildren(dir, 500);
    }

    void entryContextMenu(const std::wstring& path, bool isDir) {
        if (ImGui::BeginPopupContextItem("##ctx")) {
            if (ImGui::MenuItem(T("Open", "افتح").c_str()))
                sys::System().openPath(path);
            if (isDir && ImGui::MenuItem(T("Organize loose files here", "رتّب الملفات هنا").c_str())) {
                ag::Agent().submit(
                    arabic_ ? "رتب " + util::toUtf8(std::filesystem::path(path).filename().wstring())
                            : "organize " + util::toUtf8(std::filesystem::path(path).filename().wstring()),
                    false);
            }
            if (ImGui::MenuItem(T("Freeze (protect in place)", "جمّد (احمِ مكانه)").c_str())) {
                const auto r = sec::Security().blacklistAdd(path);
                banner_      = arabic_ ? r.message.ar : r.message.en;
                treeCache_.clear();
            }
            ImGui::EndPopup();
        }
    }

    void drawEntries(const std::wstring& dir, int depth) {
        const std::vector<sys::DirEntryView> kids =
            childrenOf(dir); // copy: the cache map may grow while we recurse
        for (const auto& e : kids) {
            const std::string name = util::toUtf8(e.name);
            ImGui::PushID(util::toUtf8(e.fullPath).c_str());
            if (e.frozen || e.shielded) {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                drawPadlock(ImGui::GetWindowDrawList(), ImVec2(p.x + 9, p.y + 9), 11.0f,
                            col32(e.frozen ? crimson() : dimText(), 0.95f));
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 24.0f);
                ImGui::TextColored(e.frozen ? crimson() : dimText(), "%s  [%s]", S(name).c_str(),
                                   (e.frozen ? T("protected", "محمي") : T("system", "نظام")).c_str());
            } else if (e.isDirectory) {
                const bool open = ImGui::TreeNodeEx(S(name).c_str(), ImGuiTreeNodeFlags_SpanAvailWidth);
                entryContextMenu(e.fullPath, true);
                if (open) {
                    if (depth < 24)
                        drawEntries(e.fullPath, depth + 1);
                    ImGui::TreePop();
                }
            } else {
                const std::string lbl = S(name) + "   " + fmtBytes(e.sizeBytes);
                if (ImGui::Selectable(lbl.c_str(), false, ImGuiSelectableFlags_AllowDoubleClick) &&
                    ImGui::IsMouseDoubleClicked(0))
                    sys::System().openPath(e.fullPath);
                entryContextMenu(e.fullPath, false);
            }
            ImGui::PopID();
        }
    }

    void drawExplorerTab(const Layout& L) {
        const float ph = L.H - L.top - L.bottom - 8.0f;
        if (beginPanel("##swan_explorer", ImVec2(8, L.top + 4), ImVec2(L.W - 16, ph), 0.82f)) {
            const float w = ImGui::GetContentRegionAvail().x;
            ImGui::BeginChild("##tree", ImVec2(w * 0.60f, 0), 0, ImGuiWindowFlags_None);
            heading(T("DRIVES & FOLDERS", "الدرايفات والمجلدات"));
            for (const auto& d : drives_) {
                const std::string root = util::toUtf8(d.root);
                char info[160];
                std::snprintf(info, sizeof info, "%s  %s   (%s %s / %s)", root.c_str(),
                              util::toUtf8(d.label).c_str(), fmtBytes(d.freeBytes).c_str(),
                              T("free", "فاضي").c_str(), fmtBytes(d.totalBytes).c_str());
                ImGui::PushID(root.c_str());
                if (d.frozen) {
                    const ImVec2 p = ImGui::GetCursorScreenPos();
                    drawPadlock(ImGui::GetWindowDrawList(), ImVec2(p.x + 9, p.y + 9), 11.0f,
                                col32(crimson(), 0.95f));
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 24.0f);
                    ImGui::TextColored(crimson(), "%s  [%s]", root.c_str(), T("protected", "محمي").c_str());
                } else {
                    const bool open = ImGui::TreeNodeEx(S(info).c_str(), ImGuiTreeNodeFlags_SpanAvailWidth);
                    if (ImGui::BeginPopupContextItem("##dctx")) {
                        if (ImGui::MenuItem(T("Open drive", "افتح الدرايف").c_str()))
                            sys::System().openPath(d.root);
                        if (ImGui::MenuItem(T("Freeze entire drive", "جمّد الدرايف كله").c_str())) {
                            const auto r = sec::Security().blacklistAdd(d.root);
                            banner_      = arabic_ ? r.message.ar : r.message.en;
                            treeCache_.clear();
                        }
                        ImGui::EndPopup();
                    }
                    if (open) {
                        drawEntries(d.root, 1);
                        ImGui::TreePop();
                    }
                }
                ImGui::PopID();
            }
            ImGui::EndChild();
            ImGui::SameLine();
            ImGui::BeginChild("##side", ImVec2(0, 0), 0, ImGuiWindowFlags_None);
            heading(T("FILE TRIE SEARCH", "بحث الشجرة (Trie)"));
            ImGui::SetNextItemWidth(-1);
            if (ImGui::InputTextWithHint(
                    "##search",
                    T("type a prefix: uni, كلية, proj...", "اكتب بداية الاسم: uni، كلية، proj...").c_str(),
                    searchBuf_, sizeof searchBuf_)) {
                searchHits_ =
                    searchBuf_[0] ? mem::Memory().searchPrefix(searchBuf_, 12) : std::vector<ds::FileRecord>();
            }
            for (const auto& h : searchHits_) {
                ImGui::PushID(util::toUtf8(h.fullPath).c_str());
                const std::string nm = S(h.name()) + "   [" + S(h.category) + "]";
                if (ImGui::Selectable(nm.c_str()))
                    sys::System().openPath(h.fullPath);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", S(util::toUtf8(h.fullPath)).c_str());
                ImGui::PopID();
            }
            ImGui::Spacing();
            heading(T("WHOLE-PC INDEX", "فهرس الجهاز كله"));
            const auto prog    = sys::System().indexProgress();
            const char* stName = prog.state == sys::IndexProgress::State::Running  ? "RUNNING"
                                 : prog.state == sys::IndexProgress::State::Paused ? "PAUSED"
                                 : prog.state == sys::IndexProgress::State::Done   ? "DONE"
                                                                                   : "IDLE";
            ImGui::TextColored(cyan(), "%s  |  %llu folders  |  %llu files  |  %us", stName,
                               static_cast<unsigned long long>(prog.dirs),
                               static_cast<unsigned long long>(prog.files), prog.elapsedSec);
            if (!prog.current.empty()) {
                std::string cur = util::toUtf8(prog.current);
                if (cur.size() > 60)
                    cur = "..." + cur.substr(cur.size() - 57);
                ImGui::TextColored(dimText(), "%s", S(cur).c_str());
            }
            ImGui::TextColored(dimText(), "%s: %llu", T("Skipped (protected)", "اتخطّى (محمي)").c_str(),
                               static_cast<unsigned long long>(prog.skippedProtected));
            if (ImGui::Button((T("Rescan all drives", "افحص كل الدرايفات") + "##rs").c_str())) {
                sys::System().startIndexing();
                treeCache_.clear();
            }
            ImGui::SameLine();
            const bool paused = prog.state == sys::IndexProgress::State::Paused;
            if (ImGui::Button(((paused ? T("Resume", "كمّل") : T("Pause", "إيقاف مؤقت")) + "##pz").c_str()))
                sys::System().pauseIndexing(!paused);
            ImGui::SameLine();
            if (ImGui::Button((T("Cancel", "إلغاء") + "##cx").c_str()))
                sys::System().cancelIndexing();
            if (ImGui::Button((T("Refresh tree", "حدّث الشجرة") + "##rt").c_str()))
                treeCache_.clear();
            ImGui::EndChild();
        }
        endPanel();
    }

    // ---- Constellation
    // ----------------------------------------------------------------------------------------------------------
    struct GNode {
        std::string name;
        ds::VertexKind kind;
        size_t files;
        bool alert;
        gfx::Vec3 pos;
    };

    void rebuildGraphLayout() {
        const auto snap = mem::Memory().graphSnapshot(3);
        std::vector<GNode> nodes;
        std::unordered_map<std::string, int> idx;
        for (const auto& v : snap) {
            GNode n{v.name, v.kind, v.fileCount, v.uninstalled || v.dependsOnMissingApp, {}};
            uint64_t h = 5381;
            for (unsigned char c : v.name)
                h = h * 33 + c;
            const float phi = static_cast<float>(h % 3600) / 3600.0f * 2.0f * kPi;
            const float yy  = (static_cast<float>((h >> 12) % 1000) / 1000.0f - 0.5f) * 3.2f;
            const float rad = v.kind == ds::VertexKind::Drive      ? 3.4f
                              : v.kind == ds::VertexKind::Category ? 4.6f
                              : v.kind == ds::VertexKind::Project  ? 5.8f
                                                                   : 6.6f;
            n.pos           = {std::cos(phi) * rad, yy, std::sin(phi) * rad};
            idx[v.name]     = static_cast<int>(nodes.size());
            nodes.push_back(n);
        }
        std::vector<gfx::GraphEdge> edges;
        std::set<std::pair<int, int>> seen;
        for (const auto& v : snap) {
            const int a = idx[v.name];
            for (const auto& nb : v.neighbors) {
                const auto it = idx.find(nb);
                if (it == idx.end())
                    continue;
                const int b = it->second;
                if (seen.insert({std::min(a, b), std::max(a, b)}).second)
                    edges.push_back({a, b});
            }
        }
        // short force-directed relaxation (V is small): repel close nodes, spring along edges
        for (int iter = 0; iter < 40; ++iter) {
            std::vector<gfx::Vec3> force(nodes.size());
            for (size_t i = 0; i < nodes.size(); ++i)
                for (size_t j = i + 1; j < nodes.size(); ++j) {
                    gfx::Vec3 d     = nodes[i].pos - nodes[j].pos;
                    const float len = std::max(0.05f, gfx::length(d));
                    if (len < 1.6f) {
                        const gfx::Vec3 f = d * ((1.6f - len) / len * 0.25f);
                        force[i]          = force[i] + f;
                        force[j]          = force[j] - f;
                    }
                }
            for (const auto& e : edges) {
                gfx::Vec3 d       = nodes[static_cast<size_t>(e.b)].pos - nodes[static_cast<size_t>(e.a)].pos;
                const float len   = std::max(0.05f, gfx::length(d));
                const gfx::Vec3 f = d * ((len - 2.6f) / len * 0.04f);
                force[static_cast<size_t>(e.a)] = force[static_cast<size_t>(e.a)] + f;
                force[static_cast<size_t>(e.b)] = force[static_cast<size_t>(e.b)] - f;
            }
            for (size_t i = 0; i < nodes.size(); ++i)
                nodes[i].pos = nodes[i].pos + force[i];
        }
        std::vector<gfx::GraphNode> gn;
        for (const auto& n : nodes) {
            gfx::GraphNode g;
            g.pos = n.pos;
            switch (n.kind) {
            case ds::VertexKind::Drive:
                g.r = 0.0f;
                g.g = 0.94f;
                g.b = 1.0f;
                break;
            case ds::VertexKind::Category:
                g.r = 0.55f;
                g.g = 0.45f;
                g.b = 1.0f;
                break;
            case ds::VertexKind::Project:
                g.r = 0.75f;
                g.g = 0.88f;
                g.b = 1.0f;
                break;
            case ds::VertexKind::App:
                g.r = 0.35f;
                g.g = 1.0f;
                g.b = 0.6f;
                break;
            }
            g.size  = 0.10f + std::min(0.16f, std::log10(1.0f + static_cast<float>(n.files)) * 0.045f);
            g.alert = n.alert;
            gn.push_back(g);
        }
        if (renderer_)
            renderer_->setConstellationGraph(gn, edges);
        gnodes_ = std::move(nodes);
    }

    void drawConstellationTab(const Layout& L) {
        if (graphAt_ < 0 ||
            (time_ - graphAt_ > 3.0 && (stats_.vertices != lastGraphV_ || stats_.edges != lastGraphE_))) {
            rebuildGraphLayout();
            graphAt_    = time_;
            lastGraphV_ = stats_.vertices;
            lastGraphE_ = stats_.edges;
        }
        ImDrawList* dl = ImGui::GetBackgroundDrawList();
        if (renderer_) {
            for (const auto& s : gfx::Renderer::cygnusStars()) {
                float sx, sy;
                if (renderer_->project(gfx::Scene::Constellation, s.pos, sx, sy))
                    dl->AddText(ImVec2(sx + 10, sy - 8), col32(0.75f, 0.92f, 1.0f, 0.85f), s.name);
            }
            const ImVec2 m = ImGui::GetIO().MousePos;
            int hover      = -1;
            float best     = 16.0f;
            for (size_t i = 0; i < gnodes_.size(); ++i) {
                float sx, sy;
                if (!renderer_->project(gfx::Scene::Constellation, gnodes_[i].pos, sx, sy))
                    continue;
                const bool major = gnodes_[i].kind != ds::VertexKind::App || gnodes_.size() < 60;
                if (major)
                    dl->AddText(ImVec2(sx + 8, sy + 4), col32(0.8f, 0.9f, 1.0f, 0.8f), S(gnodes_[i].name).c_str());
                const float d = std::hypot(m.x - sx, m.y - sy);
                if (d < best) {
                    best  = d;
                    hover = static_cast<int>(i);
                }
            }
            if (hover >= 0 && !ImGui::GetIO().WantCaptureMouse && ImGui::IsMouseClicked(0))
                selectedNode_ = gnodes_[static_cast<size_t>(hover)].name;
        }
        const float ph = L.H - L.top - L.bottom - 8.0f;
        if (beginPanel("##swan_graph", ImVec2(L.W - 372, L.top + 4), ImVec2(360, ph), 0.78f)) {
            heading(T("DEPENDENCY GRAPH", "شبكة الاعتماديات"));
            ImGui::TextColored(dimText(), "%s",
                               T("Drag = orbit, wheel = zoom, double-click = reset.",
                                 "اسحب = دوّر، العجلة = زووم، دبل كليك = رجّع.")
                                   .c_str());
            ImGui::Spacing();
            ImGui::BeginChild("##vlist", ImVec2(0, ph * 0.52f), 0, ImGuiWindowFlags_None);
            for (const auto& n : gnodes_) {
                const char* k         = n.kind == ds::VertexKind::Drive      ? "DRIVE"
                                        : n.kind == ds::VertexKind::Category ? "PURPOSE"
                                        : n.kind == ds::VertexKind::Project  ? "PROJECT"
                                                                             : "APP";
                const std::string lbl = std::string(k) + "  " + S(n.name) + "  (" + std::to_string(n.files) + ")" +
                                        (n.alert ? "  !" : "");
                if (ImGui::Selectable(lbl.c_str(), selectedNode_ == n.name))
                    selectedNode_ = n.name;
            }
            ImGui::EndChild();
            if (!selectedNode_.empty()) {
                heading(T("RELATED (BFS, 2 hops)", "المرتبط (BFS)"));
                for (const auto& r : mem::Memory().relatedTo(selectedNode_, 2))
                    ImGui::Text("%s%s", std::string(static_cast<size_t>(r.second) * 2, ' ').c_str(),
                                S(r.first).c_str());
                if (mem::Memory().uninstalledApps().count(selectedNode_))
                    ImGui::TextColored(crimson(), "%s",
                                       T("Uninstalled app - leftovers queued for cleanup.",
                                         "برنامج اتمسح - مخلفاته في قايمة التنظيف.")
                                           .c_str());
            }
        }
        endPanel();
    }

    // ---- Protected Zones
    // ---------------------------------------------------------------------------------------------------------------
    void freezePath(const std::wstring& p) {
        if (p.empty())
            return;
        const auto r = sec::Security().blacklistAdd(p);
        banner_      = arabic_ ? r.message.ar : r.message.en;
        treeCache_.clear();
    }

    void zoneControls() {
        if (ImGui::Button((T("Add folder...", "ضيف فولدر...") + "##zf").c_str()))
            freezePath(pickPath(true));
        ImGui::SameLine();
        if (ImGui::Button((T("Add file...", "ضيف ملف...") + "##zfi").c_str()))
            freezePath(pickPath(false));
        for (const auto& d : drives_) {
            ImGui::SameLine();
            if (ImGui::Button((util::toUtf8(d.root.substr(0, 2)) + T(" drive", " درايف") + "##zd" +
                               util::toUtf8(d.root.substr(0, 1)))
                                  .c_str()))
                freezePath(d.root);
        }
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 90.0f);
        ImGui::InputTextWithHint("##zonepath",
                                 T("or paste a path, e.g. D:\\Private", "أو الصق مسار، مثلًا D:\\Private").c_str(),
                                 zonePathBuf_, sizeof zonePathBuf_);
        ImGui::SameLine();
        if (ImGui::Button((T("Freeze", "جمّد") + "##zp").c_str(), ImVec2(80, 0)) && zonePathBuf_[0]) {
            freezePath(util::fromUtf8(zonePathBuf_));
            zonePathBuf_[0] = 0;
        }
    }

    void zoneList(bool allowUnfreeze) {
        const auto zones = sec::Security().frozenListForUi();
        if (zones.empty())
            ImGui::TextColored(dimText(), "%s", T("No Protected Zones yet.", "مفيش مناطق محمية لسه.").c_str());
        for (size_t i = 0; i < zones.size(); ++i) {
            const auto& z = zones[i];
            ImGui::PushID(static_cast<int>(i));
            const ImVec2 p = ImGui::GetCursorScreenPos();
            drawPadlock(ImGui::GetWindowDrawList(), ImVec2(p.x + 9, p.y + 11), 12.0f, col32(crimson(), 0.95f));
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 26.0f);
            ImGui::TextColored(z.exists ? ImVec4(0.9f, 0.95f, 1, 1) : dimText(), "%s",
                               S(util::toUtf8(z.path)).c_str());
            ImGui::SameLine();
            ImGui::TextColored(
                z.idTracked ? cyan() : dimText(), "[%s]",
                (z.idTracked ? T("follows renames", "بيتبع التغيير") : T("path only", "المسار بس")).c_str());
            if (allowUnfreeze) {
                ImGui::SameLine(ImGui::GetContentRegionAvail().x - 70.0f);
                if (ImGui::SmallButton((T("Unfreeze", "فك") + "##uf").c_str())) {
                    pendingUnfreeze_   = z.path;
                    wantUnfreezePopup_ = true;
                }
            }
            ImGui::PopID();
        }
    }

    void drawZonesTab(const Layout& L) {
        const float ph = L.H - L.top - L.bottom - 8.0f;
        if (beginPanel("##swan_zones", ImVec2(8, L.top + 4), ImVec2(L.W - 16, ph), 0.82f)) {
            heading(T("PROTECTED ZONES  (frozen in place)", "المناطق المحمية (متجمدة مكانها)"));
            paragraph(Lg("Anything you add here stays EXACTLY where it is on C:\\ or D:\\. SWAN will never enter, "
                         "read, move, rename, delete or send it to any AI - and the freeze follows the item even "
                         "if you rename or move it in Explorer.",
                         "أي حاجة تضيفها هنا بتفضل مكانها بالظبط على C: أو D:. سوان مش هيدخلها ولا يقراها ولا "
                         "يحركها ولا يمسحها ولا يبعتها لأي ذكاء اصطناعي - والتجميد بيتبعها حتى لو غيرت اسمها أو "
                         "نقلتها من الـ Explorer."),
                      dimText());
            ImGui::Spacing();
            zoneControls();
            ImGui::Spacing();
            heading(T("CURRENT ZONES", "المناطق الحالية"));
            zoneList(true);
        }
        endPanel();
    }

    // ---- Guide / Settings
    // -----------------------------------------------------------------------------------------------------------------------
    void drawGuideTab(const Layout& L) {
        const float ph = L.H - L.top - L.bottom - 8.0f;
        if (beginPanel("##swan_guide", ImVec2(8, L.top + 4), ImVec2(L.W - 16, ph), 0.84f))
            guide::renderGuidePanel(arabic_, guideBanner_);
        endPanel();
    }

    void drawSettingsTab(const Layout& L) {
        const float ph = L.H - L.top - L.bottom - 8.0f;
        if (beginPanel("##swan_settings", ImVec2(8, L.top + 4), ImVec2(L.W - 16, ph), 0.84f)) {
            heading(T("SETTINGS", "الإعدادات"));
            ImGui::Checkbox((T("Speak typed replies aloud", "انطق ردود الكتابة بصوت") + "##st").c_str(),
                            &speakTyped_);

            ImGui::Spacing();
            ImGui::TextColored(
                cyan(), "%s",
                T("Gemini API key (voice + smart chat)", "مفتاح Gemini (للصوت والمحادثة الذكية)").c_str());
            ImGui::SetNextItemWidth(420);
            ImGui::InputText("##apikey", keyBuf_, sizeof keyBuf_, ImGuiInputTextFlags_Password);
            ImGui::SameLine();
            if (ImGui::Button((T("Save key", "احفظ") + "##sk").c_str())) {
                if (keyBuf_[0] == '\0') {
                    banner_ = Lg("Paste a key first (the current key was NOT changed).",
                                 "الصق المفتاح الأول (المفتاح الحالي ما اتغيرش).");
                } else {
                    std::string why;
                    const bool saved = ai::Gemini().save(keyBuf_, &why);
                    if (saved) {
                        vo::Voice().resetGeminiTtsQuota();
                        banner_ = Lg("API key saved (encrypted for this Windows user).",
                                     "اتحفظ المفتاح (مشفّر لحساب ويندوز بتاعك).");
                    } else
                        banner_ = Lg("Key not saved: ", "المفتاح ما اتحفظش: ") + why;
                    if (saved || ai::Gemini().hasKey() == false)
                        std::memset(keyBuf_, 0, sizeof keyBuf_);
                }
            }
            ImGui::TextColored(dimText(), "%s %s", T("Current:", "الحالي:").c_str(),
                               ai::Gemini().hasKey() ? ai::Gemini().maskedKey().c_str()
                                                     : T("none", "مفيش").c_str());
            paragraph(Lg("Only what you say or type goes to Gemini. File names, folder listings and anything in a "
                         "Protected Zone are never sent.",
                         "اللي بتقوله أو بتكتبه بس هو اللي بيروح لـ Gemini. أسماء الملفات وقوايم المجلدات وأي "
                         "حاجة في منطقة محمية عمره ما بيتبعت."),
                      dimText(), 700.0f);

            ImGui::Spacing();
            ImGui::TextColored(cyan(), "%s", T("SWAN's voice", "صوت سوان").c_str());
            {
                int g        = static_cast<int>(vo::Voice().voiceGender());
                bool changed = ImGui::RadioButton((T("Female (Salma)", "صوت بنت (سلمى)") + "##vf").c_str(), &g, 0);
                ImGui::SameLine();
                changed |= ImGui::RadioButton((T("Male (Shakir)", "صوت ولد (شاكر)") + "##vm").c_str(), &g, 1);
                if (changed)
                    vo::Voice().setVoiceGender(
                        static_cast<vo::VoiceGender>(g)); // applies to the next reply, never mutes
                ImGui::SameLine();
                if (ImGui::Button((T("Test voice", "جرّب الصوت") + "##tv").c_str()))
                    vo::Voice().speak(Lg("Hello, I am SWAN. Can you hear me?", "أهلاً، أنا سوان. سامعني كويس؟"),
                                      arabic_ ? swan::intent::Style::Egyptian : swan::intent::Style::English);
            }

            ImGui::Checkbox((T("Raise the Windows microphone level automatically if it is too low",
                               "ارفع مستوى المايك في ويندوز تلقائيًا لو كان واطي") +
                             "##automic")
                                .c_str(),
                            &autoMicUi_);
            swan::local_engine::g_autoMicLevel = autoMicUi_;

            ImGui::Spacing();
            ImGui::TextColored(cyan(), "%s", T("License", "الترخيص").c_str());
            const auto li = swan::Licenses().info();
            ImGui::Text("%s: %s", T("Plan", "الباقة").c_str(), swan::tierName(li.tier));
            if (li.tier == swan::Tier::Pro)
                ImGui::TextColored(dimText(), "%s  (%s)", li.maskedKey.c_str(),
                                   li.daysRemaining < 0 ? T("perpetual", "دائم").c_str()
                                                        : (std::to_string(li.daysRemaining) + " d").c_str());
            if (ImGui::Button((T("Compare plans / activate key", "قارن الباقات / فعّل مفتاح") + "##pm").c_str())) {
                showPro_          = true;
                proOpenRequested_ = true;
            }

            ImGui::Spacing();
            ImGui::TextColored(cyan(), "%s", T("Memory & cleanup", "الذاكرة والتنظيف").c_str());
            if (ImGui::Button((T("Save memory now", "احفظ الذاكرة الآن") + "##sm").c_str())) {
                mem::Memory().saveMemory();
                banner_ = Lg("swan_memory.bin saved.", "اتحفظ swan_memory.bin.");
            }
            ImGui::SameLine();
            if (ImGui::Button((T("Empty quarantine permanently", "فضّي الحجر نهائيًا") + "##eq").c_str())) {
                const size_t n = sec::Security().purgeQuarantineOlderThan(0);
                banner_        = Lg("Quarantine emptied: ", "اتفضّى الحجر: ") + std::to_string(n);
            }
            ImGui::TextColored(dimText(), "%s: %zu", T("Items in quarantine", "عناصر في الحجر").c_str(),
                               sec::Security().quarantineItemCount());
            const std::string leftovers = std::to_string(sys::System().leftoverAlerts());
            ImGui::TextColored(dimText(), "%s: %s",
                               T("Orphaned app leftovers found", "مخلفات برامج محذوفة").c_str(),
                               leftovers.c_str());
        }
        endPanel();
    }

    // ---- Live monitor: graphs for RAM and EVERY drive
    // ------------------------------------------------------------------
    static const ImVec4& amber() {
        static const ImVec4 c(1.0f, 0.72f, 0.12f, 1.0f);
        return c;
    }

    // green-cyan below 75 %, amber 75-90 %, crimson above 90 %
    static ImVec4 loadColor(float used01) {
        if (used01 >= 0.90f)
            return crimson();
        if (used01 >= 0.75f)
            return amber();
        return cyan();
    }

    // Filled line graph, newest sample on the right. `v` holds 0..1 values, `capacity` is the number of points
    // that fill the width.
    void drawAreaGraph(const std::vector<float>& v, ImVec2 size, const ImVec4& col, size_t capacity) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::Dummy(size);
        const ImVec2 q(p.x + size.x, p.y + size.y);
        dl->AddRectFilled(p, q, col32(0, 0, 0, 0.30f), 6.0f);
        for (int g = 1; g <= 3; ++g) {
            const float y = p.y + size.y * (1.0f - 0.25f * static_cast<float>(g));
            dl->AddLine(ImVec2(p.x, y), ImVec2(q.x, y), col32(1, 1, 1, 0.07f));
        }
        if (v.size() >= 2 && capacity >= 2) {
            const float dx = size.x / static_cast<float>(capacity - 1);
            const float x0 = q.x - dx * static_cast<float>(v.size() - 1);
            std::vector<ImVec2> pts(v.size());
            for (size_t i = 0; i < v.size(); ++i) {
                const float f = std::max(0.0f, std::min(1.0f, v[i]));
                pts[i]        = ImVec2(x0 + dx * static_cast<float>(i), q.y - 2.0f - (size.y - 4.0f) * f);
            }
            for (size_t i = 0; i + 1 < pts.size(); ++i) // area under the curve
                dl->AddQuadFilled(pts[i], pts[i + 1], ImVec2(pts[i + 1].x, q.y), ImVec2(pts[i].x, q.y),
                                  col32(col, 0.18f));
            dl->AddPolyline(pts.data(), static_cast<int>(pts.size()), col32(col, 0.95f), 0, 2.0f);
            dl->AddCircleFilled(pts.back(), 3.5f, col32(col)); // the "live" dot
        }
        dl->AddRect(p, q, col32(col, 0.35f), 6.0f);
    }

    void usageBar(float used01, float width, float height, const ImVec4& col) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(width, height));
        used01 = std::max(0.0f, std::min(1.0f, used01));
        dl->AddRectFilled(p, ImVec2(p.x + width, p.y + height), col32(1, 1, 1, 0.09f), 4.0f);
        if (used01 > 0.002f)
            dl->AddRectFilled(p, ImVec2(p.x + width * used01, p.y + height), col32(col, 0.85f), 4.0f);
        dl->AddRect(p, ImVec2(p.x + width, p.y + height), col32(col, 0.45f), 4.0f);
    }

    static const char* driveKind(UINT type) {
        switch (type) {
        case DRIVE_REMOVABLE:
            return "USB";
        case DRIVE_REMOTE:
            return "NET";
        case DRIVE_RAMDISK:
            return "RAM";
        default:
            return "DISK";
        }
    }

    // One drive: name, usage bar, used / free / total / percent, and its own live history graph.
    void drawDriveCard(const LiveMonitor::DriveRow& row, float width, bool withGraph) {
        const sys::DriveInfo& d = row.info;
        const float used01 =
            d.totalBytes
                ? 1.0f - static_cast<float>(static_cast<double>(d.freeBytes) / static_cast<double>(d.totalBytes))
                : 0.0f;
        const ImVec4 col         = d.frozen ? crimson() : loadColor(used01);
        const uint64_t usedBytes = d.totalBytes > d.freeBytes ? d.totalBytes - d.freeBytes : 0;
        std::string title        = util::toUtf8(d.root.substr(0, 2));
        const std::string label  = util::toUtf8(d.label);
        title += "  " + (label.empty() ? std::string(driveKind(d.type)) : S(label)) +
                 (d.isSystem ? "  [Windows]" : "") + "  " + driveKind(d.type);
        ImGui::TextColored(d.frozen ? crimson() : ImVec4(0.9f, 0.96f, 1, 1), "%s", title.c_str());
        char pct[24];
        std::snprintf(pct, sizeof pct, "%.0f%%", used01 * 100.0f);
        const float pw = ImGui::CalcTextSize(pct).x;
        ImGui::SameLine(width - pw);
        ImGui::TextColored(col, "%s", pct);
        usageBar(used01, width, 16.0f, col);
        const std::string line = T("Used", "مستخدم") + " " + fmtBytes(usedBytes) + "   |   " + T("Free", "فاضي") +
                                 " " + fmtBytes(d.freeBytes) + "   |   " + T("Total", "الإجمالي") + " " +
                                 fmtBytes(d.totalBytes) +
                                 (d.frozen ? "   |   " + T("protected", "محمي") : std::string());
        ImGui::TextColored(dimText(), "%s", S(line).c_str());
        if (withGraph && row.usage.size() >= 2)
            drawAreaGraph(row.usage, ImVec2(width, 34.0f), col, LiveMonitor::kDrivePoints);
        ImGui::Spacing();
    }

    // Compact version used in the Command Center side panel (both Simple and Tactical modes).
    void drawMiniMonitor() {
        const float w = ImGui::GetContentRegionAvail().x;
        heading(T("LIVE MEMORY & DRIVES", "الرامات والدرايفات لحظيًا"));
        char b[96];
        std::snprintf(b, sizeof b, "RAM  %.1f / %.1f GB   (%d%%)", mon_.ramUsedGB, mon_.ramTotalGB,
                      mon_.ramPercent);
        ImGui::TextColored(loadColor(static_cast<float>(mon_.ramPercent) / 100.0f), "%s", b);
        { // SWAN's own RAM (this process only), refreshed once a second
            static ULONGLONG s_at = 0;
            static double s_mb    = 0.0;
            const ULONGLONG tick  = GetTickCount64();
            if (tick - s_at > 1000) {
                PROCESS_MEMORY_COUNTERS pmc{};
                pmc.cb = sizeof(pmc);
                if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
                    s_mb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
                s_at = tick;
            }
            char sw[48];
            std::snprintf(sw, sizeof sw, "%.0f MB", s_mb);
            const std::string swLine = T("SWAN RAM", "رام سوان") + ": " + sw;
            ImGui::TextColored(ImVec4(0.9f, 0.96f, 1, 1), "%s", S(swLine).c_str());
        }
        drawAreaGraph(mon_.ram, ImVec2(w, 46.0f), loadColor(static_cast<float>(mon_.ramPercent) / 100.0f),
                      LiveMonitor::kRamPoints);
        ImGui::Spacing();
        for (const auto& row : mon_.drives) {
            const sys::DriveInfo& d = row.info;
            const float used01      = d.totalBytes ? 1.0f - static_cast<float>(static_cast<double>(d.freeBytes) /
                                                                               static_cast<double>(d.totalBytes))
                                                   : 0.0f;
            const ImVec4 col        = d.frozen ? crimson() : loadColor(used01);
            char t[96];
            std::snprintf(t, sizeof t, "%s  %.0f%%   %s %s", util::toUtf8(d.root.substr(0, 2)).c_str(),
                          used01 * 100.0f, fmtBytes(d.freeBytes).c_str(), T("free", "فاضي").c_str());
            ImGui::TextColored(dimText(), "%s", S(t).c_str());
            usageBar(used01, w, 8.0f, col);
        }
        if (mon_.drives.empty())
            ImGui::TextColored(dimText(), "%s", T("Reading drives...", "بقرا الدرايفات...").c_str());
    }

    void drawMonitorTab(const Layout& L) {
        const float ph = L.H - L.top - L.bottom - 8.0f;
        if (beginPanel("##swan_monitor", ImVec2(8, L.top + 4), ImVec2(L.W - 16, ph), 0.82f)) {
            const float total = ImGui::GetContentRegionAvail().x;
            const float leftW = total * 0.46f;
            ImGui::BeginChild("##mon_left", ImVec2(leftW, 0), 0, ImGuiWindowFlags_None);
            heading(T("LIVE RAM", "الرامات لحظيًا"));
            const float ramFrac = static_cast<float>(mon_.ramPercent) / 100.0f;
            const ImVec4 rc     = loadColor(ramFrac);
            {
                char head[160];
                std::snprintf(head, sizeof head, "%.1f GB / %.1f GB   %d%%", mon_.ramUsedGB, mon_.ramTotalGB,
                              mon_.ramPercent);
                const ImVec2 p0 = ImGui::GetCursorScreenPos();
                const float fs  = ImGui::GetFontSize() * 1.5f;
                ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(), fs, p0, col32(rc), head);
                ImGui::Dummy(ImVec2(1.0f, fs + 4.0f));
            }
            char fr[96];
            std::snprintf(fr, sizeof fr, "%s %.1f GB    %s %.1f GB", T("Used", "مستخدم").c_str(), mon_.ramUsedGB,
                          T("Free", "متاح").c_str(), mon_.ramAvailGB);
            ImGui::TextColored(dimText(), "%s", S(fr).c_str());
            drawAreaGraph(mon_.ram, ImVec2(leftW - 6.0f, 190.0f), rc, LiveMonitor::kRamPoints);
            ImGui::TextColored(
                dimText(), "%s",
                T("Last 2 minutes - updates twice a second", "آخر دقيقتين - بيتحدّث مرتين في الثانية").c_str());

            ImGui::Spacing();
            heading(T("TOP 3 MEMORY USERS", "أكتر 3 برامج استهلاكًا"));
            if (mon_.top.empty())
                ImGui::TextColored(dimText(), "%s", T("Reading processes...", "بقرا العمليات...").c_str());
            const double totalBytes = mon_.ramTotalGB * 1024.0 * 1024.0 * 1024.0;
            for (size_t i = 0; i < mon_.top.size(); ++i) {
                const auto& g = mon_.top[i];
                const float share =
                    totalBytes > 0 ? static_cast<float>(static_cast<double>(g.bytes) / totalBytes) : 0.0f;
                ImGui::TextColored(ImVec4(0.9f, 0.96f, 1, 1), "%zu. %s", i + 1, S(g.display).c_str());
                const std::string sz = fmtBytes(g.bytes);
                ImGui::SameLine(leftW - 14.0f - ImGui::CalcTextSize(sz.c_str()).x);
                ImGui::TextColored(dimText(), "%s", sz.c_str());
                usageBar(share, leftW - 6.0f, 8.0f, violet());
            }
            ImGui::TextColored(
                dimText(), "%s",
                T("Say: \"close the first one\" to close it.", "قول: \"اقفل الأول\" وأنا أقفله.").c_str());

            ImGui::Spacing();
            heading(T("SWAN SERVICES", "خدمات سوان"));
            const auto ag_ = &ag::Agent();
            char pr[96];
            if (ag_->installedAppsReady())
                std::snprintf(pr, sizeof pr, "%s: %zu",
                              T("Installed programs indexed", "برامج متسطبة مفهرسة").c_str(),
                              ag_->installedAppCount());
            else
                std::snprintf(pr, sizeof pr, "%s %zu ...", T("Indexing programs:", "بفهرس البرامج:").c_str(),
                              ag_->installedAppCount());
            ImGui::TextColored(cyan(), "%s", S(pr).c_str());
            ImGui::SameLine();
            if (ImGui::Button((T("Rescan", "افحص تاني") + "##rsapps").c_str()))
                ag_->rescanInstalledApps();
            const std::string eng = vo::Voice().speechEngineStatus();
            ImGui::TextColored(dimText(), "%s: %s", T("Speech engine", "محرك الكلام").c_str(),
                               eng.empty() ? T("idle", "جاهز").c_str() : eng.c_str());
            ImGui::TextColored(
                dimText(), "%s",
                T("Alt + X = start / stop voice from any window", "Alt + X = ابدأ / أوقف الصوت من أي نافذة")
                    .c_str());
            if (vo::Voice().geminiTtsQuotaExhausted()) {
                paragraph(Lg("Gemini voice quota ended - using Offline voice (add a new API key in Settings for "
                             "natural voice).",
                             "باقة صوت Gemini خلصت - شغال بالصوت الأوفلاين (حط API Key جديد في الإعدادات لرجوع "
                             "الصوت الطبيعي)."),
                          amber());
            } else {
                const std::string vu = vo::Voice().lastVoiceUsed();
                if (!vu.empty()) {
                    ImGui::TextColored(cyan(), "%s: %s", T("Active voice", "الصوت النشط").c_str(), S(vu).c_str());
                }
            }
            ImGui::EndChild();

            ImGui::SameLine();
            ImGui::BeginChild("##mon_right", ImVec2(0, 0), 0, ImGuiWindowFlags_None);
            heading(T("ALL DRIVES - LIVE", "كل الدرايفات - لحظيًا"));
            const float w = ImGui::GetContentRegionAvail().x - 8.0f;
            if (mon_.drives.empty())
                ImGui::TextColored(dimText(), "%s", T("Reading drives...", "بقرا الدرايفات...").c_str());
            for (const auto& row : mon_.drives)
                drawDriveCard(row, w, true);
            ImGui::TextColored(dimText(), "%s",
                               T("Every connected drive (C:, D:, USB, network). Refreshes every 3 seconds.",
                                 "كل درايف متوصل (C:، D:، فلاشة، شبكة). بيتحدّث كل 3 ثواني.")
                                   .c_str());
            ImGui::EndChild();
        }
        endPanel();
    }

    // ---- Live speech subtitle: what the microphone catches, word by word, while you talk
    // ----------------------------------------
    void drawLiveSubtitle(const Layout& L) {
        const uint64_t ver = vo::Voice().liveSubtitleVersion();
        if (ver != subVer_) {
            subVer_       = ver;
            subText_      = vo::Voice().liveSubtitle();
            subFinal_     = vo::Voice().liveSubtitleIsFinal();
            subChangedAt_ = time_;
        }
        const bool inCall     = vo::Voice().inCall();
        const bool recentText = !subText_.empty() && (time_ - subChangedAt_) < 6.0;
        if (!inCall && !recentText)
            return;
        if (showWizard_ || showPro_)
            return;

        const vo::CallState st = vo::Voice().state();
        const float w          = std::min(L.W - 40.0f, 1000.0f);
        const float h          = subText_.size() > 75 ? 114.0f : 94.0f;
        const ImVec2 pos((L.W - w) * 0.5f, L.H - L.bottom - h - 12.0f);
        ImGui::SetNextWindowPos(pos);
        ImGui::SetNextWindowSize(ImVec2(w, h));
        const ImVec4 accent =
            st == vo::CallState::Hearing ? crimson() : (st == vo::CallState::Speaking ? violet() : cyan());
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.02f, 0.02f, 0.035f, 0.90f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(accent.x, accent.y, accent.z, 0.75f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 10.0f));
        ImGui::Begin("##swan_subtitle", nullptr,
                     kPanelFlags | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoFocusOnAppearing |
                         ImGuiWindowFlags_NoInputs);

        // status line: pulsing dot + state + silence countdown
        ImDrawList* dl    = ImGui::GetWindowDrawList();
        const ImVec2 c    = ImGui::GetCursorScreenPos();
        const float pulse = 0.55f + 0.45f * std::sin(static_cast<float>(time_) * 7.0f);
        dl->AddCircleFilled(ImVec2(c.x + 6.0f, c.y + 9.0f), 5.0f,
                            col32(accent, st == vo::CallState::Hearing ? pulse : 0.8f));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 20.0f);
        ImGui::TextColored(accent, "%s", S(stateLabel(st)).c_str());
        if (st == vo::CallState::Hearing && vo::Voice().countdownFraction() < 0.999f) {
            char cd[32];
            std::snprintf(cd, sizeof cd, "%.1fs", vo::Voice().silenceRemainingSec());
            ImGui::SameLine(w - 36.0f - ImGui::CalcTextSize(cd).x);
            ImGui::TextColored(crimson(), "%s", cd);
        }

        // text: partial (white, caret) while talking, final (cyan) once recognised; only the tail is shown for
        // long sentences
        std::string shown = subText_;
        if (shown.size() > 170) {
            size_t cut = shown.size() - 170;
            while (cut < shown.size() && (static_cast<unsigned char>(shown[cut]) & 0xC0) == 0x80)
                ++cut;
            const size_t sp = shown.find(' ', cut);
            shown           = "... " + (sp == std::string::npos ? shown.substr(cut) : shown.substr(sp + 1));
        }
        if (shown.empty()) {
            if (st == vo::CallState::Hearing) {
                const int dots = 1 + static_cast<int>(time_ * 3.0) % 3;
                shown          = std::string(static_cast<size_t>(dots), '.');
            } else if (st == vo::CallState::Transcribing) {
                shown = Lg("Writing down what you said...", "بكتب كلامك...");
            } else {
                shown = Lg("Say something - I'm listening.", "اتكلم، أنا بسمعك.");
            }
            paragraph(shown, dimText(), w - 36.0f);
        } else {
            const bool partial = !subFinal_ && (st == vo::CallState::Hearing || st == vo::CallState::Transcribing);
            if (partial && std::fmod(time_, 1.0) < 0.55)
                shown += " |"; // blinking caret while the text is still coming in
            paragraph(shown, partial ? ImVec4(1, 1, 1, 1) : ImVec4(accent.x, accent.y, accent.z, 1.0f), w - 36.0f);
        }
        // thin live mic level at the bottom edge of the bar
        const float lvl = std::min(1.0f, vo::Voice().level() * 4.0f);
        if (inCall)
            dl->AddRectFilled(ImVec2(pos.x + 10.0f, pos.y + h - 8.0f),
                              ImVec2(pos.x + 10.0f + (w - 20.0f) * lvl, pos.y + h - 5.0f), col32(accent, 0.8f),
                              2.0f);
        ImGui::End();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);
    }

    // ---- Modals
    // ------------------------------------------------------------------------------------------------------------------------------------
    void drawModals(const Layout& L) {
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(1, 1));
        ImGui::Begin("##modal_host", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_NoScrollbar);
        const ImVec2 center(L.W * 0.5f, L.H * 0.5f);

        if (showWizard_) {
            if (!wizardOpened_) {
                ImGui::OpenPopup("SWAN_WIZARD");
                wizardOpened_ = true;
            }
            ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(std::min(820.0f, L.W - 40.0f), std::min(640.0f, L.H - 40.0f)));
            if (ImGui::BeginPopupModal("SWAN_WIZARD", nullptr,
                                       ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                           ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
                heading(T("WELCOME - CHOOSE YOUR PROTECTED ZONES", "أهلًا - اختار المناطق المحمية"));
                paragraph(Lg("Before SWAN looks at your PC, tell it where NOT to go. Pick any folders, drives or "
                             "files you want SWAN to stay away from. They are frozen IN PLACE: nothing is moved, "
                             "hidden or read. You can change this any time in Protected Zones.",
                             "قبل ما سوان يبص على جهازك، قوله فين ممنوع يروح. اختار أي فولدرات أو درايفات أو "
                             "ملفات عايز سوان يبعد عنها. بتتجمد مكانها: مفيش حاجة بتتنقل ولا بتتخبى ولا بتتقرا. "
                             "وتقدر تغيّر ده في أي وقت من المناطق المحمية."),
                          dimText());
                ImGui::Spacing();
                zoneControls();
                ImGui::Spacing();
                heading(T("YOUR PROTECTED ZONES", "مناطقك المحمية"));
                ImGui::BeginChild("##wzl", ImVec2(0, -48), 0, ImGuiWindowFlags_None);
                zoneList(true);
                ImGui::EndChild();
                if (ImGui::Button((T("Start SWAN", "ابدأ سوان") + "##ws").c_str(), ImVec2(200, 36))) {
                    sys::System().markFirstRunDone();
                    sys::System().startIndexing();
                    showWizard_ = false;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }

        if (wantUnfreezePopup_) {
            ImGui::OpenPopup("SWAN_UNFREEZE");
            wantUnfreezePopup_ = false;
        }
        ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal("SWAN_UNFREEZE", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
            ImGui::TextColored(crimson(), "%s", T("Unfreeze this item?", "تفك التجميد عن العنصر ده؟").c_str());
            ImGui::TextUnformatted(S(util::toUtf8(pendingUnfreeze_)).c_str());
            paragraph(Lg("SWAN will be allowed to scan, organize and clean it again.",
                         "سوان هيقدر يفحصه ويرتبه وينضفه تاني."),
                      dimText(), 420.0f);
            if (ImGui::Button((T("Unfreeze", "فك التجميد") + "##yes").c_str(), ImVec2(140, 0))) {
                sec::Security().blacklistRemove(pendingUnfreeze_);
                treeCache_.clear();
                pendingUnfreeze_.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button((T("Keep frozen", "سيبه متجمد") + "##no").c_str(), ImVec2(140, 0))) {
                pendingUnfreeze_.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (showPro_) {
            if (proOpenRequested_) {
                ImGui::OpenPopup("SWAN_PRO");
                proOpenRequested_ = false;
            }
            ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(std::min(860.0f, L.W - 40.0f), std::min(560.0f, L.H - 40.0f)));
            if (ImGui::BeginPopupModal("SWAN_PRO", nullptr,
                                       ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                           ImGuiWindowFlags_NoMove)) {
                heading(T("UPGRADE TO SWAN PRO", "ترقية للبريميوم - SWAN Pro"));
                ImGui::Columns(3, "##procols", false);
                ImGui::SetColumnWidth(0, 230);
                ImGui::SetColumnWidth(1, 270);
                ImGui::TextColored(dimText(), "%s", T("Feature", "الميزة").c_str());
                ImGui::NextColumn();
                ImGui::TextColored(dimText(), "SWAN Free");
                ImGui::NextColumn();
                ImGui::TextColored(cyan(), "SWAN Pro");
                ImGui::NextColumn();
                ImGui::Separator();
                for (const auto& row : swan::comparisonTable()) {
                    ImGui::TextUnformatted(S(arabic_ ? row.feature.ar : row.feature.en).c_str());
                    ImGui::NextColumn();
                    ImGui::TextColored(dimText(), "%s", S(arabic_ ? row.free.ar : row.free.en).c_str());
                    ImGui::NextColumn();
                    ImGui::TextColored(cyan(), "%s", S(arabic_ ? row.pro.ar : row.pro.en).c_str());
                    ImGui::NextColumn();
                }
                ImGui::Columns(1);
                ImGui::Spacing();
                heading(T("ACTIVATE A LICENSE KEY", "تفعيل مفتاح الترخيص"));
                ImGui::SetNextItemWidth(-110);
                ImGui::InputTextWithHint("##lic", "SWAN-XXXXXX-XXXXXX-...", licBuf_, sizeof licBuf_);
                ImGui::SameLine();
                if (ImGui::Button((T("Activate", "فعّل") + "##act").c_str(), ImVec2(100, 0))) {
                    const auto r = swan::Licenses().activate(licBuf_);
                    licMsg_      = arabic_ ? r.message.ar : r.message.en;
                    if (r.ok)
                        licBuf_[0] = 0;
                }
                if (!licMsg_.empty())
                    paragraph(licMsg_, cyan());
                ImGui::SetCursorPosY(ImGui::GetWindowHeight() - 48);
                if (ImGui::Button((T("Close", "إغلاق") + "##pc").c_str(), ImVec2(140, 34))) {
                    showPro_ = false;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }
        ImGui::End();
    }

    // ---- state
    // -----------------------------------------------------------------------------------------------------------------------------------------------
    GLFWwindow* window_      = nullptr;
    gfx::Renderer* renderer_ = nullptr;
    gfx::Scene currentScene_ = gfx::Scene::Core;
    float winW_ = 1280, winH_ = 720;
    double time_ = 0, drivesAt_ = -100, statsAt_ = -100, graphAt_ = -100;

    bool arabic_ = false, simple_ = true, speakTyped_ = false;
    int tab_ = 0;
    std::string banner_, guideBanner_, licMsg_;

    char inputBuf_[512], searchBuf_[128], zonePathBuf_[520], keyBuf_[256], licBuf_[512];
    uint64_t lastHistVer_ = 0;

    bool dragging_        = false;
    double dragOffX_ = 0, dragOffY_ = 0;

    sys::Telemetry tel_;
    std::vector<sys::DriveInfo> drives_;
    LiveMonitor monitor_;
    LiveMonitor::Snapshot mon_;
    std::string subText_;
    bool subFinal_       = true;
    uint64_t subVer_     = 0;
    double subChangedAt_ = -100;
    bool autoMicUi_      = true;
    mem::MemoryStats stats_;
    size_t chain_ = 0, lastGraphV_ = 0, lastGraphE_ = 0;

    std::unordered_map<std::wstring, std::vector<sys::DirEntryView>> treeCache_;
    std::vector<ds::FileRecord> searchHits_;

    std::vector<GNode> gnodes_;
    std::string selectedNode_;

    bool showWizard_ = false, wizardOpened_ = false, showPro_ = false, proOpenRequested_ = false,
         wantUnfreezePopup_ = false;
    std::wstring pendingUnfreeze_;
};

} // namespace swan::ui
