// ============================================================================
//  SwanSecurity.h  -  Project SWAN (Cygnus Constellation)
//  Zero-Trust security core
//
//    1. Immutable OS Shield   C:\Windows, Program Files, System32, boot files, DPAPI keys ...
//    2. PROTECTED ZONES  ("In-Place Freeze")
//         The user chooses folders / drives / files SWAN may never enter. They STAY WHERE THEY
//         ARE on C:\, D:\ ... - nothing is moved, renamed, hidden in a vault or read. SWAN only
//         remembers each item's path AND its NTFS File ID, so the freeze keeps following the item
//         even if the user renames or moves it in Explorer. Only the UI can unfreeze.
//    3. Reversible moves      organize + Quarantine-First deletion (.Cygnus_X1_Vault); every move is
//                             reported to the RollbackStack through ITransactionSink for 1-click Undo.
//
//  Rules for every other module
//   * Call SwanSecurity::authorize() before you scan, index, open, send to AI or modify a path.
//     Anything but AccessDecision::Allowed means ACCESS_DENIED: skip it silently.
//   * AI-facing code asks canDiscloseToAI() and never lists frozen names.
//   * Nothing in this header ever opens a frozen item's data stream. Identity checks use
//     FILE_READ_ATTRIBUTES handles (metadata only).
//
//  Link: bcrypt crypt32 advapi32 shell32 ole32 uuid      (see SwanLicense.h)
//  C++17/20, MSVC or MinGW-w64, Windows 10+.
// ============================================================================
#pragma once

#include "SwanLicense.h"

#include <wincrypt.h>
#if defined(__has_include)
#if __has_include(<dpapi.h>)
#include <dpapi.h>
#endif
#endif

#include <cwchar>
#include <cwctype>
#include <fstream>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <set>
#include <thread>
#include <unordered_set>

namespace swan::security {

namespace fs = std::filesystem;

// ============================================================================
//  Decisions, intents and result codes
// ============================================================================
enum class AccessIntent : uint8_t {
    ExistenceProbe, // "does it still exist?" (stat only) - the only intent allowed inside the OS Shield
    Enumerate,      // list a directory / scan / open in Explorer
    IndexMetadata,  // store in FileHashTable / FileTrie / DependencyGraph
    AnalyzeWithAI,  // any use of the name or content by an AI component
    Modify          // move / delete / compress / clean
};

enum class AccessDecision : uint8_t {
    Allowed = 0,
    AccessDeniedOsShield,
    AccessDeniedBlacklist, // frozen / Protected Zone
    AccessDeniedSwanInternal,
    AccessDeniedInvalidPath
};

inline constexpr bool isAllowed(AccessDecision d) {
    return d == AccessDecision::Allowed;
}

inline const char* decisionName(AccessDecision d) {
    switch (d) {
    case AccessDecision::Allowed:
        return "ALLOWED";
    case AccessDecision::AccessDeniedOsShield:
        return "ACCESS_DENIED:OS_SHIELD";
    case AccessDecision::AccessDeniedBlacklist:
        return "ACCESS_DENIED:PROTECTED_ZONE";
    case AccessDecision::AccessDeniedSwanInternal:
        return "ACCESS_DENIED:SWAN_INTERNAL";
    case AccessDecision::AccessDeniedInvalidPath:
        return "ACCESS_DENIED:INVALID_PATH";
    }
    return "ACCESS_DENIED";
}

enum class SecError : uint8_t {
    None = 0,
    AccessDeniedOsShield,
    AccessDeniedBlacklist,
    AccessDeniedSwanInternal,
    InvalidPath,
    NotFound,
    ProtectedLocation,
    DestinationExists,
    CrossVolumeRefused,
    QuarantineUnavailable,
    FileInUse,
    IoError,
    ManifestError,
    UnknownItem,
    InitFailed
};

inline Bilingual describe(SecError e) {
    switch (e) {
    case SecError::None:
        return {"Done.", "تم."};
    case SecError::AccessDeniedOsShield:
        return {"Protected by the OS Shield. SWAN never touches core Windows files.",
                "محمي بدرع النظام. سوان مبيلمسش ملفات ويندوز الأساسية."};
    case SecError::AccessDeniedBlacklist:
        return {"That item is in a Protected Zone, so SWAN will not touch it.",
                "العنصر ده في منطقة محمية، فسوان مش هيلمسه."};
    case SecError::AccessDeniedSwanInternal:
        return {"That is part of SWAN's own protected data.", "ده جزء من بيانات سوان المحمية."};
    case SecError::InvalidPath:
        return {"That path is not valid.", "المسار ده مش صالح."};
    case SecError::NotFound:
        return {"Item not found.", "العنصر مش موجود."};
    case SecError::ProtectedLocation:
        return {"This is a protected system or profile folder. Pick an item inside it instead.",
                "ده مجلد نظام أو ملف شخصي محمي. اختار حاجة جواه بدل كده."};
    case SecError::DestinationExists:
        return {"Something already exists at the destination.", "فيه حاجة موجودة بالفعل في المكان ده."};
    case SecError::CrossVolumeRefused:
        return {"SWAN only moves items within one drive.", "سوان بينقل جوه نفس الدرايف بس."};
    case SecError::QuarantineUnavailable:
        return {"Could not create the quarantine folder on this drive.",
                "معرفتش أعمل فولدر الحجر على الدرايف ده."};
    case SecError::FileInUse:
        return {"The item is open in another program, or you don't have permission.",
                "العنصر مفتوح في برنامج تاني أو معندكش صلاحية."};
    case SecError::IoError:
        return {"A file-system error occurred.", "حصل خطأ في نظام الملفات."};
    case SecError::ManifestError:
        return {"Could not save SWAN's index, so nothing was changed.",
                "معرفتش أحفظ فهرس سوان، فمفيش حاجة اتغيرت."};
    case SecError::UnknownItem:
        return {"No such item.", "مفيش عنصر بالرقم ده."};
    case SecError::InitFailed:
        return {"Security module failed to start.", "وحدة الأمان معملتش تشغيل."};
    }
    return {};
}

struct OpResult {
    bool ok        = false;
    SecError error = SecError::None;
    std::string itemId;
    Bilingual message;

    static OpResult success(std::string id = {}, Bilingual msg = {"Done.", "تم."}) {
        OpResult r;
        r.ok      = true;
        r.itemId  = std::move(id);
        r.message = std::move(msg);
        return r;
    }
    static OpResult fail(SecError e) {
        OpResult r;
        r.error   = e;
        r.message = describe(e);
        return r;
    }
    static OpResult fail(SecError e, Bilingual msg) {
        OpResult r;
        r.error   = e;
        r.message = std::move(msg);
        return r;
    }
};

inline SecError toSecError(AccessDecision d, bool modifyingProtectedParent = false) {
    switch (d) {
    case AccessDecision::Allowed:
        return SecError::None;
    case AccessDecision::AccessDeniedOsShield:
        return modifyingProtectedParent ? SecError::ProtectedLocation : SecError::AccessDeniedOsShield;
    case AccessDecision::AccessDeniedBlacklist:
        return SecError::AccessDeniedBlacklist;
    case AccessDecision::AccessDeniedSwanInternal:
        return SecError::AccessDeniedSwanInternal;
    case AccessDecision::AccessDeniedInvalidPath:
        return SecError::InvalidPath;
    }
    return SecError::InvalidPath;
}

// Every reversible move is reported here. SwanMemory's RollbackStack implements this interface.
struct MoveTransaction {
    enum class Kind : uint8_t { Quarantine, Organize, RestoreFromQuarantine };
    Kind kind = Kind::Quarantine;
    std::string id;    // quarantine id (Quarantine / RestoreFromQuarantine)
    std::wstring from; // original location
    std::wstring to;   // where it was moved to
    int64_t unixTime = 0;
};

class ITransactionSink {
  public:
    virtual ~ITransactionSink()                           = default;
    virtual void onTransaction(const MoveTransaction& tx) = 0;
};

// ============================================================================
//  Path utilities
// ============================================================================
namespace pathutil {

inline bool isAsciiAlpha(wchar_t c) {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
}

inline std::wstring lower(std::wstring s) {
    if (!s.empty())
        CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    return s;
}

inline bool startsWithI(const std::wstring& s, const wchar_t* p) {
    const size_t n = std::wcslen(p);
    if (s.size() < n)
        return false;
    for (size_t i = 0; i < n; ++i)
        if (std::towlower(s[i]) != std::towlower(p[i]))
            return false;
    return true;
}

struct Norm {
    bool ok = false;
    std::wstring display; // absolute, case-preserved, no "\\?\" prefix, no trailing slash (except "C:\")
    std::wstring key;     // lower-cased display: the comparison key
};

// Purely lexical normalisation (no file-system access). Defeats the classic shield bypasses:
//  forward slashes, "\\?\" / "\\?\UNC\" prefixes, "." / ".." segments, duplicate slashes,
//  trailing dots and spaces ("C:\Windows. \x"), NTFS alternate data streams ("file:stream"),
//  device namespaces ("\\.\", "\??\", "\\?\GLOBALROOT", "\\?\Volume{...}") and relative paths.
// O(L).
inline Norm normalizeLexical(std::wstring in) {
    Norm r;
    if (in.empty() || in.size() > 32767 || in.find(L'\0') != std::wstring::npos)
        return r;
    for (auto& c : in)
        if (c == L'/')
            c = L'\\';
    if (startsWithI(in, L"\\\\.\\") || startsWithI(in, L"\\??\\"))
        return r;
    if (startsWithI(in, L"\\\\?\\UNC\\"))
        in = L"\\\\" + in.substr(8);
    else if (startsWithI(in, L"\\\\?\\"))
        in.erase(0, 4);

    const bool unc   = in.size() >= 2 && in[0] == L'\\' && in[1] == L'\\';
    const bool drive = in.size() >= 3 && isAsciiAlpha(in[0]) && in[1] == L':' && in[2] == L'\\';
    if (!unc && !drive)
        return r;
    const size_t bodyStart = drive ? 3 : 2;
    for (size_t i = bodyStart; i < in.size(); ++i) {
        const wchar_t c = in[i];
        if (c < 32 || c == L'<' || c == L'>' || c == L'"' || c == L'|' || c == L'?' || c == L'*' || c == L':')
            return r;
    }

    std::vector<std::wstring> parts;
    const size_t minKeep = unc ? 2 : 0; // never pop the server/share of a UNC path
    size_t i             = bodyStart;
    while (i <= in.size()) {
        size_t j = in.find(L'\\', i);
        if (j == std::wstring::npos)
            j = in.size();
        std::wstring tok = in.substr(i, j - i);
        i                = j + 1;
        if (tok.empty() || tok == L".")
            continue;
        if (tok == L"..") {
            if (parts.size() > minKeep)
                parts.pop_back(); // Win32 clamps at the root; so do we
            continue;
        }
        while (!tok.empty() && (tok.back() == L'.' || tok.back() == L' '))
            tok.pop_back();
        if (tok.empty())
            return r;
        parts.push_back(std::move(tok));
    }
    if (unc && parts.size() < 2)
        return r;

    std::wstring out = drive ? in.substr(0, 2) + L"\\" : L"\\\\";
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k)
            out.push_back(L'\\');
        out += parts[k];
    }
    r.display = out;
    r.key     = lower(out);
    r.ok      = true;
    return r;
}

// "c:\a\b" -> "c:\a", "c:\a" -> "c:\", "c:\" -> "". Works on keys and displays. O(L).
inline std::wstring parentOf(const std::wstring& p) {
    const size_t idx = p.find_last_of(L'\\');
    if (idx == std::wstring::npos || idx == 0)
        return {};
    if (idx == 2 && p.size() > 3 && p[1] == L':')
        return p.substr(0, 3);
    if (idx == 2 && p[1] == L':')
        return {}; // "c:\"
    return p.substr(0, idx);
}

inline std::wstring leafOf(const std::wstring& p) {
    const size_t idx = p.find_last_of(L'\\');
    return idx == std::wstring::npos ? p : p.substr(idx + 1);
}

// Component-boundary-aware prefix test. "c:\windowsfoo" is NOT under "c:\windows". O(L).
inline bool isUnderOrEqual(const std::wstring& p, const std::wstring& root) {
    if (root.empty() || p.size() < root.size())
        return false;
    if (p.compare(0, root.size(), root) != 0)
        return false;
    if (p.size() == root.size())
        return true;
    if (root.back() == L'\\')
        return true;
    return p[root.size()] == L'\\';
}

// 8.3 short-name hint ("PROGRA~1"): such paths must be resolved before they are trusted.
inline bool hasShortNameHint(const std::wstring& key) {
    for (size_t i = key.find(L'~'); i != std::wstring::npos; i = key.find(L'~', i + 1))
        if (i + 1 < key.size() && key[i + 1] >= L'0' && key[i + 1] <= L'9')
            return true;
    return false;
}

// Adds "\\?\" for long paths so Win32 calls work beyond MAX_PATH.
inline std::wstring extended(const std::wstring& display) {
    if (display.size() < 200)
        return display;
    if (display.compare(0, 2, L"\\\\") == 0)
        return L"\\\\?\\UNC\\" + display.substr(2);
    return L"\\\\?\\" + display;
}

// Expands 8.3 short names using the deepest existing ancestor (metadata-only).
inline std::wstring expandShortNames(const std::wstring& display) {
    std::wstring cur = display, tail;
    for (int guard = 0; guard < 64; ++guard) {
        const std::wstring ext = extended(cur);
        DWORD n                = GetLongPathNameW(ext.c_str(), nullptr, 0);
        if (n) {
            std::wstring buf(n, L'\0');
            DWORD m = GetLongPathNameW(ext.c_str(), buf.data(), n);
            buf.resize(m);
            if (buf.compare(0, 4, L"\\\\?\\") == 0)
                buf.erase(0, 4);
            return tail.empty() ? buf : buf + L"\\" + tail;
        }
        const size_t idx = cur.find_last_of(L'\\');
        if (idx == std::wstring::npos || idx <= 2)
            break;
        tail = tail.empty() ? cur.substr(idx + 1) : cur.substr(idx + 1) + L"\\" + tail;
        cur.resize(idx);
    }
    return display;
}

struct StrictPath {
    bool ok = false;
    std::wstring display;     // absolute, long names, case preserved
    std::wstring lexicalKey;  // key of the path exactly as given (after long-name expansion)
    std::wstring resolvedKey; // key after resolving symlinks/junctions in the PARENT chain
    std::wstring fsPath() const { return extended(display); }
};

// Full resolution for mutating operations. The LEAF is never followed (we move the link itself,
// never its target) but the parent chain is resolved so "C:\Users\me\link\x" cannot smuggle a
// write into C:\Windows. Callers must authorise BOTH keys. O(L + FS lookups).
inline StrictPath resolveStrict(const fs::path& in) {
    StrictPath r;
    std::error_code ec;
    fs::path abs = fs::absolute(in, ec);
    if (ec)
        return r;
    Norm n0 = normalizeLexical(abs.wstring());
    if (!n0.ok)
        return r;
    Norm n1 = normalizeLexical(expandShortNames(n0.display));
    if (!n1.ok)
        return r;
    r.display                 = n1.display;
    r.lexicalKey              = n1.key;
    const std::wstring parent = parentOf(n1.display);
    if (!parent.empty()) {
        fs::path rp = fs::weakly_canonical(fs::path(extended(parent)), ec);
        if (!ec) {
            Norm n2 = normalizeLexical((rp / leafOf(n1.display)).wstring());
            if (n2.ok)
                r.resolvedKey = n2.key;
        }
    }
    if (r.resolvedKey.empty())
        r.resolvedKey = r.lexicalKey;
    r.ok = true;
    return r;
}

inline std::wstring knownFolder(const KNOWNFOLDERID& id) {
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &p)) && p)
        r = p;
    CoTaskMemFree(p);
    return r;
}

inline std::wstring volumeRootOf(const std::wstring& display) {
    wchar_t buf[1024]      = {};
    const std::wstring ext = extended(display);
    if (!GetVolumePathNameW(ext.c_str(), buf, 1024))
        return {};
    std::wstring v = buf;
    if (v.compare(0, 4, L"\\\\?\\") == 0)
        v.erase(0, 4);
    return v;
}

} // namespace pathutil

// ============================================================================
//  Small binary I/O + DPAPI-protected stores
// ============================================================================
namespace store {

class BinWriter {
  public:
    std::vector<uint8_t> buf;
    void u8(uint8_t v) { buf.push_back(v); }
    void u32(uint32_t v) {
        uint8_t b[4];
        util::put32le(b, v);
        buf.insert(buf.end(), b, b + 4);
    }
    void u64(uint64_t v) {
        u32(static_cast<uint32_t>(v));
        u32(static_cast<uint32_t>(v >> 32));
    }
    void str(const std::string& s) {
        u32(static_cast<uint32_t>(s.size()));
        buf.insert(buf.end(), s.begin(), s.end());
    }
    void wstr(const std::wstring& w) { str(util::toUtf8(w)); }
};

class BinReader {
  public:
    explicit BinReader(const std::vector<uint8_t>& b) : b_(b) {}
    bool ok() const { return ok_; }
    uint8_t u8() { return need(1) ? b_[i_++] : 0; }
    uint32_t u32() {
        if (!need(4))
            return 0;
        uint32_t v = util::get32le(b_.data() + i_);
        i_ += 4;
        return v;
    }
    uint64_t u64() {
        const uint64_t lo = u32();
        const uint64_t hi = u32();
        return lo | (hi << 32);
    }
    std::string str(uint32_t maxLen = 1u << 20) {
        const uint32_t n = u32();
        if (!ok_ || n > maxLen || !need(n)) {
            ok_ = false;
            return {};
        }
        std::string s(reinterpret_cast<const char*>(b_.data() + i_), n);
        i_ += n;
        return s;
    }
    std::wstring wstr() { return util::fromUtf8(str()); }

  private:
    bool need(size_t n) {
        if (!ok_ || b_.size() - i_ < n) {
            ok_ = false;
            return false;
        }
        return true;
    }
    const std::vector<uint8_t>& b_;
    size_t i_ = 0;
    bool ok_  = true;
};

// Per-Windows-user encryption (DPAPI). Entropy is domain separation, not a secret.
inline const BYTE* entropyBytes() {
    static const BYTE e[] = "SWAN-Cygnus-X1-store-v1";
    return e;
}

inline bool dpapiProtect(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    DATA_BLOB inB{static_cast<DWORD>(in.size()), const_cast<BYTE*>(in.data())};
    DATA_BLOB ent{static_cast<DWORD>(sizeof("SWAN-Cygnus-X1-store-v1") - 1), const_cast<BYTE*>(entropyBytes())};
    DATA_BLOB outB{};
    if (!CryptProtectData(&inB, L"SWAN", &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outB))
        return false;
    out.assign(outB.pbData, outB.pbData + outB.cbData);
    LocalFree(outB.pbData);
    return true;
}

inline bool dpapiUnprotect(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    DATA_BLOB inB{static_cast<DWORD>(in.size()), const_cast<BYTE*>(in.data())};
    DATA_BLOB ent{static_cast<DWORD>(sizeof("SWAN-Cygnus-X1-store-v1") - 1), const_cast<BYTE*>(entropyBytes())};
    DATA_BLOB outB{};
    if (!CryptUnprotectData(&inB, nullptr, &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outB))
        return false;
    out.assign(outB.pbData, outB.pbData + outB.cbData);
    SecureZeroMemory(outB.pbData, outB.cbData);
    LocalFree(outB.pbData);
    return true;
}

inline bool saveProtected(const fs::path& file, const std::vector<uint8_t>& plain, bool keepBackup) {
    std::vector<uint8_t> enc;
    if (!dpapiProtect(plain, enc))
        return false;
    if (keepBackup) {
        fs::path bak = file;
        bak += L".bak";
        CopyFileW(file.c_str(), bak.c_str(), FALSE); // best effort
    }
    return util::atomicWriteFile(file, enc);
}

enum class LoadState { Ok, Missing, Corrupt };

inline LoadState loadProtected(const fs::path& file, std::vector<uint8_t>& plain) {
    std::vector<uint8_t> enc;
    if (!util::readWholeFile(file, enc, 256ull << 20)) {
        return GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES ? LoadState::Missing
                                                                           : LoadState::Corrupt;
    }
    return dpapiUnprotect(enc, plain) ? LoadState::Ok : LoadState::Corrupt;
}

struct ManifestEntry {
    std::string id;
    std::wstring originalPath;
    std::wstring storedPath;
    bool isDirectory    = false;
    bool encrypted      = false;
    int64_t movedAtUnix = 0;
};

// Vault / quarantine index. Original names are DPAPI-encrypted at rest.
// All operations O(1) amortised except find/erase/snapshot which are O(n) (n = items; small).
class ManifestStore {
  public:
    void open(fs::path file, uint32_t magic) {
        std::lock_guard<std::mutex> lk(mu_);
        file_  = std::move(file);
        magic_ = magic;
        entries_.clear();
        std::vector<uint8_t> plain;
        const LoadState st = loadProtected(file_, plain);
        corrupt_           = (st == LoadState::Corrupt);
        if (st == LoadState::Ok)
            corrupt_ = !parse(plain);
        if (corrupt_) {
            fs::path bad = file_;
            bad += L".corrupt";
            std::error_code ec;
            fs::rename(file_, bad, ec); // keep evidence; never silently overwrite
            entries_.clear();
        }
    }
    bool wasCorrupt() const { return corrupt_; }

    size_t size() const {
        std::lock_guard<std::mutex> lk(mu_);
        return entries_.size();
    }
    std::vector<ManifestEntry> snapshot() const {
        std::lock_guard<std::mutex> lk(mu_);
        return entries_;
    }
    bool find(const std::string& id, ManifestEntry& out) const {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& e : entries_)
            if (e.id == id) {
                out = e;
                return true;
            }
        return false;
    }
    void put(const ManifestEntry& e) {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& x : entries_)
            if (x.id == e.id) {
                x = e;
                return;
            }
        entries_.push_back(e);
    }
    bool erase(const std::string& id) {
        std::lock_guard<std::mutex> lk(mu_);
        const auto it =
            std::remove_if(entries_.begin(), entries_.end(), [&](const ManifestEntry& e) { return e.id == id; });
        const bool any = it != entries_.end();
        entries_.erase(it, entries_.end());
        return any;
    }
    bool save() {
        std::lock_guard<std::mutex> lk(mu_);
        BinWriter w;
        w.u32(magic_);
        w.u32(1);
        w.u32(static_cast<uint32_t>(entries_.size()));
        for (const auto& e : entries_) {
            w.str(e.id);
            w.wstr(e.originalPath);
            w.wstr(e.storedPath);
            w.u8(static_cast<uint8_t>((e.isDirectory ? 1 : 0) | (e.encrypted ? 2 : 0)));
            w.u64(static_cast<uint64_t>(e.movedAtUnix));
        }
        return saveProtected(file_, w.buf, true);
    }

  private:
    bool parse(const std::vector<uint8_t>& plain) {
        BinReader r(plain);
        if (r.u32() != magic_ || r.u32() != 1)
            return false;
        const uint32_t n = r.u32();
        if (!r.ok() || n > 10'000'000)
            return false;
        for (uint32_t i = 0; i < n; ++i) {
            ManifestEntry e;
            e.id                = r.str(128);
            e.originalPath      = r.wstr();
            e.storedPath        = r.wstr();
            const uint8_t flags = r.u8();
            e.isDirectory       = (flags & 1) != 0;
            e.encrypted         = (flags & 2) != 0;
            e.movedAtUnix       = static_cast<int64_t>(r.u64());
            if (!r.ok())
                return false;
            entries_.push_back(std::move(e));
        }
        return true;
    }
    mutable std::mutex mu_;
    fs::path file_;
    uint32_t magic_ = 0;
    std::vector<ManifestEntry> entries_;
    bool corrupt_ = false;
};

} // namespace store

// ============================================================================
//  OS Shield  (immutable: no API exists to remove an entry)
// ============================================================================
class OsShield {
  public:
    OsShield() { build(); }

    // Anything inside these trees is untouchable (except ExistenceProbe). O(R*L), R ~ 25.
    bool isProtected(const std::wstring& key) const {
        for (const auto& r : subtree_)
            if (pathutil::isUnderOrEqual(key, r))
                return true;
        return isProtectedLeaf(key);
    }
    // Folders that may be browsed but never moved/deleted themselves (drive roots, Users, Documents ...).
    bool isExactProtected(const std::wstring& key) const { return exact_.count(key) != 0; }
    // True when `key` is an ancestor of (or equal to) a protected path: moving it would drag the OS along.
    bool containsProtected(const std::wstring& key) const {
        for (const auto& r : subtree_)
            if (pathutil::isUnderOrEqual(r, key))
                return true;
        for (const auto& r : exact_)
            if (pathutil::isUnderOrEqual(r, key))
                return true;
        return false;
    }
    const std::vector<std::wstring>& subtreeRoots() const { return subtree_; }

  private:
    bool isProtectedLeaf(const std::wstring& key) const {
        const std::wstring leaf = pathutil::leafOf(key);
        if (leaf.compare(0, 10, L"ntuser.dat") == 0 || leaf.compare(0, 12, L"usrclass.dat") == 0)
            return true;
        const std::wstring parent = pathutil::parentOf(key);
        if (!parent.empty() && driveRoots_.count(parent)) {
            if (rootFiles_.count(leaf))
                return true;
            if (!leaf.empty() && leaf[0] == L'$' && leaf != L"$recycle.bin")
                return true; // NTFS metafiles
        }
        return false;
    }

    void addSub(const std::wstring& p) {
        if (p.empty())
            return;
        auto n = pathutil::normalizeLexical(p);
        if (n.ok && std::find(subtree_.begin(), subtree_.end(), n.key) == subtree_.end())
            subtree_.push_back(n.key);
    }
    void addExact(const std::wstring& p) {
        if (p.empty())
            return;
        auto n = pathutil::normalizeLexical(p);
        if (n.ok)
            exact_.insert(n.key);
    }

    void build() {
        // Hard-coded floor, in case the shell APIs fail.
        for (const wchar_t* p : {L"C:\\Windows", L"C:\\Windows\\System32", L"C:\\Windows\\SysWOW64",
                                 L"C:\\Program Files", L"C:\\Program Files (x86)", L"C:\\Recovery",
                                 L"C:\\System Volume Information", L"C:\\Boot", L"C:\\EFI"})
            addSub(p);

        wchar_t win[MAX_PATH] = {};
        GetWindowsDirectoryW(win, MAX_PATH);
        const std::wstring winDir = win;
        addSub(winDir);
        std::wstring sysDrive = winDir.size() >= 3 ? winDir.substr(0, 3) : L"C:\\";
        for (const wchar_t* d : {L"Recovery", L"System Volume Information", L"Boot", L"EFI", L"$WinREAgent"})
            addSub(sysDrive + d);

        using pathutil::knownFolder;
        addSub(knownFolder(FOLDERID_Windows));
        addSub(knownFolder(FOLDERID_System));
        addSub(knownFolder(FOLDERID_SystemX86));
        addSub(knownFolder(FOLDERID_ProgramFiles));
        addSub(knownFolder(FOLDERID_ProgramFilesX86));
        addSub(knownFolder(FOLDERID_ProgramFilesX64));
        addSub(knownFolder(FOLDERID_ProgramFilesCommon));
        addSub(knownFolder(FOLDERID_ProgramFilesCommonX86));
        const std::wstring programData = knownFolder(FOLDERID_ProgramData);
        if (!programData.empty())
            addSub(programData + L"\\Microsoft");

        const std::wstring local = knownFolder(FOLDERID_LocalAppData);
        const std::wstring roam  = knownFolder(FOLDERID_RoamingAppData);
        if (!local.empty())
            addSub(local + L"\\Microsoft\\Windows");
        if (!roam.empty()) {
            addSub(roam + L"\\Microsoft\\Windows");
            addSub(roam + L"\\Microsoft\\Protect"); // DPAPI master keys
            addSub(roam + L"\\Microsoft\\Crypto");
            addSub(roam + L"\\Microsoft\\SystemCertificates");
        }

        for (wchar_t c = L'a'; c <= L'z'; ++c) {
            const std::wstring root = std::wstring(1, c) + L":\\";
            driveRoots_.insert(root);
            exact_.insert(root);
        }
        for (const KNOWNFOLDERID* id :
             {&FOLDERID_UserProfiles, &FOLDERID_Profile, &FOLDERID_Desktop, &FOLDERID_Documents,
              &FOLDERID_Downloads, &FOLDERID_Pictures, &FOLDERID_Music, &FOLDERID_Videos, &FOLDERID_LocalAppData,
              &FOLDERID_RoamingAppData, &FOLDERID_ProgramData, &FOLDERID_Public})
            addExact(knownFolder(*id));
        const std::wstring prof = knownFolder(FOLDERID_Profile);
        if (!prof.empty())
            addExact(prof + L"\\AppData");

        for (const wchar_t* f : {L"bootmgr", L"bootnxt", L"bootsect.bak", L"pagefile.sys", L"hiberfil.sys",
                                 L"swapfile.sys", L"config.sys", L"io.sys", L"msdos.sys"})
            rootFiles_.insert(f);
    }

    std::vector<std::wstring> subtree_;
    std::unordered_set<std::wstring> exact_;
    std::unordered_set<std::wstring> driveRoots_;
    std::unordered_set<std::wstring> rootFiles_;
};

// ============================================================================
//  Audit log: operation + salted fingerprint + result. NEVER a file name.
// ============================================================================
class AuditLog {
  public:
    void init(const fs::path& dir) {
        std::lock_guard<std::mutex> lk(mu_);
        file_ = dir / L"security_audit.log";
        std::vector<uint8_t> plain;
        const fs::path saltFile = dir / L"audit_salt.dat";
        if (store::loadProtected(saltFile, plain) != store::LoadState::Ok || plain.size() != 16) {
            plain.assign(16, 0);
            util::secureRandom(plain.data(), 16);
            store::saveProtected(saltFile, plain, false);
        }
        std::copy(plain.begin(), plain.end(), salt_.begin());
    }
    // 12 hex chars of SHA-256(salt || key). Lets support correlate events without learning names.
    std::string fingerprint(const std::wstring& key) const {
        std::string in(reinterpret_cast<const char*>(salt_.data()), salt_.size());
        in += util::toUtf8(key);
        uint8_t h[32];
        if (!util::sha256(in.data(), in.size(), h))
            return "000000000000";
        return util::toHex(h, 6);
    }
    void record(const char* op, const std::string& fp, const char* result) {
        std::lock_guard<std::mutex> lk(mu_);
        if (file_.empty())
            return;
        std::error_code ec;
        if (fs::exists(file_, ec) && fs::file_size(file_, ec) > (1u << 20)) {
            fs::path old = file_;
            old += L".1";
            fs::rename(file_, old, ec);
        }
        SYSTEMTIME st;
        GetSystemTime(&st);
        char ts[40];
        std::snprintf(ts, sizeof ts, "%04u-%02u-%02uT%02u:%02u:%02uZ", st.wYear, st.wMonth, st.wDay, st.wHour,
                      st.wMinute, st.wSecond);
        std::ofstream out(file_, std::ios::app);
        out << ts << " | " << op << " | " << fp << " | " << result << "\n";
    }

  private:
    std::mutex mu_;
    fs::path file_;
    std::array<uint8_t, 16> salt_{};
};

// ============================================================================
//  Raw file-system helpers (attribute-aware, never follow reparse points)
// ============================================================================
namespace fsx {

struct DirItem {
    std::wstring name;
    DWORD attrs   = 0;
    uint64_t size = 0;
    bool isDir() const { return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0; }
    bool isReparse() const { return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0; }
};

// O(children)
inline bool listDir(const std::wstring& dirDisplay, std::vector<DirItem>& out) {
    out.clear();
    std::wstring pattern = pathutil::extended(dirDisplay);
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
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..")
            continue;
        out.push_back(
            {name, fd.dwFileAttributes, (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow});
    } while (FindNextFileW(h, &fd));
    const DWORD e = GetLastError();
    FindClose(h);
    return e == ERROR_NO_MORE_FILES;
}

// Deletes a tree WITHOUT ever following junctions/symlinks (a link is removed, its target untouched). O(n).
inline bool removeTreeNoFollow(const std::wstring& path, int depth = 0) {
    if (depth > 200)
        return false;
    const std::wstring ext = pathutil::extended(path);
    const DWORD a          = GetFileAttributesW(ext.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) {
        const DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
    }
    if (a & FILE_ATTRIBUTE_READONLY)
        SetFileAttributesW(ext.c_str(), a & ~FILE_ATTRIBUTE_READONLY);
    if (!(a & FILE_ATTRIBUTE_DIRECTORY))
        return DeleteFileW(ext.c_str()) != 0;
    if (!(a & FILE_ATTRIBUTE_REPARSE_POINT)) {
        std::vector<DirItem> kids;
        listDir(path, kids);
        bool ok = true;
        for (const auto& k : kids)
            ok = removeTreeNoFollow(path + L"\\" + k.name, depth + 1) && ok;
        if (!ok)
            return false;
    }
    return RemoveDirectoryW(ext.c_str()) != 0;
}

// Same-volume move that can never replace an existing target and can never fall back to copy+delete
// (no MOVEFILE_COPY_ALLOWED). Returns 0 on success, else the Win32 error. O(1).
inline DWORD moveNoReplace(const std::wstring& src, const std::wstring& dst) {
    if (MoveFileExW(pathutil::extended(src).c_str(), pathutil::extended(dst).c_str(), 0))
        return 0;
    return GetLastError();
}

inline SecError mapWin32(DWORD e) {
    switch (e) {
    case ERROR_NOT_SAME_DEVICE:
        return SecError::CrossVolumeRefused;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
        return SecError::NotFound;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
        return SecError::DestinationExists;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return SecError::FileInUse;
    default:
        return SecError::IoError;
    }
}

inline SecError mapErrorCode(const std::error_code& ec) {
    if (ec == std::errc::cross_device_link)
        return SecError::CrossVolumeRefused;
    if (ec == std::errc::no_such_file_or_directory)
        return SecError::NotFound;
    if (ec == std::errc::file_exists)
        return SecError::DestinationExists;
    if (ec == std::errc::permission_denied || ec == std::errc::device_or_resource_busy)
        return SecError::FileInUse;
    if (ec.category() == std::system_category())
        return mapWin32(static_cast<DWORD>(ec.value()));
    return SecError::IoError;
}

inline std::string randomIdHex() {
    uint8_t b[16];
    if (!util::secureRandom(b, 16))
        std::memset(b, 0, sizeof b);
    return util::toHex(b, 16);
}

inline int64_t nowUnix() {
    return static_cast<int64_t>(std::time(nullptr));
}

} // namespace fsx

// ============================================================================
//  NTFS file identity  -  what makes a freeze survive renames and moves
//
//  A frozen item is remembered by BOTH its path and its NTFS File ID
//  (volume serial number + 64-bit file index, read with GetFileInformationByHandle).
//  The handle is opened with FILE_READ_ATTRIBUTES only: no data stream is ever
//  opened and no byte of the item is read. When the user renames or moves a frozen
//  folder in Explorer the File ID stays the same, so OpenFileById() +
//  GetFinalPathNameByHandle() tell SWAN where it lives now and the freeze follows it.
//  Volumes without stable IDs (FAT/exFAT) fall back to path-only protection.
// ============================================================================
namespace ntfs {

struct Identity {
    bool valid            = false; // false: not NTFS or not found -> path-only protection
    uint32_t volumeSerial = 0;
    uint64_t fileId       = 0;
    bool isDirectory      = false;
};

inline constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// Metadata-only handle (never reads data, never follows the leaf if it is a link). O(1).
inline Identity queryIdentity(const std::wstring& display) {
    Identity id;
    HANDLE h = CreateFileW(pathutil::extended(display).c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return id;
    BY_HANDLE_FILE_INFORMATION info{};
    wchar_t fsName[32] = {};
    if (GetFileInformationByHandle(h, &info)) {
        id.isDirectory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (GetVolumeInformationByHandleW(h, nullptr, 0, nullptr, nullptr, nullptr, fsName, 32) &&
            lstrcmpiW(fsName, L"NTFS") == 0) {
            id.valid        = true;
            id.volumeSerial = info.dwVolumeSerialNumber;
            id.fileId       = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
        }
    }
    CloseHandle(h);
    return id;
}

// Volume serial -> a directory on that volume (hint handle for OpenFileById).
struct VolumeMap {
    std::unordered_map<uint32_t, std::wstring> roots;
    void build() {
        roots.clear();
        const DWORD mask = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if (!(mask & (1u << i)))
                continue;
            const std::wstring root = std::wstring(1, static_cast<wchar_t>(L'A' + i)) + L":\\";
            const UINT t            = GetDriveTypeW(root.c_str());
            if (t != DRIVE_FIXED && t != DRIVE_REMOVABLE)
                continue; // never wake optical drives or hit network shares
            DWORD serial = 0;
            if (GetVolumeInformationW(root.c_str(), nullptr, 0, &serial, nullptr, nullptr, nullptr, 0))
                roots[serial] = root;
        }
    }
};

// Current path of a file ID (follows renames/moves). false if it no longer exists / volume offline. O(1).
inline bool pathFromIdentity(const VolumeMap& vm, uint32_t serial, uint64_t fileId, std::wstring& displayOut) {
    const auto it = vm.roots.find(serial);
    if (it == vm.roots.end())
        return false;
    HANDLE hint = CreateFileW(it->second.c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (hint == INVALID_HANDLE_VALUE)
        return false;
    FILE_ID_DESCRIPTOR d{};
    d.dwSize          = sizeof(d);
    d.Type            = FileIdType;
    d.FileId.QuadPart = static_cast<LONGLONG>(fileId);
    HANDLE h = OpenFileById(hint, &d, FILE_READ_ATTRIBUTES, kShareAll, nullptr, FILE_FLAG_BACKUP_SEMANTICS);
    CloseHandle(hint);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    std::wstring buf(512, L'\0');
    DWORD n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()),
                                        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n >= buf.size()) {
        buf.assign(n + 1, L'\0');
        n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()),
                                      FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    }
    CloseHandle(h);
    if (n == 0 || n >= buf.size())
        return false;
    buf.resize(n);
    displayOut = buf; // normalizeLexical() strips the "\\?\" prefix
    return true;
}

} // namespace ntfs

// ============================================================================
//  FreezeManager  -  Protected Zones ("In-Place Freeze")
//  Frozen items NEVER move: they stay exactly where they are on C:\, D:\, ...
//  This class only remembers them (path + NTFS file ID) and answers "is it frozen?".
//  Persisted DPAPI-encrypted (the list of sensitive names is itself sensitive).
// ============================================================================
struct FrozenView { // UI ONLY
    std::wstring path;
    bool isDirectory = false;
    bool idTracked   = false; // survives rename/move
    bool exists      = false;
};

class FreezeManager {
  public:
    struct Entry {
        std::wstring display;
        std::wstring key;
        ntfs::Identity id;
        int64_t addedAt = 0;
    };
    struct Relocation {
        std::wstring oldKey, newKey;
    };

    // Reads v2 (with file IDs) or the legacy v1 path-only format (IDs are captured on load).
    bool load(const fs::path& file) {
        std::unique_lock<std::shared_mutex> lk(mu_);
        file_ = file;
        entries_.clear();
        std::vector<uint8_t> plain;
        const auto st = store::loadProtected(file_, plain);
        if (st == store::LoadState::Missing)
            return true;
        bool ok = (st == store::LoadState::Ok);
        if (ok) {
            store::BinReader r(plain);
            const uint32_t magic = r.u32(), ver = r.u32();
            const uint32_t n = r.u32();
            ok               = magic == 0x4C42574Fu && (ver == 1 || ver == 2) && r.ok() && n < 1000000;
            for (uint32_t i = 0; ok && i < n; ++i) {
                Entry e;
                e.display = r.wstr();
                if (ver == 2) {
                    e.id.volumeSerial = r.u32();
                    e.id.fileId       = r.u64();
                    const uint8_t fl  = r.u8();
                    e.id.valid        = (fl & 1) != 0;
                    e.id.isDirectory  = (fl & 2) != 0;
                    e.addedAt         = static_cast<int64_t>(r.u64());
                }
                if (!r.ok()) {
                    ok = false;
                    break;
                }
                const auto nm = pathutil::normalizeLexical(e.display);
                if (!nm.ok)
                    continue;
                e.display = nm.display;
                e.key     = nm.key;
                if (ver == 1)
                    e.id = ntfs::queryIdentity(e.display);
                if (e.addedAt == 0)
                    e.addedAt = fsx::nowUnix();
                entries_.push_back(std::move(e));
            }
        }
        if (!ok) {
            entries_.clear();
            fs::path bad = file_;
            bad += L".corrupt";
            std::error_code ec;
            fs::rename(file_, bad, ec);
        }
        rebuildLocked();
        if (ok)
            saveLocked(); // upgrade v1 -> v2
        return ok;
    }

    bool add(const std::wstring& display, const std::wstring& key, const ntfs::Identity& id) {
        std::unique_lock<std::shared_mutex> lk(mu_);
        if (byKey_.count(key))
            return true;
        Entry e;
        e.display = display;
        e.key     = key;
        e.id      = id;
        e.addedAt = fsx::nowUnix();
        entries_.push_back(std::move(e));
        rebuildLocked();
        return saveLocked();
    }

    // Unfreeze (UI only). Removes the entry for `key` and any twin sharing its file ID.
    bool removeByKey(const std::wstring& key) {
        std::unique_lock<std::shared_mutex> lk(mu_);
        const auto it = byKey_.find(key);
        if (it == byKey_.end())
            return true;
        const ntfs::Identity id = entries_[it->second].id;
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                      [&](const Entry& e) {
                                          return e.key == key ||
                                                 (id.valid && e.id.valid && e.id.volumeSerial == id.volumeSerial &&
                                                  e.id.fileId == id.fileId);
                                      }),
                       entries_.end());
        rebuildLocked();
        return saveLocked();
    }

    // True if `key` itself or any ancestor is frozen. O(depth) hash lookups.
    bool coveredBy(const std::wstring& key) const {
        std::shared_lock<std::shared_mutex> lk(mu_);
        if (byKey_.empty())
            return false;
        for (std::wstring cur = key; !cur.empty(); cur = pathutil::parentOf(cur))
            if (byKey_.count(cur))
                return true;
        return false;
    }
    // True if a frozen path lives strictly inside `key` (modifying `key` would sweep it up).
    bool hasDescendant(const std::wstring& key) const {
        std::shared_lock<std::shared_mutex> lk(mu_);
        for (const auto& e : entries_)
            if (e.key != key && pathutil::isUnderOrEqual(e.key, key))
                return true;
        return false;
    }
    bool identityFrozen(const ntfs::Identity& id) const {
        if (!id.valid)
            return false;
        std::shared_lock<std::shared_mutex> lk(mu_);
        return ids_.count({id.volumeSerial, id.fileId}) != 0;
    }

    // Follows renames/moves: re-resolves every tracked file ID to its CURRENT path.
    // The slow I/O happens without holding the lock. Returns what moved. O(F) handle opens.
    std::vector<Relocation> refresh() {
        std::vector<Entry> snap;
        {
            std::shared_lock<std::shared_mutex> lk(mu_);
            snap = entries_;
        }
        std::vector<Relocation> moved;
        if (snap.empty())
            return moved;
        ntfs::VolumeMap vm;
        vm.build();
        struct Upd {
            std::wstring oldKey, display, key;
            ntfs::Identity id;
        };
        std::vector<Upd> ups;
        for (const auto& e : snap) {
            if (!e.id.valid)
                continue;
            std::wstring cur;
            if (!ntfs::pathFromIdentity(vm, e.id.volumeSerial, e.id.fileId, cur))
                continue;
            const auto n = pathutil::normalizeLexical(cur);
            if (n.ok && n.key != e.key)
                ups.push_back({e.key, n.display, n.key, e.id});
        }
        if (ups.empty())
            return moved;
        std::unique_lock<std::shared_mutex> lk(mu_);
        for (const auto& u : ups)
            for (auto& e : entries_)
                if (e.key == u.oldKey && e.id.valid && e.id.fileId == u.id.fileId &&
                    e.id.volumeSerial == u.id.volumeSerial) {
                    e.display = u.display;
                    e.key     = u.key;
                    moved.push_back({u.oldKey, u.key});
                    break;
                }
        // twins (lexical + resolved alias) may now collide: keep one per key
        std::unordered_set<std::wstring> seen;
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                      [&](const Entry& e) { return !seen.insert(e.key).second; }),
                       entries_.end());
        rebuildLocked();
        saveLocked();
        return moved;
    }

    std::vector<FrozenView> listForUi() const {
        std::vector<Entry> snap;
        {
            std::shared_lock<std::shared_mutex> lk(mu_);
            snap = entries_;
        }
        std::vector<FrozenView> out;
        for (const auto& e : snap) {
            FrozenView v;
            v.path        = e.display;
            v.idTracked   = e.id.valid;
            const DWORD a = GetFileAttributesW(pathutil::extended(e.display).c_str());
            v.exists      = a != INVALID_FILE_ATTRIBUTES;
            v.isDirectory = v.exists ? (a & FILE_ATTRIBUTE_DIRECTORY) != 0 : e.id.isDirectory;
            out.push_back(std::move(v));
        }
        std::sort(out.begin(), out.end(),
                  [](const FrozenView& a, const FrozenView& b) { return a.path < b.path; });
        return out;
    }
    size_t size() const {
        std::shared_lock<std::shared_mutex> lk(mu_);
        return entries_.size();
    }

  private:
    void rebuildLocked() {
        byKey_.clear();
        ids_.clear();
        for (size_t i = 0; i < entries_.size(); ++i) {
            byKey_[entries_[i].key] = i;
            if (entries_[i].id.valid)
                ids_.insert({entries_[i].id.volumeSerial, entries_[i].id.fileId});
        }
    }
    bool saveLocked() {
        store::BinWriter w;
        w.u32(0x4C42574Fu);
        w.u32(2);
        w.u32(static_cast<uint32_t>(entries_.size()));
        for (const auto& e : entries_) {
            w.wstr(e.display);
            w.u32(e.id.volumeSerial);
            w.u64(e.id.fileId);
            w.u8(static_cast<uint8_t>((e.id.valid ? 1 : 0) | (e.id.isDirectory ? 2 : 0)));
            w.u64(static_cast<uint64_t>(e.addedAt));
        }
        return store::saveProtected(file_, w.buf, true);
    }

    mutable std::shared_mutex mu_;
    fs::path file_;
    std::vector<Entry> entries_;
    std::unordered_map<std::wstring, size_t> byKey_;
    std::set<std::pair<uint32_t, uint64_t>> ids_;
};

// ============================================================================
//  SwanSecurity  -  the facade every other module talks to
// ============================================================================
struct QuarantineItemView { // UI ONLY
    std::string id;
    std::wstring originalPath;
    bool isDirectory    = false;
    int64_t movedAtUnix = 0;
};

class SwanSecurity {
  public:
    struct Options {
        fs::path quarantineRootOverride; // tests / portable mode
    };

    static SwanSecurity& instance() {
        static SwanSecurity s;
        return s;
    }
    SwanSecurity(const SwanSecurity&)            = delete;
    SwanSecurity& operator=(const SwanSecurity&) = delete;

    // ------------------------------------------------------------------------
    //  Lifecycle
    // ------------------------------------------------------------------------
    SecError initialize(const Options& opt = {}) {
        std::lock_guard<std::mutex> lk(initMu_);
        if (initialized_)
            return SecError::None;
        opt_          = opt;
        dataDir_      = util::dataDir();
        const auto dd = pathutil::normalizeLexical(dataDir_.wstring());
        if (!dd.ok)
            return SecError::InitFailed;
        addInternalRoot(dd.key);
        profileDisplay_ = pathutil::knownFolder(FOLDERID_Profile);

        audit_.init(dataDir_);
        freeze_.load(dataDir_ / L"blacklist.dat");
        quarantine_.open(dataDir_ / L"quarantine_manifest.dat", 0x4E525153u);
        for (const auto& e : quarantine_.snapshot())
            registerQuarantineRoot(e.storedPath);
        reconcileQuarantine();
        initialized_ = true;
        refreshFrozenPaths(true);
        return SecError::None;
    }

    // Background thread that keeps frozen paths current while the user renames/moves things in Explorer.
    void startFreezeWatcher(unsigned intervalMs = 2000) {
        std::lock_guard<std::mutex> lk(watchMu_);
        if (watcher_.joinable())
            return;
        stopWatch_ = false;
        watcher_   = std::thread([this, intervalMs] {
            std::unique_lock<std::mutex> lk(watchMu_);
            while (!stopWatch_) {
                watchCv_.wait_for(lk, std::chrono::milliseconds(intervalMs), [this] { return stopWatch_; });
                if (stopWatch_)
                    break;
                lk.unlock();
                refreshFrozenPaths(true);
                lk.lock();
            }
        });
    }
    void shutdown() {
        {
            std::lock_guard<std::mutex> lk(watchMu_);
            stopWatch_ = true;
        }
        watchCv_.notify_all();
        if (watcher_.joinable())
            watcher_.join();
    }
    ~SwanSecurity() { shutdown(); }

    // ------------------------------------------------------------------------
    //  Access gate  (call before ANY scan / index / AI / open / clean step)
    // ------------------------------------------------------------------------
    // Fast path (default): purely lexical, O(L + depth) hash lookups, no syscalls - safe for enumerating
    // millions of files. Paths with 8.3 short names are auto-escalated to strict.
    // strict=true (use it for anything user-typed and for every mutating/opening action) additionally
    //   * resolves symlinks/junctions in the parent chain and
    //   * checks the item's own NTFS File ID against the frozen set, so an item renamed in Explorer a
    //     moment ago is still recognised.
    AccessDecision authorize(const fs::path& p, AccessIntent intent, bool strict = false) const {
        const auto n = pathutil::normalizeLexical(p.wstring());
        if (!n.ok)
            return AccessDecision::AccessDeniedInvalidPath;
        if (strict || pathutil::hasShortNameHint(n.key)) {
            if (strict)
                const_cast<SwanSecurity*>(this)->refreshFrozenPaths(false);
            const auto sp = pathutil::resolveStrict(p);
            if (!sp.ok)
                return AccessDecision::AccessDeniedInvalidPath;
            AccessDecision d = decideKey(sp.lexicalKey, intent, false);
            if (d == AccessDecision::Allowed && sp.resolvedKey != sp.lexicalKey)
                d = decideKey(sp.resolvedKey, intent, false);
            if (d == AccessDecision::Allowed && strict && freeze_.size() > 0 &&
                freeze_.identityFrozen(ntfs::queryIdentity(sp.display)))
                d = AccessDecision::AccessDeniedBlacklist;
            return d;
        }
        return decideKey(n.key, intent, false);
    }

    // The ONLY question an AI component may ask about a path. false => do not send its name or content.
    bool canDiscloseToAI(const fs::path& p) const {
        return authorize(p, AccessIntent::AnalyzeWithAI, true) == AccessDecision::Allowed;
    }

    // ------------------------------------------------------------------------
    //  Protected Zones (freeze in place)
    // ------------------------------------------------------------------------
    // The listener (SwanMemory) must purge anything indexed under the given key prefix, so a path frozen
    // AFTER it was indexed disappears from the Trie/HashTable/Graph and from swan_memory.bin.
    void setSensitiveListener(std::function<void(const std::wstring& keyPrefix)> cb) {
        std::lock_guard<std::mutex> lk(listenerMu_);
        sensitiveListener_ = std::move(cb);
    }

    // Freezes a file, folder or whole drive IN PLACE. Nothing is moved, renamed, opened or read.
    OpResult blacklistAdd(const fs::path& userPath) {
        const auto sp = pathutil::resolveStrict(userPath);
        if (!sp.ok)
            return OpResult::fail(SecError::InvalidPath);
        std::vector<std::pair<std::wstring, std::wstring>> keys{{sp.lexicalKey, sp.display}};
        if (sp.resolvedKey != sp.lexicalKey)
            keys.push_back({sp.resolvedKey, sp.display});

        const ntfs::Identity id = ntfs::queryIdentity(sp.display);
        // A frozen link would not protect its target: freeze the real object too.
        const DWORD attrs = GetFileAttributesW(sp.fsPath().c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
            std::error_code ec;
            const fs::path real = fs::canonical(fs::path(sp.fsPath()), ec);
            if (!ec) {
                const auto rn = pathutil::normalizeLexical(real.wstring());
                if (rn.ok) {
                    const ntfs::Identity rid = ntfs::queryIdentity(rn.display);
                    if (!freeze_.add(rn.display, rn.key, rid))
                        return OpResult::fail(SecError::ManifestError);
                    notifySensitive(rn.key);
                }
            }
        }
        for (const auto& k : keys) {
            if (!freeze_.add(k.second, k.first, id))
                return OpResult::fail(SecError::ManifestError);
            notifySensitive(k.first);
        }
        audit_.record("FREEZE_ADD", audit_.fingerprint(sp.lexicalKey),
                      id.valid ? "OK_ID_TRACKED" : "OK_PATH_ONLY");
        return OpResult::success({}, {"Frozen in place. SWAN will never enter, move, rename or read it.",
                                      "تم تجميده مكانه. سوان مش هيدخله ولا يحركه ولا يغيّر اسمه ولا يقرأه."});
    }

    // Unfreeze: UI-only operation. No agent/voice code path may call this.
    OpResult blacklistRemove(const fs::path& userPath) {
        const auto sp = pathutil::resolveStrict(userPath);
        if (!sp.ok)
            return OpResult::fail(SecError::InvalidPath);
        bool ok = freeze_.removeByKey(sp.lexicalKey);
        if (sp.resolvedKey != sp.lexicalKey)
            ok = freeze_.removeByKey(sp.resolvedKey) && ok;
        audit_.record("FREEZE_REMOVE", audit_.fingerprint(sp.lexicalKey), ok ? "OK" : "FAIL");
        return ok ? OpResult::success() : OpResult::fail(SecError::ManifestError);
    }

    bool isBlacklisted(const fs::path& p) const {
        const auto n = pathutil::normalizeLexical(p.wstring());
        return n.ok && freeze_.coveredBy(n.key);
    }
    std::vector<FrozenView> frozenListForUi() const { return freeze_.listForUi(); }
    size_t blacklistCount() const { return freeze_.size(); }

    // Re-resolves every frozen item's NTFS File ID to its current path. Cheap (a few handle opens);
    // throttled to once per 250 ms unless forced. Returns how many frozen items had moved/been renamed.
    size_t refreshFrozenPaths(bool force) {
        if (!initialized_ || freeze_.size() == 0)
            return 0;
        const ULONGLONG now = GetTickCount64();
        if (!force && now - lastRefreshMs_.load() < 250)
            return 0;
        std::unique_lock<std::mutex> lk(refreshMu_, std::try_to_lock);
        if (!lk.owns_lock())
            return 0;
        lastRefreshMs_   = now;
        const auto moved = freeze_.refresh();
        for (const auto& m : moved) {
            audit_.record("FREEZE_FOLLOW", audit_.fingerprint(m.newKey), "OK");
            notifySensitive(m.oldKey);
            notifySensitive(m.newKey);
        }
        return moved.size();
    }

    // ------------------------------------------------------------------------
    //  Reversible moves (organize + quarantine). Every one is reported to the sink (RollbackStack).
    // ------------------------------------------------------------------------
    void setTransactionSink(ITransactionSink* sink) {
        std::lock_guard<std::mutex> lk(listenerMu_);
        sink_ = sink;
    }

    // Moves `from` to `to` on the same volume (never replaces, never copies). Both ends are authorised.
    OpResult moveTracked(const fs::path& from, const fs::path& to) {
        if (!initialized_)
            return OpResult::fail(SecError::InitFailed);
        refreshFrozenPaths(false);
        const auto src = pathutil::resolveStrict(from);
        const auto dst = pathutil::resolveStrict(to);
        if (!src.ok || !dst.ok)
            return OpResult::fail(SecError::InvalidPath);
        for (const std::wstring* key : {&src.lexicalKey, &src.resolvedKey}) {
            const AccessDecision d = decideKey(*key, AccessIntent::Modify, false);
            if (d != AccessDecision::Allowed)
                return OpResult::fail(toSecError(d));
        }
        if (freeze_.identityFrozen(ntfs::queryIdentity(src.display)))
            return OpResult::fail(SecError::AccessDeniedBlacklist);
        for (const std::wstring* key : {&dst.lexicalKey, &dst.resolvedKey}) {
            const AccessDecision d = decideKey(*key, AccessIntent::Modify, false);
            if (d != AccessDecision::Allowed)
                return OpResult::fail(toSecError(d));
        }
        if (GetFileAttributesW(src.fsPath().c_str()) == INVALID_FILE_ATTRIBUTES)
            return OpResult::fail(SecError::NotFound);
        std::error_code ec;
        fs::create_directories(fs::path(pathutil::extended(pathutil::parentOf(dst.display))), ec);
        const DWORD err = fsx::moveNoReplace(src.display, dst.display);
        if (err)
            return OpResult::fail(fsx::mapWin32(err));
        audit_.record("ORGANIZE_MOVE", audit_.fingerprint(src.lexicalKey), "OK");
        notifySink({MoveTransaction::Kind::Organize, {}, src.display, dst.display, fsx::nowUnix()});
        return OpResult::success();
    }

    // Reverses a moveTracked(): puts `movedTo` back at `originalFrom`.
    OpResult undoMove(const std::wstring& originalFrom, const std::wstring& movedTo) {
        if (!initialized_)
            return OpResult::fail(SecError::InitFailed);
        const auto back = pathutil::resolveStrict(fs::path(originalFrom));
        const auto cur  = pathutil::resolveStrict(fs::path(movedTo));
        if (!back.ok || !cur.ok)
            return OpResult::fail(SecError::InvalidPath);
        for (const std::wstring* key : {&back.lexicalKey, &cur.lexicalKey}) {
            const AccessDecision d = decideKey(*key, AccessIntent::Modify, true);
            if (d != AccessDecision::Allowed)
                return OpResult::fail(toSecError(d));
        }
        std::error_code ec;
        fs::create_directories(fs::path(pathutil::extended(pathutil::parentOf(back.display))), ec);
        const DWORD err = fsx::moveNoReplace(cur.display, back.display);
        if (err)
            return OpResult::fail(fsx::mapWin32(err));
        audit_.record("ORGANIZE_UNDO", audit_.fingerprint(back.lexicalKey), "OK");
        return OpResult::success({}, {"Moved back.", "رجّعته مكانه."});
    }

    // ------------------------------------------------------------------------
    //  Quarantine-First deletion  (.Cygnus_X1_Vault) with Undo
    // ------------------------------------------------------------------------
    OpResult quarantine(const fs::path& p) {
        std::lock_guard<std::mutex> lk(quarMu_);
        OpResult r = quarantineLocked(p);
        if (r.ok && !quarantine_.save()) {
            rollbackQuarantineLocked(r.itemId);
            return OpResult::fail(SecError::ManifestError);
        }
        return r;
    }

    // One manifest write for the whole batch (cleanup runs can contain thousands of items).
    std::vector<OpResult> quarantineBatch(const std::vector<fs::path>& paths) {
        std::lock_guard<std::mutex> lk(quarMu_);
        refreshFrozenPaths(true);
        std::vector<OpResult> results;
        results.reserve(paths.size());
        for (const auto& p : paths)
            results.push_back(quarantineLocked(p));
        if (!quarantine_.save()) {
            for (auto& r : results)
                if (r.ok) {
                    rollbackQuarantineLocked(r.itemId);
                    r = OpResult::fail(SecError::ManifestError);
                }
        }
        return results;
    }

    OpResult undoQuarantine(const std::string& id) {
        std::lock_guard<std::mutex> lk(quarMu_);
        if (!initialized_)
            return OpResult::fail(SecError::InitFailed);
        store::ManifestEntry e;
        if (!quarantine_.find(id, e))
            return OpResult::fail(SecError::UnknownItem);
        const auto dsp = pathutil::resolveStrict(fs::path(e.originalPath));
        if (!dsp.ok)
            return OpResult::fail(SecError::InvalidPath);
        for (const std::wstring* key : {&dsp.lexicalKey, &dsp.resolvedKey})
            if (decideKey(*key, AccessIntent::Modify, true) != AccessDecision::Allowed)
                return OpResult::fail(SecError::ProtectedLocation);
        std::error_code ec;
        fs::create_directories(fs::path(pathutil::extended(pathutil::parentOf(dsp.display))), ec);
        const DWORD err = fsx::moveNoReplace(e.storedPath, dsp.display);
        if (err)
            return OpResult::fail(fsx::mapWin32(err));
        quarantine_.erase(id);
        const bool saved = quarantine_.save();
        audit_.record("QUARANTINE_UNDO", audit_.fingerprint(dsp.lexicalKey), saved ? "OK" : "OK_MANIFEST_STALE");
        notifySink({MoveTransaction::Kind::RestoreFromQuarantine, id, e.storedPath, dsp.display, fsx::nowUnix()});
        return OpResult::success(id, {"Restored from quarantine.", "تمت الاستعادة من الحجر."});
    }

    // Permanently deletes quarantined items older than `days` (0 = everything). Returns items purged.
    size_t purgeQuarantineOlderThan(uint32_t days) {
        std::lock_guard<std::mutex> lk(quarMu_);
        const int64_t cutoff = fsx::nowUnix() - static_cast<int64_t>(days) * 86400;
        size_t n             = 0;
        for (const auto& e : quarantine_.snapshot()) {
            if (e.movedAtUnix > cutoff)
                continue;
            if (fsx::removeTreeNoFollow(e.storedPath)) {
                quarantine_.erase(e.id);
                ++n;
            }
        }
        if (n) {
            quarantine_.save();
            audit_.record("QUARANTINE_PURGE", "-", "OK");
        }
        return n;
    }

    OpResult purgeQuarantineItem(const std::string& id) {
        std::lock_guard<std::mutex> lk(quarMu_);
        store::ManifestEntry e;
        if (!quarantine_.find(id, e))
            return OpResult::fail(SecError::UnknownItem);
        if (!fsx::removeTreeNoFollow(e.storedPath))
            return OpResult::fail(SecError::FileInUse);
        quarantine_.erase(id);
        quarantine_.save();
        return OpResult::success(id);
    }

    size_t quarantineItemCount() const { return quarantine_.size(); }
    std::vector<QuarantineItemView> quarantineListForUi() const { // UI ONLY
        std::vector<QuarantineItemView> out;
        for (const auto& e : quarantine_.snapshot())
            out.push_back({e.id, e.originalPath, e.isDirectory, e.movedAtUnix});
        return out;
    }

    const OsShield& osShield() const { return shield_; }

  private:
    SwanSecurity() = default;

    // ---- decision engine ----------------------------------------------------
    AccessDecision decideKey(const std::wstring& key, AccessIntent intent, bool ignoreFrozen) const {
        if (!ignoreFrozen && freeze_.coveredBy(key))
            return AccessDecision::AccessDeniedBlacklist;
        if (insideInternalRoot(key))
            return AccessDecision::AccessDeniedSwanInternal;
        if (shield_.isProtected(key))
            return intent == AccessIntent::ExistenceProbe ? AccessDecision::Allowed
                                                          : AccessDecision::AccessDeniedOsShield;
        if (intent == AccessIntent::Modify) {
            if (shield_.isExactProtected(key) || shield_.containsProtected(key))
                return AccessDecision::AccessDeniedOsShield;
            if (!ignoreFrozen && freeze_.hasDescendant(key))
                return AccessDecision::AccessDeniedBlacklist; // would sweep up a frozen item
            if (containsInternalRoot(key))
                return AccessDecision::AccessDeniedSwanInternal;
        }
        return AccessDecision::Allowed;
    }

    bool insideInternalRoot(const std::wstring& key) const {
        std::lock_guard<std::mutex> lk(rootsMu_);
        for (const auto& r : internalRoots_)
            if (pathutil::isUnderOrEqual(key, r))
                return true;
        return false;
    }
    bool containsInternalRoot(const std::wstring& key) const {
        std::lock_guard<std::mutex> lk(rootsMu_);
        for (const auto& r : internalRoots_)
            if (pathutil::isUnderOrEqual(r, key))
                return true;
        return false;
    }
    void addInternalRoot(const std::wstring& key) {
        std::lock_guard<std::mutex> lk(rootsMu_);
        internalRoots_.insert(key);
    }
    void registerQuarantineRoot(const std::wstring& storedPath) {
        const auto n = pathutil::normalizeLexical(pathutil::parentOf(storedPath));
        if (n.ok)
            addInternalRoot(n.key);
    }

    void notifySensitive(const std::wstring& key) {
        std::function<void(const std::wstring&)> cb;
        {
            std::lock_guard<std::mutex> lk(listenerMu_);
            cb = sensitiveListener_;
        }
        if (cb)
            cb(key);
    }

    // Drops manifest rows whose payload vanished, but only when the volume itself is mounted
    // (an unplugged external drive must not erase its quarantine index).
    void reconcileQuarantine() {
        bool changed = false;
        for (const auto& e : quarantine_.snapshot()) {
            const std::wstring vol = pathutil::volumeRootOf(e.storedPath);
            if (vol.empty() || GetFileAttributesW(vol.c_str()) == INVALID_FILE_ATTRIBUTES)
                continue;
            if (GetFileAttributesW(pathutil::extended(e.storedPath).c_str()) == INVALID_FILE_ATTRIBUTES) {
                const DWORD err = GetLastError();
                if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
                    changed = quarantine_.erase(e.id) || changed;
            }
        }
        if (changed)
            quarantine_.save();
    }

    // One quarantine folder per volume => a quarantine move is always a same-volume rename.
    fs::path quarantineRootFor(const std::wstring& pathDisplay, SecError& err) {
        err = SecError::None;
        fs::path root;
        if (!opt_.quarantineRootOverride.empty()) {
            root = opt_.quarantineRootOverride;
        } else {
            const std::wstring vol     = pathutil::volumeRootOf(pathDisplay);
            const std::wstring profVol = pathutil::volumeRootOf(profileDisplay_);
            if (vol.empty()) {
                err = SecError::QuarantineUnavailable;
                return {};
            }
            root = (!profVol.empty() && pathutil::lower(vol) == pathutil::lower(profVol))
                       ? dataDir_ / L".Cygnus_X1_Vault"
                       : fs::path(vol) / L".Cygnus_X1_Vault";
        }
        std::error_code ec;
        fs::create_directories(fs::path(pathutil::extended(root.wstring())), ec);
        if (ec) {
            err = SecError::QuarantineUnavailable;
            return {};
        }
        SetFileAttributesW(pathutil::extended(root.wstring()).c_str(),
                           FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED);
        registerQuarantineRoot((root / L"x").wstring());
        return root;
    }

    // ---- quarantine internals (caller holds quarMu_) --------------------------
    OpResult quarantineLocked(const fs::path& p) {
        if (!initialized_)
            return OpResult::fail(SecError::InitFailed);
        const auto sp = pathutil::resolveStrict(p);
        if (!sp.ok)
            return OpResult::fail(SecError::InvalidPath);
        for (const std::wstring* key : {&sp.lexicalKey, &sp.resolvedKey}) {
            const AccessDecision d = decideKey(*key, AccessIntent::Modify, false);
            if (d != AccessDecision::Allowed)
                return OpResult::fail(
                    toSecError(d, shield_.isExactProtected(*key) || shield_.containsProtected(*key)));
        }
        if (freeze_.identityFrozen(ntfs::queryIdentity(sp.display)))
            return OpResult::fail(SecError::AccessDeniedBlacklist);
        const DWORD attrs = GetFileAttributesW(sp.fsPath().c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
            return OpResult::fail(SecError::NotFound);

        SecError rootErr    = SecError::None;
        const fs::path root = quarantineRootFor(sp.display, rootErr);
        if (rootErr != SecError::None)
            return OpResult::fail(rootErr);

        const std::string id = fsx::randomIdHex();
        const fs::path dest  = root / util::fromUtf8(id);
        const DWORD err      = fsx::moveNoReplace(sp.display, dest.wstring());
        if (err) {
            audit_.record("QUARANTINE", audit_.fingerprint(sp.lexicalKey), "FAIL");
            return OpResult::fail(fsx::mapWin32(err));
        }
        store::ManifestEntry e;
        e.id           = id;
        e.originalPath = sp.display;
        e.storedPath   = dest.wstring();
        e.isDirectory  = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        e.movedAtUnix  = fsx::nowUnix();
        quarantine_.put(e);
        audit_.record("QUARANTINE", audit_.fingerprint(sp.lexicalKey), "OK");
        notifySink({MoveTransaction::Kind::Quarantine, id, e.originalPath, e.storedPath, e.movedAtUnix});
        return OpResult::success(id,
                                 {"Moved to quarantine. You can undo this.", "تم النقل إلى الحجر. تقدر تتراجع."});
    }

    void rollbackQuarantineLocked(const std::string& id) {
        store::ManifestEntry e;
        if (!quarantine_.find(id, e))
            return;
        fsx::moveNoReplace(e.storedPath, e.originalPath);
        quarantine_.erase(id);
    }

    void notifySink(const MoveTransaction& tx) {
        ITransactionSink* s;
        {
            std::lock_guard<std::mutex> lk(listenerMu_);
            s = sink_;
        }
        if (s)
            s->onTransaction(tx);
    }

    // ---- state ------------------------------------------------------------------
    std::mutex initMu_, quarMu_, listenerMu_, refreshMu_, watchMu_;
    mutable std::mutex rootsMu_;
    std::condition_variable watchCv_;
    std::thread watcher_;
    bool stopWatch_ = false;
    std::atomic<ULONGLONG> lastRefreshMs_{0};
    bool initialized_ = false;
    Options opt_;
    fs::path dataDir_;
    std::wstring profileDisplay_;
    OsShield shield_;
    FreezeManager freeze_;
    store::ManifestStore quarantine_;
    AuditLog audit_;
    std::unordered_set<std::wstring> internalRoots_;
    std::function<void(const std::wstring&)> sensitiveListener_;
    ITransactionSink* sink_ = nullptr;
};

inline SwanSecurity& Security() {
    return SwanSecurity::instance();
}

} // namespace swan::security
