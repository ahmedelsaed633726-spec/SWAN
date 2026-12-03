// ============================================================================
//  swan_security_selftest  -  end-to-end checks of SwanLicense.h + SwanSecurity.h
//  Runs inside a throw-away temp directory (own data dir, own quarantine root,
//  no registry writes). Exit code 0 = all passed.
//     ctest --preset msvc-release        or        .\swan_security_selftest.exe
// ============================================================================
#ifndef SWAN_LICENSE_ISSUER_BUILD
#define SWAN_LICENSE_ISSUER_BUILD 1 // lets the test mint licenses with a throw-away key pair
#endif
#include "SwanSecurity.h"

#include <fstream>
#include <iostream>
#include <sstream>

using namespace swan;
using namespace swan::security;

static int g_fail = 0, g_pass = 0, g_skip = 0;
#define CHECK(cond)                                                                                               \
    do {                                                                                                          \
        if (cond)                                                                                                 \
            ++g_pass;                                                                                             \
        else {                                                                                                    \
            ++g_fail;                                                                                             \
            std::cerr << "FAIL  line " << __LINE__ << ": " #cond "\n";                                            \
        }                                                                                                         \
    } while (0)

static void writeText(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}
static std::string readText(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
static bool fileContains(const fs::path& p, const std::string& needle) {
    return readText(p).find(needle) != std::string::npos;
}

struct Sink : ITransactionSink {
    int quarantined = 0, organized = 0, restored = 0;
    void onTransaction(const MoveTransaction& tx) override {
        if (tx.kind == MoveTransaction::Kind::Quarantine)
            ++quarantined;
        else if (tx.kind == MoveTransaction::Kind::Organize)
            ++organized;
        else
            ++restored;
    }
};

int main() {
    // ---- isolated sandbox ----------------------------------------------------
    std::error_code ec;
    const fs::path box =
        fs::temp_directory_path() / (L"swan_selftest_" + util::fromUtf8(fsx::randomIdHex().substr(0, 8)));
    fs::create_directories(box, ec);
    util::dataDirOverride() = box / L"data";
    const fs::path work     = box / L"work";
    fs::create_directories(work, ec);

    // ---- license: Free tier, quotas, key validation ----------------------------
    license::KeyPair kp;
    CHECK(license::generateKeyPair(kp));
    auto& lic = Licenses();
    lic.setVerificationKey(kp.publicXY);
    lic.initialize();
    CHECK(lic.tier() == Tier::Free);
    CHECK(!lic.isEnabled(Feature::AutopilotGuard));
    CHECK(lic.isEnabled(Feature::ManualScan));
    CHECK(lic.voiceSecondsRemainingToday() == kFreeVoiceSecondsPerDay);
    CHECK(lic.consumeVoiceSeconds(200));
    CHECK(lic.voiceSecondsRemainingToday() == 100);
    CHECK(!lic.consumeVoiceSeconds(150));
    CHECK(lic.voiceSecondsRemainingToday() == 0);

    uint8_t id[8];
    util::secureRandom(id, 8);
    const uint32_t today         = util::todayUtcDay();
    const std::string goodKey    = license::issueKey(kp.privateBlob, Tier::Pro, today, today + 30, id);
    const std::string expiredKey = license::issueKey(kp.privateBlob, Tier::Pro, today - 90, today - 1, id);
    CHECK(!goodKey.empty());
    CHECK(lic.activate("SWAN-AAAA-BBBB").status == LicenseStatus::Malformed);
    CHECK(lic.activate(expiredKey).status == LicenseStatus::Expired);
    std::string tampered = goodKey;
    tampered[10]         = (tampered[10] == '2') ? '3' : '2';
    CHECK(lic.activate(tampered).status != LicenseStatus::Valid);
    license::KeyPair other;
    license::generateKeyPair(other);
    CHECK(lic.activate(license::issueKey(other.privateBlob, Tier::Pro, today, 0, id)).status ==
          LicenseStatus::BadSignature);
    CHECK(lic.tier() == Tier::Free);
    CHECK(lic.activate(goodKey).ok);
    CHECK(lic.tier() == Tier::Pro);
    CHECK(lic.isEnabled(Feature::AutopilotGuard));

    // ---- OS Shield + bypass attempts -----------------------------------------
    Security().initialize({box / L"quarantine"});
    auto& sec = Security();
    for (const wchar_t* p :
         {L"C:\\Windows", L"c:/WINDOWS/system32/cmd.exe", L"C:\\Windows\\..\\Windows\\System32",
          L"\\\\?\\C:\\Windows\\x", L"C:\\Windows. \\x", L"C:\\Program Files\\App", L"C:\\PROGRA~1\\App"}) {
        CHECK(!isAllowed(sec.authorize(p, AccessIntent::Enumerate)));
    }
    CHECK(isAllowed(sec.authorize(L"C:\\Windows\\Notepad", AccessIntent::ExistenceProbe))); // probe-only exception
    CHECK(!isAllowed(sec.authorize(L"C:\\Windows\\x:stream", AccessIntent::ExistenceProbe))); // ADS rejected
    CHECK(isAllowed(sec.authorize(L"C:\\Windowsfoo\\a.txt", AccessIntent::Enumerate)));
    CHECK(!isAllowed(sec.authorize(L"C:\\", AccessIntent::Modify))); // a drive root can never be moved/deleted
    CHECK(sec.authorize(work / L"a.txt", AccessIntent::AnalyzeWithAI) == AccessDecision::Allowed);

    // ---- In-Place Freeze: nothing moves ----------------------------------------
    const fs::path diary = work / L"diary";
    writeText(diary / L"day1.txt", "dear diary");
    writeText(diary / L"sub" / L"day2.txt", "more secrets");
    const fs::path other1 = work / L"notes.txt";
    writeText(other1, "public notes");

    std::vector<std::wstring> listenerHits;
    sec.setSensitiveListener([&](const std::wstring& k) { listenerHits.push_back(k); });
    CHECK(sec.blacklistAdd(diary).ok);
    CHECK(!listenerHits.empty());           // SwanMemory gets told to purge it from the index
    CHECK(fs::exists(diary / L"day1.txt")); // STAYS IN PLACE
    CHECK(readText(diary / L"day1.txt") == "dear diary");
    CHECK(!fs::exists(box / L"classified") && !fs::exists(box / L"SWAN_Classified_Vault")); // no vault anywhere
    CHECK(sec.authorize(diary, AccessIntent::Enumerate) == AccessDecision::AccessDeniedBlacklist);
    CHECK(sec.authorize(diary / L"day1.txt", AccessIntent::IndexMetadata) ==
          AccessDecision::AccessDeniedBlacklist);
    CHECK(sec.authorize(diary / L"sub" / L"day2.txt", AccessIntent::AnalyzeWithAI) ==
          AccessDecision::AccessDeniedBlacklist);
    CHECK(sec.authorize(diary / L"day1.txt", AccessIntent::Enumerate, true) ==
          AccessDecision::AccessDeniedBlacklist); // opening
    CHECK(!sec.canDiscloseToAI(diary / L"day1.txt"));
    CHECK(sec.authorize(other1, AccessIntent::IndexMetadata) == AccessDecision::Allowed); // neighbours unaffected
    CHECK(sec.authorize(work, AccessIntent::Modify, true) ==
          AccessDecision::AccessDeniedBlacklist); // would sweep it up
    CHECK(sec.quarantine(diary / L"day1.txt").error == SecError::AccessDeniedBlacklist);
    CHECK(sec.moveTracked(diary / L"day1.txt", work / L"stolen.txt").error == SecError::AccessDeniedBlacklist);
    CHECK(fs::exists(diary / L"day1.txt") && !fs::exists(work / L"stolen.txt"));

    // ---- NTFS File ID tracking: rename / move in "Explorer" ---------------------
    const auto zones   = sec.frozenListForUi();
    const bool tracked = !zones.empty() && zones[0].idTracked;
    if (!tracked) {
        ++g_skip;
        std::cout << "SKIP  file-ID tracking tests (temp folder is not on NTFS)\n";
    } else {
        const fs::path renamed = work / L"totally_innocent_folder";
        fs::rename(diary, renamed, ec); // user renames it in Explorer
        CHECK(!ec);
        CHECK(sec.refreshFrozenPaths(true) >= 1); // SWAN follows the File ID
        CHECK(sec.authorize(renamed / L"day1.txt", AccessIntent::IndexMetadata) ==
              AccessDecision::AccessDeniedBlacklist);
        CHECK(sec.authorize(renamed, AccessIntent::Modify, true) == AccessDecision::AccessDeniedBlacklist);
        CHECK(sec.authorize(diary, AccessIntent::IndexMetadata) ==
              AccessDecision::Allowed); // old name is free again
        CHECK(sec.moveTracked(renamed / L"day1.txt", work / L"x.txt").error == SecError::AccessDeniedBlacklist);

        const fs::path moved = box / L"elsewhere"; // user drags it to another folder
        fs::create_directories(moved, ec);
        fs::rename(renamed, moved / L"relocated", ec);
        CHECK(!ec);
        CHECK(sec.authorize(moved / L"relocated" / L"sub" / L"day2.txt", AccessIntent::Enumerate, true) ==
              AccessDecision::AccessDeniedBlacklist); // strict path: identity check, even before the next refresh
        CHECK(sec.refreshFrozenPaths(true) >= 1);
        CHECK(sec.authorize(moved / L"relocated" / L"sub" / L"day2.txt", AccessIntent::IndexMetadata) ==
              AccessDecision::AccessDeniedBlacklist);
        CHECK(readText(moved / L"relocated" / L"day1.txt") == "dear diary");

        // The background watcher does the same without being asked.
        sec.startFreezeWatcher(100);
        fs::rename(moved / L"relocated", moved / L"again", ec);
        Sleep(700);
        CHECK(sec.authorize(moved / L"again" / L"day1.txt", AccessIntent::IndexMetadata) ==
              AccessDecision::AccessDeniedBlacklist);
        sec.shutdown();

        // Unfreeze is explicit and only via the UI call.
        CHECK(sec.blacklistRemove(moved / L"again").ok);
        CHECK(sec.authorize(moved / L"again" / L"day1.txt", AccessIntent::IndexMetadata) ==
              AccessDecision::Allowed);
        CHECK(sec.frozenListForUi().empty());
        CHECK(sec.blacklistAdd(moved / L"again").ok); // freeze again for the remaining checks
    }

    // a single frozen FILE and a path that does not exist yet
    const fs::path secretFile = work / L"passwords.txt";
    writeText(secretFile, "hunter2");
    CHECK(sec.blacklistAdd(secretFile).ok);
    CHECK(sec.authorize(secretFile, AccessIntent::Enumerate) == AccessDecision::AccessDeniedBlacklist);
    CHECK(sec.blacklistAdd(work / L"future_private").ok);
    CHECK(sec.authorize(work / L"future_private" / L"later.txt", AccessIntent::IndexMetadata) ==
          AccessDecision::AccessDeniedBlacklist);
    CHECK(fileContains(box / L"data" / L"blacklist.dat", "passwords") == false); // DPAPI-encrypted at rest

    // ---- tracked (undoable) organize moves ------------------------------------------
    Sink sink;
    sec.setTransactionSink(&sink);
    const fs::path loose = work / L"photo.jpg";
    writeText(loose, "jpegbytes");
    CHECK(sec.moveTracked(loose, work / L"Images" / L"photo.jpg").ok);
    CHECK(!fs::exists(loose) && fs::exists(work / L"Images" / L"photo.jpg"));
    CHECK(sink.organized == 1);
    CHECK(sec.moveTracked(work / L"Images" / L"photo.jpg", other1).error ==
          SecError::DestinationExists); // never replaces
    CHECK(sec.undoMove(loose.wstring(), (work / L"Images" / L"photo.jpg").wstring()).ok);
    CHECK(readText(loose) == "jpegbytes");
    CHECK(sec.moveTracked(L"C:\\Windows\\notepad.exe", work / L"n.exe").error == SecError::AccessDeniedOsShield);

    // ---- quarantine + undo ---------------------------------------------------------------
    const fs::path junk = work / L"junk.tmp";
    writeText(junk, "junk");
    OpResult q = sec.quarantine(junk);
    CHECK(q.ok);
    CHECK(!fs::exists(junk));
    CHECK(sink.quarantined == 1);
    CHECK(sec.undoQuarantine(q.itemId).ok);
    CHECK(readText(junk) == "junk");
    writeText(work / L"a.tmp", "a");
    writeText(work / L"b.tmp", "b");
    auto batch = sec.quarantineBatch({work / L"a.tmp", work / L"b.tmp", secretFile, work / L"missing.tmp"});
    CHECK(batch[0].ok && batch[1].ok);
    CHECK(batch[2].error == SecError::AccessDeniedBlacklist); // frozen file skipped inside a batch
    CHECK(batch[3].error == SecError::NotFound);
    CHECK(fs::exists(secretFile));
    CHECK(sec.quarantineItemCount() == 2);
    CHECK(sec.purgeQuarantineOlderThan(0) == 2);
    CHECK(sec.undoQuarantine(batch[0].itemId).error == SecError::UnknownItem);
    CHECK(!fileContains(box / L"data" / L"security_audit.log",
                        "diary")); // audit log holds fingerprints, never names
    CHECK(!fileContains(box / L"data" / L"security_audit.log", "passwords"));

    // ---- done ----------------------------------------------------------------------------
    sec.shutdown();
    lic.flush();
    fs::remove_all(box, ec);
    std::cout << "swan_security_selftest: " << g_pass << " passed, " << g_fail << " failed, " << g_skip
              << " skipped\n";
    return g_fail == 0 ? 0 : 1;
}
