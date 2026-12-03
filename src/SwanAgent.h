#pragma once

#include "SwanGemini.h"
#include "SwanIntent.h"
#include "SwanMemory.h"
#include "SwanSystemController.h"
#include "SwanVoice.h"
#include "SwanLocalEngine.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include <tlhelp32.h>
#include <psapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace swan::agent {

namespace sec = swan::security;
namespace mem = swan::mem;
namespace sys = swan::sys;
using intent::Kind;
using intent::ParsedIntent;
using intent::Style;

struct ChatLine {
    bool fromUser = false;
    bool viaVoice = false;
    std::string text;
    Style style      = Style::English;
    int64_t unixTime = 0;
};

struct AgentReply {
    std::string text;
    Style style = Style::English;
    Kind kind   = Kind::None;
    bool ok     = false;
};

namespace detail {

struct Phrase {
    std::string en;
    std::string eg;
    std::string msa;
};
inline std::string pick(Style s, const Phrase& p) {
    return s == Style::Egyptian ? p.eg : s == Style::ArabicMSA ? p.msa : p.en;
}

inline std::string fmtBytes(uint64_t b) {
    char buf[48];
    if (b >= (1ull << 30))
        std::snprintf(buf, sizeof buf, "%.1f GB", static_cast<double>(b) / (1ull << 30));
    else if (b >= (1ull << 20))
        std::snprintf(buf, sizeof buf, "%.0f MB", static_cast<double>(b) / (1ull << 20));
    else
        std::snprintf(buf, sizeof buf, "%.0f KB", static_cast<double>(b) / 1024.0);
    return buf;
}

inline std::string num(uint64_t n) {
    return std::to_string(n);
}

inline std::string joinTokens(const std::vector<std::string>& t) {
    std::string s;
    for (const auto& x : t)
        s += (s.empty() ? "" : " ") + x;
    return s;
}

inline std::pair<std::string, std::string> folderLabel(const std::string& kf) {
    if (kf == "desktop")
        return {"Desktop", "سطح المكتب"};
    if (kf == "downloads")
        return {"Downloads", "التنزيلات"};
    if (kf == "documents")
        return {"Documents", "المستندات"};
    if (kf == "pictures")
        return {"Pictures", "الصور"};
    if (kf == "music")
        return {"Music", "الموسيقى"};
    if (kf == "videos")
        return {"Videos", "الفيديوهات"};
    if (kf == "all")
        return {"Desktop, Downloads, Documents and Pictures", "سطح المكتب والتنزيلات والمستندات والصور"};
    return {kf, kf};
}
inline std::string label(Style s, const std::string& kf) {
    const auto l = folderLabel(kf);
    return s == Style::English ? l.first : l.second;
}

inline std::string leaf(const std::wstring& path) {
    const std::filesystem::path p(path);
    const std::wstring n = p.filename().wstring();
    return util::toUtf8(n.empty() ? path : n);
}

inline void sendMediaKey(BYTE vk, int taps = 1) {
    for (int i = 0; i < taps; ++i) {
        keybd_event(vk, 0, 0, 0);
        keybd_event(vk, 0, KEYEVENTF_KEYUP, 0);
        if (i + 1 < taps)
            Sleep(15);
    }
}

} // namespace detail

// ============================================================================
//  Windows-side helpers
//    procs::   RAM status, process groups (Task-Manager style, one row per program), top consumers, graceful close
//    AppIndexer: background thread that fills intent::InstalledAppIndex from
//                 - Start Menu (current user + all users, *.lnk)
//                 - registry Uninstall keys (HKLM, HKLM\WOW6432Node, HKCU)
//                 - Program Files / Program Files (x86)
// ============================================================================
namespace fs = std::filesystem;

namespace procs {

struct RamInfo {
    double totalGB = 0, usedGB = 0, availGB = 0;
    int percent = 0;
};

inline RamInfo ram() {
    RamInfo r;
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        const double gb = 1024.0 * 1024.0 * 1024.0;
        r.totalGB       = static_cast<double>(ms.ullTotalPhys) / gb;
        r.availGB       = static_cast<double>(ms.ullAvailPhys) / gb;
        r.usedGB        = r.totalGB - r.availGB;
        r.percent       = static_cast<int>(ms.dwMemoryLoad);
    }
    return r;
}

struct Group {
    std::wstring exe;    // lower-case image name, e.g. L"chrome.exe"
    std::string display; // "Google Chrome"
    uint64_t bytes = 0;  // private working set summed over all its processes (what Task Manager calls "Memory")
    std::vector<DWORD> pids;
    bool closable = true;
};

// PROCESS_MEMORY_COUNTERS_EX2 (Windows 10+); declared here so the code compiles with any SDK.
struct PmcEx2 {
    DWORD cb;
    DWORD PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage,
        QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage, PrivateUsage,
        PrivateWorkingSetSize;
    ULONG64 SharedCommitUsage;
};

inline uint64_t privateBytes(HANDLE h) {
    PmcEx2 p{};
    p.cb = sizeof(p);
    if (GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&p), sizeof(p)) &&
        p.PrivateWorkingSetSize)
        return p.PrivateWorkingSetSize;
    PROCESS_MEMORY_COUNTERS_EX q{};
    q.cb = sizeof(q);
    if (GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&q), sizeof(q)))
        return q.WorkingSetSize;
    return 0;
}

inline std::wstring lowerW(std::wstring s) {
    for (auto& c : s)
        c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

// Operating-system / security / SWAN's own processes: never listed as "top consumers", never closable.
inline bool isProtectedExe(const std::wstring& lower) {
    static const std::set<std::wstring> p = {L"system",
                                             L"registry",
                                             L"memory compression",
                                             L"secure system",
                                             L"system idle process",
                                             L"svchost.exe",
                                             L"csrss.exe",
                                             L"smss.exe",
                                             L"wininit.exe",
                                             L"services.exe",
                                             L"lsass.exe",
                                             L"winlogon.exe",
                                             L"dwm.exe",
                                             L"fontdrvhost.exe",
                                             L"explorer.exe",
                                             L"sihost.exe",
                                             L"ctfmon.exe",
                                             L"taskhostw.exe",
                                             L"runtimebroker.exe",
                                             L"searchhost.exe",
                                             L"searchindexer.exe",
                                             L"startmenuexperiencehost.exe",
                                             L"shellexperiencehost.exe",
                                             L"textinputhost.exe",
                                             L"msmpeng.exe",
                                             L"nissrv.exe",
                                             L"securityhealthservice.exe",
                                             L"audiodg.exe",
                                             L"conhost.exe",
                                             L"wudfhost.exe",
                                             L"dllhost.exe",
                                             L"spoolsv.exe",
                                             L"lsaiso.exe",
                                             L"lockapp.exe",
                                             L"werfault.exe",
                                             L"applicationframehost.exe",
                                             L"whisper-server.exe",
                                             L"whisper-cli.exe"};
    return p.count(lower) != 0;
}

inline std::string displayNameFor(const std::wstring& exeLower) {
    std::wstring stemW = exeLower;
    if (stemW.size() > 4 && stemW.compare(stemW.size() - 4, 4, L".exe") == 0)
        stemW.resize(stemW.size() - 4);
    const std::string stem                                = util::toUtf8(stemW);
    static const std::map<std::string, std::string> known = {{"chrome", "Google Chrome"},
                                                             {"msedge", "Microsoft Edge"},
                                                             {"firefox", "Firefox"},
                                                             {"code", "VS Code"},
                                                             {"cursor", "Cursor"},
                                                             {"windsurf", "Windsurf"},
                                                             {"discord", "Discord"},
                                                             {"spotify", "Spotify"},
                                                             {"whatsapp", "WhatsApp"},
                                                             {"whatsapp.root", "WhatsApp"},
                                                             {"telegram", "Telegram"},
                                                             {"ms-teams", "Microsoft Teams"},
                                                             {"teams", "Microsoft Teams"},
                                                             {"slack", "Slack"},
                                                             {"zoom", "Zoom"},
                                                             {"outlook", "Outlook"},
                                                             {"winword", "Word"},
                                                             {"excel", "Excel"},
                                                             {"powerpnt", "PowerPoint"},
                                                             {"notepad", "Notepad"},
                                                             {"steam", "Steam"},
                                                             {"steamwebhelper", "Steam"},
                                                             {"vlc", "VLC"},
                                                             {"potplayer64", "PotPlayer"},
                                                             {"obs64", "OBS Studio"},
                                                             {"brave", "Brave"},
                                                             {"opera", "Opera"},
                                                             {"operagx", "Opera GX"},
                                                             {"vivaldi", "Vivaldi"},
                                                             {"comet", "Comet Browser"},
                                                             {"photoshop", "Photoshop"},
                                                             {"illustrator", "Illustrator"},
                                                             {"acrobat", "Acrobat"},
                                                             {"onedrive", "OneDrive"},
                                                             {"dropbox", "Dropbox"},
                                                             {"teamviewer", "TeamViewer"},
                                                             {"anydesk", "AnyDesk"},
                                                             {"devenv", "Visual Studio"},
                                                             {"pycharm64", "PyCharm"},
                                                             {"idea64", "IntelliJ IDEA"},
                                                             {"studio64", "Android Studio"},
                                                             {"matlab", "MATLAB"},
                                                             {"node", "Node.js"},
                                                             {"python", "Python"},
                                                             {"java", "Java"},
                                                             {"javaw", "Java"},
                                                             {"blender", "Blender"},
                                                             {"taskmgr", "Task Manager"},
                                                             {"mspaint", "Paint"},
                                                             {"calculatorapp", "Calculator"},
                                                             {"windowsterminal", "Terminal"},
                                                             {"powershell", "PowerShell"},
                                                             {"pwsh", "PowerShell"},
                                                             {"cmd", "Command Prompt"},
                                                             {"winrar", "WinRAR"},
                                                             {"7zfm", "7-Zip"},
                                                             {"virtualbox", "VirtualBox"},
                                                             {"vmware", "VMware"},
                                                             {"epicgameslauncher", "Epic Games"},
                                                             {"riotclientservices", "Riot Client"},
                                                             {"valorant", "VALORANT"},
                                                             {"docker desktop", "Docker Desktop"},
                                                             {"postman", "Postman"},
                                                             {"figma", "Figma"},
                                                             {"notion", "Notion"},
                                                             {"obsidian", "Obsidian"},
                                                             {"capcut", "CapCut"},
                                                             {"canva", "Canva"}};
    const auto it                                         = known.find(stem);
    if (it != known.end())
        return it->second;
    for (const auto& a : intent::appTable()) {
        std::string tgt = a.launchTarget;
        if (tgt.find(':') != std::string::npos)
            continue;
        if (tgt == stem || std::string(a.id) == stem)
            return a.display;
    }
    std::string d = stem;
    if (!d.empty())
        d[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(d[0])));
    return d;
}

// One row per program (all of Chrome's processes together), same-session user processes only. Largest memory
// first.
inline std::vector<Group> groups(bool onlyClosable) {
    std::map<std::wstring, Group> g;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return {};
    const DWORD me  = GetCurrentProcessId();
    DWORD mySession = 0;
    ProcessIdToSessionId(me, &mySession);
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    std::set<std::wstring> ownExe;
    if (Process32FirstW(snap, &pe)) {
        do {
            const DWORD pid = pe.th32ProcessID;
            if (pid <= 4)
                continue;
            const std::wstring exe = lowerW(pe.szExeFile);
            if (pid == me) {
                ownExe.insert(exe);
                continue;
            }
            DWORD sess = 0;
            if (!ProcessIdToSessionId(pid, &sess) || sess != mySession)
                continue;
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!h)
                continue;
            const uint64_t b = privateBytes(h);
            CloseHandle(h);
            Group& G = g[exe];
            G.exe    = exe;
            G.bytes += b;
            G.pids.push_back(pid);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    std::vector<Group> out;
    for (auto& kv : g) {
        Group G    = std::move(kv.second);
        G.closable = !isProtectedExe(G.exe) && ownExe.count(G.exe) == 0;
        if (onlyClosable && !G.closable)
            continue;
        G.display = displayNameFor(G.exe);
        out.push_back(std::move(G));
    }
    std::sort(out.begin(), out.end(), [](const Group& a, const Group& b) { return a.bytes > b.bytes; });
    return out;
}

inline std::vector<Group> topConsumers(size_t n) {
    std::vector<Group> all = groups(true);
    if (all.size() > n)
        all.resize(n);
    return all;
}

inline bool pidAlive(DWORD pid) {
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h)
        return false;
    const bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
}

// Visible, un-owned top-level windows that belong to one of `pids`; posts WM_CLOSE to them when `post`.
inline size_t topLevelWindows(const std::set<DWORD>& pids, bool post) {
    struct Ctx {
        const std::set<DWORD>* pids;
        bool post;
        size_t n;
    } ctx{&pids, post, 0};
    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER) != nullptr)
                return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (!c->pids->count(pid))
                return TRUE;
            ++c->n;
            if (c->post)
                PostMessageW(h, WM_CLOSE, 0, 0);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.n;
}

struct CloseOutcome {
    bool closed      = false;
    bool hadWindows  = false;
    bool isProtected = false;
};

// Graceful (WM_CLOSE: the program may still ask "save changes?"). force = TerminateProcess, only after the user
// said yes.
inline CloseOutcome closeGroup(const Group& g, bool force) {
    CloseOutcome o;
    if (!g.closable) {
        o.isProtected = true;
        return o;
    }
    const std::set<DWORD> pids(g.pids.begin(), g.pids.end());
    auto anyAlive = [&] {
        for (DWORD p : pids)
            if (pidAlive(p))
                return true;
        return false;
    };
    if (!force) {
        o.hadWindows = topLevelWindows(pids, true) > 0;
        for (int i = 0; i < 30; ++i) { // up to 3 s
            Sleep(100);
            if (!anyAlive()) {
                o.closed = true;
                break;
            }
            if (o.hadWindows && i >= 6 && topLevelWindows(pids, false) == 0) {
                o.closed = true;
                break;
            } // windows gone, only background helpers left
        }
        return o;
    }
    for (DWORD pid : pids) {
        HANDLE h = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
        if (!h)
            continue;
        wchar_t buf[MAX_PATH * 2] = {};
        DWORD n                   = MAX_PATH * 2;
        // PID re-use guard: only terminate if the pid still belongs to the same program
        if (QueryFullProcessImageNameW(h, 0, buf, &n) &&
            lowerW(std::filesystem::path(buf).filename().wstring()) == g.exe)
            TerminateProcess(h, 1);
        CloseHandle(h);
    }
    Sleep(400);
    o.closed = !anyAlive();
    return o;
}

} // namespace procs

class AppIndexer {
  public:
    AppIndexer()                             = default;
    AppIndexer(const AppIndexer&)            = delete;
    AppIndexer& operator=(const AppIndexer&) = delete;
    ~AppIndexer() { stop(); }

    // Starts (or restarts) the background scan. Returns immediately.
    void start() {
        std::lock_guard<std::mutex> lk(ctlMu_);
        if (scanning_.load())
            return;
        if (th_.joinable())
            th_.join();
        quit_     = false;
        scanning_ = true;
        found_    = 0;
        th_       = std::thread([this] {
            run();
            scanning_ = false;
        });
    }
    void stop() {
        quit_ = true;
        std::thread t;
        {
            std::lock_guard<std::mutex> lk(ctlMu_);
            t = std::move(th_);
        }
        if (t.joinable())
            t.join();
    }
    bool ready() const { return ready_.load(); }
    bool scanning() const { return scanning_.load(); }
    size_t found() const { return found_.load(); } // programs found so far while the scan is still running
    // Blocks (polling) until the first scan finished or `ms` elapsed.
    bool waitReady(unsigned ms) const {
        const ULONGLONG until = GetTickCount64() + ms;
        while (!ready_.load() && scanning_.load() && GetTickCount64() < until)
            Sleep(25);
        return ready_.load();
    }
    std::shared_ptr<const intent::InstalledAppIndex> index() const {
        std::lock_guard<std::mutex> lk(idxMu_);
        return idx_;
    }

    static bool launchPath(const std::wstring& path) {
        if (path.empty())
            return false;
        const std::wstring dir = std::filesystem::path(path).parent_path().wstring();
        HINSTANCE h = ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, dir.empty() ? nullptr : dir.c_str(),
                                    SW_SHOWNORMAL);
        return reinterpret_cast<INT_PTR>(h) > 32;
    }

  private:
    static std::wstring expandEnv(const std::wstring& s) {
        if (s.find(L'%') == std::wstring::npos)
            return s;
        wchar_t buf[MAX_PATH * 2] = {};
        const DWORD n             = ExpandEnvironmentStringsW(s.c_str(), buf, MAX_PATH * 2);
        return (n > 0 && n < MAX_PATH * 2) ? std::wstring(buf) : s;
    }
    static bool endsWithI(const std::wstring& s, const wchar_t* suf) {
        const std::wstring x = procs::lowerW(s);
        const std::wstring y = procs::lowerW(suf);
        return x.size() >= y.size() && x.compare(x.size() - y.size(), y.size(), y) == 0;
    }
    static std::wstring regStr(HKEY k, const wchar_t* name) {
        DWORD type = 0, size = 0;
        if (RegQueryValueExW(k, name, nullptr, &type, nullptr, &size) != ERROR_SUCCESS ||
            (type != REG_SZ && type != REG_EXPAND_SZ) || size < 2)
            return {};
        std::wstring v(size / sizeof(wchar_t) + 1, L'\0');
        DWORD sz2 = size;
        if (RegQueryValueExW(k, name, nullptr, &type, reinterpret_cast<LPBYTE>(v.data()), &sz2) != ERROR_SUCCESS)
            return {};
        v.resize(wcsnlen(v.c_str(), v.size()));
        return type == REG_EXPAND_SZ ? expandEnv(v) : v;
    }
    static DWORD regDword(HKEY k, const wchar_t* name) {
        DWORD type = 0, v = 0, size = sizeof(v);
        if (RegQueryValueExW(k, name, nullptr, &type, reinterpret_cast<LPBYTE>(&v), &size) != ERROR_SUCCESS ||
            type != REG_DWORD)
            return 0;
        return v;
    }

    // "C:\Program Files\App\app.exe,0" / "\"C:\...\app.exe\",-101" -> the exe path when it exists
    static std::wstring exeFromIconSpec(std::wstring s) {
        s = expandEnv(s);
        while (!s.empty() && s.front() == L'"')
            s.erase(s.begin());
        const size_t q = s.find(L'"');
        if (q != std::wstring::npos)
            s.resize(q);
        const size_t comma = s.rfind(L',');
        if (comma != std::wstring::npos && comma + 1 < s.size() &&
            (std::iswdigit(s[comma + 1]) || s[comma + 1] == L'-'))
            s.resize(comma);
        std::error_code ec;
        return (endsWithI(s, L".exe") && fs::is_regular_file(s, ec)) ? s : std::wstring();
    }

    // The program's main executable inside `dir` (depth <= 2): the exe whose name sounds like the program, else
    // the biggest one.
    std::wstring pickMainExe(const std::wstring& dir, const std::string& programName) const {
        std::error_code ec;
        if (dir.empty() || !fs::is_directory(dir, ec))
            return {};
        static const char* bad[] = {"unins",   "uninst", "setup",    "install",        "update",   "upgrade",
                                    "crash",   "helper", "report",   "vc_redist",      "redist",   "dxsetup",
                                    "elevate", "notif",  "cefsharp", "launcherhelper", "squirrel", "diagnos"};
        const std::string sk     = intent::detail::phoneticSkeleton(programName);
        std::wstring bestPath, biggestPath;
        double bestScore  = 0.0;
        uintmax_t biggest = 0;
        size_t visited    = 0;
        auto consider     = [&](const fs::path& p) {
            if (!endsWithI(p.wstring(), L".exe"))
                return;
            const std::string stem = ds::detail::normalizeKey(ds::detail::wideToUtf8(p.stem().wstring()));
            for (const char* b : bad)
                if (stem.find(b) != std::string::npos)
                    return;
            const double sc = intent::detail::editSimilarity(sk, intent::detail::phoneticSkeleton(stem));
            if (sc > bestScore) {
                bestScore = sc;
                bestPath  = p.wstring();
            }
            std::error_code e2;
            const uintmax_t sz = fs::file_size(p, e2);
            if (!e2 && sz > biggest) {
                biggest     = sz;
                biggestPath = p.wstring();
            }
        };
        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end && visited < 400; it.increment(ec), ++visited) {
            if (quit_.load())
                return {};
            if (it->is_regular_file(ec))
                consider(it->path());
            else if (it->is_directory(ec)) {
                size_t inner = 0;
                std::error_code e3;
                for (fs::directory_iterator it2(it->path(), fs::directory_options::skip_permission_denied, e3),
                     end2;
                     !e3 && it2 != end2 && inner < 200; it2.increment(e3), ++inner)
                    if (it2->is_regular_file(e3))
                        consider(it2->path());
            }
        }
        if (bestScore >= 0.6)
            return bestPath;
        return biggest > 5ull * 1024 * 1024 ? biggestPath : std::wstring();
    }

    void scanStartMenu(intent::InstalledAppIndex& idx) {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IShellLinkW* sl  = nullptr;
        IPersistFile* pf = nullptr;
        if (SUCCEEDED(CoCreateInstance(__uuidof(ShellLink), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IShellLinkW),
                                       reinterpret_cast<void**>(&sl))) &&
            sl)
            sl->QueryInterface(__uuidof(IPersistFile), reinterpret_cast<void**>(&pf));
        const KNOWNFOLDERID* ids[] = {&FOLDERID_Programs, &FOLDERID_CommonPrograms};
        for (const KNOWNFOLDERID* id : ids) {
            const std::wstring root = sec::pathutil::knownFolder(*id);
            std::error_code ec;
            if (root.empty() || !fs::is_directory(root, ec))
                continue;
            for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec)) {
                if (quit_.load())
                    break;
                if (!it->is_regular_file(ec) || !endsWithI(it->path().wstring(), L".lnk"))
                    continue;
                const std::string name = ds::detail::wideToUtf8(it->path().stem().wstring());
                if (intent::isNoiseAppName(name))
                    continue;
                std::wstring target;
                if (pf && sl && SUCCEEDED(pf->Load(it->path().c_str(), STGM_READ))) {
                    wchar_t buf[MAX_PATH * 2] = {};
                    if (SUCCEEDED(sl->GetPath(buf, MAX_PATH * 2, nullptr, SLGP_RAWPATH)))
                        target = expandEnv(buf);
                }
                if (!target.empty()) {
                    if (fs::is_directory(target, ec))
                        continue; // folder shortcuts
                    const bool runnable =
                        endsWithI(target, L".exe") || endsWithI(target, L".bat") || endsWithI(target, L".cmd");
                    if (!runnable)
                        continue; // docs / links / .msc tools
                    const std::string stem =
                        ds::detail::normalizeKey(ds::detail::wideToUtf8(fs::path(target).stem().wstring()));
                    if (stem.find("unins") != std::string::npos)
                        continue;
                }
                if (idx.add(name, it->path().wstring(), "lnk"))
                    ++found_;
            }
        }
        if (pf)
            pf->Release();
        if (sl)
            sl->Release();
        if (SUCCEEDED(hr))
            CoUninitialize();
    }

    void scanUninstallKey(HKEY root, const wchar_t* subkey, REGSAM view, intent::InstalledAppIndex& idx) {
        HKEY h = nullptr;
        if (RegOpenKeyExW(root, subkey, 0, KEY_READ | view, &h) != ERROR_SUCCESS)
            return;
        for (DWORD i = 0;; ++i) {
            if (quit_.load())
                break;
            wchar_t name[256];
            DWORD len        = 256;
            const LSTATUS st = RegEnumKeyExW(h, i, name, &len, nullptr, nullptr, nullptr, nullptr);
            if (st == ERROR_NO_MORE_ITEMS)
                break;
            if (st != ERROR_SUCCESS)
                continue;
            HKEY k = nullptr;
            if (RegOpenKeyExW(h, name, 0, KEY_READ | view, &k) != ERROR_SUCCESS)
                continue;
            const std::wstring disp      = regStr(k, L"DisplayName");
            const bool isSystemComponent = regDword(k, L"SystemComponent") == 1;
            const bool isPatch           = !regStr(k, L"ParentKeyName").empty();
            const std::wstring rel       = procs::lowerW(regStr(k, L"ReleaseType"));
            const bool isUpdate =
                rel.find(L"update") != std::wstring::npos || rel.find(L"hotfix") != std::wstring::npos;
            if (!disp.empty() && !isSystemComponent && !isPatch && !isUpdate) {
                const std::string utf = ds::detail::wideToUtf8(disp);
                if (!intent::isNoiseAppName(utf)) {
                    std::wstring launch = exeFromIconSpec(regStr(k, L"DisplayIcon"));
                    if (launch.empty()) {
                        std::wstring loc = regStr(k, L"InstallLocation");
                        while (!loc.empty() && (loc.back() == L'\\' || loc.back() == L'"'))
                            loc.pop_back();
                        while (!loc.empty() && loc.front() == L'"')
                            loc.erase(loc.begin());
                        launch = pickMainExe(loc, utf);
                    }
                    if (idx.add(utf, launch, "reg"))
                        ++found_;
                }
            }
            RegCloseKey(k);
        }
        RegCloseKey(h);
    }

    void scanProgramFiles(intent::InstalledAppIndex& idx) {
        static const std::set<std::string> skip = {"common files",
                                                   "windowsapps",
                                                   "modifiablewindowsapps",
                                                   "uninstall information",
                                                   "windows defender",
                                                   "windows defender advanced threat protection",
                                                   "windows mail",
                                                   "windows media player",
                                                   "windows nt",
                                                   "windows photo viewer",
                                                   "windows portable devices",
                                                   "windows security",
                                                   "windows sidebar",
                                                   "internet explorer",
                                                   "msbuild",
                                                   "reference assemblies",
                                                   "dotnet",
                                                   "microsoft update health tools",
                                                   "windowspowershell",
                                                   "microsoft.net",
                                                   "installshield installation information"};
        const KNOWNFOLDERID* ids[]              = {&FOLDERID_ProgramFiles, &FOLDERID_ProgramFilesX86};
        std::set<std::wstring> seen;
        for (const KNOWNFOLDERID* id : ids) {
            const std::wstring root = sec::pathutil::knownFolder(*id);
            std::error_code ec;
            if (root.empty() || !fs::is_directory(root, ec) || !seen.insert(procs::lowerW(root)).second)
                continue;
            for (fs::directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec)) {
                if (quit_.load())
                    return;
                if (!it->is_directory(ec))
                    continue;
                const std::string name = ds::detail::wideToUtf8(it->path().filename().wstring());
                if (skip.count(ds::detail::normalizeKey(name)) || intent::isNoiseAppName(name))
                    continue;
                const auto covered = idx.find(name, 1); // the Start Menu / registry already listed it
                if (!covered.empty() && covered[0].score >= 0.84)
                    continue;
                const std::wstring exe = pickMainExe(it->path().wstring(), name);
                if (!exe.empty() && idx.add(name, exe, "dir"))
                    ++found_;
            }
        }
    }

    void run() {
        auto idx = std::make_shared<intent::InstalledAppIndex>();
        try {
            scanStartMenu(*idx); // 1. Start Menu (user + all users)
            scanUninstallKey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
                             KEY_WOW64_64KEY, *idx); // 2. registry
            scanUninstallKey(HKEY_LOCAL_MACHINE,
                             L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
                             KEY_WOW64_64KEY, *idx);
            scanUninstallKey(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
                             KEY_WOW64_64KEY, *idx);
            scanProgramFiles(*idx); // 3. Program Files (x64 + x86)
        } catch (...) {
        }
        if (quit_.load())
            return;
        {
            std::lock_guard<std::mutex> lk(idxMu_);
            idx_ = std::move(idx); // published once, read-only afterwards: lookups need no lock
        }
        ready_ = true;
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1,
                                 (SIZE_T)-1); // indexing finished: hand the extra RAM back to Windows right away
    }

    std::atomic<bool> ready_{false}, scanning_{false}, quit_{false};
    std::atomic<size_t> found_{0};
    mutable std::mutex ctlMu_, idxMu_;
    std::thread th_;
    std::shared_ptr<const intent::InstalledAppIndex> idx_;
};

class SwanAgent {
  public:
    static SwanAgent& instance() {
        static SwanAgent a;
        return a;
    }
    SwanAgent(const SwanAgent&)            = delete;
    SwanAgent& operator=(const SwanAgent&) = delete;
    ~SwanAgent() { stop(); }

    void start() {
        {
            std::lock_guard<std::mutex> lk(qMu_);
            if (running_)
                return;
            running_ = true;
            worker_  = std::thread([this] { workerLoop(); });
        }
        apps_.start(); // installed-programs index is built in the background right away
    }
    void stop() {
        apps_.stop();
        {
            std::lock_guard<std::mutex> lk(qMu_);
            if (!running_)
                return;
            running_ = false;
        }
        qCv_.notify_all();
        if (worker_.joinable())
            worker_.join();
    }

    // ---- installed programs (for the HUD / diagnostics)
    // ------------------------------------------------------------------
    bool installedAppsReady() const { return apps_.ready(); }
    size_t installedAppCount() const {
        const auto idx = apps_.index();
        return idx ? idx->size() : apps_.found();
    }
    std::vector<std::string> completeAppName(const std::string& prefix, size_t maxResults = 8) const {
        const auto idx = apps_.index();
        return idx ? idx->complete(prefix, maxResults) : std::vector<std::string>();
    }
    void rescanInstalledApps() { apps_.start(); }

    void attachVoice() {
        voice::Voice().setHandler([this](const std::string& transcript, Style style) -> std::string {
            addLine(true, true, transcript, style);
            AgentReply r = handle(transcript);
            addLine(false, true, r.text, r.style);
            return r.text;
        });
        voice::Voice().setNotifier([this](const std::string& en, const std::string& ar, Style style) {
            addLine(false, true, style == Style::English ? en : ar, style);
        });
    }

    void submit(const std::string& text, bool speakReply = false) {
        if (text.empty())
            return;
        addLine(true, false, text, intent::detectStyle(text));
        {
            std::lock_guard<std::mutex> lk(qMu_);
            queue_.push_back({text, speakReply});
        }
        qCv_.notify_one();
    }
    bool busy() const { return busy_ || pending() > 0; }
    size_t pending() const {
        std::lock_guard<std::mutex> lk(qMu_);
        return queue_.size();
    }

    std::vector<ChatLine> history(size_t maxLines = 60) const {
        std::lock_guard<std::mutex> lk(hMu_);
        const size_t from = history_.size() > maxLines ? history_.size() - maxLines : 0;
        return std::vector<ChatLine>(history_.begin() + static_cast<std::ptrdiff_t>(from), history_.end());
    }
    uint64_t historyVersion() const { return histVersion_; }

    // ------------------------------------------------------------------------------------------------------------------------
    //  The brain.  Order: (1) multi-turn follow-up answer  (2) offline parser  (3) bare program name  (4) Gemini
    //  (5) offline chat
    // ------------------------------------------------------------------------------------------------------------------------
    AgentReply handle(const std::string& text) {
        AgentReply out;
        out.style = intent::detectStyle(text);

        // phase-1 semantic engine (colloquial / mis-heard phrasing -> canonical command), then the offline parser
        const std::string resolvedText = swan::local_engine::mapColloquialCommand(text);
        ParsedIntent pi                = intent::parse(resolvedText);
        pi.style = out.style; // reply in the language the user SPOKE, not the language of the canonical command
        pi.raw   = text;

        Pending pend;
        if (takePending(pend)) {
            AgentReply r;
            if (resolvePending(pend, text, pi, r))
                return r;
        }

        if (resolvedText == "no action") { // the semantic engine saw an explicit "don't ..." -> never run anything
            pi.missing = "negated";
            return answerMissing(pi);
        }
        if (pi.kind == Kind::None && !pi.missing.empty())
            return answerMissing(pi);
        if (pi.kind != Kind::None && pi.confidence >= 0.7f)
            return execute(pi);

        {
            AgentReply r;
            if (tryBareProgramName(text, out.style, r))
                return r;
        }

        if (ai::Gemini().hasKey()) {
            const GeminiTurn g = askGemini(text, out.style);
            if (g.error.empty()) {
                if (g.isFunction) {
                    ParsedIntent fp = fromFunctionCall(g.name, g.args, text, out.style);
                    if (fp.kind != Kind::None)
                        return execute(fp);
                }
                if (!g.text.empty()) {
                    out.text = g.text;
                    swan::local_engine::localizeActionReply(text, out.text);
                    out.ok = true;
                    noteChat(text, g.text);
                    return out;
                }
            }
        }
        if (pi.kind != Kind::None)
            return execute(pi);
        out.text = swan::local_engine::smartOfflineReply(text, out.style);
        swan::local_engine::localizeActionReply(text, out.text);
        out.ok = true;
        return out;
    }

    AgentReply execute(const ParsedIntent& pi) {
        AgentReply r;
        r.style = pi.style;
        r.kind  = pi.kind;
        switch (pi.kind) {
        case Kind::OpenTarget:
            return doOpen(pi);
        case Kind::LaunchApp:
            return doLaunch(pi);
        case Kind::CloseApp:
            return doClose(pi);
        case Kind::OrganizeFolder:
            return doOrganize(pi);
        case Kind::CleanCache:
            return doClean(pi);
        case Kind::ScanPc:
            return doScan(pi);
        case Kind::UndoLast:
            return doUndo(pi);
        case Kind::PcStatus:
            return doStatus(pi);
        case Kind::PrepCoding:
            return doCoding(pi);
        case Kind::ListDrives:
            return doDrives(pi);
        case Kind::FreezePath:
            return doFreeze(pi);
        case Kind::AppCount:
            return doAppCount(pi);
        case Kind::RamStatus:
            return doRam(pi);
        case Kind::Volume:
            return doVolume(pi);
        case Kind::Time:
            return doTime(pi);
        case Kind::ScreenVision:
            return doScreenVision(pi);
        case Kind::UnfreezeRefused:
            r.text = detail::pick(
                pi.style,
                {"I can't lift protection myself - that's deliberate. Open Protected Zones and unfreeze it there.",
                 "أنا مبقدرش أفك الحماية بنفسي، ده مقصود. افتح المناطق المحمية وفكها من هناك.",
                 "لا أستطيع رفع الحماية بنفسي، وهذا مقصود. افتح المناطق المحمية وارفعها من هناك."});
            r.ok = true;
            return r;
        case Kind::StopListening:
            r.text = detail::pick(pi.style, {"Okay, I'll stop listening. Tap the mic when you need me.",
                                             "تمام، هبطل أسمع. دوس على الميكروفون لما تحتاجني.",
                                             "حسنًا، سأتوقف عن الاستماع. اضغط على الميكروفون عندما تحتاجني."});
            r.ok   = true;
            voice::Voice().stopCall();
            return r;
        case Kind::Greeting:
            r.text = detail::pick(pi.style,
                                  {"Hey! SWAN online. What do you need?", "أهلاً بيك! سوان معاك، تحب أعملك إيه؟",
                                   "مرحبًا! سوان في خدمتك، كيف أساعدك؟"});
            r.ok   = true;
            return r;
        case Kind::Help:
            r.text = detail::pick(
                pi.style,
                {"I can open any folder, file, drive or installed program by name, organize your loose files, "
                 "clean junk, scan your drives, undo my last move, report your RAM and the heaviest programs, "
                 "close them for you, control volume, and tell the time. Protected Zones are never touched.",
                 "أقدر أفتحلك أي فولدر أو ملف أو درايف أو برنامج متسطب بالاسم، وأرتبلك الملفات، وأنضف الجهاز، "
                 "وأفحص الدرايفات، وأتراجع عن آخر حاجة، وأقولك الرامات وأتقل البرامج وأقفلهالك، وأتحكم في الصوت، "
                 "وأقولك الساعة كام. والمناطق المحمية مبلمسهاش أبدًا.",
                 "أستطيع فتح أي مجلد أو ملف أو قرص أو برنامج مثبت بالاسم، وترتيب ملفاتك، وتنظيف الجهاز، وفحص "
                 "الأقراص، والتراجع عن آخر خطوة، وعرض الذاكرة وأثقل البرامج وإغلاقها، والتحكم في الصوت، وإخبارك "
                 "بالوقت. أما المناطق المحمية فلا ألمسها أبدًا."});
            r.ok = true;
            return r;
        case Kind::None:
            break;
        }
        r.text = swan::local_engine::smartOfflineReply(pi.raw, pi.style);
        r.ok   = true;
        return r;
    }

  private:
    SwanAgent() = default;

    struct Job {
        std::string text;
        bool speak;
    };
    struct GeminiTurn {
        bool isFunction = false;
        std::string name;
        ai::json args;
        std::string text;
        std::string error;
    };

    // ---- multi-turn follow-up context (pendingFollowUp_)
    // -------------------------------------------------------------------- kind: "organize" | "open" | "find" |
    // "launch_app" | "close" | "ram_close" | "launch_confirm" | "force_close"
    struct Pending {
        std::string kind;
        Style style         = Style::English;
        ULONGLONG expiresAt = 0;
        std::string name;    // launch_confirm / force_close: what we asked about
        std::wstring launch; // launch_confirm: the path to start
        procs::Group group;  // force_close: the program to terminate
    };

    void setPending(Pending p) {
        p.expiresAt = GetTickCount64() + 60000; // the question stays open for 60 s
        std::lock_guard<std::mutex> lk(pendMu_);
        pendingFollowUp_ = std::move(p);
    }
    void setPending(const std::string& kind, Style style) {
        Pending p;
        p.kind  = kind;
        p.style = style;
        setPending(std::move(p));
    }
    // Returns the open question (and clears it). False when there is none or it expired.
    bool takePending(Pending& out) {
        std::lock_guard<std::mutex> lk(pendMu_);
        if (pendingFollowUp_.kind.empty())
            return false;
        const bool alive = GetTickCount64() < pendingFollowUp_.expiresAt;
        if (alive)
            out = std::move(pendingFollowUp_);
        pendingFollowUp_ = Pending();
        return alive;
    }

    static AgentReply say(Style s, const detail::Phrase& p, bool ok = true) {
        AgentReply r;
        r.style = s;
        r.text  = detail::pick(s, p);
        r.ok    = ok;
        return r;
    }

    // A complete NEW command (with its own verb) is never swallowed as an "answer".
    static bool isFreshCommand(const ParsedIntent& pi) {
        if (pi.confidence < 0.9f)
            return false;
        switch (pi.kind) {
        case Kind::OrganizeFolder:
        case Kind::CleanCache:
        case Kind::UndoLast:
        case Kind::ScanPc:
        case Kind::CloseApp:
        case Kind::PcStatus:
        case Kind::RamStatus:
        case Kind::AppCount:
        case Kind::ListDrives:
        case Kind::Volume:
        case Kind::Time:
        case Kind::StopListening:
        case Kind::ScreenVision:
        case Kind::PrepCoding:
        case Kind::FreezePath:
            return true;
        default:
            return false;
        }
    }

    // Turns the user's NEXT message into the missing piece of the previous question ("الديسكتوب", "كل الملفات",
    // "فوتوشوب", "الأول"). Returns true when the message was consumed.
    bool resolvePending(const Pending& pend, const std::string& text, const ParsedIntent& pi, AgentReply& out) {
        const Style style = pi.style;
        if (intent::isCancelUtterance(text) && !isFreshCommand(pi)) {
            out = say(style, {"Okay, never mind.", "تمام، سيبناها.", "حسنًا، تجاهلت الأمر."});
            return true;
        }
        if (isFreshCommand(pi))
            return false; // the user moved on: run the new command normally

        const std::string mapped    = swan::local_engine::mapColloquialCommand(text);
        const std::string replyAtom = (mapped == "no action" || mapped.empty()) ? text : mapped;

        auto runParsed              = [&](ParsedIntent a, Kind expect) {
            a.style = style;
            a.raw   = text;
            if (a.kind != expect)
                return false;
            out = execute(a);
            return true;
        };

        if (pend.kind == "ram_close" && intent::isAffirmativeUtterance(text) &&
            intent::rankFromUtterance(text) == 0) {
            setPending("ram_close", style); // "yes" - but which one?
            out = say(style, {"Which one - the first, second or third? Or say its name.",
                              "أنهي واحد؟ الأول ولا التاني ولا التالت؟ أو قولي اسمه.",
                              "أي واحد؟ الأول أم الثاني أم الثالث؟ أو اذكر اسمه."});
            return true;
        }
        if ((pend.kind == "organize" || pend.kind == "open" || pend.kind == "find" || pend.kind == "launch_app" ||
             pend.kind == "close") &&
            intent::isAffirmativeUtterance(text))
            return false; // a bare "yes" does not answer "which folder / program?"
        if (pend.kind == "organize") {
            ParsedIntent a = intent::parse("organize " + replyAtom);
            if (a.kind == Kind::OrganizeFolder)
                return runParsed(a, Kind::OrganizeFolder);
            if (!isFreshCommand(pi) && pi.kind == Kind::None) {
                a.kind        = Kind::OrganizeFolder;
                a.knownFolder = "all";
                return runParsed(a, Kind::OrganizeFolder);
            }
            return false;
        }
        if (pend.kind == "open" || pend.kind == "find") {
            ParsedIntent a = intent::parse("open " + replyAtom);
            if (a.kind == Kind::OpenTarget || a.kind == Kind::LaunchApp)
                return runParsed(a, a.kind);
            return false;
        }
        if (pend.kind == "launch_app") {
            ParsedIntent a = intent::parse("launch program " + replyAtom);
            if (a.kind == Kind::LaunchApp)
                return runParsed(a, Kind::LaunchApp);
            return false;
        }
        if (pend.kind == "close" || pend.kind == "ram_close") {
            ParsedIntent a = intent::parse("close " + replyAtom);
            if (a.kind == Kind::CloseApp)
                return runParsed(a, Kind::CloseApp);
            return false;
        }
        if (pend.kind == "launch_confirm") {
            if (!intent::isAffirmativeUtterance(text))
                return false;
            out = launchPathReply(pend.name, pend.launch, style);
            return true;
        }
        if (pend.kind == "force_close") {
            if (!intent::isAffirmativeUtterance(text))
                return false;
            const procs::CloseOutcome o = procs::closeGroup(pend.group, true);
            out = o.closed
                      ? say(style, {"Done - I force-closed " + pend.name + ".",
                                    "تمام، قفلت " + pend.name + " بالقوة.", "تم إغلاق " + pend.name + " بالقوة."})
                      : say(style,
                            {"I couldn't force-close " + pend.name + ".", "معرفتش أقفل " + pend.name + " بالقوة.",
                             "تعذر إغلاق " + pend.name + " بالقوة."},
                            false);
            return true;
        }
        return false;
    }

    // Bare verbs ("انقل" / "رتب" / "افتح" / "دور" / "اقفل") and guards (uninstall, negation): ask, and remember
    // the question.
    AgentReply answerMissing(const ParsedIntent& pi) {
        const Style s        = pi.style;
        const std::string& m = pi.missing;
        if (m == "organize") {
            setPending("organize", s);
            return say(s, {"What should I organize? Say Desktop, Downloads, Documents, Pictures, or all files.",
                           "أنقل وأرتبلك إيه؟ قولي الديسكتوب، الداونلودز، المستندات، الصور، أو كل الملفات.",
                           "ماذا تريد أن أرتّب؟ قل سطح المكتب أو التنزيلات أو المستندات أو الصور أو كل الملفات."});
        }
        if (m == "open") {
            setPending("open", s);
            return say(s, {"What should I open?", "أفتحلك إيه؟", "ماذا تريد أن أفتح؟"});
        }
        if (m == "launch_app") {
            setPending("launch_app", s);
            return say(s, {"Which program should I start?", "أشغلك أنهي برنامج؟", "أي برنامج تريد أن أشغّله؟"});
        }
        if (m == "find") {
            setPending("find", s);
            return say(s, {"What should I look for?", "أدورلك على إيه؟", "عن ماذا تريدني أن أبحث؟"});
        }
        if (m == "close") {
            setPending("close", s);
            return say(s, {"Which program should I close? Say its name, or ask about RAM first and then \"close "
                           "the first one\".",
                           "أقفلك أنهي برنامج؟ قولي اسمه، أو اسألني عن الرامات الأول وبعدين قولي \"اقفل الأول\".",
                           "أي برنامج تريد إغلاقه؟ اذكر اسمه، أو اسألني عن الذاكرة ثم قل \"أغلق الأول\"."});
        }
        if (m == "uninstall") {
            return say(
                s, {"I don't uninstall programs. I can open Windows Settings > Apps if you want to remove one.",
                    "أنا مبمسحش برامج. لو عايز تشيل برنامج افتح إعدادات ويندوز > التطبيقات.",
                    "لا أقوم بإزالة البرامج. إن أردت حذف برنامج فافتح إعدادات ويندوز > التطبيقات."});
        }
        if (m == "negated") {
            return say(s, {"Okay, I won't do anything.", "تمام، مش هعمل حاجة.", "حسنًا، لن أفعل شيئًا."});
        }
        return say(s, {"I didn't get that.", "مفهمتش قصدك.", "لم أفهم قصدك."}, false);
    }

    void addLine(bool user, bool viaVoice, const std::string& text, Style style) {
        std::lock_guard<std::mutex> lk(hMu_);
        history_.push_back({user, viaVoice, text, style, static_cast<int64_t>(std::time(nullptr))});
        if (history_.size() > 300)
            history_.erase(history_.begin(), history_.begin() + 100);
        ++histVersion_;
    }
    void noteChat(const std::string& user, const std::string& model) {
        std::lock_guard<std::mutex> lk(hMu_);
        chatContext_.push_back({user, model});
        if (chatContext_.size() > 6)
            chatContext_.pop_front();
    }

    void workerLoop() {
        std::unique_lock<std::mutex> lk(qMu_);
        while (running_) {
            qCv_.wait(lk, [this] { return !running_ || !queue_.empty(); });
            if (!running_)
                break;
            Job j = std::move(queue_.front());
            queue_.pop_front();
            busy_ = true;
            lk.unlock();
            AgentReply r = handle(j.text);
            addLine(false, false, r.text, r.style);
            if (j.speak)
                voice::Voice().speak(r.text, r.style);
            busy_ = false;
            lk.lock();
        }
    }

    // ---- Gemini function calling
    // -------------------------------------------------------------------------------------------
    static ai::json toolDeclarations() {
        ai::json apps = ai::json::array();
        for (const auto& a : intent::appTable())
            apps.push_back(a.id);
        ai::json decl = ai::json::parse(R"JSON([
          {"name":"open_target","description":"Open a folder, file or drive on the user's PC by the name they said, in any language.",
           "parameters":{"type":"OBJECT","properties":{"query":{"type":"STRING"},"kind":{"type":"STRING","enum":["folder","file","any"]}},"required":["query"]}},
          {"name":"launch_app","description":"Start one of the built-in well-known applications.","parameters":{"type":"OBJECT","properties":{"app":{"type":"STRING"}},"required":["app"]}},
          {"name":"launch_installed_app","description":"Start ANY program installed on the PC (Photoshop, Discord, Telegram, a game...) by the name the user said, in Arabic or English.","parameters":{"type":"OBJECT","properties":{"name":{"type":"STRING"}},"required":["name"]}},
          {"name":"close_app","description":"Gracefully close a built-in well-known application.","parameters":{"type":"OBJECT","properties":{"app":{"type":"STRING"}},"required":["app"]}},
          {"name":"close_process","description":"Gracefully close a running program by name, or by its rank in the RAM top-3 list (1 = heaviest, -1 = last).","parameters":{"type":"OBJECT","properties":{"name":{"type":"STRING"},"rank":{"type":"INTEGER"}}}},
          {"name":"organize_folder","description":"Sort the loose files of a folder into category sub-folders.","parameters":{"type":"OBJECT","properties":{"target":{"type":"STRING"}},"required":["target"]}},
          {"name":"clean_junk","description":"Move temp files and caches into quarantine."},
          {"name":"scan_pc","description":"Re-index every drive."},
          {"name":"undo_last","description":"Undo the most recent file move or cleanup."},
          {"name":"pc_status","description":"Report CPU, RAM and disk status."},
          {"name":"ram_status","description":"Report used / free / total RAM and the 3 programs using the most memory."},
          {"name":"count_apps","description":"Report how many programs are installed on the PC."},
          {"name":"prep_coding","description":"Prepare a coding workspace.","parameters":{"type":"OBJECT","properties":{"project":{"type":"STRING"}}}},
          {"name":"list_drives","description":"List the PC's drives and free space."},
          {"name":"freeze_path","description":"Protect a folder, file or drive.","parameters":{"type":"OBJECT","properties":{"query":{"type":"STRING"}},"required":["query"]}},
          {"name":"control_volume","description":"Turn system volume up, down, mute, or unmute.","parameters":{"type":"OBJECT","properties":{"action":{"type":"STRING","enum":["up","down","mute","unmute"]}},"required":["action"]}},
          {"name":"get_time","description":"Tell the current local time and date."}
        ])JSON");
        for (auto& d : decl)
            if ((d["name"] == "launch_app" || d["name"] == "close_app"))
                d["parameters"]["properties"]["app"]["enum"] = apps;
        return decl;
    }

    GeminiTurn askGemini(const std::string& text, Style style) {
        GeminiTurn t;
        std::string system = "You are SWAN (Smart Windows Assistant & Navigator), a native C++ JARVIS-style "
                             "local-first AI desktop assistant that controls the user's Windows PC safely with "
                             "custom data structures and local Whisper voice recognition. "
                             "If the user wants a PC action, call the matching tool. Otherwise, reply in 1-2 "
                             "short, natural sentences in the user's exact language and dialect (Egyptian "
                             "colloquial Arabic if spoken/written in Arabic, casual English if in English).";
        (void)style;
        ai::json contents = ai::json::array();
        {
            std::lock_guard<std::mutex> lk(hMu_);
            for (const auto& c : chatContext_) {
                ai::json u, m;
                u["role"]  = "user";
                u["parts"] = ai::json::array({ai::json{{"text", c.first}}});
                m["role"]  = "model";
                m["parts"] = ai::json::array({ai::json{{"text", c.second}}});
                contents.push_back(u);
                contents.push_back(m);
            }
        }
        ai::json cur;
        cur["role"]  = "user";
        cur["parts"] = ai::json::array({ai::json{{"text", text}}});
        contents.push_back(cur);

        ai::json body;
        body["systemInstruction"]["parts"] = ai::json::array({ai::json{{"text", system}}});
        body["contents"]                   = contents;
        body["tools"] = ai::json::array({ai::json{{"functionDeclarations", toolDeclarations()}}});
        body["toolConfig"]["functionCallingConfig"]["mode"] = "AUTO";
        body["generationConfig"]["temperature"]             = 0.3;
        body["generationConfig"]["maxOutputTokens"]         = 800;

        const auto r = ai::Gemini().generate(ai::Gemini().textModel, body, 15000, 1);
        if (!r.ok) {
            t.error = r.error;
            return t;
        }
        try {
            const auto& parts = r.body["candidates"][0]["content"]["parts"];
            for (const auto& p : parts) {
                if (p.contains("functionCall")) {
                    t.isFunction = true;
                    t.name       = p["functionCall"].value("name", std::string());
                    t.args = p["functionCall"].contains("args") ? p["functionCall"]["args"] : ai::json::object();
                    return t;
                }
                if (p.contains("text"))
                    t.text += p["text"].get<std::string>();
            }
        } catch (...) {
            t.error = "unexpected response";
        }
        while (!t.text.empty() && std::isspace(static_cast<unsigned char>(t.text.back())))
            t.text.pop_back();
        return t;
    }

    static ParsedIntent fromFunctionCall(const std::string& name, const ai::json& args,
                                         const std::string& userText, Style style) {
        ParsedIntent p;
        auto str = [&](const char* k) {
            return args.contains(k) && args[k].is_string() ? args[k].get<std::string>() : std::string();
        };
        if (name == "open_target") {
            const std::string kind = str("kind");
            p                      = intent::parse("open " + str("query") +
                                                   (kind == "folder" ? " folder"
                                                    : kind == "file" ? " file"
                                                                     : ""));
            if (p.kind == Kind::None || p.kind == Kind::StopListening) {
                p.kind = Kind::OpenTarget;
                p.tokens.clear();
                for (const auto& t : ds::detail::tokenize(str("query")))
                    p.tokens.push_back(ds::detail::stripArabicArticle(t));
            }
            if (p.kind != Kind::LaunchApp)
                p.kind = Kind::OpenTarget;
        } else if (name == "launch_app" || name == "close_app") {
            p.kind               = name == "launch_app" ? Kind::LaunchApp : Kind::CloseApp;
            const std::string id = str("app");
            for (const auto& a : intent::appTable())
                if (id == a.id)
                    p.appId = a.id;
            if (p.appId.empty())
                p.kind = Kind::None;
        } else if (name == "launch_installed_app") {
            p.kind = Kind::LaunchApp;
            std::vector<std::string> q;
            for (const auto& t : ds::detail::tokenize(str("name")))
                q.push_back(ds::detail::stripArabicArticle(t));
            p.tokens   = q;
            p.appQuery = intent::detail_joinTokens(q);
            if (p.appQuery.empty())
                p.kind = Kind::None;
        } else if (name == "close_process") {
            p.kind = Kind::CloseApp;
            if (args.contains("rank") && args["rank"].is_number_integer())
                p.rank = args["rank"].get<int>();
            std::vector<std::string> q;
            for (const auto& t : ds::detail::tokenize(str("name")))
                q.push_back(ds::detail::stripArabicArticle(t));
            p.appQuery = intent::detail_joinTokens(q);
            if (p.rank == 0 && p.appQuery.empty())
                p.kind = Kind::None;
        } else if (name == "organize_folder") {
            p      = intent::parse("organize " + str("target"));
            p.kind = Kind::OrganizeFolder;
            if (p.tokens.empty() && p.knownFolder.empty() && p.driveLetter.empty())
                p.knownFolder = "all";
        } else if (name == "clean_junk")
            p.kind = Kind::CleanCache;
        else if (name == "scan_pc")
            p.kind = Kind::ScanPc;
        else if (name == "undo_last")
            p.kind = Kind::UndoLast;
        else if (name == "pc_status")
            p.kind = Kind::PcStatus;
        else if (name == "ram_status")
            p.kind = Kind::RamStatus;
        else if (name == "count_apps")
            p.kind = Kind::AppCount;
        else if (name == "list_drives")
            p.kind = Kind::ListDrives;
        else if (name == "prep_coding") {
            p.kind = Kind::PrepCoding;
            for (const auto& t : ds::detail::tokenize(str("project")))
                p.tokens.push_back(ds::detail::stripArabicArticle(t));
        } else if (name == "freeze_path") {
            p      = intent::parse("freeze " + str("query"));
            p.kind = Kind::FreezePath;
        } else if (name == "control_volume") {
            p.kind     = Kind::Volume;
            p.appQuery = str("action");
        } else if (name == "get_time") {
            p.kind = Kind::Time;
        }
        p.style = style;
        p.raw   = userText;
        return p;
    }

    AgentReply base(const ParsedIntent& pi) const {
        AgentReply r;
        r.style = pi.style;
        r.kind  = pi.kind;
        return r;
    }

    // ---- installed programs: launch
    // ---------------------------------------------------------------------------------------------
    AgentReply launchPathReply(const std::string& name, const std::wstring& launch, Style s) {
        AgentReply r;
        r.style = s;
        r.kind  = Kind::LaunchApp;
        if (launch.empty()) {
            r.text = detail::pick(s, {"I found " + name + " but I couldn't work out how to start it.",
                                      "لقيت " + name + " بس معرفتش أشغله منين.",
                                      "وجدت " + name + " لكنني لم أعرف كيف أشغّله."});
            return r;
        }
        r.ok   = AppIndexer::launchPath(launch);
        r.text = r.ok ? detail::pick(
                            s, {"Launching " + name + ".", "تمام، شغلتلك " + name + ".", "تم تشغيل " + name + "."})
                      : detail::pick(s, {"I couldn't start " + name + ".", "معرفتش أشغل " + name + ".",
                                         "تعذر تشغيل " + name + "."});
        return r;
    }

    // query -> program. >= 0.9 launches at once, 0.7..0.9 asks "did you mean ...?", otherwise "not found".
    AgentReply launchFromIndex(const std::string& query, Style s, bool askWhenUnsure = true) {
        AgentReply r;
        r.style = s;
        r.kind  = Kind::LaunchApp;
        if (!apps_.ready() && !apps_.waitReady(3000)) {
            r.text = detail::pick(s, {"I'm still indexing your installed programs (" + detail::num(apps_.found()) +
                                          " so far). Ask me again in a few seconds.",
                                      "لسه بفهرس البرامج المتسطبة (" + detail::num(apps_.found()) +
                                          " لحد دلوقتي). اسألني تاني كمان ثواني.",
                                      "ما زلت أفهرس البرامج المثبتة (" + detail::num(apps_.found()) +
                                          " حتى الآن). اسألني مجددًا بعد ثوانٍ."});
            return r;
        }
        const auto idx = apps_.index();
        const auto m   = idx ? idx->find(query, 3) : std::vector<intent::AppMatch>();
        if (m.empty() || m[0].score < 0.7) {
            r.text = detail::pick(s, {"I couldn't find an installed program called \"" + query +
                                          "\". If it's new, say \"scan my PC\" and I'll refresh my list.",
                                      "ملقيتش برنامج متسطب بالاسم ده (\"" + query +
                                          "\"). لو جديد قولي \"افحص الجهاز\" وأنا أحدّث القايمة.",
                                      "لم أجد برنامجًا مثبتًا باسم \"" + query +
                                          "\". إن كان جديدًا فقل \"افحص الجهاز\" لأحدّث القائمة."});
            return r;
        }
        const double margin = m[0].score - (m.size() > 1 ? m[1].score : 0.0);
        if (m[0].score >= 0.9 && (margin >= 0.015 || m[0].score >= 0.99 || !askWhenUnsure))
            return launchPathReply(m[0].name, m[0].launch, s);
        Pending p;
        p.kind   = "launch_confirm";
        p.style  = s;
        p.name   = m[0].name;
        p.launch = m[0].launch;
        setPending(std::move(p));
        const std::string alt = m.size() > 1 && m[1].score >= 0.7 ? m[1].name : std::string();
        r.ok                  = true;
        r.text =
            alt.empty()
                ? detail::pick(s, {"Did you mean " + m[0].name + "?", "تقصد " + m[0].name + "؟",
                                   "هل تقصد " + m[0].name + "؟"})
                : detail::pick(
                      s, {"Did you mean " + m[0].name + " (or " + alt + ")? Say yes, or tell me the exact name.",
                          "تقصد " + m[0].name + " (ولا " + alt + ")؟ قولي أيوه، أو قولي الاسم بالظبط.",
                          "هل تقصد " + m[0].name + " (أم " + alt + ")؟ قل نعم، أو اذكر الاسم بدقة."});
        return r;
    }

    // "فوتوشوب" / "discord" said on their own (no verb): start the program only when the match is certain.
    bool tryBareProgramName(const std::string& text, Style s, AgentReply& out) {
        const auto toks = ds::detail::tokenize(text);
        if (toks.empty() || toks.size() > 3 || !apps_.ready())
            return false;
        const std::string key = ds::detail::normalizeKey(text);
        if (key.size() < 5)
            return false; // short everyday words ("ورد", "زوم") are never auto-launched
        const auto idx = apps_.index();
        if (!idx)
            return false;
        const auto m = idx->find(text, 2);
        if (m.empty() || m[0].score < 0.96 || (m.size() > 1 && m[0].score - m[1].score < 0.015))
            return false;
        out = launchPathReply(m[0].name, m[0].launch, s);
        return out.ok;
    }

    AgentReply doOpen(const ParsedIntent& pi) {
        AgentReply r  = base(pi);
        const Style s = pi.style;
        if (pi.tokens.empty() && pi.knownFolder.empty() && pi.driveLetter.empty()) {
            setPending("open", s);
            r.text = detail::pick(s, {"What should I open?", "أفتحلك إيه؟", "ماذا تريد أن أفتح؟"});
            return r;
        }
        // "افتح فوتوشوب": if it is an installed program, start it (O(1) hash / trie lookup) before searching files
        if (!pi.wantsFolder && !pi.wantsFile && pi.knownFolder.empty() && pi.driveLetter.empty() &&
            !pi.tokens.empty() && apps_.ready()) {
            if (const auto idx = apps_.index()) {
                const auto m = idx->find(intent::detail_joinTokens(pi.tokens), 2);
                if (!m.empty() && m[0].score >= 0.9 &&
                    (m.size() < 2 || m[0].score - m[1].score >= 0.015 || m[0].score >= 0.99) &&
                    !m[0].launch.empty()) {
                    AgentReply a = launchPathReply(m[0].name, m[0].launch, s);
                    if (a.ok)
                        return a;
                }
            }
        }
        const auto idx        = mem::Memory().stats();
        const bool needsIndex = pi.knownFolder.empty() && pi.driveLetter.empty();
        if (needsIndex && idx.records == 0) {
            sys::System().startIndexing();
            r.text = detail::pick(s, {"I haven't indexed your PC yet - starting now. Ask me again in a minute.",
                                      "لسه مفهرستش جهازك، بدأت دلوقتي. اسألني تاني بعد دقيقة.",
                                      "لم أفهرس جهازك بعد، وقد بدأت الآن. اسألني مجددًا بعد دقيقة."});
            return r;
        }
        const auto o            = sys::System().openByQuery(pi);
        const std::string query = detail::joinTokens(pi.tokens);
        if (o.action.ok) {
            r.ok = true;
            std::string name;
            if (!pi.driveLetter.empty() && pi.tokens.empty() && pi.knownFolder.empty()) {
                name   = pi.driveLetter + ":";
                r.text = detail::pick(s, {"Opening drive " + name + ".", "فتحتلك درايف " + name + ".",
                                          "تم فتح القرص " + name + "."});
                return r;
            }
            const bool known = !pi.knownFolder.empty() && pi.knownFolder != "all" && o.alternatives.empty() &&
                               o.action.detail == pi.knownFolder;
            name             = known ? detail::label(s, pi.knownFolder) : detail::leaf(o.action.path);
            if (o.action.detail == "revealed")
                r.text =
                    detail::pick(s, {name + " is a program, so I showed it in Explorer instead of running it.",
                                     name + " ده برنامج، فوريتهولك في الـ Explorer من غير ما أشغله.",
                                     name + " برنامج، لذلك عرضته في المستكشف بدلًا من تشغيله."});
            else if (o.action.isDirectory)
                r.text = detail::pick(s, {"On it, opening your " + name + " folder.",
                                          "تمام، فتحتلك فولدر " + name + ".", "تم فتح مجلد " + name + "."});
            else
                r.text = detail::pick(
                    s, {"Opening " + name + ".", "تمام، فتحتلك " + name + ".", "تم فتح الملف " + name + "."});
            if (!o.alternatives.empty())
                r.text += detail::pick(
                    s, {" (I picked the best match of " + detail::num(o.alternatives.size() + 1) + ".)",
                        " (اخترت أنسب واحد من " + detail::num(o.alternatives.size() + 1) + ".)",
                        " (اخترت الأنسب من بين " + detail::num(o.alternatives.size() + 1) + ".)"});
            return r;
        }
        r.text = detail::pick(
            s, {"I couldn't find anything matching \"" + query +
                    "\". If it's new, say \"scan my PC\" and I'll index it.",
                "ملقيتش حاجة بالاسم ده (\"" + query + "\"). لو جديد قولي \"افحص الجهاز\" وأنا أفهرسه.",
                "لم أجد ما يطابق \"" + query + "\". إن كان جديدًا فقل \"افحص الجهاز\" لأفهرسه."});
        return r;
    }

    AgentReply doLaunch(const ParsedIntent& pi) {
        if (pi.appId.empty())
            return launchFromIndex(pi.appQuery.empty() ? detail::joinTokens(pi.tokens) : pi.appQuery, pi.style);
        AgentReply r           = base(pi);
        const auto a           = sys::System().launchApp(pi.appId);
        r.ok                   = a.ok;
        const std::string name = a.detail.empty() ? pi.appId : a.detail;
        if (!a.ok &&
            apps_.ready()) { // not on PATH / App Paths: the installed-programs index usually knows where it lives
            AgentReply viaIndex = launchFromIndex(name, pi.style, false);
            if (viaIndex.ok)
                return viaIndex;
        }
        r.text = a.ok ? detail::pick(pi.style, {"Launching " + name + ".", "تمام، شغلتلك " + name + ".",
                                                "تم تشغيل " + name + "."})
                      : detail::pick(pi.style, {"I couldn't start " + name + ". Is it installed?",
                                                "معرفتش أشغل " + name + ". هو متسطّب؟",
                                                "تعذر تشغيل " + name + ". هل هو مثبت؟"});
        return r;
    }

    // ---- RAM + top consumers + closing
    // ---------------------------------------------------------------------------------------------
    void rememberTop(const std::vector<procs::Group>& t) {
        std::lock_guard<std::mutex> lk(topMu_);
        lastTop_     = t;
        lastTopTick_ = GetTickCount64();
    }
    std::vector<procs::Group> recentTop() {
        std::lock_guard<std::mutex> lk(topMu_);
        if (!lastTop_.empty() && GetTickCount64() - lastTopTick_ < 10ull * 60ull * 1000ull)
            return lastTop_;
        return {};
    }

    AgentReply doRam(const ParsedIntent& pi) {
        AgentReply r             = base(pi);
        const Style s            = pi.style;
        const procs::RamInfo ram = procs::ram();
        const auto top           = procs::topConsumers(3);
        rememberTop(top);
        char used[16], total[16], avail[16], pct[16];
        std::snprintf(used, sizeof used, "%.1f", ram.usedGB);
        std::snprintf(total, sizeof total, "%.1f", ram.totalGB);
        std::snprintf(avail, sizeof avail, "%.1f", ram.availGB);
        std::snprintf(pct, sizeof pct, "%d", ram.percent);
        std::string list;
        for (size_t i = 0; i < top.size(); ++i)
            list += (i ? (s == Style::English ? ", " : "، ") : "") + top[i].display + " " +
                    detail::fmtBytes(top[i].bytes);
        r.ok   = true;
        r.text = detail::pick(s, {std::string("RAM: ") + used + " GB used of " + total + " GB (" + pct + "%), " +
                                      avail + " GB free.",
                                  std::string("الرامات: مستخدم ") + used + " جيجا من " + total + " (" + pct +
                                      "%)، والمتاح " + avail + " جيجا.",
                                  std::string("الذاكرة: المستخدم ") + used + " جيجابايت من " + total + " (" + pct +
                                      "%)، والمتاح " + avail + " جيجابايت."});
        if (!top.empty()) {
            r.text += detail::pick(
                s, {" Top 3 memory users: " + list + ". Say \"close the first one\" or a name and I'll close it.",
                    " أكتر 3 برامج استهلاكًا: " + list + ". قولي \"اقفل الأول\" أو اسم البرنامج وأنا أقفله.",
                    " أكثر ثلاثة برامج استهلاكًا: " + list + ". قل \"أغلق الأول\" أو اسم البرنامج وسأغلقه."});
            setPending("ram_close", s);
        }
        return r;
    }

    AgentReply reportClose(const procs::Group& g, const procs::CloseOutcome& o, Style s, AgentReply r) {
        const std::string sz = detail::fmtBytes(g.bytes);
        if (o.isProtected) {
            r.text = detail::pick(s, {g.display + " is a system program - I won't close it.",
                                      g.display + " ده من برامج النظام، مش هقفله.",
                                      g.display + " من برامج النظام ولن أغلقه."});
            return r;
        }
        if (o.closed) {
            r.ok   = true;
            r.text = detail::pick(s, {"Closed " + g.display + " (it was using " + sz + ").",
                                      "قفلتلك " + g.display + " (كان واخد " + sz + ").",
                                      "تم إغلاق " + g.display + " (كان يستهلك " + sz + ")."});
            return r;
        }
        Pending p;
        p.kind  = "force_close";
        p.style = s;
        p.name  = g.display;
        p.group = g;
        setPending(std::move(p));
        r.text =
            o.hadWindows
                ? detail::pick(
                      s, {g.display +
                              " didn't close - it may be asking you to save something. Want me to force-close it?",
                          g.display + " مقفلش، ممكن بيسألك تحفظ حاجة. تحب أقفله بالقوة؟",
                          "لم يُغلق " + g.display + "، ربما يسألك عن حفظ شيء. هل تريد إغلاقه بالقوة؟"})
                : detail::pick(s, {g.display + " has no window I can close politely. Want me to force-close it?",
                                   g.display + " معندوش نافذة أقفلها بالذوق. تحب أقفله بالقوة؟",
                                   g.display + " ليست له نافذة يمكن إغلاقها بلطف. هل تريد إغلاقه بالقوة؟"});
        return r;
    }

    AgentReply doClose(const ParsedIntent& pi) {
        AgentReply r  = base(pi);
        const Style s = pi.style;
        if (!pi.appId.empty()) {
            const auto a           = sys::System().closeApp(pi.appId);
            const std::string name = a.detail.empty() ? pi.appId : a.detail;
            r.ok                   = a.ok;
            r.text =
                a.ok ? detail::pick(s, {"Closing " + name + ".", "قفلتلك " + name + ".", "تم إغلاق " + name + "."})
                     : detail::pick(
                           s, {name + " isn't running.", name + " مش شغال أصلاً.", name + " غير قيد التشغيل."});
            return r;
        }
        if (pi.rank != 0) { // "اقفل أول برنامج": rank in the list we just read out (or in a fresh top-3)
            std::vector<procs::Group> top = recentTop();
            if (top.empty()) {
                top = procs::topConsumers(3);
                rememberTop(top);
            }
            const int idx = pi.rank == -1 ? static_cast<int>(top.size()) - 1 : pi.rank - 1;
            if (idx < 0 || idx >= static_cast<int>(top.size())) {
                r.text = detail::pick(s, {"There's no program at that position - ask me about RAM first.",
                                          "مفيش برنامج في الترتيب ده، اسألني عن الرامات الأول.",
                                          "لا يوجد برنامج في هذا الترتيب، اسألني عن الذاكرة أولًا."});
                return r;
            }
            procs::Group g = top[static_cast<size_t>(idx)];
            // refresh the pid list: the program may have started / closed helper processes since the list was made
            for (const auto& cur : procs::groups(false))
                if (cur.exe == g.exe) {
                    g.pids  = cur.pids;
                    g.bytes = cur.bytes;
                    break;
                }
            return reportClose(g, procs::closeGroup(g, false), s, r);
        }
        return closeByName(pi.appQuery.empty() ? detail::joinTokens(pi.tokens) : pi.appQuery, s, r);
    }

    // "اقفل فوتوشوب" for any running program: matches the image name / display name, also across Arabic <->
    // English spelling.
    AgentReply closeByName(const std::string& query, Style s, AgentReply r) {
        const std::string qKey = ds::detail::normalizeKey(query);
        const std::string qSk  = intent::detail::phoneticSkeleton(query);
        std::string latinHint;
        if (apps_.ready())
            if (const auto idx = apps_.index()) {
                const auto m = idx->find(query, 1);
                if (!m.empty() && m[0].score >= 0.84)
                    latinHint = m[0].name;
            }
        if (latinHint.empty()) {
            for (const auto& a : intent::appTable()) {
                const std::string dKey = ds::detail::normalizeKey(a.display);
                if ((!qKey.empty() && (dKey == qKey || dKey.find(qKey) != std::string::npos)) ||
                    (qSk.size() >= 3 &&
                     intent::detail::editSimilarity(qSk, intent::detail::phoneticSkeleton(a.display)) >= 0.85)) {
                    latinHint = a.display;
                    break;
                }
            }
        }
        const std::string hintSk = intent::detail::phoneticSkeleton(latinHint);
        const procs::Group* best = nullptr;
        double bestScore         = 0.0;
        const auto all           = procs::groups(false);
        for (const auto& g : all) {
            const std::string stem = ds::detail::normalizeKey(
                util::toUtf8(g.exe.size() > 4 ? g.exe.substr(0, g.exe.size() - 4) : g.exe));
            const std::string disp = ds::detail::normalizeKey(g.display);
            double sc              = 0.0;
            if (!qKey.empty() && (stem == qKey || disp == qKey))
                sc = 1.0;
            else if (qKey.size() >= 3 &&
                     (stem.find(qKey) != std::string::npos || disp.find(qKey) != std::string::npos))
                sc = 0.95;
            if (qSk.size() >= 3) {
                sc = (std::max)(sc,
                                0.9 * intent::detail::editSimilarity(qSk, intent::detail::phoneticSkeleton(stem)));
                sc = (std::max)(sc,
                                0.9 * intent::detail::editSimilarity(qSk, intent::detail::phoneticSkeleton(disp)));
            }
            if (hintSk.size() >= 3) {
                sc = (std::max)(sc, 0.9 * intent::detail::editSimilarity(hintSk,
                                                                         intent::detail::phoneticSkeleton(stem)));
                sc = (std::max)(sc, 0.9 * intent::detail::editSimilarity(hintSk,
                                                                         intent::detail::phoneticSkeleton(disp)));
            }
            if (sc > bestScore) {
                bestScore = sc;
                best      = &g;
            }
        }
        if (!best || bestScore < 0.8) {
            r.text = detail::pick(s, {"I couldn't find a running program called \"" + query + "\".",
                                      "ملقيتش برنامج شغال بالاسم ده (\"" + query + "\").",
                                      "لم أجد برنامجًا قيد التشغيل باسم \"" + query + "\"."});
            return r;
        }
        return reportClose(*best, procs::closeGroup(*best, false), s, r);
    }

    AgentReply doVolume(const ParsedIntent& pi) {
        AgentReply r        = base(pi);
        const Style s       = pi.style;
        const std::string q = ds::detail::normalizeKey(pi.appQuery + " " + pi.raw);
        r.ok                = true;
        if (q.find("unmute") != std::string::npos || q.find("فك الكتم") != std::string::npos ||
            q.find("شغل الصوت") != std::string::npos || q.find("افتح الصوت") != std::string::npos ||
            q.find("رجع الصوت") != std::string::npos) {
            detail::sendMediaKey(VK_VOLUME_UP, 1);
            r.text = detail::pick(s, {"Unmuted the volume.", "تمام، شغّلت الصوت.", "تم إلغاء كتم الصوت."});
            return r;
        }
        if (q.find("mute") != std::string::npos || q.find("اكتم") != std::string::npos ||
            q.find("كتم") != std::string::npos || q.find("اقفل الصوت") != std::string::npos ||
            q.find("اصمت") != std::string::npos) {
            detail::sendMediaKey(VK_VOLUME_MUTE, 1);
            r.text = detail::pick(s, {"Muted the volume.", "تمام، كتمت الصوت.", "تم كتم الصوت."});
            return r;
        }
        if (q.find("down") != std::string::npos || q.find("lower") != std::string::npos ||
            q.find("decrease") != std::string::npos || q.find("وطي") != std::string::npos ||
            q.find("نزل") != std::string::npos || q.find("قلل") != std::string::npos ||
            q.find("اخفض") != std::string::npos) {
            detail::sendMediaKey(VK_VOLUME_DOWN, 5);
            r.text = detail::pick(s, {"Turned the volume down.", "تمام، وطيت الصوت.", "تم خفض مستوى الصوت."});
            return r;
        }
        detail::sendMediaKey(VK_VOLUME_UP, 5);
        r.text = detail::pick(s, {"Turned the volume up.", "تمام، عليّت الصوت.", "تم رفع مستوى الصوت."});
        return r;
    }

    AgentReply doTime(const ParsedIntent& pi) {
        AgentReply r  = base(pi);
        const Style s = pi.style;
        SYSTEMTIME st{};
        GetLocalTime(&st);
        const int hour12 = (st.wHour % 12 == 0) ? 12 : (st.wHour % 12);
        const bool pm    = st.wHour >= 12;
        char tEn[32], tAr[32], dEn[64], dAr[64];
        std::snprintf(tEn, sizeof tEn, "%d:%02d %s", hour12, static_cast<int>(st.wMinute), pm ? "PM" : "AM");
        std::snprintf(tAr, sizeof tAr, "%d:%02d %s", hour12, static_cast<int>(st.wMinute), pm ? "مساءً" : "صباحًا");
        static const char* daysEn[] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                                       "Thursday", "Friday", "Saturday"};
        static const char* daysAr[] = {"الأحد", "الإثنين", "الثلاثاء", "الأربعاء", "الخميس", "الجمعة", "السبت"};
        static const char* monsEn[] = {"",    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
        static const char* monsAr[] = {"",      "يناير", "فبراير", "مارس",   "أبريل",  "مايو",  "يونيو",
                                       "يوليو", "أغسطس", "سبتمبر", "أكتوبر", "نوفمبر", "ديسمبر"};
        const int dow               = (st.wDayOfWeek < 7) ? st.wDayOfWeek : 0;
        const int mon               = (st.wMonth >= 1 && st.wMonth <= 12) ? st.wMonth : 1;
        std::snprintf(dEn, sizeof dEn, "%s, %s %d, %d", daysEn[dow], monsEn[mon], static_cast<int>(st.wDay),
                      static_cast<int>(st.wYear));
        std::snprintf(dAr, sizeof dAr, "%s %d %s %d", daysAr[dow], static_cast<int>(st.wDay), monsAr[mon],
                      static_cast<int>(st.wYear));
        r.ok   = true;
        r.text = detail::pick(s, {std::string("It's ") + tEn + " (" + dEn + ").",
                                  std::string("الساعة دلوقتي ") + tAr + "، والنهاردة " + dAr + ".",
                                  std::string("الوقت الآن ") + tAr + "، والتاريخ " + dAr + "."});
        return r;
    }

    AgentReply doScreenVision(const ParsedIntent& pi) {
        AgentReply r  = base(pi);
        const Style s = pi.style;
        r.ok          = false;
        r.text = detail::pick(s, {"Screen reading isn't enabled in this offline build yet — ask me to open any "
                                  "file, check RAM, or organize your folders.",
                                  "ميزة قراءة الشاشة مش مفعّلة في الوضع الأوفلاين ده لسه — تقدر تطلب مني أفتح أي "
                                  "ملف أو أفحص الرامات أو أرتب الفولدرات.",
                                  "ميزة قراءة الشاشة غير مفعّلة في هذا الوضع حاليًا — يمكنك أن تطلب مني فتح أي ملف "
                                  "أو فحص الذاكرة أو ترتيب المجلدات."});
        return r;
    }

    AgentReply doAppCount(const ParsedIntent& pi) {
        AgentReply r  = base(pi);
        const Style s = pi.style;
        if (!apps_.ready() && !apps_.waitReady(2500)) {
            r.ok   = true;
            r.text = detail::pick(
                s, {"I'm still counting your programs - " + detail::num(apps_.found()) +
                        " so far. Ask me again in a few seconds.",
                    "لسه بعدّ البرامج - " + detail::num(apps_.found()) + " لحد دلوقتي. اسألني تاني كمان ثواني.",
                    "ما زلت أعدّ برامجك، وصلت إلى " + detail::num(apps_.found()) + ". اسألني مجددًا بعد ثوانٍ."});
            return r;
        }
        const auto idx      = apps_.index();
        const std::string n = detail::num(idx ? idx->size() : 0);
        r.ok                = true;
        r.text              = detail::pick(
            s, {"You have " + n + " programs installed. Tell me the name of any of them and I'll open it.",
                "عندك " + n + " برنامج متسطب على الجهاز. قولي اسم أي واحد فيهم وأنا أفتحهولك.",
                "لديك " + n + " برنامجًا مثبتًا على جهازك. اذكر اسم أي برنامج وسأفتحه لك."});
        return r;
    }

    AgentReply doOrganize(const ParsedIntent& pi) {
        AgentReply r  = base(pi);
        const Style s = pi.style;
        sys::ActionResult a;
        std::string where;
        if (pi.knownFolder == "all") {
            a     = sys::System().organizeEverything();
            where = detail::label(s, "all");
        } else if (!pi.knownFolder.empty()) {
            static const std::map<std::string, const KNOWNFOLDERID*> ids = {
                {"desktop", &FOLDERID_Desktop},     {"downloads", &FOLDERID_Downloads},
                {"documents", &FOLDERID_Documents}, {"pictures", &FOLDERID_Pictures},
                {"music", &FOLDERID_Music},         {"videos", &FOLDERID_Videos}};
            const auto it = ids.find(pi.knownFolder);
            if (it == ids.end())
                return r;
            a     = sys::System().organizeFolder(sec::pathutil::knownFolder(*it->second));
            where = detail::label(s, pi.knownFolder);
        } else {
            std::wstring folder;
            if (!pi.driveLetter.empty())
                folder = std::wstring(1, static_cast<wchar_t>(pi.driveLetter[0])) + L":\\";
            else {
                const auto c = mem::Memory().resolveTarget(pi.tokens, true, false, 1);
                if (!c.empty() && c[0].rec.isDirectory)
                    folder = c[0].rec.fullPath;
            }
            if (folder.empty()) {
                setPending("organize", s);
                r.text = detail::pick(s, {"Which folder should I organize?",
                                          "أنقل وأرتبلك أنهي فولدر؟ قولي الديسكتوب أو الداونلودز أو كل الملفات.",
                                          "أي مجلد تريد أن أرتّبه؟"});
                return r;
            }
            a     = sys::System().organizeFolder(folder);
            where = detail::leaf(folder);
        }
        r.ok                = a.ok;
        const std::string n = detail::num(a.count);
        if (a.count == 0)
            r.text = detail::pick(s, {"Nothing to organize in " + where + " - it's already tidy.",
                                      "مفيش حاجة أرتبها في " + where + " - هو مترتب أصلاً.",
                                      "لا يوجد ما يحتاج إلى ترتيب في " + where + "."});
        else
            r.text = detail::pick(
                s, {"Done - I sorted " + n + " loose files in " + where + ". Say \"undo\" to put them back.",
                    "خلصت، رتبتلك " + n + " ملف في " + where + ". قولي \"تراجع\" لو عايزهم يرجعوا.",
                    "تم ترتيب " + n + " ملفًا في " + where + ". قل \"تراجع\" لإعادتها."});
        if (a.skipped)
            r.text += detail::pick(s, {" I left " + detail::num(a.skipped) + " protected item(s) untouched.",
                                       " وسيبت " + detail::num(a.skipped) + " حاجة محمية زي ما هي.",
                                       " وتركت " + detail::num(a.skipped) + " عنصرًا محميًا دون مساس."});
        return r;
    }

    AgentReply doClean(const ParsedIntent& pi) {
        AgentReply r = base(pi);
        sys::System().huntJunk();
        const auto a = sys::System().cleanupTop(2000);
        r.ok         = true;
        if (a.count == 0) {
            r.text = detail::pick(pi.style, {"Your PC is already clean - nothing worth removing.",
                                             "جهازك نضيف أصلاً، مفيش حاجة تستاهل.",
                                             "جهازك نظيف بالفعل، لا شيء يستحق الحذف."});
            return r;
        }
        const std::string sz = detail::fmtBytes(a.bytes), n = detail::num(a.count);
        r.text = detail::pick(
            pi.style, {"Cleaned " + n + " items (" + sz + ") into quarantine. Say \"undo\" to restore them.",
                       "نضفتلك " + n + " عنصر (" + sz + ") وحطيتهم في الحجر. قولي \"تراجع\" ترجّعهم.",
                       "تم تنظيف " + n + " عنصرًا (" + sz + ") ونقلها إلى الحجر. قل \"تراجع\" لاستعادتها."});
        return r;
    }

    AgentReply doScan(const ParsedIntent& pi) {
        AgentReply r = base(pi);
        const auto p = sys::System().indexProgress();
        r.ok         = true;
        if (p.state == sys::IndexProgress::State::Running) {
            const std::string f = detail::num(p.files);
            r.text              = detail::pick(pi.style, {"A scan is already running (" + f + " files so far).",
                                                          "الفحص شغال بالفعل (" + f + " ملف لحد دلوقتي).",
                                                          "الفحص جارٍ بالفعل (" + f + " ملفًا حتى الآن)."});
            return r;
        }
        sys::System().startIndexing();
        r.text =
            detail::pick(pi.style, {"Starting a full scan of all your drives. I'll keep working while it runs.",
                                    "بدأت أفحص كل الدرايفات. هكمل شغل جنب الفحص.",
                                    "بدأت فحصًا كاملًا لكل الأقراص، وسأواصل العمل أثناءه."});
        return r;
    }

    AgentReply doUndo(const ParsedIntent& pi) {
        AgentReply r = base(pi);
        const auto u = mem::Memory().undoLast();
        r.ok         = u.ok;
        if (u.ok)
            r.text = detail::pick(
                pi.style, {"Done - I undid the last move.", "تمام، رجّعتلك آخر حاجة.", "تم التراجع عن آخر خطوة."});
        else if (u.nothingToUndo)
            r.text = detail::pick(
                pi.style, {"There's nothing to undo.", "مفيش حاجة أتراجع عنها.", "لا يوجد ما أتراجع عنه."});
        else
            r.text = pi.style == Style::English ? u.message.en : u.message.ar;
        return r;
    }

    AgentReply doStatus(const ParsedIntent& pi) {
        AgentReply r = base(pi);
        const auto t = sys::System().telemetry();
        char cpu[16], ram[16], used[16], total[16];
        std::snprintf(cpu, sizeof cpu, "%.0f", t.cpuPercent);
        std::snprintf(ram, sizeof ram, "%.0f", t.ramPercent);
        std::snprintf(used, sizeof used, "%.1f", t.ramUsedGB);
        std::snprintf(total, sizeof total, "%.0f", t.ramTotalGB);
        const std::string fd = detail::num(t.freeDiskGB);
        r.ok                 = true;
        r.text =
            detail::pick(pi.style, {std::string("CPU is at ") + cpu + "%, RAM " + ram + "% (" + used + " of " +
                                        total + " GB), and " + fd + " GB are free on the system drive.",
                                    std::string("المعالج ") + cpu + "%، والرامات " + ram + "% (" + used + " من " +
                                        total + " جيجا)، ومتاح " + fd + " جيجا على درايف ويندوز.",
                                    std::string("المعالج عند ") + cpu + "%، والذاكرة " + ram + "% (" + used +
                                        " من " + total + " جيجابايت)، ومتاح " + fd + " جيجابايت على قرص النظام."});
        return r;
    }

    AgentReply doCoding(const ParsedIntent& pi) {
        AgentReply r = base(pi);
        const auto a = sys::System().prepCodingWorkspace(pi.tokens);
        r.ok         = a.ok;
        if (!a.ok) {
            r.text = detail::pick(pi.style, {"I couldn't start VS Code. Is it installed?",
                                             "معرفتش أشغل VS Code. هو متسطّب؟", "تعذر تشغيل VS Code. هل هو مثبت؟"});
            return r;
        }
        const std::string proj = a.detail;
        r.text =
            proj.empty()
                ? detail::pick(pi.style, {"Coding mode: VS Code is open.", "جهزتلك وضع البرمجة: فتحت VS Code.",
                                          "وضع البرمجة: تم فتح VS Code."})
                : detail::pick(pi.style, {"Coding mode: VS Code is open on your " + proj + " project.",
                                          "جهزتلك وضع البرمجة: فتحت VS Code على مشروع " + proj + ".",
                                          "وضع البرمجة: تم فتح VS Code على مشروع " + proj + "."});
        return r;
    }

    AgentReply doDrives(const ParsedIntent& pi) {
        AgentReply r  = base(pi);
        const auto ds = sys::System().drives();
        std::string list;
        for (const auto& d : ds) {
            if (!list.empty())
                list += pi.style == Style::English ? ", " : "، ";
            list += util::toUtf8(std::wstring(1, d.letter)) + ": (" + detail::num(d.freeBytes >> 30) + "/" +
                    detail::num(d.totalBytes >> 30) + " GB)";
        }
        r.ok                = true;
        const std::string n = detail::num(ds.size());
        r.text =
            detail::pick(pi.style, {"You have " + n + " drives: " + list + ".",
                                    "عندك " + n + " درايف: " + list + ".", "لديك " + n + " أقراص: " + list + "."});
        return r;
    }

    AgentReply doFreeze(const ParsedIntent& pi) {
        AgentReply r = base(pi);
        const auto a = sys::System().freezeByQuery(pi);
        r.ok         = a.ok;
        if (!a.ok) {
            r.text =
                detail::pick(pi.style, {"Which folder should I protect? Tell me its name, or use Protected Zones.",
                                        "أحمي أنهي فولدر؟ قولي اسمه أو استخدم المناطق المحمية.",
                                        "أي مجلد تريد حمايته؟ اذكر اسمه أو استخدم المناطق المحمية."});
            return r;
        }
        r.text = detail::pick(
            pi.style,
            {"Frozen \"" + a.detail +
                 "\". I'll never open, move or read it. You can unfreeze it in Protected Zones.",
             "جمدتلك \"" + a.detail + "\". مش هفتحه ولا أحركه ولا أقراه. تقدر تفكه من المناطق المحمية.",
             "تم تجميد \"" + a.detail + "\". لن أفتحه أو أنقله أو أقرأه. يمكنك رفع التجميد من المناطق المحمية."});
        return r;
    }

    mutable std::mutex qMu_, hMu_, pendMu_, topMu_;
    std::condition_variable qCv_;
    std::deque<Job> queue_;
    std::thread worker_;
    bool running_ = false;
    std::atomic<bool> busy_{false};
    std::vector<ChatLine> history_;
    std::atomic<uint64_t> histVersion_{0};
    std::deque<std::pair<std::string, std::string>> chatContext_;
    Pending pendingFollowUp_; // the open question ("أنقل وأرتبلك إيه؟") waiting for the user's next message
    std::vector<procs::Group> lastTop_; // the RAM top-3 that was read out last
    ULONGLONG lastTopTick_ = 0;
    AppIndexer apps_; // background installed-programs indexer
};

inline SwanAgent& Agent() {
    return SwanAgent::instance();
}

} // namespace swan::agent
