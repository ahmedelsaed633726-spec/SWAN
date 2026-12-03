// ============================================================================
//  SwanSystemController.h  -  Project SWAN : hands on the Windows PC
//
//   * Drive Explorer      every logical drive (C:\, D:\, ...) + lazy folder browsing
//   * Whole-PC Indexer    background BFS over all fixed/removable drives -> SwanMemory
//                         (path, purpose/category, size, age) so "open my university
//                         folder" resolves instantly. Skips the OS Shield, frozen
//                         Protected Zones, links/junctions and dependency dumps.
//   * Hunters             %TEMP% / browser caches (Free), dev junk across all drives and
//                         orphaned AppData leftovers of uninstalled apps (Pro)
//   * Orchestrator        autonomous, UNDOABLE organizing of loose files; quarantine-first cleanup
//   * Summoning           open folder/file/drive/app by resolved target; graceful app closing
//   * Telemetry           CPU / RAM / disk (cached, sampled on a background thread)
//   * Autopilot Guard     Pro: background cleanup of stale temp caches + AI-download sorting
//
//  EVERY path that is listed, indexed, opened or moved goes through
//  security::SwanSecurity::authorize()  (Protected Zones, OS Shield).
// ============================================================================
#pragma once

#include "SwanIntent.h"
#include "SwanLicense.h"
#include "SwanMemory.h"
#include "SwanSecurity.h"

#include <pdh.h>
#include <psapi.h>
#include <shellapi.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <thread>

namespace swan::sys {

namespace fs  = std::filesystem;
namespace sec = swan::security;
namespace mem = swan::mem;
using ds::FileRecord;
using ds::VertexKind;

// ---------------------------------------------------------------------------
//  Small shared types
// ---------------------------------------------------------------------------
struct ActionResult {
    bool ok        = false;
    size_t count   = 0; // items affected
    uint64_t bytes = 0; // bytes isolated / freed
    size_t skipped = 0; // items skipped because they are frozen / protected
    std::wstring path;  // primary path (opened folder, etc.)
    bool isDirectory = false;
    std::string detail; // short factual token used by replies ("Education", "chrome", ...)
    Bilingual note;     // optional extra info for the UI
};

struct Telemetry {
    double cpuPercent = 0, ramPercent = 0, ramUsedGB = 0, ramTotalGB = 0;
    uint64_t freeDiskGB = 0, totalDiskGB = 0;
    uint32_t processCount = 0;
};

struct DriveInfo {
    wchar_t letter = L'C';
    std::wstring root;
    std::wstring label;
    std::wstring fileSystem;
    UINT type           = 0;
    uint64_t totalBytes = 0, freeBytes = 0;
    bool frozen   = false;
    bool isSystem = false;
};

struct DirEntryView {
    std::wstring name;
    std::wstring fullPath;
    bool isDirectory   = false;
    bool frozen        = false; // Protected Zone: shown with a lock, never entered
    bool shielded      = false; // OS Shield
    bool isLink        = false;
    uint64_t sizeBytes = 0;
};

struct IndexProgress {
    enum class State : uint8_t { Idle, Running, Paused, Done } state = State::Idle;
    uint64_t dirs = 0, files = 0, skippedProtected = 0;
    std::wstring current;
    uint32_t elapsedSec = 0;
};

// ---------------------------------------------------------------------------
//  Helpers
// ---------------------------------------------------------------------------
namespace detail {

inline int64_t ftToUnix(const FILETIME& ft) {
    ULARGE_INTEGER u;
    u.LowPart  = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return static_cast<int64_t>(u.QuadPart / 10000000ULL) - 11644473600LL;
}

inline uint32_t daysSince(int64_t unixTime) {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    return unixTime >= now ? 0 : static_cast<uint32_t>((now - unixTime) / 86400);
}

struct RawEntry {
    std::wstring name;
    DWORD attrs      = 0;
    uint64_t size    = 0;
    int64_t modified = 0;
    bool isDir() const { return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0; }
    bool isLink() const { return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0; }
};

// FindFirstFileEx wrapper with timestamps. O(children).
inline bool listDirRaw(const std::wstring& dir, std::vector<RawEntry>& out) {
    out.clear();
    std::wstring pattern = sec::pathutil::extended(dir);
    if (pattern.empty())
        return false;
    if (pattern.back() != L'\\')
        pattern.push_back(L'\\');
    pattern.push_back(L'*');
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    do {
        const std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..")
            continue;
        out.push_back({n, fd.dwFileAttributes, (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow,
                       ftToUnix(fd.ftLastWriteTime)});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return true;
}

inline std::wstring lowerW(std::wstring s) {
    return sec::pathutil::lower(std::move(s));
}

inline std::wstring join(const std::wstring& a, const std::wstring& b) {
    return a.empty() || a.back() == L'\\' ? a + b : a + L"\\" + b;
}

inline std::wstring ext(const std::wstring& name) {
    const size_t i = name.find_last_of(L'.');
    return i == std::wstring::npos ? L"" : lowerW(name.substr(i));
}

inline std::wstring envPath(const wchar_t* var) {
    wchar_t buf[MAX_PATH * 2] = {};
    const DWORD n             = GetEnvironmentVariableW(var, buf, MAX_PATH * 2);
    return (n > 0 && n < MAX_PATH * 2) ? std::wstring(buf) : std::wstring();
}

inline std::wstring knownFolder(const KNOWNFOLDERID& id) {
    return sec::pathutil::knownFolder(id);
}

// Iterative directory size with a hard cap (never follows links). O(entries visited).
inline uint64_t dirSize(const std::wstring& root, uint64_t capBytes = 64ull << 30, size_t maxEntries = 400000) {
    uint64_t total = 0;
    size_t seen    = 0;
    std::vector<std::wstring> stack{root};
    std::vector<RawEntry> kids;
    while (!stack.empty() && seen < maxEntries && total < capBytes) {
        const std::wstring d = std::move(stack.back());
        stack.pop_back();
        if (!listDirRaw(d, kids))
            continue;
        for (const auto& k : kids) {
            ++seen;
            if (k.isLink())
                continue;
            if (k.isDir())
                stack.push_back(join(d, k.name));
            else
                total += k.size;
        }
    }
    return total;
}

inline bool isExecutableExt(const std::wstring& e) {
    static const wchar_t* ex[] = {L".exe", L".bat", L".cmd", L".com", L".msi", L".scr",  L".ps1",
                                  L".vbs", L".vbe", L".js",  L".jse", L".wsf", L".lnk",  L".hta",
                                  L".cpl", L".reg", L".jar", L".msc", L".pif", L".appx", L".msix"};
    for (const wchar_t* x : ex)
        if (e == x)
            return true;
    return false;
}

// ---- purpose classification -----------------------------------------------------
struct Purpose {
    const char* category;
    std::vector<const char*> words;
};

inline const std::vector<Purpose>& purposes() {
    static const std::vector<Purpose> p = {
        {"Education",
         {"university", "uni", "college", "campus", "faculty", "school", "lectures", "courses", "semester",
          "study", "كلية", "جامعة", "محاضرات", "كورسات", "دراسة", "مدرسة", "ترم", "سكاشن"}},
        {"Development",
         {"project", "projects", "src", "source", "repos", "repo", "git", "dev", "code", "coding", "workspace",
          "visual studio", "vscode", "مشاريع", "مشروع", "برمجة", "تخرج", "graduation"}},
        {"Games", {"games", "game", "steam", "epic games", "gaming", "العاب", "ألعاب"}},
        {"Media",
         {"photos", "pictures", "images", "music", "videos", "movies", "camera", "screenshots", "صور", "فيديوهات",
          "اغاني", "أغاني", "افلام"}},
        {"Documents",
         {"documents", "docs", "work", "office", "reports", "resume", "cv", "books", "invoices", "مستندات", "شغل",
          "كتب", "اوراق", "أوراق"}},
        {"Downloads", {"downloads", "تنزيلات", "تحميلات"}},
        {"Backups", {"backup", "backups", "نسخ احتياطي", "باك اب"}},
        {"App Data", {"appdata"}},
    };
    return p;
}

// Category for a folder NAME, or "" if the name says nothing.
inline std::string categoryFromName(const std::wstring& folderName) {
    const auto toks         = ds::detail::tokenize(ds::detail::wideToUtf8(folderName));
    const std::string whole = ds::detail::normalizeKey(ds::detail::wideToUtf8(folderName));
    for (const auto& p : purposes())
        for (const char* w : p.words) {
            const std::string key = ds::detail::normalizeKey(w);
            for (const auto& t : toks)
                if (ds::detail::stripArabicArticle(t) == ds::detail::stripArabicArticle(key))
                    return p.category;
            if (key.find(' ') != std::string::npos && whole.find(key) != std::string::npos)
                return p.category;
        }
    return "";
}

} // namespace detail

// ---------------------------------------------------------------------------
//  Controller
// ---------------------------------------------------------------------------
class SystemController {
  public:
    static SystemController& instance() {
        static SystemController c;
        return c;
    }
    SystemController(const SystemController&)            = delete;
    SystemController& operator=(const SystemController&) = delete;

    // ------------------------------------------------------------------------
    //  Lifecycle
    // ------------------------------------------------------------------------
    void start() {
        std::lock_guard<std::mutex> lk(lifeMu_);
        if (running_)
            return;
        running_ = true;
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX); // no "insert disk" dialogs
        telemetryThread_   = std::thread([this] { telemetryLoop(); });
        maintenanceThread_ = std::thread([this] { maintenanceLoop(); });
    }
    void stop() {
        {
            std::lock_guard<std::mutex> lk(lifeMu_);
            if (!running_)
                return;
            running_   = false;
            stopIndex_ = true;
            autopilot_ = false;
        }
        cv_.notify_all();
        if (telemetryThread_.joinable())
            telemetryThread_.join();
        if (maintenanceThread_.joinable())
            maintenanceThread_.join();
        if (indexThread_.joinable())
            indexThread_.join();
    }
    ~SystemController() { stop(); }

    // ------------------------------------------------------------------------
    //  Telemetry (cached; safe to call every frame)
    // ------------------------------------------------------------------------
    Telemetry telemetry() const {
        std::lock_guard<std::mutex> lk(telMu_);
        return tel_;
    }

    // ------------------------------------------------------------------------
    //  Drive Explorer
    // ------------------------------------------------------------------------
    std::vector<DriveInfo> drives() const {
        std::vector<DriveInfo> out;
        wchar_t winDir[MAX_PATH] = {};
        GetWindowsDirectoryW(winDir, MAX_PATH);
        const wchar_t sysLetter = static_cast<wchar_t>(std::towupper(winDir[0]));
        const DWORD mask        = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if (!(mask & (1u << i)))
                continue;
            DriveInfo d;
            d.letter = static_cast<wchar_t>(L'A' + i);
            d.root   = std::wstring(1, d.letter) + L":\\";
            d.type   = GetDriveTypeW(d.root.c_str());
            if (d.type == DRIVE_CDROM || d.type == DRIVE_NO_ROOT_DIR || d.type == DRIVE_UNKNOWN)
                continue;
            wchar_t label[MAX_PATH + 1] = {}, fsn[32] = {};
            if (GetVolumeInformationW(d.root.c_str(), label, MAX_PATH, nullptr, nullptr, nullptr, fsn, 32)) {
                d.label      = label;
                d.fileSystem = fsn;
            }
            ULARGE_INTEGER freeB{}, totalB{}, totalFree{};
            if (GetDiskFreeSpaceExW(d.root.c_str(), &freeB, &totalB, &totalFree)) {
                d.totalBytes = totalB.QuadPart;
                d.freeBytes  = freeB.QuadPart;
            }
            d.isSystem = d.letter == sysLetter;
            d.frozen   = sec::Security().isBlacklisted(d.root);
            out.push_back(std::move(d));
        }
        return out;
    }

    // Lazy folder listing for the HUD tree. Frozen / shielded entries are returned flagged, never entered.
    std::vector<DirEntryView> listChildren(const std::wstring& dir, size_t maxEntries = 600) const {
        std::vector<DirEntryView> out;
        if (sec::Security().authorize(dir, sec::AccessIntent::Enumerate, false) != sec::AccessDecision::Allowed)
            return out;
        std::vector<detail::RawEntry> raw;
        if (!detail::listDirRaw(dir, raw))
            return out;
        std::sort(raw.begin(), raw.end(), [](const detail::RawEntry& a, const detail::RawEntry& b) {
            if (a.isDir() != b.isDir())
                return a.isDir();
            return detail::lowerW(a.name) < detail::lowerW(b.name);
        });
        for (const auto& e : raw) {
            if (out.size() >= maxEntries)
                break;
            if (e.attrs & FILE_ATTRIBUTE_HIDDEN && !(e.attrs & FILE_ATTRIBUTE_DIRECTORY))
                continue;
            DirEntryView v;
            v.name        = e.name;
            v.fullPath    = detail::join(dir, e.name);
            v.isDirectory = e.isDir();
            v.isLink      = e.isLink();
            v.sizeBytes   = e.size;
            const auto d  = sec::Security().authorize(v.fullPath, sec::AccessIntent::Enumerate, false);
            v.frozen      = d == sec::AccessDecision::AccessDeniedBlacklist;
            v.shielded    = d == sec::AccessDecision::AccessDeniedOsShield ||
                            d == sec::AccessDecision::AccessDeniedSwanInternal;
            out.push_back(std::move(v));
        }
        return out;
    }

    // ------------------------------------------------------------------------
    //  Whole-PC indexer
    // ------------------------------------------------------------------------
    void startIndexing(bool includeRemovable = true) {
        std::lock_guard<std::mutex> lk(lifeMu_);
        if (!running_)
            return;
        if (indexRunning_)
            return;
        if (indexThread_.joinable())
            indexThread_.join();
        stopIndex_    = false;
        pauseIndex_   = false;
        indexRunning_ = true;
        indexDirs_ = indexFiles_ = indexSkipped_ = 0;
        indexStartMs_                            = GetTickCount64();
        indexState_                              = IndexProgress::State::Running;
        indexThread_ = std::thread([this, includeRemovable] { indexLoop(includeRemovable); });
    }
    void pauseIndexing(bool p) {
        pauseIndex_ = p;
        if (indexRunning_)
            indexState_ = p ? IndexProgress::State::Paused : IndexProgress::State::Running;
    }
    void cancelIndexing() { stopIndex_ = true; }
    IndexProgress indexProgress() const {
        IndexProgress p;
        p.state            = indexState_;
        p.dirs             = indexDirs_;
        p.files            = indexFiles_;
        p.skippedProtected = indexSkipped_;
        {
            std::lock_guard<std::mutex> lk(idxMu_);
            p.current = indexCurrent_;
        }
        p.elapsedSec = indexStartMs_ ? static_cast<uint32_t>((GetTickCount64() - indexStartMs_) / 1000) : 0;
        return p;
    }

    // ------------------------------------------------------------------------
    //  Hunters  (feed the CleanupMaxHeap)
    // ------------------------------------------------------------------------
    // Free: user temp + browser caches. Pro: also dev junk on every drive + orphaned AppData leftovers.
    ActionResult huntJunk() {
        ActionResult r;
        size_t queued = 0;
        std::vector<std::wstring> roots;
        auto add = [&](const std::wstring& p) {
            if (!p.empty())
                roots.push_back(p);
        };
        const std::wstring local = detail::knownFolder(FOLDERID_LocalAppData);
        add(detail::envPath(L"TEMP"));
        add(detail::join(local, L"Temp"));
        add(detail::join(local, L"Google\\Chrome\\User Data\\Default\\Cache\\Cache_Data"));
        add(detail::join(local, L"Google\\Chrome\\User Data\\Default\\Code Cache"));
        add(detail::join(local, L"Microsoft\\Edge\\User Data\\Default\\Cache\\Cache_Data"));
        add(detail::join(local, L"Microsoft\\Edge\\User Data\\Default\\Code Cache"));
        add(detail::join(local, L"Mozilla\\Firefox\\Profiles"));
        add(detail::join(local, L"npm-cache"));
        add(detail::join(local, L"pip\\Cache"));
        std::sort(roots.begin(), roots.end());
        roots.erase(
            std::unique(roots.begin(), roots.end(),
                        [](const auto& a, const auto& b) { return detail::lowerW(a) == detail::lowerW(b); }),
            roots.end());

        for (const auto& root : roots) {
            if (sec::Security().authorize(root, sec::AccessIntent::Enumerate) != sec::AccessDecision::Allowed)
                continue;
            std::vector<detail::RawEntry> kids;
            if (!detail::listDirRaw(root, kids))
                continue;
            for (const auto& k : kids) {
                if (k.isLink())
                    continue;
                const std::wstring full = detail::join(root, k.name);
                if (sec::Security().authorize(full, sec::AccessIntent::Modify) != sec::AccessDecision::Allowed)
                    continue;
                FileRecord rec;
                rec.fullPath     = full;
                rec.category     = "System Cache";
                rec.origin       = "System Cache";
                rec.isDirectory  = k.isDir();
                rec.sizeBytes    = k.isDir() ? detail::dirSize(full, 8ull << 30, 60000) : k.size;
                rec.modifiedUnix = k.modified;
                rec.daysInactive = detail::daysSince(k.modified);
                if (rec.sizeBytes == 0)
                    continue;
                mem::Memory().enqueueCleanup(rec);
                ++queued;
                r.bytes += rec.sizeBytes;
            }
        }
        if (Licenses().isEnabled(Feature::DeepCacheHunter)) {
            const auto dev = huntDevJunk();
            queued += dev.count;
            r.bytes += dev.bytes;
            const auto left = huntLeftovers();
            queued += left.count;
            r.bytes += left.bytes;
        }
        r.ok    = true;
        r.count = queued;
        return r;
    }

    // node_modules / bin / obj / __pycache__ / .gradle folders found by the indexer (Pro).
    ActionResult huntDevJunk() {
        ActionResult r;
        static const std::set<std::wstring> junkNames = {L"node_modules",  L"__pycache__", L".gradle",
                                                         L".pytest_cache", L".next",       L".nuget"};
        std::vector<FileRecord> candidates;
        for (const auto& rec : mem::Memory().searchPrefix("node_modules", 200))
            candidates.push_back(rec);
        for (const auto& n : {"__pycache__", ".gradle", ".pytest_cache", "obj"})
            for (const auto& rec : mem::Memory().searchPrefix(n, 100))
                candidates.push_back(rec);
        std::set<std::wstring> seen;
        for (auto& c : candidates) {
            if (!c.isDirectory)
                continue;
            const std::wstring nm = detail::lowerW(fs::path(c.fullPath).filename().wstring());
            const bool obj        = nm == L"obj" || nm == L"bin";
            if (!junkNames.count(nm) && !obj)
                continue;
            if (obj && !hasProjectFile(fs::path(c.fullPath).parent_path()))
                continue;
            if (!seen.insert(detail::lowerW(c.fullPath)).second)
                continue;
            if (sec::Security().authorize(c.fullPath, sec::AccessIntent::Modify) != sec::AccessDecision::Allowed)
                continue;
            c.sizeBytes = detail::dirSize(c.fullPath, 16ull << 30, 200000);
            if (c.sizeBytes < (1u << 20))
                continue;
            c.category   = "Dev Junk";
            c.origin     = "Dev Junk";
            c.vertexKind = VertexKind::Category;
            mem::Memory().enqueueCleanup(c);
            ++r.count;
            r.bytes += c.sizeBytes;
        }
        r.ok = true;
        return r;
    }

    // Top-level AppData\Local / Roaming folders whose app is no longer installed (Pro). Conservative:
    // not matched to an installed app, not touched for 60+ days, > 1 MiB. Items go to the heap, never
    // auto-deleted.
    ActionResult huntLeftovers() {
        ActionResult r;
        const auto installed                         = installedAppTokens();
        static const std::set<std::string> neverFlag = {
            "microsoft",     "packages",     "temp",          "programs", "google",     "mozilla",
            "adobe",         "nvidia",       "intel",         "amd",      "apple",      "connecteddevices",
            "d3dscache",     "publishers",   "historyfolder", "comms",    "crashdumps", "diagnostics",
            "peerdistrepub", "virtualstore", "windowsapps",   "cygnus",   "swan"};
        for (const wchar_t* base : {L"Local", L"Roaming"}) {
            const std::wstring root = detail::join(
                detail::knownFolder(base[0] == L'L' ? FOLDERID_LocalAppData : FOLDERID_RoamingAppData), L"");
            if (root.empty())
                continue;
            std::vector<detail::RawEntry> kids;
            if (!detail::listDirRaw(root, kids))
                continue;
            for (const auto& k : kids) {
                if (!k.isDir() || k.isLink())
                    continue;
                const std::string key = ds::detail::normalizeKey(ds::detail::wideToUtf8(k.name));
                const auto toks       = ds::detail::tokenize(ds::detail::wideToUtf8(k.name));
                if (neverFlag.count(key))
                    continue;
                bool matched = false;
                for (const auto& t : toks)
                    if (t.size() >= 3 && (installed.count(t) || neverFlag.count(t))) {
                        matched = true;
                        break;
                    }
                for (const auto& inst : installed)
                    if (!matched && inst.size() >= 4 && key.find(inst) != std::string::npos)
                        matched = true;
                if (matched)
                    continue;
                const uint32_t idle = detail::daysSince(k.modified);
                if (idle < 60)
                    continue;
                const std::wstring full = detail::join(root, k.name);
                if (sec::Security().authorize(full, sec::AccessIntent::Modify) != sec::AccessDecision::Allowed)
                    continue;
                const uint64_t sz = detail::dirSize(full, 4ull << 30, 80000);
                if (sz < (1u << 20))
                    continue;
                FileRecord rec;
                rec.fullPath         = full;
                rec.category         = ds::detail::wideToUtf8(k.name);
                rec.vertexKind       = VertexKind::App;
                rec.origin           = "App Leftover";
                rec.isDirectory      = true;
                rec.isHiddenLeftover = true;
                rec.isOrphaned       = true;
                rec.sizeBytes        = sz;
                rec.modifiedUnix     = k.modified;
                rec.daysInactive     = idle;
                mem::Memory().indexRecord(rec);
                mem::Memory().enqueueCleanup(rec);
                mem::Memory().markAppUninstalled(rec.category);
                ++r.count;
                r.bytes += sz;
            }
        }
        leftoverAlerts_ = static_cast<uint32_t>(r.count);
        r.ok            = true;
        return r;
    }
    uint32_t leftoverAlerts() const { return leftoverAlerts_; }

    // Quarantines the heaviest `n` queued items (reversible). Frozen items are skipped by the security layer.
    ActionResult cleanupTop(size_t n) {
        ActionResult r;
        const auto batch = mem::Memory().popCleanupBatch(n);
        std::vector<fs::path> paths;
        for (const auto& f : batch)
            paths.push_back(f.fullPath);
        if (paths.empty()) {
            r.ok = true;
            return r;
        }
        const auto res = sec::Security().quarantineBatch(paths);
        for (size_t i = 0; i < res.size(); ++i) {
            if (res[i].ok) {
                ++r.count;
                r.bytes += batch[i].sizeBytes;
                mem::Memory().markGone(batch[i].fullPath);
            } else if (res[i].error == sec::SecError::AccessDeniedBlacklist ||
                       res[i].error == sec::SecError::AccessDeniedOsShield)
                ++r.skipped;
        }
        r.ok = true;
        return r;
    }

    // ------------------------------------------------------------------------
    //  Organizer: loose files -> category folders, fully undoable
    // ------------------------------------------------------------------------
    // Only FILES directly inside `folder` move (never existing sub-folders, never shortcuts, never anything
    // frozen). Returns count moved. Each move is an Undo entry on the RollbackStack.
    ActionResult organizeFolder(const std::wstring& folder, size_t maxMoves = 3000) {
        ActionResult r;
        r.path = folder;
        if (sec::Security().authorize(folder, sec::AccessIntent::Modify, true) != sec::AccessDecision::Allowed) {
            // a folder that merely CONTAINS a frozen item may still be organised file-by-file
            if (sec::Security().authorize(folder, sec::AccessIntent::Enumerate, true) !=
                sec::AccessDecision::Allowed) {
                r.skipped = 1;
                return r;
            }
        }
        std::vector<detail::RawEntry> kids;
        if (!detail::listDirRaw(folder, kids))
            return r;
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        for (const auto& k : kids) {
            if (r.count >= maxMoves)
                break;
            if (k.isDir() || k.isLink() || (k.attrs & FILE_ATTRIBUTE_HIDDEN) || (k.attrs & FILE_ATTRIBUTE_SYSTEM))
                continue;
            if (now - k.modified < 30)
                continue; // probably still being written
            const std::wstring e = detail::ext(k.name);
            if (e == L".lnk" || e == L".url" || e == L".ini" || e == L".tmp" || e == L".crdownload" ||
                e == L".part" || e == L".partial")
                continue;
            const std::wstring src = detail::join(folder, k.name);
            std::wstring bucket    = bucketFor(e);
            if (isAiDownload(src))
                bucket = L"SWAN_AI_Assets";
            if (bucket.empty())
                continue;
            const auto res = sec::Security().moveTracked(src, fs::path(folder) / bucket / k.name);
            if (res.ok) {
                ++r.count;
                mem::Memory().markGone(src);
            } else if (res.error == sec::SecError::AccessDeniedBlacklist ||
                       res.error == sec::SecError::AccessDeniedOsShield)
                ++r.skipped;
        }
        r.ok = true;
        return r;
    }

    // "organize my files": loose files of Desktop, Downloads, Documents and Pictures.
    ActionResult organizeEverything() {
        ActionResult total;
        for (const KNOWNFOLDERID* id :
             {&FOLDERID_Desktop, &FOLDERID_Downloads, &FOLDERID_Documents, &FOLDERID_Pictures}) {
            const std::wstring f = detail::knownFolder(*id);
            if (f.empty())
                continue;
            const auto r = organizeFolder(f);
            total.count += r.count;
            total.skipped += r.skipped;
        }
        total.ok = true;
        return total;
    }

    // ------------------------------------------------------------------------
    //  Summoning: open folder / file / drive / app
    // ------------------------------------------------------------------------
    ActionResult openPath(const std::wstring& path) {
        ActionResult r;
        r.path       = path;
        const auto d = sec::Security().authorize(path, sec::AccessIntent::Enumerate, true);
        if (d != sec::AccessDecision::Allowed) {
            r.skipped = 1;
            r.detail  = sec::decisionName(d);
            return r;
        }
        const DWORD a = GetFileAttributesW(sec::pathutil::extended(path).c_str());
        if (a == INVALID_FILE_ATTRIBUTES)
            return r;
        r.isDirectory = (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
        HINSTANCE h;
        if (!(a & FILE_ATTRIBUTE_DIRECTORY) && detail::isExecutableExt(detail::ext(path))) {
            // never launch a program because a voice command matched its name: show it in Explorer instead
            const std::wstring args = L"/select,\"" + path + L"\"";
            h        = ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
            r.detail = "revealed";
        } else {
            h        = ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            r.detail = "opened";
        }
        r.ok = reinterpret_cast<INT_PTR>(h) > 32;
        if (r.ok)
            r.count = 1;
        return r;
    }

    ActionResult openDrive(wchar_t letter) {
        return openPath(std::wstring(1, static_cast<wchar_t>(std::towupper(letter))) + L":\\");
    }

    ActionResult openKnownFolder(const std::string& which) {
        const KNOWNFOLDERID* id = nullptr;
        if (which == "desktop")
            id = &FOLDERID_Desktop;
        else if (which == "documents")
            id = &FOLDERID_Documents;
        else if (which == "downloads")
            id = &FOLDERID_Downloads;
        else if (which == "pictures")
            id = &FOLDERID_Pictures;
        else if (which == "music")
            id = &FOLDERID_Music;
        else if (which == "videos")
            id = &FOLDERID_Videos;
        if (!id)
            return {};
        const std::wstring p = detail::knownFolder(*id);
        if (p.empty())
            return {};
        ActionResult r = openPath(p);
        r.detail       = which;
        return r;
    }

    // "open my university folder": semantic resolve -> authorise -> launch.
    struct OpenOutcome {
        ActionResult action;
        std::vector<mem::Candidate> alternatives; // other plausible matches
        bool foundAny = false;
    };
    OpenOutcome openByQuery(const intent::ParsedIntent& pi) {
        OpenOutcome out;
        if (!pi.driveLetter.empty() && pi.tokens.empty() && pi.knownFolder.empty()) {
            out.action        = openDrive(static_cast<wchar_t>(pi.driveLetter[0]));
            out.foundAny      = true;
            out.action.detail = pi.driveLetter + ":";
            return out;
        }
        if (!pi.knownFolder.empty() && pi.knownFolder != "all") {
            out.action   = openKnownFolder(pi.knownFolder);
            out.foundAny = out.action.ok;
            if (out.action.ok)
                return out;
        }
        const bool preferFolder = pi.wantsFolder || !pi.wantsFile;
        auto cands              = mem::Memory().resolveTarget(pi.tokens, preferFolder, pi.wantsFile, 6);
        if (cands.empty())
            return out;
        out.foundAny = true;
        for (size_t i = 0; i < cands.size(); ++i) {
            ActionResult a = openPath(cands[i].rec.fullPath);
            if (a.ok) {
                a.detail   = cands[i].rec.category;
                out.action = a;
                cands.erase(cands.begin() + static_cast<std::ptrdiff_t>(i));
                out.alternatives = std::move(cands);
                return out;
            }
        }
        out.alternatives = std::move(cands);
        return out;
    }

    ActionResult launchApp(const std::string& appId) {
        ActionResult r;
        for (const auto& a : intent::appTable()) {
            if (appId != a.id)
                continue;
            r.detail                  = a.display;
            const std::wstring target = util::fromUtf8(a.launchTarget);
            HINSTANCE h = ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            r.ok        = reinterpret_cast<INT_PTR>(h) > 32;
            r.count     = r.ok ? 1 : 0;
            return r;
        }
        return r;
    }

    // Graceful: posts WM_CLOSE to the app's windows (the app can still ask "save changes?"). Never kills.
    ActionResult closeApp(const std::string& appId) {
        ActionResult r;
        std::vector<std::wstring> exes;
        static const std::map<std::string, std::vector<std::wstring>> images = {
            {"chrome", {L"chrome.exe"}},
            {"edge", {L"msedge.exe"}},
            {"firefox", {L"firefox.exe"}},
            {"code", {L"code.exe"}},
            {"notepad", {L"notepad.exe"}},
            {"calc", {L"calculatorapp.exe", L"calc.exe", L"calculator.exe"}},
            {"word", {L"winword.exe"}},
            {"excel", {L"excel.exe"}},
            {"powerpoint", {L"powerpnt.exe"}},
            {"spotify", {L"spotify.exe"}},
            {"discord", {L"discord.exe"}},
            {"whatsapp", {L"whatsapp.exe", L"whatsapp.root.exe"}},
            {"telegram", {L"telegram.exe"}},
            {"terminal", {L"windowsterminal.exe"}},
            {"settings", {L"systemsettings.exe"}},
            {"taskmgr", {L"taskmgr.exe"}},
            {"paint", {L"mspaint.exe"}},
            {"steam", {L"steam.exe"}},
            {"vlc", {L"vlc.exe"}}};
        const auto it = images.find(appId);
        for (const auto& a : intent::appTable())
            if (appId == a.id)
                r.detail = a.display;
        if (it == images.end())
            return r; // explorer & friends are intentionally not closable
        struct Ctx {
            const std::vector<std::wstring>* exes;
            size_t closed;
        } ctx{&it->second, 0};
        EnumWindows(
            [](HWND h, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(lp);
                if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER) != nullptr)
                    return TRUE;
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                if (!p)
                    return TRUE;
                wchar_t buf[MAX_PATH * 2] = {};
                DWORD n                   = MAX_PATH * 2;
                if (QueryFullProcessImageNameW(p, 0, buf, &n)) {
                    std::wstring img = detail::lowerW(fs::path(buf).filename().wstring());
                    for (const auto& e : *c->exes)
                        if (img == e) {
                            PostMessageW(h, WM_CLOSE, 0, 0);
                            ++c->closed;
                            break;
                        }
                }
                CloseHandle(p);
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx));
        r.ok    = ctx.closed > 0;
        r.count = ctx.closed;
        return r;
    }

    // Coding workspace: VS Code on the best-matching project folder (if any). Non-destructive: nothing is closed.
    ActionResult prepCodingWorkspace(const std::vector<std::string>& projectTokens) {
        ActionResult r;
        std::wstring folder;
        std::vector<std::string> toks =
            projectTokens.empty() ? std::vector<std::string>{"project"} : projectTokens;
        for (const auto& c : mem::Memory().resolveTarget(toks, true, false, 4))
            if (c.rec.isDirectory && sec::Security().authorize(c.rec.fullPath, sec::AccessIntent::Enumerate,
                                                               true) == sec::AccessDecision::Allowed) {
                folder = c.rec.fullPath;
                break;
            }
        const std::wstring args = folder.empty() ? L"" : L"\"" + folder + L"\"";
        HINSTANCE h = ShellExecuteW(nullptr, L"open", L"code", args.empty() ? nullptr : args.c_str(), nullptr,
                                    SW_SHOWNORMAL);
        r.ok        = reinterpret_cast<INT_PTR>(h) > 32;
        r.path      = folder;
        r.detail    = folder.empty() ? "" : ds::detail::wideToUtf8(fs::path(folder).filename().wstring());
        r.count     = r.ok ? 1 : 0;
        return r;
    }

    // Freeze by name: resolves like open-by-name, then Protected-Zone-adds the top match. (Unfreeze is UI-only.)
    ActionResult freezeByQuery(const intent::ParsedIntent& pi) {
        ActionResult r;
        std::wstring path;
        if (!pi.driveLetter.empty())
            path = std::wstring(1, static_cast<wchar_t>(pi.driveLetter[0])) + L":\\";
        else if (!pi.knownFolder.empty() && pi.knownFolder != "all") {
            const std::string kf    = pi.knownFolder;
            const KNOWNFOLDERID* id = kf == "desktop"     ? &FOLDERID_Desktop
                                      : kf == "documents" ? &FOLDERID_Documents
                                      : kf == "downloads" ? &FOLDERID_Downloads
                                      : kf == "pictures"  ? &FOLDERID_Pictures
                                      : kf == "music"     ? &FOLDERID_Music
                                                          : &FOLDERID_Videos;
            path                    = detail::knownFolder(*id);
        } else {
            const auto c = mem::Memory().resolveTarget(pi.tokens, true, pi.wantsFile, 1);
            if (!c.empty())
                path = c[0].rec.fullPath;
        }
        if (path.empty())
            return r;
        const auto res = sec::Security().blacklistAdd(path);
        r.ok           = res.ok;
        r.path         = path;
        r.detail =
            ds::detail::wideToUtf8(fs::path(path).filename().empty() ? path : fs::path(path).filename().wstring());
        r.count = res.ok ? 1 : 0;
        return r;
    }

    // ------------------------------------------------------------------------
    //  Active window sniffer
    // ------------------------------------------------------------------------
    struct ActiveWindow {
        std::wstring title;
        std::wstring process;
    };
    ActiveWindow activeWindow() const {
        ActiveWindow w;
        HWND h = GetForegroundWindow();
        if (!h)
            return w;
        wchar_t t[256] = {};
        GetWindowTextW(h, t, 256);
        w.title   = t;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            wchar_t buf[MAX_PATH * 2] = {};
            DWORD n                   = MAX_PATH * 2;
            if (QueryFullProcessImageNameW(p, 0, buf, &n))
                w.process = fs::path(buf).filename().wstring();
            CloseHandle(p);
        }
        return w;
    }

    // ------------------------------------------------------------------------
    //  Autopilot Guard (Pro)
    // ------------------------------------------------------------------------
    void setAutopilot(bool on) {
        if (on && !Licenses().isEnabled(Feature::AutopilotGuard))
            on = false;
        autopilot_ = on;
        cv_.notify_all();
    }
    bool autopilot() const { return autopilot_; }
    uint64_t autopilotBytesCleaned() const { return autopilotBytes_; }

    // ------------------------------------------------------------------------
    //  Misc state for the HUD
    // ------------------------------------------------------------------------
    bool firstRunDone() const { return fs::exists(util::dataDir() / L"first_run_done"); }
    void markFirstRunDone() { std::ofstream(util::dataDir() / L"first_run_done") << "1"; }

  private:
    SystemController() = default;

    static bool hasProjectFile(const fs::path& dir) {
        std::vector<detail::RawEntry> kids;
        if (!detail::listDirRaw(dir.wstring(), kids))
            return false;
        for (const auto& k : kids) {
            const std::wstring e = detail::ext(k.name);
            if (e == L".csproj" || e == L".vcxproj" || e == L".fsproj" || e == L".sln")
                return true;
        }
        return false;
    }

    static std::wstring bucketFor(const std::wstring& e) {
        static const std::map<std::wstring, std::wstring> m = [] {
            std::map<std::wstring, std::wstring> r;
            for (auto x :
                 {L".jpg", L".jpeg", L".png", L".gif", L".bmp", L".webp", L".heic", L".svg", L".tiff", L".raw"})
                r[x] = L"Images";
            for (auto x : {L".mp4", L".mkv", L".avi", L".mov", L".wmv", L".webm", L".flv"})
                r[x] = L"Videos";
            for (auto x : {L".mp3", L".wav", L".flac", L".aac", L".ogg", L".m4a", L".opus"})
                r[x] = L"Audio";
            for (auto x : {L".pdf"})
                r[x] = L"PDFs";
            for (auto x : {L".doc", L".docx", L".odt", L".rtf", L".txt", L".md"})
                r[x] = L"Documents";
            for (auto x : {L".xls", L".xlsx", L".csv", L".ods"})
                r[x] = L"Spreadsheets";
            for (auto x : {L".ppt", L".pptx", L".odp"})
                r[x] = L"Presentations";
            for (auto x : {L".zip", L".rar", L".7z", L".tar", L".gz", L".bz2", L".iso"})
                r[x] = L"Archives";
            for (auto x : {L".exe", L".msi", L".msix", L".appx"})
                r[x] = L"Installers";
            for (auto x : {L".py", L".js", L".ts", L".cpp", L".h", L".hpp", L".c", L".cs", L".java", L".json",
                           L".html", L".css", L".ipynb", L".sql"})
                r[x] = L"Code";
            return r;
        }();
        const auto it = m.find(e);
        return it == m.end() ? L"" : it->second;
    }

    // NTFS Zone.Identifier: HostUrl/ReferrerUrl of an AI web app => the file came from an AI tool.
    static bool isAiDownload(const std::wstring& path) {
        std::ifstream ads(fs::path(path + L":Zone.Identifier"));
        if (!ads)
            return false;
        std::string line;
        while (std::getline(ads, line)) {
            if (line.rfind("HostUrl=", 0) != 0 && line.rfind("ReferrerUrl=", 0) != 0)
                continue;
            std::string l = line;
            std::transform(l.begin(), l.end(), l.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            for (const char* d : {"gemini.google.com", "chatgpt.com", "chat.openai.com", "oaiusercontent",
                                  "claude.ai", "perplexity.ai", "midjourney.com", "huggingface.co", "civitai.com",
                                  "leonardo.ai", "ideogram.ai", "aistudio.google.com", "copilot.microsoft.com"})
                if (l.find(d) != std::string::npos)
                    return true;
        }
        return false;
    }

    // Lower-cased word tokens of every installed program / running app (registry + Program Files + processes).
    std::set<std::string> installedAppTokens() const {
        std::set<std::string> out;
        auto addName = [&](const std::wstring& w) {
            for (const auto& t : ds::detail::tokenize(ds::detail::wideToUtf8(w)))
                if (t.size() >= 3)
                    out.insert(t);
            const std::string whole = ds::detail::normalizeKey(ds::detail::wideToUtf8(w));
            if (whole.size() >= 4)
                out.insert(whole);
        };
        const struct {
            HKEY root;
            const wchar_t* key;
            REGSAM flags;
        } hives[] = {{HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
                      KEY_READ | KEY_WOW64_64KEY},
                     {HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
                      KEY_READ | KEY_WOW64_32KEY},
                     {HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall", KEY_READ}};
        for (const auto& h : hives) {
            HKEY k;
            if (RegOpenKeyExW(h.root, h.key, 0, h.flags, &k) != ERROR_SUCCESS)
                continue;
            wchar_t sub[256];
            for (DWORD i = 0, n                                                                            = 256;
                 RegEnumKeyExW(k, i, sub, &n, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS; ++i, n = 256) {
                HKEY s;
                if (RegOpenKeyExW(k, sub, 0, h.flags, &s) != ERROR_SUCCESS)
                    continue;
                for (const wchar_t* val : {L"DisplayName", L"Publisher"}) {
                    wchar_t buf[512] = {};
                    DWORD cb         = sizeof(buf) - sizeof(wchar_t);
                    if (RegGetValueW(s, nullptr, val, RRF_RT_REG_SZ, nullptr, buf, &cb) == ERROR_SUCCESS)
                        addName(buf);
                }
                RegCloseKey(s);
            }
            RegCloseKey(k);
        }
        for (const KNOWNFOLDERID* id :
             {&FOLDERID_ProgramFiles, &FOLDERID_ProgramFilesX86, &FOLDERID_LocalAppData}) {
            std::wstring base = detail::knownFolder(*id);
            if (id == &FOLDERID_LocalAppData)
                base = detail::join(base, L"Programs");
            std::vector<detail::RawEntry> kids;
            if (!base.empty() && detail::listDirRaw(base, kids))
                for (const auto& k : kids)
                    if (k.isDir())
                        addName(k.name);
        }
        DWORD pids[2048], bytes = 0;
        if (EnumProcesses(pids, sizeof(pids), &bytes))
            for (DWORD i = 0; i < bytes / sizeof(DWORD); ++i)
                if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pids[i])) {
                    wchar_t buf[MAX_PATH * 2] = {};
                    DWORD n                   = MAX_PATH * 2;
                    if (QueryFullProcessImageNameW(p, 0, buf, &n))
                        addName(fs::path(buf).stem().wstring());
                    CloseHandle(p);
                }
        return out;
    }

    // ---- threads --------------------------------------------------------------------
    void telemetryLoop() {
        ULARGE_INTEGER pi{}, pk{}, pu{};
        bool have = false;
        std::unique_lock<std::mutex> lk(lifeMu_);
        while (running_) {
            lk.unlock();
            Telemetry t;
            FILETIME idle, kernel, user;
            if (GetSystemTimes(&idle, &kernel, &user)) {
                ULARGE_INTEGER i, k, u;
                i.LowPart  = idle.dwLowDateTime;
                i.HighPart = idle.dwHighDateTime;
                k.LowPart  = kernel.dwLowDateTime;
                k.HighPart = kernel.dwHighDateTime;
                u.LowPart  = user.dwLowDateTime;
                u.HighPart = user.dwHighDateTime;
                if (have) {
                    const double dIdle = static_cast<double>(i.QuadPart - pi.QuadPart);
                    const double dTot =
                        static_cast<double>((k.QuadPart - pk.QuadPart) + (u.QuadPart - pu.QuadPart));
                    if (dTot > 0)
                        t.cpuPercent = std::clamp(100.0 * (1.0 - dIdle / dTot), 0.0, 100.0);
                }
                pi   = i;
                pk   = k;
                pu   = u;
                have = true;
            }
            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            if (GlobalMemoryStatusEx(&ms)) {
                t.ramPercent = ms.dwMemoryLoad;
                t.ramTotalGB = static_cast<double>(ms.ullTotalPhys) / (1ull << 30);
                t.ramUsedGB  = static_cast<double>(ms.ullTotalPhys - ms.ullAvailPhys) / (1ull << 30);
            }
            ULARGE_INTEGER fb{}, tb{}, tf{};
            wchar_t win[MAX_PATH] = {};
            GetWindowsDirectoryW(win, MAX_PATH);
            const wchar_t root[4] = {win[0], L':', L'\\', 0};
            if (GetDiskFreeSpaceExW(root, &fb, &tb, &tf)) {
                t.freeDiskGB  = fb.QuadPart >> 30;
                t.totalDiskGB = tb.QuadPart >> 30;
            }
            PERFORMANCE_INFORMATION pf{};
            pf.cb = sizeof(pf);
            if (GetPerformanceInfo(&pf, sizeof(pf)))
                t.processCount = pf.ProcessCount;
            {
                std::lock_guard<std::mutex> tl(telMu_);
                tel_ = t;
            }
            lk.lock();
            cv_.wait_for(lk, std::chrono::milliseconds(500), [this] { return !running_; });
        }
    }

    void maintenanceLoop() {
        std::unique_lock<std::mutex> lk(lifeMu_);
        ULONGLONG lastAutopilot = 0;
        while (running_) {
            cv_.wait_for(lk, std::chrono::seconds(5), [this] { return !running_; });
            if (!running_)
                break;
            lk.unlock();
            mem::Memory().flushIfDirty(60000);
            if (autopilot_ && Licenses().isEnabled(Feature::AutopilotGuard) &&
                GetTickCount64() - lastAutopilot > 10ull * 60 * 1000) {
                lastAutopilot = GetTickCount64();
                autopilotPass();
            } else if (autopilot_ && !Licenses().isEnabled(Feature::AutopilotGuard)) {
                autopilot_ = false; // license lapsed: stop acting in the background
            }
            lk.lock();
        }
    }

    // One Autopilot pass: sort AI downloads, quarantine STALE (>= 7 days) temp-cache items, alert on leftovers.
    void autopilotPass() {
        const std::wstring dl = detail::knownFolder(FOLDERID_Downloads);
        if (!dl.empty()) {
            std::vector<detail::RawEntry> kids;
            if (detail::listDirRaw(dl, kids)) {
                const int64_t now = static_cast<int64_t>(std::time(nullptr));
                for (const auto& k : kids) {
                    if (k.isDir() || k.isLink() || now - k.modified < 60)
                        continue;
                    const std::wstring src = detail::join(dl, k.name);
                    if (isAiDownload(src) &&
                        sec::Security().moveTracked(src, fs::path(dl) / L"SWAN_AI_Assets" / k.name).ok)
                        mem::Memory().markGone(src);
                }
            }
        }
        huntJunk();
        std::vector<FileRecord> keep;
        uint64_t bytes = 0;
        for (const auto& f : mem::Memory().popCleanupBatch(5000)) {
            if (f.category == "System Cache" && f.daysInactive >= 7) {
                const auto r = sec::Security().quarantine(f.fullPath);
                if (r.ok) {
                    bytes += f.sizeBytes;
                    mem::Memory().markGone(f.fullPath);
                    continue;
                }
            }
            keep.push_back(f);
        }
        for (auto& f : keep)
            mem::Memory().enqueueCleanup(f); // everything not auto-cleaned goes back in the queue
        autopilotBytes_ += bytes;
        if (Licenses().isEnabled(Feature::DeepCacheHunter))
            huntLeftovers();
    }

    // ---- the indexer -----------------------------------------------------------------
    void indexLoop(bool includeRemovable) {
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN); // low CPU + low I/O priority
        const uint32_t gen = mem::Memory().beginScan();
        std::vector<std::wstring> roots;
        for (const auto& d : drives())
            if (!d.frozen && (d.type == DRIVE_FIXED || (includeRemovable && d.type == DRIVE_REMOVABLE)))
                roots.push_back(d.root);

        struct Item {
            std::wstring path;
            std::string category;
            int depth;
            bool noRecurseFiles;
        };
        std::vector<FileRecord> batch;
        batch.reserve(600);
        std::vector<std::wstring> appDataDirs; // AppData folders seen (listed as one entry each, never crawled)
        const uint64_t maxRecords = 75000;
        uint64_t records          = 0;
        bool complete             = true;

        auto flush                = [&] {
            if (!batch.empty())
                mem::Memory().indexBatch(batch);
            batch.clear();
        };
        static const std::set<std::wstring> shallowOnly = {L"node_modules",
                                                           L".git",
                                                           L"__pycache__",
                                                           L".vs",
                                                           L".gradle",
                                                           L".idea",
                                                           L"$recycle.bin",
                                                           L"system volume information",
                                                           L"windows.old",
                                                           L"$windows.~bt",
                                                           L"$windows.~ws",
                                                           L"winsxs",
                                                           L"temp",
                                                           L"build",
                                                           L"cmake-build-debug",
                                                           L"cmake-build-release",
                                                           L"dist",
                                                           L"target",
                                                           L"bin",
                                                           L"obj",
                                                           L"x64",
                                                           L"debug",
                                                           L"release",
                                                           L"venv",
                                                           L".venv",
                                                           L".nuget",
                                                           L".cargo",
                                                           L"packages",
                                                           L"vendor",
                                                           L"library",
                                                           L"logs",
                                                           L".cache",
                                                           L"cache",
                                                           L"whisper"};

        // Scope: on the system drive (C:\) only the user's Desktop / Downloads / Documents / Pictures are crawled
        // (the folders above them are listed but not entered). Every other fixed/removable drive (D:\ ...) is
        // crawled fully, minus the excluded system / cache folders.
        std::wstring sysDrive = detail::lowerW(detail::envPath(L"SystemDrive"));
        if (sysDrive.size() < 2)
            sysDrive = L"c:";
        sysDrive.resize(2);
        std::vector<std::wstring> userDirs; // lower-case, no trailing backslash
        bool anyResolved = false;
        for (const KNOWNFOLDERID* id :
             {&FOLDERID_Desktop, &FOLDERID_Downloads, &FOLDERID_Documents, &FOLDERID_Pictures}) {
            std::wstring f = detail::lowerW(detail::knownFolder(*id));
            while (!f.empty() && f.back() == L'\\')
                f.pop_back();
            if (f.empty())
                continue;
            anyResolved = true;
            if (f.size() > 3 && f.compare(0, 2, sysDrive) == 0)
                userDirs.push_back(std::move(f));
        }
        // `lowerFull` = lower-case path of a folder on the system drive: true if it is a user folder, inside one,
        // or a parent leading to one.
        auto inUserScope = [&](const std::wstring& lowerFull) {
            for (const auto& u : userDirs) {
                if (lowerFull == u)
                    return true;
                if (lowerFull.size() < u.size() && u.compare(0, lowerFull.size(), lowerFull) == 0 &&
                    u[lowerFull.size()] == L'\\')
                    return true;
                if (lowerFull.size() > u.size() && lowerFull.compare(0, u.size(), u) == 0 &&
                    lowerFull[u.size()] == L'\\')
                    return true;
            }
            return false;
        };
        auto insideUserDir = [&](const std::wstring& lowerFull) {
            for (const auto& u : userDirs) {
                if (lowerFull == u)
                    return true;
                if (lowerFull.size() > u.size() && lowerFull.compare(0, u.size(), u) == 0 &&
                    lowerFull[u.size()] == L'\\')
                    return true;
            }
            return false;
        };

        for (const auto& root : roots) {
            const bool restrictRoot = anyResolved && detail::lowerW(root).compare(0, 2, sysDrive) == 0;
            std::deque<Item> queue;
            queue.push_back({root, "General", 0, false});
            {
                FileRecord drv;
                drv.fullPath    = root;
                drv.category    = ds::detail::wideToUtf8(root.substr(0, 2));
                drv.vertexKind  = VertexKind::Drive;
                drv.origin      = "Drive";
                drv.isDirectory = true;
                batch.push_back(drv);
            }
            std::vector<detail::RawEntry> kids;
            uint64_t sinceYield = 0;
            while (!queue.empty() && !stopIndex_) {
                while (pauseIndex_ && !stopIndex_)
                    Sleep(100);
                Item it = std::move(queue.front());
                queue.pop_front();
                {
                    std::lock_guard<std::mutex> lk(idxMu_);
                    indexCurrent_ = it.path;
                }
                if (sec::Security().authorize(it.path, sec::AccessIntent::Enumerate) !=
                    sec::AccessDecision::Allowed) {
                    ++indexSkipped_;
                    continue;
                }
                if (!detail::listDirRaw(it.path, kids))
                    continue;
                const std::wstring dirName = detail::lowerW(fs::path(it.path).filename().wstring());
                const bool appData         = dirName == L"appdata";
                for (const auto& k : kids) {
                    if (stopIndex_)
                        break;
                    if (k.isLink())
                        continue;
                    const std::wstring full = detail::join(it.path, k.name);
                    if (k.isDir()) {
                        const std::wstring lname = detail::lowerW(k.name);
                        if (sec::Security().authorize(full, sec::AccessIntent::IndexMetadata) !=
                            sec::AccessDecision::Allowed) {
                            ++indexSkipped_;
                            continue;
                        }
                        std::string cat = detail::categoryFromName(k.name);
                        if (cat.empty())
                            cat = it.category;
                        FileRecord rec;
                        rec.fullPath     = full;
                        rec.category     = cat;
                        rec.origin       = "Folder";
                        rec.isDirectory  = true;
                        rec.modifiedUnix = k.modified;
                        rec.daysInactive = detail::daysSince(k.modified);
                        batch.push_back(std::move(rec));
                        ++indexDirs_;
                        ++records;
                        // Windows system folders, AppData / Temp / WinSxS caches and everything on C:\ outside the
                        // user's own folders add hundreds of thousands of useless Trie nodes: the folder itself is
                        // still listed (so "open AppData" works) but its contents are not crawled. Programs (Start
                        // Menu / registry / Program Files) are indexed separately by SwanAgent's AppIndexer.
                        const bool isAppDataDir = lname == L"appdata";
                        const bool systemRoot = it.depth == 0 && (lname == L"windows" || lname == L"programdata");
                        if (isAppDataDir)
                            appDataDirs.push_back(full);
                        const bool outsideUserScope = restrictRoot && !inUserScope(detail::lowerW(full));
                        const bool shallow = shallowOnly.count(lname) != 0 || isAppDataDir || systemRoot ||
                                             (appData && it.depth > 6) || outsideUserScope;
                        if (!shallow && !(it.noRecurseFiles && it.depth > 3))
                            queue.push_back(
                                {full, cat, it.depth + 1, appData || it.noRecurseFiles || lname == L"appdata"});
                    } else if (!it.noRecurseFiles && (!restrictRoot || insideUserDir(detail::lowerW(it.path)))) {
                        if (sec::Security().authorize(full, sec::AccessIntent::IndexMetadata) !=
                            sec::AccessDecision::Allowed) {
                            ++indexSkipped_;
                            continue;
                        }
                        FileRecord rec;
                        rec.fullPath     = full;
                        rec.category     = it.category;
                        rec.origin       = "File";
                        rec.sizeBytes    = k.size;
                        rec.modifiedUnix = k.modified;
                        rec.daysInactive = detail::daysSince(k.modified);
                        batch.push_back(std::move(rec));
                        ++indexFiles_;
                        ++records;
                    }
                    if (batch.size() >= 512)
                        flush();
                    if (++sinceYield % 512 == 0)
                        Sleep(1); // keep the disk and the HUD responsive
                    if (records >= maxRecords) {
                        complete   = false;
                        stopIndex_ = true;
                    }
                }
            }
            flush();
            if (stopIndex_)
                complete = false;
        }
        flush();
        if (complete)
            mem::Memory().endScan(roots, gen, appDataDirs);
        mem::Memory().saveMemory();
        SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1),
                                 static_cast<SIZE_T>(-1)); // hand the scan's temporary pages back to Windows
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
        {
            std::lock_guard<std::mutex> lk(idxMu_);
            indexCurrent_.clear();
        }
        indexState_   = IndexProgress::State::Done;
        indexRunning_ = false;
    }

    // ---- state ------------------------------------------------------------------------
    std::mutex lifeMu_;
    std::condition_variable cv_;
    bool running_ = false;
    std::thread telemetryThread_, maintenanceThread_, indexThread_;

    mutable std::mutex telMu_;
    Telemetry tel_;

    std::atomic<bool> stopIndex_{false}, pauseIndex_{false}, indexRunning_{false}, autopilot_{false};
    std::atomic<IndexProgress::State> indexState_{IndexProgress::State::Idle};
    std::atomic<uint64_t> indexDirs_{0}, indexFiles_{0}, indexSkipped_{0}, autopilotBytes_{0};
    std::atomic<ULONGLONG> indexStartMs_{0};
    std::atomic<uint32_t> leftoverAlerts_{0};
    mutable std::mutex idxMu_;
    std::wstring indexCurrent_;
};

inline SystemController& System() {
    return SystemController::instance();
}

} // namespace swan::sys
