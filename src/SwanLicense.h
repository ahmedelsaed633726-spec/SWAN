// ============================================================================
//  SwanLicense.h  -  Project SWAN (Cygnus Constellation)
//  Feature-Flag & License Key Manager: SWAN Free  vs  SWAN Pro
//
//  * Offline license keys signed with ECDSA P-256 (Windows CNG / bcrypt).
//    Only the PUBLIC key ships inside the app, so a cracker cannot mint keys
//    by extracting a secret from the binary (unlike HMAC-style schemes).
//  * Usage quotas (Free: 5 voice-minutes/day, 10 Classified-Vault items) with
//    clock-rollback resistance and tamper-evident, dual-stored counters.
//  * Bilingual (English / Arabic) user-facing strings for the Upgrade modal.
//
//  Target : Windows 10/11, MSVC 2019+ or MinGW-w64, C++17 / C++20.
//  Link   : bcrypt  advapi32  shell32  ole32  uuid
//  Source : must be compiled as UTF-8 (/utf-8 on MSVC; CMake does this).
//
//  Threading: every public member of LicenseManager is thread-safe.
//
//  Complexity notes: all operations here are O(1) in the number of features
//  and O(k) in key length (k = 135 chars) apart from file I/O.
// ============================================================================
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
//  Embedded verification key.
//  CMake generates "SwanLicensePubKey.h" (via the swan_keygen tool) into the
//  build tree. The key *issuer* tool itself is compiled with
//  SWAN_LICENSE_ISSUER_BUILD and therefore has no embedded key.
// ---------------------------------------------------------------------------
#if !defined(SWAN_LICENSE_ISSUER_BUILD)
#if defined(__has_include)
#if __has_include("SwanLicensePubKey.h")
#include "SwanLicensePubKey.h"
#else
#error                                                                                                            \
    "SwanLicensePubKey.h not found. Build through CMake (it generates the header with swan_keygen) or define SWAN_LICENSE_ISSUER_BUILD."
#endif
#else
#include "SwanLicensePubKey.h"
#endif
#endif

namespace swan {

// ============================================================================
//  Shared small types
// ============================================================================
struct Bilingual {
    std::string en;
    std::string ar; // UTF-8 Arabic (shaping is done by SwanLocalization.h at draw time)
};

enum class Tier : uint8_t { Free = 0, Pro = 1 };

inline const char* tierName(Tier t) {
    return t == Tier::Pro ? "SWAN Pro" : "SWAN Free";
}

// ============================================================================
//  Low-level utilities shared by SwanLicense.h and SwanSecurity.h
// ============================================================================
namespace util {

// Overrides %LOCALAPPDATA%\SWAN (portable mode, unit tests). Call before first use.
inline std::filesystem::path& dataDirOverride() {
    static std::filesystem::path p;
    return p;
}

// O(1). Creates the directory when missing.
inline std::filesystem::path dataDir() {
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    std::filesystem::path p = dataDirOverride();
    if (p.empty()) {
        PWSTR raw = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &raw)) && raw) {
            p = std::filesystem::path(raw) / L"SWAN";
            CoTaskMemFree(raw);
        } else {
            wchar_t buf[MAX_PATH];
            DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
            p       = (n > 0 && n < MAX_PATH) ? std::filesystem::path(buf) / L"SWAN"
                                              : std::filesystem::temp_directory_path() / L"SWAN";
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return p;
}

inline std::string toUtf8(const std::wstring& w) {
    if (w.empty())
        return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

inline std::wstring fromUtf8(const std::string& s) {
    if (s.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// Cryptographically secure random bytes (CNG system RNG). O(n).
inline bool secureRandom(void* buf, size_t n) {
    return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, static_cast<PUCHAR>(buf), static_cast<ULONG>(n),
                                          BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

inline std::string toHex(const uint8_t* d, size_t n) {
    static const char* k = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        s.push_back(k[d[i] >> 4]);
        s.push_back(k[d[i] & 15]);
    }
    return s;
}

// Cached CNG providers (opened once, process lifetime; BCryptHash is thread-safe on them).
struct HashProviders {
    BCRYPT_ALG_HANDLE sha256     = nullptr;
    BCRYPT_ALG_HANDLE hmacSha256 = nullptr;
    HashProviders() {
        BCryptOpenAlgorithmProvider(&sha256, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
        BCryptOpenAlgorithmProvider(&hmacSha256, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    }
};
inline const HashProviders& hashProviders() {
    static const HashProviders p;
    return p;
}

// SHA-256 one-shot. O(n).
inline bool sha256(const void* data, size_t len, uint8_t out[32]) {
    const auto& hp = hashProviders();
    if (!hp.sha256)
        return false;
    return BCRYPT_SUCCESS(BCryptHash(hp.sha256, nullptr, 0, static_cast<PUCHAR>(const_cast<void*>(data)),
                                     static_cast<ULONG>(len), out, 32));
}

// HMAC-SHA-256 one-shot. O(n).
inline bool hmacSha256(const uint8_t* key, size_t keyLen, const void* data, size_t len, uint8_t out[32]) {
    const auto& hp = hashProviders();
    if (!hp.hmacSha256)
        return false;
    return BCRYPT_SUCCESS(BCryptHash(hp.hmacSha256, const_cast<PUCHAR>(key), static_cast<ULONG>(keyLen),
                                     static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(len), out,
                                     32));
}

inline bool constantTimeEqual(const uint8_t* a, const uint8_t* b, size_t n) {
    uint8_t acc = 0;
    for (size_t i = 0; i < n; ++i)
        acc = static_cast<uint8_t>(acc | (a[i] ^ b[i]));
    return acc == 0;
}

// Crash-safe replace: write temp, FlushFileBuffers, MoveFileEx(REPLACE|WRITE_THROUGH). O(n).
inline bool atomicWriteFile(const std::filesystem::path& dst, const std::vector<uint8_t>& data) {
    std::filesystem::path tmp = dst;
    tmp += L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    bool ok    = true;
    size_t off = 0;
    while (ok && off < data.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - off, size_t(1) << 24));
        DWORD w     = 0;
        ok          = WriteFile(h, data.data() + off, chunk, &w, nullptr) && w == chunk;
        off += w;
    }
    if (ok)
        ok = FlushFileBuffers(h) != 0;
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

// Reads a small SWAN-owned state file (never user files). O(n).
inline bool readWholeFile(const std::filesystem::path& p, std::vector<uint8_t>& out,
                          uint64_t maxBytes = 64ull << 20) {
    out.clear();
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || static_cast<uint64_t>(sz.QuadPart) > maxBytes) {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<size_t>(sz.QuadPart));
    size_t off = 0;
    bool ok    = true;
    while (ok && off < out.size()) {
        DWORD want = static_cast<DWORD>(std::min<size_t>(out.size() - off, size_t(1) << 24));
        DWORD got  = 0;
        ok         = ReadFile(h, out.data() + off, want, &got, nullptr) && got == want;
        off += got;
    }
    CloseHandle(h);
    if (!ok)
        out.clear();
    return ok;
}

inline uint32_t todayUtcDay() {
    return static_cast<uint32_t>(std::time(nullptr) / 86400);
}

inline void put32le(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}
inline uint32_t get32le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

} // namespace util

// ============================================================================
//  Features, tiers and limits
// ============================================================================
inline constexpr size_t kFreeVaultItemLimit = 10;
inline constexpr uint32_t kFreeVoiceSecondsPerDay =
    60 * 60; // Free: 60 min/day (a call never cuts off after minutes); Pro: unlimited

enum class Feature : uint8_t {
    // ---- SWAN Free ----
    BasicCacheCleanup = 0,
    ManualDownloadsOrganize,
    ManualScan,
    ClassifiedVaultLimited, // up to kFreeVaultItemLimit items
    VoiceChatMetered,       // up to kFreeVoiceSecondsPerDay per day
    // ---- SWAN Pro ----
    UnlimitedVoiceCalls,
    AutopilotGuard,
    UnlimitedClassifiedVault,
    VaultAesEncryption,
    CryoFreeze,
    DeepCacheHunter,
    Count_
};

struct FeatureInfo {
    Feature id;
    Tier minTier;
    Bilingual name;
    Bilingual blurb;
};

// O(1) table lookup.
inline const FeatureInfo& featureInfo(Feature f) {
    static const std::array<FeatureInfo, static_cast<size_t>(Feature::Count_)> table = {{
        {Feature::BasicCacheCleanup,
         Tier::Free,
         {"Basic Cache Cleanup", "تنظيف الكاش الأساسي"},
         {"Clears your user-level caches safely.", "يمسح ملفات الكاش الخاصة بحسابك بأمان."}},
        {Feature::ManualDownloadsOrganize,
         Tier::Free,
         {"Manual Downloads Organizer", "ترتيب التنزيلات يدويًا"},
         {"Sort your Downloads folder with one tap.", "رتّب مجلد التنزيلات بضغطة واحدة."}},
        {Feature::ManualScan,
         Tier::Free,
         {"Manual Scan", "فحص يدوي"},
         {"Scan your PC whenever you choose.", "افحص جهازك وقتما تشاء."}},
        {Feature::ClassifiedVaultLimited,
         Tier::Free,
         {"Classified Vault (10 items)", "الخزنة السرية (حتى 10 عناصر)"},
         {"Blind-move up to 10 private items out of SWAN's sight.", "انقل حتى 10 عناصر خاصة دون أن يراها سوان."}},
        {Feature::VoiceChatMetered,
         Tier::Free,
         {"Voice Chat (60 min/day)", "المحادثة الصوتية (60 دقيقة يوميًا)"},
         {"Talk to SWAN for five minutes every day.", "تكلّم مع سوان خمس دقائق كل يوم."}},
        {Feature::UnlimitedVoiceCalls,
         Tier::Pro,
         {"Unlimited Real-Time Voice Calls", "مكالمات صوتية فورية بلا حدود"},
         {"Natural Egyptian / Modern Standard Arabic and English neural voices, no daily cap.",
          "أصوات عصبية طبيعية بالعربية المصرية والفصحى والإنجليزية دون حد يومي."}},
        {Feature::AutopilotGuard,
         Tier::Pro,
         {"24/7 Autopilot Guard", "الحارس الآلي على مدار الساعة"},
         {"Cleans temp caches, sorts AI downloads and warns about uninstalled-app leftovers in the background.",
          "ينظّف الملفات المؤقتة ويرتّب تنزيلات الذكاء الاصطناعي وينبّهك لمخلفات البرامج المحذوفة في الخلفية."}},
        {Feature::UnlimitedClassifiedVault,
         Tier::Pro,
         {"Unlimited Classified Vault", "خزنة سرية بلا حدود"},
         {"Store as many private items as you like.", "خزّن أي عدد من العناصر الخاصة."}},
        {Feature::VaultAesEncryption,
         Tier::Pro,
         {"AES-256 Vault Encryption", "تشفير الخزنة AES-256"},
         {"Password-protected encryption on top of Blind-Move isolation.",
          "تشفير بكلمة مرور فوق عزل النقل الأعمى."}},
        {Feature::CryoFreeze,
         Tier::Pro,
         {"Project & Game Cryo-Freeze", "التجميد البارد للمشاريع والألعاب"},
         {"Compress inactive heavy folders and win back gigabytes.",
          "اضغط المجلدات الثقيلة غير المستخدمة واسترجع جيجابايتات من المساحة."}},
        {Feature::DeepCacheHunter,
         Tier::Pro,
         {"Deep Multi-Drive Cache & Dev-Junk Hunter", "صائد الكاش ومخلفات المطورين عبر كل الأقراص"},
         {"%TEMP%, Prefetch, browser caches, node_modules, bin/obj across every drive.",
          "%TEMP% وPrefetch وكاش المتصفحات وnode_modules وbin/obj على كل الأقراص."}},
    }};
    return table[static_cast<size_t>(f)];
}

struct ComparisonRow {
    Bilingual feature;
    Bilingual free;
    Bilingual pro;
};

// Rows for the "Upgrade to SWAN Pro / ترقية للبريميوم" modal. O(1).
inline const std::vector<ComparisonRow>& comparisonTable() {
    static const std::vector<ComparisonRow> rows = {
        {{"Cache cleanup", "تنظيف الكاش"},
         {"Basic (user caches)", "أساسي (كاش المستخدم)"},
         {"Deep, every drive: %TEMP%, Prefetch, browsers, node_modules, bin/obj",
          "عميق على كل الأقراص: %TEMP% وPrefetch والمتصفحات وnode_modules وbin/obj"}},
        {{"Downloads", "التنزيلات"},
         {"Manual organizing", "ترتيب يدوي"},
         {"Automatic AI-download sorting", "ترتيب تلقائي لتنزيلات الذكاء الاصطناعي"}},
        {{"Scanning", "الفحص"}, {"Manual scan", "فحص يدوي"}, {"24/7 Autopilot Guard", "حارس آلي 24/7"}},
        {{"Classified Vault", "الخزنة السرية"},
         {"Up to 10 items", "حتى 10 عناصر"},
         {"Unlimited + AES-256 encryption", "بلا حدود + تشفير AES-256"}},
        {{"Voice with SWAN", "الكلام مع سوان"},
         {"60 minutes / day", "60 دقيقة يوميًا"},
         {"Unlimited real-time duplex calls", "مكالمات فورية بلا حدود"}},
        {{"Cryo-Freeze", "التجميد البارد"},
         {"Not included", "غير متاح"},
         {"Compress idle projects & games", "ضغط المشاريع والألعاب الخاملة"}},
    };
    return rows;
}

struct GateResult {
    bool allowed      = false;
    Tier requiredTier = Tier::Free;
    Bilingual reason; // empty when allowed
};

// ============================================================================
//  License key format + verification (namespace swan::license)
//
//  Key text  : "SWAN-" + 135 Crockford-Base32 chars in groups of 6, e.g.
//              SWAN-8H2K3Q-...-XXX
//  Raw bytes : 20-byte payload || 64-byte ECDSA-P256(SHA-256(payload)) (r||s)
//  Payload   : [0]=version(1) [1]='S' [2]=tier [3]=flags
//              [4..7]=issuedDay  [8..11]=expiryDay(0=perpetual)  [12..19]=licenseId
//              (days since 1970-01-01 UTC, little-endian)
// ============================================================================
enum class LicenseStatus : uint8_t {
    Valid = 0,
    Missing,
    Malformed,
    BadSignature,
    WrongProduct,
    Expired,
    NotYetValid
};

inline Bilingual statusMessage(LicenseStatus s) {
    switch (s) {
    case LicenseStatus::Valid:
        return {"SWAN Pro is active. Thank you for your support!", "تم تفعيل SWAN Pro. شكرًا لدعمك!"};
    case LicenseStatus::Missing:
        return {"No license key entered.", "لم يتم إدخال مفتاح ترخيص."};
    case LicenseStatus::Malformed:
        return {"That key doesn't look right. Check for typos and try again.",
                "المفتاح غير صحيح. راجع الأحرف وحاول مرة أخرى."};
    case LicenseStatus::BadSignature:
        return {"This key is not genuine.", "هذا المفتاح غير أصلي."};
    case LicenseStatus::WrongProduct:
        return {"This key belongs to a different product or version.", "هذا المفتاح لمنتج أو إصدار آخر."};
    case LicenseStatus::Expired:
        return {"This license has expired. Renew to keep Pro features.",
                "انتهت صلاحية هذا الترخيص. جدّده للاحتفاظ بمزايا Pro."};
    case LicenseStatus::NotYetValid:
        return {"This key is not valid yet. Check your PC's date and time.",
                "هذا المفتاح غير صالح بعد. تحقق من تاريخ ووقت جهازك."};
    }
    return {};
}

struct LicenseInfo {
    LicenseStatus status = LicenseStatus::Missing;
    Tier tier            = Tier::Free; // effective tier right now
    std::string licenseId;             // 16 hex chars (empty if none)
    uint32_t issuedDay = 0;
    uint32_t expiryDay = 0;     // 0 = perpetual
    int daysRemaining  = -1;    // -1 = perpetual / n.a.
    bool isGift        = false; // Pro GIFT code: bound to the PC it was redeemed on
    std::string maskedKey;      // "SWAN-8H2K3Q-••••"
    Bilingual message;
};

namespace license {

inline constexpr uint8_t kKeyVersion   = 1;
inline constexpr uint8_t kProductId    = 'S';
inline constexpr uint8_t kFlagGift     = 0x01; // payload.flags bit 0: Pro GIFT code (machine-bound on redemption)
inline constexpr size_t kPayloadSize   = 20;
inline constexpr size_t kSignatureSize = 64;
inline constexpr size_t kRawKeySize    = kPayloadSize + kSignatureSize; // 84
inline constexpr size_t kEncodedChars  = 135;                           // ceil(84*8/5)

struct Payload {
    uint8_t version    = kKeyVersion;
    uint8_t product    = kProductId;
    uint8_t tier       = 1;
    uint8_t flags      = 0;
    uint32_t issuedDay = 0;
    uint32_t expiryDay = 0;
    uint8_t id[8]      = {};
};

inline void encodePayload(const Payload& p, uint8_t out[kPayloadSize]) {
    out[0] = p.version;
    out[1] = p.product;
    out[2] = p.tier;
    out[3] = p.flags;
    util::put32le(out + 4, p.issuedDay);
    util::put32le(out + 8, p.expiryDay);
    std::memcpy(out + 12, p.id, 8);
}

inline Payload decodePayload(const uint8_t in[kPayloadSize]) {
    Payload p;
    p.version   = in[0];
    p.product   = in[1];
    p.tier      = in[2];
    p.flags     = in[3];
    p.issuedDay = util::get32le(in + 4);
    p.expiryDay = util::get32le(in + 8);
    std::memcpy(p.id, in + 12, 8);
    return p;
}

// ---- Crockford Base32 -------------------------------------------------------
inline constexpr char kB32[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

inline std::string b32encode(const uint8_t* d, size_t n) {
    std::string out;
    uint32_t buf = 0;
    int bits     = 0;
    for (size_t i = 0; i < n; ++i) {
        buf = (buf << 8) | d[i];
        bits += 8;
        while (bits >= 5) {
            out.push_back(kB32[(buf >> (bits - 5)) & 31u]);
            bits -= 5;
        }
    }
    if (bits > 0)
        out.push_back(kB32[(buf << (5 - bits)) & 31u]);
    return out;
}

inline int b32val(char c) {
    if (c == 'O')
        c = '0';
    if (c == 'I' || c == 'L')
        c = '1';
    const char* p = std::strchr(kB32, c);
    return (p && c != '\0') ? static_cast<int>(p - kB32) : -1;
}

inline bool b32decode(const std::string& s, uint8_t* out, size_t outLen) {
    uint32_t buf = 0;
    int bits     = 0;
    size_t o     = 0;
    for (char ch : s) {
        int v = b32val(ch);
        if (v < 0)
            return false;
        buf = (buf << 5) | static_cast<uint32_t>(v);
        bits += 5;
        if (bits >= 8) {
            if (o >= outLen)
                return false;
            out[o++] = static_cast<uint8_t>((buf >> (bits - 8)) & 0xFFu);
            bits -= 8;
        }
    }
    if (o != outLen)
        return false;
    return (buf & ((1u << bits) - 1u)) == 0; // canonical encoding only
}

inline std::string formatKey(const uint8_t raw[kRawKeySize]) {
    std::string enc = b32encode(raw, kRawKeySize);
    std::string out = "SWAN";
    for (size_t i = 0; i < enc.size(); i += 6) {
        out.push_back('-');
        out.append(enc, i, 6);
    }
    return out;
}

// Reduces whatever the user pasted/typed to the bare Base32 payload (upper-case ASCII letters + digits, no "SWAN"
// prefix). Tolerates what chats, e-mail clients, PDFs and Arabic keyboards do to a key: Unicode dashes
// (en/em/non-breaking hyphen, minus sign), zero-width and bidi marks, NBSP, curly quotes, trailing punctuation,
// Arabic-Indic digits, and text around the key
// ("Your key: SWAN-...."). Returns false only when no SWAN key can be located. The ECDSA signature still guards
// authenticity.
inline bool cleanKeyText(const std::string& key, std::string& payloadOut, size_t* rawLenOut = nullptr) {
    std::string s;
    s.reserve(key.size());
    const size_t n = key.size();
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(key[i]);
        if (c < 0x80) {
            if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z'))
                s.push_back(static_cast<char>(c));
            else if (c >= 'a' && c <= 'z')
                s.push_back(static_cast<char>(c - 32));
            continue; // '-', spaces, quotes, punctuation: ignored
        }
        // Arabic-Indic digits U+0660..0669 (D9 A0..A9) and Extended U+06F0..06F9 (DB B0..B9)
        if (c == 0xD9 && i + 1 < n && static_cast<unsigned char>(key[i + 1]) >= 0xA0 &&
            static_cast<unsigned char>(key[i + 1]) <= 0xA9) {
            s.push_back(static_cast<char>('0' + (static_cast<unsigned char>(key[i + 1]) - 0xA0)));
            ++i;
            continue;
        }
        if (c == 0xDB && i + 1 < n && static_cast<unsigned char>(key[i + 1]) >= 0xB0 &&
            static_cast<unsigned char>(key[i + 1]) <= 0xB9) {
            s.push_back(static_cast<char>('0' + (static_cast<unsigned char>(key[i + 1]) - 0xB0)));
            ++i;
            continue;
        }
        // every other non-ASCII sequence (dashes, ZWSP, RLM/LRM, BOM, NBSP, curly quotes, Arabic letters) is
        // skipped whole
        size_t len = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
        i += len - 1;
    }
    if (rawLenOut)
        *rawLenOut = s.size();
    // locate "SWAN" such that exactly kEncodedChars characters follow (ignores leading words like "key" or "code")
    size_t at = std::string::npos;
    if (s.size() >= 4 + kEncodedChars) {
        for (size_t p = 0; p + 4 + kEncodedChars <= s.size(); ++p)
            if (s.compare(p, 4, "SWAN") == 0 && s.size() - p - 4 >= kEncodedChars) {
                at = p;
                if (s.size() - p - 4 == kEncodedChars)
                    break;
            }
    }
    if (at == std::string::npos) {
        const size_t p = s.find("SWAN");
        if (p == std::string::npos)
            return false;
        payloadOut = s.substr(p + 4);
        return false; // prefix found but length is wrong: caller reports the count
    }
    payloadOut = s.substr(at + 4, kEncodedChars);
    return true;
}

inline bool parseKey(const std::string& key, uint8_t raw[kRawKeySize]) {
    std::string payload;
    if (!cleanKeyText(key, payload))
        return false;
    if (payload.size() != kEncodedChars)
        return false;
    return b32decode(payload, raw, kRawKeySize);
}

// Human-readable reason a key text was rejected as Malformed (bilingual, never reveals secrets).
inline Bilingual describeMalformed(const std::string& key) {
    std::string payload;
    size_t cleaned     = 0;
    const bool located = cleanKeyText(key, payload, &cleaned);
    if (!located && payload.empty() && key.find("SWAN") == std::string::npos &&
        key.find("swan") == std::string::npos && key.find("Swan") == std::string::npos)
        return {
            "That isn't a SWAN key - it must start with SWAN- (copy the whole code, e.g. SWAN-XXXXXX-XXXXXX-...).",
            "ده مش مفتاح SWAN - لازم يبدأ بـ SWAN- (انسخ الكود كله، مثلًا SWAN-XXXXXX-XXXXXX-...)."};
    if (payload.size() != kEncodedChars)
        return {"The key looks cut off: it has " + std::to_string(payload.size()) +
                    " characters after SWAN- but needs " + std::to_string(kEncodedChars) +
                    ". Copy the whole code.",
                "المفتاح ناقص أو متقطّع: فيه " + std::to_string(payload.size()) + " حرف بعد SWAN- والمطلوب " +
                    std::to_string(kEncodedChars) + ". انسخ الكود كله."};
    for (char ch : payload)
        if (b32val(ch) < 0)
            return {std::string("The key contains the character '") + ch +
                        "', which never appears in SWAN keys (no U). Check for a typo.",
                    std::string("المفتاح فيه الحرف '") + ch + "' وده مش بيظهر في مفاتيح SWAN. راجع الكتابة."};
    return {"That key doesn't look right. Check for typos and try again.",
            "المفتاح غير صحيح. راجع الأحرف وحاول مرة أخرى."};
}

// ---- ECDSA P-256 verify (public key = X||Y, 64 bytes) -----------------------
inline bool ecdsaVerify(const uint8_t pubXY[64], const uint8_t hash[32], const uint8_t sig[64]) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0)))
        return false;
    uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + 64];
    BCRYPT_ECCKEY_BLOB hdr{};
    hdr.dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
    hdr.cbKey   = 32;
    std::memcpy(blob, &hdr, sizeof(hdr));
    std::memcpy(blob + sizeof(hdr), pubXY, 64);
    BCRYPT_KEY_HANDLE hKey = nullptr;
    bool ok                = false;
    if (BCRYPT_SUCCESS(BCryptImportKeyPair(hAlg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &hKey, blob,
                                           static_cast<ULONG>(sizeof(blob)), 0))) {
        ok = BCRYPT_SUCCESS(
            BCryptVerifySignature(hKey, nullptr, const_cast<PUCHAR>(hash), 32, const_cast<PUCHAR>(sig), 64, 0));
        BCryptDestroyKey(hKey);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

inline std::string maskKey(const std::string& formatted) {
    // "SWAN-XXXXXX-..." -> "SWAN-XXXXXX-••••"
    size_t second    = formatted.find('-', formatted.find('-') + 1);
    std::string head = (second == std::string::npos) ? formatted.substr(0, 4) : formatted.substr(0, second);
    return head + "-\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2";
}

// Validates `key` against `pubXY` at day `today`. Fills `out` when the key decodes
// and is genuine (even if Expired, so the UI can show details). O(k).
inline LicenseStatus verifyKeyString(const std::string& key, const uint8_t* pubXY, uint32_t today,
                                     LicenseInfo* out, std::string* canonicalOut = nullptr) {
    uint8_t raw[kRawKeySize];
    if (key.empty())
        return LicenseStatus::Missing;
    if (!parseKey(key, raw))
        return LicenseStatus::Malformed;
    const Payload p = decodePayload(raw);
    if (p.version != kKeyVersion || p.product != kProductId || p.tier > 1)
        return LicenseStatus::WrongProduct;

    uint8_t h[32];
    if (!util::sha256(raw, kPayloadSize, h) || pubXY == nullptr || !ecdsaVerify(pubXY, h, raw + kPayloadSize)) {
        return LicenseStatus::BadSignature;
    }

    const std::string canon = formatKey(raw);
    if (canonicalOut)
        *canonicalOut = canon;
    LicenseStatus st = LicenseStatus::Valid;
    if (p.issuedDay > today + 2)
        st = LicenseStatus::NotYetValid; // 2 days of clock slack
    else if (p.expiryDay != 0 && today > p.expiryDay)
        st = LicenseStatus::Expired;

    if (out) {
        out->status        = st;
        out->tier          = (st == LicenseStatus::Valid && p.tier == 1) ? Tier::Pro : Tier::Free;
        out->licenseId     = util::toHex(p.id, 8);
        out->isGift        = (p.flags & kFlagGift) != 0;
        out->issuedDay     = p.issuedDay;
        out->expiryDay     = p.expiryDay;
        out->daysRemaining = (p.expiryDay == 0) ? -1 : static_cast<int>(p.expiryDay) - static_cast<int>(today);
        out->maskedKey     = maskKey(canon);
        out->message       = statusMessage(st);
    }
    return st;
}

inline const uint8_t* embeddedPublicKeyXY() {
#if defined(SWAN_LICENSE_ISSUER_BUILD)
    return nullptr;
#else
    return ::swan::license::generated::kPublicKeyXY;
#endif
}

// ---------------------------------------------------------------------------
//  Issuer side (swan_keygen + unit tests only; never shipped in the product)
// ---------------------------------------------------------------------------
#if defined(SWAN_LICENSE_ISSUER_BUILD)
struct KeyPair {
    std::vector<uint8_t> privateBlob; // BCRYPT_ECCPRIVATE_BLOB (header||X||Y||d)  -- KEEP SECRET
    uint8_t publicXY[64] = {};
};

inline bool generateKeyPair(KeyPair& kp) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0)))
        return false;
    bool ok = BCRYPT_SUCCESS(BCryptGenerateKeyPair(hAlg, &hKey, 256, 0)) &&
              BCRYPT_SUCCESS(BCryptFinalizeKeyPair(hKey, 0));
    if (ok) {
        ULONG cb = 0;
        ok       = BCRYPT_SUCCESS(BCryptExportKey(hKey, nullptr, BCRYPT_ECCPRIVATE_BLOB, nullptr, 0, &cb, 0));
        if (ok) {
            kp.privateBlob.assign(cb, 0);
            ok = BCRYPT_SUCCESS(
                     BCryptExportKey(hKey, nullptr, BCRYPT_ECCPRIVATE_BLOB, kp.privateBlob.data(), cb, &cb, 0)) &&
                 cb == sizeof(BCRYPT_ECCKEY_BLOB) + 96;
            if (ok)
                std::memcpy(kp.publicXY, kp.privateBlob.data() + sizeof(BCRYPT_ECCKEY_BLOB), 64);
        }
    }
    if (hKey)
        BCryptDestroyKey(hKey);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

inline bool publicFromPrivateBlob(const std::vector<uint8_t>& priv, uint8_t pubXY[64]) {
    if (priv.size() != sizeof(BCRYPT_ECCKEY_BLOB) + 96)
        return false;
    std::memcpy(pubXY, priv.data() + sizeof(BCRYPT_ECCKEY_BLOB), 64);
    return true;
}

inline std::string issueKey(const std::vector<uint8_t>& privateBlob, Tier tier, uint32_t issuedDay,
                            uint32_t expiryDay, const uint8_t licenseId[8], uint8_t flags = 0) {
    Payload p;
    p.flags     = flags;
    p.tier      = static_cast<uint8_t>(tier);
    p.issuedDay = issuedDay;
    p.expiryDay = expiryDay;
    std::memcpy(p.id, licenseId, 8);
    uint8_t raw[kRawKeySize];
    encodePayload(p, raw);
    uint8_t h[32];
    if (!util::sha256(raw, kPayloadSize, h))
        return {};

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    std::string result;
    if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0))) {
        if (BCRYPT_SUCCESS(BCryptImportKeyPair(hAlg, nullptr, BCRYPT_ECCPRIVATE_BLOB, &hKey,
                                               const_cast<PUCHAR>(privateBlob.data()),
                                               static_cast<ULONG>(privateBlob.size()), 0))) {
            ULONG cb = 0;
            if (BCRYPT_SUCCESS(BCryptSignHash(hKey, nullptr, h, 32, raw + kPayloadSize, 64, &cb, 0)) && cb == 64)
                result = formatKey(raw);
            BCryptDestroyKey(hKey);
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    return result;
}
#endif // SWAN_LICENSE_ISSUER_BUILD

} // namespace license

// ============================================================================
//  LicenseManager  -  the single source of truth for "may the user do X?"
// ============================================================================
struct ActivationResult {
    bool ok              = false;
    LicenseStatus status = LicenseStatus::Missing;
    Bilingual message;
};

class LicenseManager {
  public:
    using TierListener = std::function<void(Tier)>;

    static LicenseManager& instance() {
        static LicenseManager m;
        return m;
    }
    LicenseManager(const LicenseManager&)            = delete;
    LicenseManager& operator=(const LicenseManager&) = delete;

    // Loads license.key and the usage counters. Idempotent. O(1).
    void initialize() {
        std::lock_guard<std::mutex> lk(m_mu);
        if (m_initialized)
            return;
        m_initialized = true;
        loadUsageLocked();
        loadLicenseFileLocked();
    }

    // Validates and persists a key typed/pasted by the user. O(k).
    ActivationResult activate(const std::string& rawKey) {
        initialize();
        Tier before, after;
        ActivationResult res;
        {
            std::lock_guard<std::mutex> lk(m_mu);
            before = tierLocked();
            LicenseInfo li;
            std::string canon;
            const uint32_t day = effectiveDayLocked();
            LicenseStatus st   = license::verifyKeyString(rawKey, publicKeyLocked(), day, &li, &canon);
            res.status         = st;
            res.message =
                (st == LicenseStatus::Malformed) ? license::describeMalformed(rawKey) : statusMessage(st);
            if (st == LicenseStatus::Valid) {
                std::vector<uint8_t> bytes(canon.begin(), canon.end());
                if (!util::atomicWriteFile(util::dataDir() / L"license.key", bytes)) {
                    res.ok      = false;
                    res.message = {"Could not save the license on this PC.", "تعذر حفظ الترخيص على هذا الجهاز."};
                    return res;
                }
                if (li.isGift && !writeGiftBindLocked(li.licenseId)) {
                    res.ok      = false;
                    res.message = {"Could not bind the gift code to this PC.", "تعذر ربط كود الهدية بهذا الجهاز."};
                    return res;
                }
                m_info = li;
                res.ok = true;
                if (li.isGift)
                    res.message = {"Pro gift code accepted - SWAN Pro is unlocked on this PC. Enjoy!",
                                   "تم قبول كود هدية Pro - تم فتح SWAN Pro على هذا الجهاز. استمتع!"};
            }
            after = tierLocked();
        }
        if (before != after)
            notify(after);
        return res;
    }

    // Removes the license (e.g. "Sign out of Pro").
    void deactivate() {
        Tier before, after;
        {
            std::lock_guard<std::mutex> lk(m_mu);
            before = tierLocked();
            m_info = LicenseInfo{};
            std::error_code ec;
            std::filesystem::remove(util::dataDir() / L"license.key", ec);
            std::filesystem::remove(util::dataDir() / L"pro_gift.bind", ec);
            after = tierLocked();
        }
        if (before != after)
            notify(after);
    }

    // Call about once per second from the UI/main loop: re-checks expiry and
    // notifies listeners if the effective tier changed (e.g. license expired).
    void tick() {
        Tier now;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(m_mu);
            const uint32_t today = util::todayUtcDay();
            if (today > m_usage.lastSeenDay) {
                m_usage.lastSeenDay = today;
                m_usageDirty        = true;
            }
            now = tierLocked();
            if (now != m_lastNotified) {
                m_lastNotified = now;
                changed        = true;
            }
        }
        if (changed)
            notify(now);
    }

    Tier tier() const {
        std::lock_guard<std::mutex> lk(m_mu);
        return tierLocked();
    }

    LicenseInfo info() const {
        std::lock_guard<std::mutex> lk(m_mu);
        LicenseInfo li     = m_info;
        const uint32_t day = effectiveDayLocked();
        if (li.status == LicenseStatus::Valid && li.expiryDay != 0 && day > li.expiryDay) {
            li.status  = LicenseStatus::Expired;
            li.message = statusMessage(li.status);
        }
        li.tier          = tierLocked();
        li.daysRemaining = (li.expiryDay == 0) ? -1 : static_cast<int>(li.expiryDay) - static_cast<int>(day);
        return li;
    }

    // O(1). True while a valid, unexpired Pro license (or machine-bound Pro gift code) is active.
    bool isPro() const { return tier() == Tier::Pro; }

    // O(1)
    bool isEnabled(Feature f) const { return tier() >= featureInfo(f).minTier; }

    // O(1). Use this in UI handlers to show the upsell text when blocked.
    GateResult gate(Feature f) const {
        const FeatureInfo& fi = featureInfo(f);
        GateResult g;
        g.requiredTier = fi.minTier;
        if (tier() >= fi.minTier) {
            g.allowed = true;
            return g;
        }
        g.reason.en = fi.name.en + " is a SWAN Pro feature. Upgrade to unlock it.";
        g.reason.ar = fi.name.ar + " ميزة في SWAN Pro. رقِّ حسابك لتفعيلها.";
        return g;
    }

    // ---- Classified Vault quota (Free: 10 items) ----------------------------
    size_t vaultItemLimit() const {
        return isEnabled(Feature::UnlimitedClassifiedVault) ? std::numeric_limits<size_t>::max()
                                                            : kFreeVaultItemLimit;
    }

    GateResult checkVaultQuota(size_t currentItems) const {
        GateResult g;
        g.requiredTier = Tier::Pro;
        if (currentItems < vaultItemLimit()) {
            g.allowed = true;
            return g;
        }
        g.reason.en =
            "SWAN Free holds up to 10 items in the Classified Vault. Upgrade to SWAN Pro for unlimited space.";
        g.reason.ar = "النسخة المجانية تتسع لحتى 10 عناصر في الخزنة السرية. رقِّ إلى SWAN Pro لمساحة غير محدودة.";
        return g;
    }

    // ---- Voice quota (Free: 60 min/day) --------------------------------------
    // Seconds of voice chat left today. UINT32_MAX for Pro.
    uint32_t voiceSecondsRemainingToday() const {
        std::lock_guard<std::mutex> lk(m_mu);
        if (tierLocked() == Tier::Pro)
            return std::numeric_limits<uint32_t>::max();
        const uint32_t day  = effectiveDayLocked();
        const uint32_t used = (m_usage.day == day) ? m_usage.voiceSeconds : 0;
        return used >= kFreeVoiceSecondsPerDay ? 0 : kFreeVoiceSecondsPerDay - used;
    }

    // Charges `seconds` of call time. Returns false when the daily allowance is
    // exhausted (the caller must end the call and show the upgrade modal).
    bool consumeVoiceSeconds(uint32_t seconds) {
        std::lock_guard<std::mutex> lk(m_mu);
        if (tierLocked() == Tier::Pro)
            return true;
        const uint32_t day = effectiveDayLocked();
        if (m_usage.day != day) {
            m_usage.day          = day;
            m_usage.voiceSeconds = 0;
        }
        m_usage.lastSeenDay = day;
        const uint32_t left = kFreeVoiceSecondsPerDay - std::min(m_usage.voiceSeconds, kFreeVoiceSecondsPerDay);
        const bool enough   = seconds <= left;
        m_usage.voiceSeconds += enough ? seconds : left;
        m_usageDirty   = true;
        const auto now = GetTickCount64();
        if (!enough || now - m_lastUsageFlushMs >= 5000)
            flushUsageLocked();
        return enough;
    }

    void flush() {
        std::lock_guard<std::mutex> lk(m_mu);
        flushUsageLocked();
    }

    int addListener(TierListener cb) {
        std::lock_guard<std::mutex> lk(m_mu);
        m_listeners.emplace_back(++m_nextListenerId, std::move(cb));
        return m_nextListenerId;
    }
    void removeListener(int id) {
        std::lock_guard<std::mutex> lk(m_mu);
        m_listeners.erase(
            std::remove_if(m_listeners.begin(), m_listeners.end(), [id](const auto& p) { return p.first == id; }),
            m_listeners.end());
    }

#if defined(SWAN_LICENSE_ISSUER_BUILD)
    // Issuer / unit-test builds only: verify against a caller-supplied public key.
    void setVerificationKey(const uint8_t pubXY[64]) {
        std::lock_guard<std::mutex> lk(m_mu);
        std::memcpy(m_pub.data(), pubXY, 64);
        m_hasPub = true;
    }
    void resetForTesting() {
        std::lock_guard<std::mutex> lk(m_mu);
        m_info         = LicenseInfo{};
        m_usage        = UsageState{};
        m_usageDirty   = false;
        m_initialized  = false;
        m_lastNotified = Tier::Free;
    }
#endif

  private:
    struct UsageState {
        uint32_t day          = 0; // UTC day the voiceSeconds counter belongs to
        uint32_t voiceSeconds = 0;
        uint32_t lastSeenDay  = 0; // highest UTC day ever observed (clock-rollback guard)
    };

    LicenseManager() {
#if !defined(SWAN_LICENSE_ISSUER_BUILD)
        std::memcpy(m_pub.data(), license::embeddedPublicKeyXY(), 64);
        m_hasPub = true;
#endif
    }
    ~LicenseManager() { flush(); }

    const uint8_t* publicKeyLocked() const { return m_hasPub ? m_pub.data() : nullptr; }

    // A rolled-back clock can neither reset the daily quota nor un-expire a license.
    uint32_t effectiveDayLocked() const { return std::max(util::todayUtcDay(), m_usage.lastSeenDay); }

    Tier tierLocked() const {
        if (m_info.status != LicenseStatus::Valid)
            return Tier::Free;
        if (m_info.expiryDay != 0 && effectiveDayLocked() > m_info.expiryDay)
            return Tier::Free;
        return m_info.tier;
    }

    void notify(Tier t) {
        std::vector<TierListener> copy;
        {
            std::lock_guard<std::mutex> lk(m_mu);
            for (auto& p : m_listeners)
                copy.push_back(p.second);
            m_lastNotified = t;
        }
        for (auto& cb : copy)
            if (cb)
                cb(t);
    }

    void loadLicenseFileLocked() {
        std::vector<uint8_t> bytes;
        if (!util::readWholeFile(util::dataDir() / L"license.key", bytes, 4096)) {
            m_info = LicenseInfo{};
            return;
        }
        std::string key(bytes.begin(), bytes.end());
        LicenseInfo li;
        li.status = license::verifyKeyString(key, publicKeyLocked(), effectiveDayLocked(), &li);
        if (li.status != LicenseStatus::Valid && li.status != LicenseStatus::Expired &&
            li.status != LicenseStatus::NotYetValid) {
            li         = LicenseInfo{};
            li.status  = LicenseStatus::BadSignature;
            li.message = statusMessage(LicenseStatus::BadSignature);
        }
        if (li.status == LicenseStatus::Valid && li.isGift && !giftBindOkLocked(li.licenseId)) {
            // A gift code copied from another PC (license.key without this PC's seal) does NOT unlock Pro.
            li         = LicenseInfo{};
            li.status  = LicenseStatus::BadSignature;
            li.message = {"This gift code was not redeemed on this PC. Enter it again in 'Upgrade to Pro'.",
                          "كود الهدية ده مش متفعّل على الجهاز ده. اكتبه تاني في 'ترقية للبريميوم'."};
        }
        m_info         = li;
        m_lastNotified = tierLocked();
    }

    // ---- Pro gift-code machine seal
    // ------------------------------------------------------------------------------- pro_gift.bind = 'SWGB' |
    // ver=1 | licenseId(16 hex chars) | HMAC-SHA256(key = SHA256("SWAN-GIFT-V1" + machineKey), data). Valid only
    // on the PC (MachineGuid) where the gift code was redeemed; editing or copying it breaks the HMAC.
    static std::vector<uint8_t> giftKey() {
        const auto mk    = machineKey();
        std::string seed = "SWAN-GIFT-V1|";
        seed.append(reinterpret_cast<const char*>(mk.data()), mk.size());
        std::vector<uint8_t> k(32);
        util::sha256(seed.data(), seed.size(), k.data());
        return k;
    }
    static bool giftMac(const std::string& idHex, uint8_t mac[32]) {
        std::vector<uint8_t> data(24);
        util::put32le(data.data(), 0x42475753u); // 'SWGB'
        util::put32le(data.data() + 4, 1);
        std::memset(data.data() + 8, 0, 16);
        std::memcpy(data.data() + 8, idHex.data(), std::min<size_t>(16, idHex.size()));
        const auto key = giftKey();
        return util::hmacSha256(key.data(), key.size(), data.data(), data.size(), mac);
    }
    bool writeGiftBindLocked(const std::string& idHex) const {
        uint8_t mac[32];
        if (!giftMac(idHex, mac))
            return false;
        std::vector<uint8_t> b(8 + 16 + 32, 0);
        util::put32le(b.data(), 0x42475753u);
        util::put32le(b.data() + 4, 1);
        std::memcpy(b.data() + 8, idHex.data(), std::min<size_t>(16, idHex.size()));
        std::memcpy(b.data() + 24, mac, 32);
        return util::atomicWriteFile(util::dataDir() / L"pro_gift.bind", b);
    }
    bool giftBindOkLocked(const std::string& idHex) const {
        std::vector<uint8_t> b;
        if (!util::readWholeFile(util::dataDir() / L"pro_gift.bind", b, 256) || b.size() != 56)
            return false;
        if (util::get32le(b.data()) != 0x42475753u || util::get32le(b.data() + 4) != 1)
            return false;
        uint8_t mac[32];
        if (!giftMac(idHex, mac))
            return false;
        std::string stored(reinterpret_cast<const char*>(b.data() + 8), 16);
        stored.resize(std::min<size_t>(stored.find('\0') == std::string::npos ? 16 : stored.find('\0'), 16));
        if (stored != idHex)
            return false;
        return util::constantTimeEqual(mac, b.data() + 24, 32);
    }

    // ---- tamper-evident usage counters --------------------------------------
    // 52 bytes: magic'SWUS' | ver | day | voiceSeconds | lastSeenDay | HMAC-SHA256
    // The HMAC key derives from the Windows MachineGuid, so editing the file by
    // hand or copying it between PCs invalidates it. The record is stored in
    // BOTH a file and HKCU; deleting one restores it from the other.
    static std::vector<uint8_t> machineKey() {
        wchar_t guid[128] = {};
        DWORD cb          = sizeof(guid) - sizeof(wchar_t);
        std::wstring seed;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", L"MachineGuid",
                         RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, guid, &cb) == ERROR_SUCCESS)
            seed = guid;
        else {
            wchar_t name[MAX_COMPUTERNAME_LENGTH + 1] = {};
            DWORD n                                   = MAX_COMPUTERNAME_LENGTH + 1;
            GetComputerNameW(name, &n);
            seed = name;
        }
        const std::string s = "SWAN-USAGE-V1|" + util::toUtf8(seed);
        std::vector<uint8_t> k(32);
        util::sha256(s.data(), s.size(), k.data());
        return k;
    }

    static std::vector<uint8_t> encodeUsage(const UsageState& u) {
        std::vector<uint8_t> b(52, 0);
        util::put32le(b.data() + 0, 0x53555753u); // 'SWUS'
        util::put32le(b.data() + 4, 1);
        util::put32le(b.data() + 8, u.day);
        util::put32le(b.data() + 12, u.voiceSeconds);
        util::put32le(b.data() + 16, u.lastSeenDay);
        const auto key = machineKey();
        util::hmacSha256(key.data(), key.size(), b.data(), 20, b.data() + 20);
        return b;
    }

    static bool decodeUsage(const std::vector<uint8_t>& b, UsageState& u) {
        if (b.size() != 52 || util::get32le(b.data()) != 0x53555753u || util::get32le(b.data() + 4) != 1)
            return false;
        uint8_t mac[32];
        const auto key = machineKey();
        if (!util::hmacSha256(key.data(), key.size(), b.data(), 20, mac))
            return false;
        if (!util::constantTimeEqual(mac, b.data() + 20, 32))
            return false;
        u.day          = util::get32le(b.data() + 8);
        u.voiceSeconds = util::get32le(b.data() + 12);
        u.lastSeenDay  = util::get32le(b.data() + 16);
        return true;
    }

    static bool newerThan(const UsageState& a, const UsageState& b) {
        if (a.lastSeenDay != b.lastSeenDay)
            return a.lastSeenDay > b.lastSeenDay;
        if (a.day != b.day)
            return a.day > b.day;
        return a.voiceSeconds > b.voiceSeconds;
    }

    void loadUsageLocked() {
        UsageState fromFile, fromReg, best;
        bool haveFile = false, haveReg = false;
        std::vector<uint8_t> bytes;
        if (util::readWholeFile(util::dataDir() / L"usage.dat", bytes, 4096))
            haveFile = decodeUsage(bytes, fromFile);
        if (registryEnabled()) {
            uint8_t buf[64];
            DWORD cb = sizeof(buf);
            if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\SWAN", L"UsageState", RRF_RT_REG_BINARY, nullptr, buf,
                             &cb) == ERROR_SUCCESS)
                haveReg = decodeUsage(std::vector<uint8_t>(buf, buf + cb), fromReg);
        }
        if (haveFile && haveReg)
            best = newerThan(fromReg, fromFile) ? fromReg : fromFile;
        else if (haveFile)
            best = fromFile;
        else if (haveReg)
            best = fromReg;
        m_usage              = best;
        const uint32_t today = util::todayUtcDay();
        if (today > m_usage.lastSeenDay)
            m_usage.lastSeenDay = today;
        m_usageDirty = true;
        flushUsageLocked(); // heals whichever copy was missing or corrupt
    }

    static bool registryEnabled() { return util::dataDirOverride().empty(); }

    void flushUsageLocked() {
        if (!m_usageDirty)
            return;
        const auto bytes = encodeUsage(m_usage);
        util::atomicWriteFile(util::dataDir() / L"usage.dat", bytes);
        if (registryEnabled())
            RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\SWAN", L"UsageState", REG_BINARY, bytes.data(),
                            static_cast<DWORD>(bytes.size()));
        m_usageDirty       = false;
        m_lastUsageFlushMs = GetTickCount64();
    }

    mutable std::mutex m_mu;
    bool m_initialized = false;
    LicenseInfo m_info;
    UsageState m_usage;
    bool m_usageDirty            = false;
    ULONGLONG m_lastUsageFlushMs = 0;
    std::array<uint8_t, 64> m_pub{};
    bool m_hasPub       = false;
    Tier m_lastNotified = Tier::Free;
    std::vector<std::pair<int, TierListener>> m_listeners;
    int m_nextListenerId = 0;
};

// Convenience accessor used across the code base.
inline LicenseManager& Licenses() {
    return LicenseManager::instance();
}

} // namespace swan
