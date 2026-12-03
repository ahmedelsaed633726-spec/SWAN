// Native unit test for SwanIntent.h. Exit 0 = pass.
#include "SwanIntent.h"
#include <cstdio>
using namespace swan::intent;
static int g_fail = 0;
struct Case {
    const char* text;
    Kind kind;
    Style style;
    const char* extra;
}; // extra: "tok1,tok2" | "kf:desktop" | "app:chrome" | "drive:D" | ""
static std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (size_t i = 0; i < v.size(); ++i)
        s += (i ? "," : "") + v[i];
    return s;
}
static bool check(const Case& c) {
    ParsedIntent p = parse(c.text);
    bool ok        = p.kind == c.kind && p.style == c.style;
    std::string ex = c.extra;
    if (ok && ex.rfind("kf:", 0) == 0)
        ok = p.knownFolder == ex.substr(3);
    else if (ok && ex.rfind("app:", 0) == 0)
        ok = p.appId == ex.substr(4);
    else if (ok && ex.rfind("drive:", 0) == 0)
        ok = p.driveLetter == ex.substr(6);
    else if (ok && !ex.empty())
        ok = join(p.tokens) == swan::ds::detail::normalizeKey(ex);
    if (!ok) {
        std::printf("FAIL  \"%s\"\n   got kind=%s style=%d tokens=[%s] kf=%s app=%s drive=%s | want kind=%s "
                    "style=%d extra=%s\n",
                    c.text, kindName(p.kind), (int)p.style, join(p.tokens).c_str(), p.knownFolder.c_str(),
                    p.appId.c_str(), p.driveLetter.c_str(), kindName(c.kind), (int)c.style, c.extra);
        ++g_fail;
    }
    return ok;
}
int main() {
    const Style EN = Style::English, EG = Style::Egyptian, MS = Style::ArabicMSA;
    const Case cases[] = {
        // --- open folders / files (the headline use case) ---
        {"open my university folder", Kind::OpenTarget, EN, "university"},
        {"هات ملفات الكلية", Kind::OpenTarget, EG, "كلية"},
        {"افتحلي فولدر الكلية", Kind::OpenTarget, EG, "كلية"},
        {"open SWAN project", Kind::OpenTarget, EN, "swan,project"},
        {"يا سوان افتح مشروع التخرج", Kind::OpenTarget, EG, "مشروع,تخرج"},
        {"افتح مجلد الجامعة", Kind::OpenTarget, MS, "جامعة"},
        {"أريد فتح ملفات الشغل", Kind::None, MS, ""}, // MSA noun-form "فتح": left to Gemini
        {"هاتلي فولدر الشغل", Kind::OpenTarget, EG, "شغل"},
        {"pull up my work files", Kind::OpenTarget, EN, "work"},
        {"show me my photos", Kind::OpenTarget, EN, "photos"},
        {"hey swan, bring up the college stuff", Kind::OpenTarget, EN, "college,stuff"},
        {"open downloads", Kind::OpenTarget, EN, "kf:downloads"},
        {"افتح التنزيلات", Kind::OpenTarget, MS, "kf:downloads"},
        {"وريني الصور", Kind::OpenTarget, EG, "kf:pictures"},
        {"open the desktop folder", Kind::OpenTarget, EN, "kf:desktop"},
        {"افتح درايف D", Kind::OpenTarget, MS, "drive:D"},
        {"open d: drive", Kind::OpenTarget, EN, "drive:D"},
        {"open C:\\", Kind::OpenTarget, EN, "drive:C"},
        // --- apps ---
        {"افتح كروم", Kind::LaunchApp, MS, "app:chrome"},
        {"شغللي سبوتيفاي", Kind::LaunchApp, EG, "app:spotify"},
        {"open visual studio code", Kind::LaunchApp, EN, "app:code"},
        {"launch the calculator", Kind::LaunchApp, EN, "app:calc"},
        {"اقفل الديسكورد", Kind::CloseApp, MS, "app:discord"},
        {"close chrome", Kind::CloseApp, EN, "app:chrome"},
        // --- clean / organize / scan / undo / status ---
        {"نضفلي الجهاز", Kind::CleanCache, EG, ""},
        {"نظف الكاش", Kind::CleanCache, MS, ""},
        {"clean up my junk", Kind::CleanCache, EN, ""},
        {"free up some space", Kind::None, EN, ""},
        {"clear the cache please", Kind::CleanCache, EN, ""},
        {"رتبلي الديسكتوب", Kind::OrganizeFolder, EG, "kf:desktop"},
        {"رتب التنزيلات", Kind::OrganizeFolder, MS, "kf:downloads"},
        {"yo swan tidy up my desktop", Kind::OrganizeFolder, EN, "kf:desktop"},
        {"organize my files", Kind::OrganizeFolder, EN, "kf:all"},
        {"رتبلي ملفاتي", Kind::OrganizeFolder, EG, "kf:all"},
        {"افحص الجهاز", Kind::ScanPc, MS, ""},
        {"scan my pc", Kind::ScanPc, EN, ""},
        {"تراجع", Kind::UndoLast, MS, ""},
        {"رجعلي اللي عملته", Kind::UndoLast, EG, ""},
        {"undo that", Kind::UndoLast, EN, ""},
        {"take it back, undo", Kind::UndoLast, EN, ""},
        {"حالة الجهاز", Kind::PcStatus, MS, ""},
        {"الجهاز عامل ايه", Kind::PcStatus, EG, ""},
        {"how's my pc doing", Kind::PcStatus, EN, ""},
        {"what's my cpu usage", Kind::PcStatus, EN, ""},
        {"جهزلي وضع البرمجة", Kind::PrepCoding, EG, ""},
        {"coding mode", Kind::PrepCoding, EN, ""},
        {"show my drives", Kind::ListDrives, EN, ""},
        {"الدرايفات", Kind::ListDrives, MS, ""},
        // --- protection ---
        {"freeze my private folder", Kind::FreezePath, EN, "private"},
        {"احمي فولدر الاوراق الخاصة", Kind::FreezePath, EG, "اوراق"},
        {"unfreeze my private folder", Kind::UnfreezeRefused, EN, ""},
        {"الغي الحماية عن فولدر الصور", Kind::UnfreezeRefused, EG, ""},
        // --- conversation ---
        {"خلاص كفاية", Kind::StopListening, EG, ""},
        {"thanks bye", Kind::StopListening, EN, ""},
        {"hello swan", Kind::Greeting, EN, ""},
        {"ازيك يا سوان", Kind::Greeting, EG, ""},
        // --- must NOT be mis-parsed as commands ---
        {"what is the capital of france", Kind::None, EN, ""},
        {"اشرحلي نظرية النسبية", Kind::None, MS, ""},
    };
    int n = 0;
    for (const auto& c : cases) {
        check(c);
        ++n;
    }
    std::printf(g_fail ? "FAILED %d / %d\n" : "swan_intent_test: ALL %d PASS\n", g_fail ? g_fail : n, n);
    return g_fail;
}
