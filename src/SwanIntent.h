// ============================================================================
//  SwanIntent.h  -  Project SWAN : offline natural-language command parser
//
//  Understands casual requests in Egyptian colloquial Arabic (عامية مصرية),
//  Modern Standard Arabic and English (incl. slang) WITHOUT a network call, so
//  the most common commands are instant, free and work offline. Anything it
//  cannot classify with confidence is passed on to the Gemini function-calling
//  brain (SwanAgent.h).
//
//  Pure C++17, no Windows dependency (unit-tested natively).
//
//  Phase 2 additions: installed-programs index (Hash Table + Trie, Arabic/English/phonetic matching), "how many
//  programs do I have", RAM + top-consumers questions, closing a program by name or by rank ("اقفل أول برنامج"),
//  bare-verb detection for the multi-turn follow-up ("انقل" -> "أنقل إيه؟"), negation ("متنضفش") and uninstall
//  guards.
//
//    "هات ملفات الكلية"        -> OpenTarget  {education cluster}
//    "افتحلي فولدر SWAN"       -> OpenTarget  {swan}
//    "open my university folder" -> OpenTarget {university ~ كلية/جامعة/college}
//    "نضفلي الجهاز"            -> CleanCache
//    "nadaflii el temp"        (Franco-Arabic)  -> CleanCache      "اعمل كلين للتيمب" -> CleanCache
//    "ارفع الصوت" / "volume down" -> Volume   "كام الساعة" -> Time
//    "yo swan, tidy up my desktop" -> OrganizeFolder {desktop}
//
//  Matching is done on FOLDED text (case, hamza/alef, ya/maqsura, ta-marbuta,
//  diacritics) via ds::detail::normalizeKey, so spelling variants are equal.
// ============================================================================
#pragma once

#include "SwanDataStructures.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace swan::intent {

enum class Kind : uint8_t {
    None,
    OpenTarget,
    LaunchApp,
    CloseApp,
    OrganizeFolder,
    CleanCache,
    ScanPc,
    UndoLast,
    PcStatus,
    PrepCoding,
    ListDrives,
    FreezePath,
    UnfreezeRefused, // agents may never lift protection; only the UI can
    StopListening,
    Greeting,
    Help,
    Volume,       // up / down / mute (offline, instant)
    Time,         // "what time is it" (offline)
    ScreenVision, // "look at my screen" / "بص على الشاشة": screenshot -> Gemini vision (needs a key)
    AppCount,     // "عندي كام برنامج؟" / "how many programs do I have"
    RamStatus     // "مستخدم كام رام؟" / "RAM usage": used / free / total + top 3 consumers
};

enum class Style : uint8_t { English, Egyptian, ArabicMSA };

struct ParsedIntent {
    Kind kind   = Kind::None;
    Style style = Style::English;
    std::string raw;
    std::vector<std::string> tokens; // query words, folded, article-stripped ("الكلية" -> "كليه")
    std::string knownFolder;         // "desktop" "documents" "downloads" "pictures" "music" "videos" "all"
    std::string driveLetter;         // "D" (upper-case) when a drive was named
    std::string appId;               // see appTable()
    std::string volumeAction;        // Kind::Volume: "up" | "down" | "mute"
    int amount       = 0;            // Kind::Volume: percent the user asked for (0 = default step)
    bool wantsFolder = false;
    bool wantsFile   = false;
    bool wantsApp    = false; // the user said "program / app / برنامج / تطبيق"
    std::string appQuery;     // LaunchApp / CloseApp for a program that is not in appTable(): the name as said
    int rank = 0;             // CloseApp: 1..3 = first..third of the RAM top list, -1 = the last one
    std::string missing; // Kind::None only: "organize" | "open" | "launch_app" | "find" | "close" | "uninstall" |
                         // "negated"
    float confidence = 0.0f;
};

struct AppAlias {
    const char* id;
    const char* launchTarget; // ShellExecute target: exe on PATH / App Paths, or URI
    const char* display;
    std::vector<std::string> names; // aliases (space separated words)
};

namespace detail {

inline std::string N(const std::string& s) {
    return ds::detail::normalizeKey(s);
}

inline std::set<std::string> toSet(std::initializer_list<const char*> l) {
    std::set<std::string> s;
    for (const char* x : l)
        s.insert(N(x));
    return s;
}

inline bool has(const std::set<std::string>& s, const std::string& t) {
    return s.count(t) != 0;
}

inline bool startsWithAny(const std::string& t, const std::vector<std::string>& prefixes) {
    for (const auto& p : prefixes)
        if (t.size() >= p.size() && t.compare(0, p.size(), p) == 0)
            return true;
    return false;
}

inline bool isArabicCp(uint32_t cp) {
    return (cp >= 0x0600 && cp <= 0x06FF) || (cp >= 0xFB50 && cp <= 0xFEFF);
}

} // namespace detail

// ---------------------------------------------------------------------------
//  Vocabulary
// ---------------------------------------------------------------------------
struct Vocab {
    std::set<std::string> openVerbs, closeVerbs, cleanVerbs, cleanObjects, organizeVerbs, scanVerbs, undoVerbs,
        statusWords, codingWords, modeWords, driveWords, freezeVerbs, unfreezeWords, protectNouns, stopWords,
        folderWords, fileWords, greetings, helpWords, stopListening, egyptianMarkers, driveListWords, hiWords,
        volumeNouns, volUp, volDown, volMute, volStandalone, timeWords, timeAsk, slowWords, pcWords, msaMarkers,
        appWords, ramWords, cpuWords, countWords, consumeWords, removeVerbs, negWords, allWords, findVerbs,
        rankFirst, rankSecond, rankThird, rankLast, cancelWords, yesWords;
    std::vector<std::string> openPrefixes, closePrefixes, cleanPrefixes, organizePrefixes;

    Vocab() {
        using detail::toSet;
        openVerbs =
            toSet({"افتح", "افتحلي", "افتحلى", "افتحي", "افتحوا", "هات",   "هاتلي", "هاتلى", "هاتي",  "وريني",
                   "ورني", "وريلي",  "شغل",    "شغلي",  "شغللي",  "روح",   "خدني",  "طلعلي", "طلعلى", "جيبلي",
                   "جبلي", "open",   "launch", "show",  "pull",   "bring", "fire",  "start", "run",   "access",
                   "goto", "take",   "load",   "get",   "go",     "opn",   "فتح",   "فتحلي", "تشغيل"});
        closeVerbs   = toSet({"اقفل", "اقفلي", "اقفللي", "قفللي", "قفلي", "سكر", "سكرلي", "اغلق", "اغلقي", "قفل",
                              "close", "quit", "exit", "kill", "terminate", "shut"});
        cleanVerbs   = toSet({"نضف", "نضفلي", "نضفي", "نظف", "نظفلي", "تنضيف", "تنظيف", "امسح", "امسحلي", "فضي",
                              "فضيلي", "clean", "cleanup", "clear", "purge", "wipe", "declutter", "empty"});
        cleanObjects = toSet({"كاش",      "الكاش",   "كاشه",    "temp",      "tmp",    "مؤقته",    "المؤقته",
                              "زباله",    "الزباله", "زبالة",   "cache",     "junk",   "trash",    "garbage",
                              "space",    "مساحه",   "المساحه", "الجهاز",    "اللاب",  "اللابتوب", "pc",
                              "computer", "laptop",  "system",  "leftovers", "مخلفات", "المخلفات"});
        organizeVerbs =
            toSet({"رتب",      "رتبلي",    "رتبي",   "رتبها", "رتبهم",   "رتبه",       "ترتيب", "نظم",    "نظملي",
                   "نظمها",    "نظمهم",    "نظمه",   "نظمي",  "نسق",     "ظبط",        "ظبطلي", "ظبطها",  "ظبطهم",
                   "organize", "organise", "sort",   "tidy",  "arrange", "categorize", "وضب",   "وضبلي",  "وضبي",
                   "لملم",     "لملمي",    "لململي", "وزع",   "ارتب",    "ارتبلي",     "انظم",  "انظملي", "وزعلي",
                   "صنف",      "صنفلي",    "انقل",   "انقلي", "انقللي"});
        scanVerbs = toSet(
            {"افحص", "افحصلي", "فحص", "سكان", "scan", "index", "reindex", "فهرس", "فهرسه", "refresh", "حدث"});
        undoVerbs = toSet({"تراجع", "تراجعي", "ارجع", "رجع", "رجعلي", "رجعها", "الغي", "الغاء", "undo", "revert",
                           "rollback", "restore", "unmove"});
        statusWords =
            toSet({"حاله", "حالة", "status", "cpu", "ram", "رام", "الرام", "رامات", "معالج", "المعالج",
                   "performance", "usage", "specs", "battery", "بطاريه", "البطاريه", "temperature", "telemetry"});
        codingWords =
            toSet({"برمجه", "البرمجه", "coding", "code", "كود", "dev", "developer", "programming", "workspace"});
        modeWords  = toSet({"وضع", "mode", "جهز", "جهزلي", "حضر", "حضرلي", "prep", "prepare", "setup", "ready"});
        driveWords = toSet({"درايف", "الدرايف", "درايفات", "قرص", "القرص", "هارد", "الهارد", "drive", "disk",
                            "partition", "بارتشن", "volume"});
        driveListWords =
            toSet({"درايفات", "الدرايفات", "الاقراص", "اقراص", "drives", "disks", "partitions", "الهاردات"});
        freezeVerbs   = toSet({"جمد", "جمدلي", "احمي", "احميلي", "حمايه", "freeze", "protect", "lock", "shield",
                               "ban", "exclude", "blacklist"});
        unfreezeWords = toSet({"unfreeze", "unprotect", "unlock", "unblacklist", "فك", "الغي"});
        protectNouns =
            toSet({"الحمايه", "حمايه", "التجميد", "تجميد", "protection", "freeze", "frozen", "الحمايه"});
        folderWords = toSet({"فولدر", "الفولدر", "فولدرات", "مجلد", "المجلد", "مجلدات", "folder", "folders",
                             "directory", "dir", "dirs"});
        fileWords =
            toSet({"ملف", "الملف", "ملفات", "ملفاتي", "ملفاتك", "files", "file", "docs", "document", "documents"});
        stopWords = toSet(
            {"my",   "the",   "a",     "an",     "to",     "me",    "please", "pls",   "plz",    "for",    "of",
             "in",   "on",    "up",    "and",    "it",     "that",  "this",   "can",   "you",    "could",  "would",
             "will", "i",     "want",  "need",   "wanna",  "gonna", "just",   "quick", "real",   "right",  "now",
             "asap", "dude",  "bro",   "mate",   "man",    "yo",    "hey",    "ok",    "okay",   "some",   "all",
             "your", "our",   "from",  "with",   "at",     "so",    "like",   "lets",  "let",    "s",      "و",
             "لي",   "لى",    "بتاعي", "بتاعتي", "بتاع",   "بتاعه", "بتاعنا", "الخاص", "الخاصه", "يا",     "سوان",
             "يلا",  "لو",    "سمحت",  "فضلك",   "من",     "ياعم",  "ده",     "دي",    "دا",     "اللي",   "الي",
             "عندي", "علي",   "على",   "عايز",   "عاوز",   "عايزه", "عاوزه",  "اريد",  "ابغي",   "محتاج",  "نفسي",
             "اوي",  "شويه",  "كده",   "كدا",    "دلوقتي", "دلوقت", "في",     "ف",     "عن",     "الى",    "الي",
             "ممكن", "هل",    "تقدر",  "ينفع",   "لازم",   "بقى",   "بقي",    "معلش",  "طيب",    "ماشي",   "تمام",
             "خلاص", "انا",   "انت",   "هو",     "هي",     "كل",    "اعمل",   "اعملي", "اعمللي", "اعملى",  "عملي",
             "شوف",  "شوفلي", "شوفلى", "بص",     "كام",    "كم",    "قم",     "بفتح",  "بتشغيل", "تفتحلي", "تفتح",
             "تشغل", "تنضف",  "تقفل"});
        greetings     = toSet({"hello", "hi", "hey", "yo", "sup", "هاي", "هلو", "اهلا", "مرحبا", "السلام", "صباح",
                               "مساء", "ازيك", "ازيك", "سلام", "اهلين", "صباحو", "مساك"});
        hiWords       = toSet({"swan", "سوان"});
        helpWords     = toSet({"help", "مساعده", "ساعدني", "تعرف", "تعمل", "تقدر", "commands", "اوامر"});
        stopListening = toSet({"خلاص", "كفايه", "وقف", "اسكت", "سكت", "stop", "bye", "goodbye", "سلام", "enough"});
        egyptianMarkers =
            toSet({"ده",     "دي",     "دا",     "ايه",    "ازاي",  "فين",   "ليه",    "عايز",   "عاوز",  "عايزه",
                   "عاوزه",  "هات",    "هاتلي",  "وريني",  "ورني",  "بتاع",  "بتاعي",  "بتاعتي", "كده",   "كدا",
                   "اوي",    "دلوقتي", "دلوقت",  "معلش",   "يلا",   "انهي",  "لسه",    "برضو",   "بقى",   "بقي",
                   "ايوه",   "ماشي",   "افتحلي", "نضفلي",  "رتبلي", "جيبلي", "جبلي",   "طلعلي",  "شغللي", "فولدر",
                   "ياعم",   "ياباشا", "باشا",   "يسطا",   "يا",    "عامل",  "حاجه",   "حاجة",   "مش",    "مفيش",
                   "ايش",    "رجعلي",  "سكرلي",  "اقفللي", "فضيلي", "ظبطلي", "امسحلي", "جهزلي",  "حضرلي", "خلاص",
                   "كفايه",  "ياريت",  "اهو",    "عشان",   "علشان", "كام",   "شوف",    "شوفلي",  "اعمل",  "اعملي",
                   "اعمللي", "عملي",   "بص",     "وطي",    "واطي",  "علي",   "بطيء",   "بتاعتك", "بتاعك", "ايوا",
                   "لاه",    "لا",     "تفتحلي", "تنضف",   "تقفل",  "اكتم",  "ارفع",   "زود",    "نزل",   "صوت"});
        volumeNouns = toSet({"صوت", "الصوت", "volume", "sound", "vol", "السماعه", "سماعه", "السماعات", "audio"});
        volUp   = toSet({"ارفع", "ارفعلي", "ارفعي", "زود", "زودلي", "زودي", "علي", "على", "اعلي", "اعلى", "عالي",
                         "up", "raise", "increase", "louder", "higher", "boost", "كبر", "كبرلي"});
        volDown = toSet({"وطي", "وطيلي", "وطيه", "واطي", "نزل", "نزلي", "نزللي", "قلل", "قللي", "اخفض", "خفض",
                         "خفضلي", "down", "lower", "decrease", "quieter", "softer", "reduce", "قليل"});
        volMute = toSet({"اكتم", "اكتمي", "كتم", "اكتملي", "mute", "unmute", "silence", "ميوت", "silent"});
        volStandalone = toSet({"louder", "quieter", "softer", "mute", "unmute", "اكتم", "اكتمي", "ميوت"});
        timeWords     = toSet({"ساعه", "الساعه", "وقت", "الوقت", "time", "clock", "ساعة"});
        timeAsk = toSet({"what", "whats", "tell", "current", "now", "كام", "كم", "دلوقتي", "دلوقت", "الان", "ايه",
                         "قولي", "قوللي", "s"});
        slowWords  = toSet({"بطيء", "بطي", "بطئ", "بطيئ", "بطيءه", "slow", "lag", "laggy", "لاج", "بيهنج", "هنج",
                            "hang", "hanging", "hangs", "تقيل", "ثقيل", "تقل"});
        pcWords    = toSet({"الجهاز", "جهاز", "جهازي", "اللاب", "اللابتوب", "لاب", "pc", "computer", "laptop",
                            "machine", "الكمبيوتر", "كمبيوتر"});
        msaMarkers = toSet({"هل",   "ماذا",   "كيف", "لماذا", "اريد", "ارجو",  "يرجي", "الان", "حاليا",
                            "سوف",  "لن",     "لم",  "ليس",   "اغلق", "اغلقي", "اظهر", "اعرض", "نظف",
                            "نظفي", "اخبرني", "هلا", "لدي",   "لديك", "ماهي",  "ما"});
        appWords =
            toSet({"برنامج",  "البرنامج", "برنامجي",   "برامج",     "البرامج", "برامجي",      "تطبيق",
                   "التطبيق", "تطبيقات",  "التطبيقات", "app",       "apps",    "application", "applications",
                   "program", "programs", "software",  "softwares", "سوفت",    "سوفتوير"});
        ramWords = toSet({"رام", "الرام", "رامات", "الرامات", "رامز", "رم", "الرم", "ram", "memory", "ذاكره",
                          "الذاكره", "ميموري", "الميموري"});
        cpuWords = toSet({"cpu", "معالج", "المعالج", "بروسيسور", "processor", "حاله", "status", "performance",
                          "battery", "بطاريه", "البطاريه", "temperature", "telemetry", "specs", "مواصفات"});
        countWords =
            toSet({"عدد", "كام", "كم", "how", "many", "count", "total", "number", "اجمالي", "مجموع", "كمية"});
        consumeWords = toSet({"استهلاك", "بيستهلك", "مستهلك", "يستهلك", "تستهلك", "بياكل", "ياكل", "مستخدم",
                              "consuming", "consumes", "hogging", "eating", "heaviest", "اتقل", "اثقل", "اكتر"});
        removeVerbs  = toSet({"شيل", "شيلي", "ازل", "ازاله", "احذف", "احذفي", "امسح", "امسحلي", "مسح", "حذف",
                              "remove", "delete", "uninstall"});
        negWords     = toSet({"لا", "dont", "don", "not", "never", "مش", "بلاش", "متعملش", "ماتعملش"});
        allWords     = toSet({"كل",      "كله",     "الكل",       "كلها",   "وبس",    "بس",      "عادي",
                              "اي",      "أي",      "everything", "stuff",  "things", "all",     "حاجه",
                              "حاجات",   "الحاجات", "دنيا",       "الدنيا", "كركبه",  "الكركبه", "اغراض",
                              "الاغراض", "خربطه",   "الخربطه",    "فوضي",   "الفوضي", "mess",    "clutter"});
        findVerbs    = toSet({"دور", "دورلي", "دورلى", "دوري", "ابحث", "ابحثلي", "فتش", "فتشلي", "search", "find",
                              "look", "lookup", "locate"});
        rankFirst    = toSet({"اول", "الاول", "اولي", "الاولي", "اولى", "الاولى", "1", "first", "واحد", "الواحد"});
        rankSecond   = toSet(
            {"تاني", "التاني", "ثاني", "الثاني", "التانيه", "ثانيه", "2", "second", "اتنين", "اثنين", "الاتنين"});
        rankThird = toSet(
            {"تالت", "التالت", "ثالث", "الثالث", "التالته", "ثالثه", "3", "third", "تلاته", "ثلاثه", "التلاته"});
        rankLast      = toSet({"اخر", "الاخير", "اخير", "الاخيره", "last"});
        cancelWords   = toSet({"لا", "لأ", "لاء", "خلاص", "سيبك", "سيبها", "ولا", "كنسل", "الغي", "بلاش", "cancel",
                               "nevermind", "never", "forget", "no", "nope", "stop", "مش", "مفيش"});
        yesWords      = toSet({"ايوه",  "ايوا",   "اه",    "ايه",  "نعم",  "اجل",  "ماشي", "تمام",  "اوكي",
                               "اوك",   "ok",     "okay",  "yes",  "yeah", "yep",  "sure", "اجبره", "اجبر",
                               "اقفله", "اقفلها", "force", "kill", "كمل",  "اكيد", "طبعا", "yup",   "do"});
        openPrefixes  = {N("افتح"), N("هات"), N("وريني"), N("ورني"), N("شغل")};
        closePrefixes = {N("اقفل"), N("سكر"), N("اغلق")};
        cleanPrefixes = {N("نضف"), N("نظف"), N("امسح"), N("فضي")};
        organizePrefixes = {N("رتب"), N("نظم"), N("نسق"), N("ظبط"), N("وضب"), N("لملم"), N("ارتب"), N("انظم")};
    }

  private:
    static std::string N(const char* s) { return ds::detail::normalizeKey(s); }
};

inline const Vocab& vocab() {
    static const Vocab v;
    return v;
}

// Groups of words that mean the same thing (folded, article-free). A query word expands to its whole group.
inline const std::vector<std::vector<std::string>>& synonymClusters() {
    static const std::vector<std::vector<std::string>> c = [] {
        const std::vector<std::vector<const char*>> raw = {
            {"university", "uni",   "college",  "campus",   "faculty", "school",   "study",
             "كلية",       "جامعة", "دراسة",    "مدرسة",    "محاضرات", "lectures", "courses",
             "كورسات",     "سكاشن", "sections", "semester", "ترم",     "education"},
            {"project", "projects", "مشروع", "مشاريع", "proj", "src", "repos", "repo", "code", "dev",
             "development", "git", "تخرج", "graduation", "thesis", "بحث"},
            {"photos", "photo", "pictures", "picture", "images", "image", "pics", "pic", "صور", "صورة", "camera",
             "كاميرا"},
            {"music", "songs", "song", "mp3", "audio", "اغاني", "اغنية", "موسيقى", "صوتيات"},
            {"videos", "video", "movies", "movie", "clips", "فيديوهات", "فيديو", "افلام", "فيلم"},
            {"downloads", "download", "تنزيلات", "تحميلات", "تحميل", "تنزيل"},
            {"documents", "docs", "doc", "مستندات", "مستند", "وثائق", "اوراق", "ورق"},
            {"work", "job", "office", "business", "شغل", "عمل", "وظيفة", "مكتب"},
            {"games", "game", "gaming", "العاب", "لعبة", "steam", "ستيم"},
            {"backup", "backups", "نسخ", "احتياطي", "باك اب"},
            {"desktop", "سطح المكتب", "ديسكتوب", "المكتب"},
            {"books", "book", "كتب", "كتاب", "pdf"},
            {"resume", "cv", "سيرة", "سي في"},
        };
        std::vector<std::vector<std::string>> out;
        for (const auto& grp : raw) {
            std::vector<std::string> g;
            for (const char* w : grp) {
                for (const auto& t : ds::detail::tokenize(w)) {
                    const std::string bare = ds::detail::stripArabicArticle(t);
                    if (std::find(g.begin(), g.end(), bare) == g.end())
                        g.push_back(bare);
                }
            }
            out.push_back(std::move(g));
        }
        return out;
    }();
    return c;
}

// Folded word -> the whole synonym group it belongs to (or just itself). O(groups * size).
inline std::vector<std::string> synonymsOf(const std::string& foldedWord) {
    const std::string bare = ds::detail::stripArabicArticle(foldedWord);
    for (const auto& g : synonymClusters())
        if (std::find(g.begin(), g.end(), bare) != g.end())
            return g;
    return {bare};
}

inline const std::vector<AppAlias>& appTable() {
    static const std::vector<AppAlias> t = {
        {"chrome", "chrome", "Google Chrome", {"chrome", "كروم", "جوجل كروم", "google chrome"}},
        {"edge", "msedge", "Microsoft Edge", {"edge", "ايدج", "microsoft edge", "مايكروسوفت ايدج"}},
        {"firefox", "firefox", "Firefox", {"firefox", "فايرفوكس"}},
        {"code", "code", "VS Code", {"vscode", "vs code", "visual studio code", "فيجوال ستوديو كود", "في اس كود"}},
        {"notepad", "notepad", "Notepad", {"notepad", "نوت باد", "نوتباد", "المفكرة"}},
        {"calc", "calc", "Calculator", {"calculator", "calc", "الحاسبة", "الة حاسبة", "كالكيوليتر"}},
        {"word", "winword", "Word", {"word", "ورد", "winword", "microsoft word"}},
        {"excel", "excel", "Excel", {"excel", "اكسل", "اكسيل"}},
        {"powerpoint", "powerpnt", "PowerPoint", {"powerpoint", "باوربوينت", "بوربوينت", "ppt"}},
        {"spotify", "spotify", "Spotify", {"spotify", "سبوتيفاي"}},
        {"discord", "discord://", "Discord", {"discord", "ديسكورد"}},
        {"whatsapp", "whatsapp://", "WhatsApp", {"whatsapp", "واتساب", "واتس اب", "واتس"}},
        {"telegram", "tg://", "Telegram", {"telegram", "تيليجرام", "تليجرام"}},
        {"explorer", "explorer", "File Explorer", {"explorer", "file explorer", "مستكشف الملفات", "ايكسبلورر"}},
        {"terminal",
         "wt",
         "Terminal",
         {"terminal", "cmd", "powershell", "تيرمنال", "ترمنال", "سي ام دي", "command prompt"}},
        {"settings", "ms-settings:", "Settings", {"settings", "الاعدادات", "اعدادات ويندوز", "سيتنجز", "سيتينجز"}},
        {"taskmgr", "taskmgr", "Task Manager", {"task manager", "taskmgr", "مدير المهام", "تاسك مانجر", "تاسك"}},
        {"paint", "mspaint", "Paint", {"paint", "mspaint", "بينت", "الرسام"}},
        {"steam", "steam://open/main", "Steam", {"steam", "ستيم"}},
        {"vlc", "vlc", "VLC", {"vlc", "في ال سي"}},
    };
    return t;
}

// ---------------------------------------------------------------------------
//  Franco-Arabic (Arabizi) + phonetic-Arabic normalisation
//
//  "iftah chrome", "nadaflii el temp", "shoof el cpu kam", "اعمل كلين للتيمب", "سي بي يو كام"
//  are rewritten to the canonical words the vocabulary already knows ("افتح chrome", "نضف temp", "شوف cpu كام",
//  "اعمل clean temp", "cpu كام"). Matching is done on folded tokens; attached prepositions ("للتيمب", "بالكاش")
//  are peeled.
// ---------------------------------------------------------------------------
namespace detail {

struct FrancoTables {
    std::unordered_map<std::string, std::vector<std::string>> one; // folded token -> replacement tokens
    std::vector<std::pair<std::vector<std::string>, std::vector<std::string>>> many; // multi-token sequences
    std::set<std::string> latinSources; // Franco words (for dialect detection)

    static std::vector<std::string> words(const char* list) {
        std::vector<std::string> w;
        std::string cur;
        for (const char* c = list;; ++c) {
            if (*c == ' ' || *c == '\0') {
                if (!cur.empty())
                    w.push_back(cur);
                cur.clear();
                if (*c == '\0')
                    break;
            } else
                cur.push_back(*c);
        }
        return w;
    }
    void add(const char* sources, const char* replacement, bool latin) {
        const auto repl = ds::detail::tokenize(replacement);
        for (const auto& w : words(sources)) {
            const std::string key = ds::detail::normalizeKey(w);
            one[key]              = repl;
            if (latin)
                latinSources.insert(key);
        }
    }
    void addSeq(const char* sequence, const char* replacement) {
        many.push_back({ds::detail::tokenize(sequence), ds::detail::tokenize(replacement)});
    }

    FrancoTables() {
        // ---- Franco-Arabic (Latin letters, digits for Arabic sounds: 2=ء 3=ع 5=خ 7=ح) ----
        add("iftah eftah aftah ifta7 efta7 afta7 iftahly iftahli eftahli eftahly aftahli aftahly afta7li afta7ly "
            "ifta7li ifta7ly efta7li efta7ly",
            "افتح", true);
        add("shaghel shaghal shaghlly shaghalli shaghelli shagghel", "شغل", true);
        add("wareeny wereeny wareni wirini wiriny wareny", "وريني", true);
        add("hatly hatli hatlee hatlly", "هات", true);
        add("e2fel i2fel a2fel aqfel e2felly e2fely i2fely a2felli ee2fel eqfel iqfil e2fellee", "اقفل", true);
        add("sakker sakkar sakkarly sakar sakkerly", "سكر", true);
        add("nadaf nadaff nadafli nadafly nazaf nazzaf nazafli nadafni nadefli nadfly nadflee nadaflii nadafliii",
            "نضف", true);
        add("kleen klin klean kalin kleenn", "clean", true);
        add("rattib rateb ratteb ratebli rattebli rattibli ratib ratebly", "رتب", true);
        add("zabbat zabat zabbatli zabatli", "ظبط", true);
        add("ifhas efhas afhas ifha7 efha7", "افحص", true);
        add("7alet 7alt halet halat 7ala hala 7alit", "حاله", true);
        add("batarya batareya baterya bataria battariya", "بطاريه", true);
        add("mo3alg mo3aleg moalg mo3algh", "معالج", true);
        add("gehaz gihaz geheaz gehazy gehazi", "الجهاز", true);
        add("kam kaam", "كام", true);
        add("ezay ezzay izay ezaay", "ازاي", true);
        add("eh eih ayh", "ايه", true);
        add("feen fen", "فين", true);
        add("leh leeh lih", "ليه", true);
        add("3ayez 3ayz 3ayes 3awez 3awz 3ayza 3awza 3ayeza 3aiz aayez ayez", "عايز", true);
        add("e3mel a3mel i3mel 3mel e3mly a3mly e3mlly a3melli e3melly e3mlii", "اعمل", true);
        add("shoof shouf shof shuf shoofli shofli shooflee", "شوف", true);
        add("sot soot sout sawt elsot elsoot elsout elsawt", "volume", true);
        add("irfa3 erfa3 arfa3 erfa3ly irfa3li arfa3ly erfa3li", "ارفع", true);
        add("zawwed zawed zawid zawedly zawwedly", "زود", true);
        add("watti wati watty wata wattiily", "وطي", true);
        add("nazzel nazel nazzelly", "نزل", true);
        add("e2tem ektem aktem iktem e2temly", "اكتم", true);
        add("sa3a elsa3a sa3et", "الساعه", true);
        add("wa2t waqt elwa2t", "الوقت", true);
        add("ezayak ezayek ezzayak ezzayek ezayyak izayak ezayk", "ازيك", true);
        add("ahlan ahlen ahlan", "اهلا", true);
        add("marhaba mar7aba", "مرحبا", true);
        add("salam", "سلام", true);
        add("shokran shukran shokrn", "شكرا", true);
        add("khalas 5alas 5alaas", "خلاص", true);
        add("yalla yala", "يلا", true);
        add("el", "", false); // article "el" (el cpu, el temp)
        // ---- Arabic spellings of English words (what STT and keyboards produce) ----
        add("كلين كلينر كلن كلي", "clean", false);
        add("كلير", "clear", false);
        add("تيمب تمب تيمبورري تيمبوراري تيمبز", "temp", false);
        add("ستاتس ستاتوس استاتس استاتوس ستيتس", "status", false);
        add("سيبيو", "cpu", false);
        add("فوليوم فولوم فوليم فوليوما", "volume", false);
        add("ميوت", "mute", false);
        add("داون", "down", false);
        add("لاونش", "launch", false);
        add("اوبن", "open", false);
        add("كلوز", "close", false);
        add("اورجنايز", "organize", false);
        add("فايلز", "files", false);
        add("داونلودز داونلود", "downloads", false);
        add("كومبيوتر كمبيوتر", "computer", false);
        add("لابتوب", "laptop", false);
        add("تايم", "time", false);
        add("باتري", "بطاريه", false);
        add("كاشي", "cache", false);
        add("ال لل", "", false); // lone article / preposition tokens left behind by "الـ" and "للـ"
        addSeq("سي بي يو", "cpu");
        addSeq("سى بى يو", "cpu");
        addSeq("باك اب", "backup");
        addSeq("ان مي", "me");
    }
};

inline const FrancoTables& franco() {
    static const FrancoTables t;
    return t;
}

// Looks up a folded token, peeling attached Arabic prefixes (للتيمب, بالكاش, وكلين ...) when the bare word is a
// known rule.
inline const std::vector<std::string>* francoLookup(const std::string& tok, std::string* peeled = nullptr) {
    const auto& t = franco();
    auto it       = t.one.find(tok);
    if (it != t.one.end())
        return &it->second;
    static const std::vector<std::string> prefixes = {
        ds::detail::normalizeKey("لل"),  ds::detail::normalizeKey("وال"), ds::detail::normalizeKey("بال"),
        ds::detail::normalizeKey("فال"), ds::detail::normalizeKey("كال"), ds::detail::normalizeKey("ال"),
        ds::detail::normalizeKey("ل"),   ds::detail::normalizeKey("ب"),   ds::detail::normalizeKey("و"),
        ds::detail::normalizeKey("ف")};
    for (const auto& p : prefixes) {
        if (tok.size() > p.size() + 3 && tok.compare(0, p.size(), p) == 0) {
            auto jt = t.one.find(tok.substr(p.size()));
            if (jt != t.one.end() && !jt->second.empty()) {
                if (peeled)
                    *peeled = p;
                return &jt->second;
            }
        }
    }
    return nullptr;
}

// Rewrites tokens to canonical vocabulary. `francoHits` counts Latin-letter Arabizi words found. O(n * rules) with
// tiny constants.
inline std::vector<std::string> canonicalize(const std::vector<std::string>& in, int* francoHits = nullptr) {
    const auto& t = franco();
    std::vector<std::string> out;
    int hits = 0;
    for (size_t i = 0; i < in.size();) {
        bool matched = false;
        for (const auto& m : t.many) {
            const auto& seq = m.first;
            if (seq.empty() || i + seq.size() > in.size())
                continue;
            bool ok = true;
            for (size_t j = 0; j < seq.size(); ++j)
                if (in[i + j] != seq[j]) {
                    ok = false;
                    break;
                }
            if (ok) {
                out.insert(out.end(), m.second.begin(), m.second.end());
                i += seq.size();
                matched = true;
                break;
            }
        }
        if (matched)
            continue;
        if (const auto* rep = francoLookup(in[i])) {
            if (t.latinSources.count(in[i]))
                ++hits;
            out.insert(out.end(), rep->begin(), rep->end());
        } else {
            out.push_back(in[i]);
        }
        ++i;
    }
    if (francoHits)
        *francoHits = hits;
    return out;
}

inline bool tokenHasArabic(const std::string& tok) {
    for (uint32_t cp : ds::detail::decodeUtf8(tok))
        if (isArabicCp(cp))
            return true;
    return false;
}
inline bool tokenHasLatin(const std::string& tok) {
    for (unsigned char c : tok)
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
            return true;
    return false;
}

} // namespace detail

// ---------------------------------------------------------------------------
//  Dialect / language detection
//
//   Arabic-led text (more Arabic words than Latin ones, or equal with an Arabic first word) -> Egyptian
//   colloquial, unless it carries Modern-Standard markers and no Egyptian ones -> ArabicMSA. Latin text with
//   Franco-Arabic words ("shoof el cpu kam") -> Egyptian (the reply comes back in Arabic script). Everything else
//   -> English.
// ---------------------------------------------------------------------------
inline Style detectStyle(const std::string& utf8) {
    const auto& v                      = vocab();
    const std::vector<std::string> raw = ds::detail::tokenize(utf8);
    size_t arTok = 0, laTok = 0;
    bool firstArabic = false;
    bool first       = true;
    for (const auto& t : raw) {
        const bool ar = detail::tokenHasArabic(t), la = detail::tokenHasLatin(t);
        if (!ar && !la)
            continue;
        if (first) {
            firstArabic = ar;
            first       = false;
        }
        if (ar)
            ++arTok;
        else
            ++laTok;
    }
    if (arTok == 0) {
        int hits = 0;
        detail::canonicalize(raw, &hits);
        return hits >= 1 ? Style::Egyptian : Style::English;
    }
    const bool arabicLed = arTok > laTok || (arTok == laTok && firstArabic);
    if (!arabicLed)
        return Style::English;
    size_t egy = 0, msa = 0;
    for (const auto& t : raw) {
        if (detail::has(v.egyptianMarkers, t))
            ++egy;
        if (detail::has(v.msaMarkers, t))
            ++msa;
    }
    return (msa >= 1 && egy == 0) ? Style::ArabicMSA : Style::Egyptian;
}

// ---------------------------------------------------------------------------
//  Parser
// ---------------------------------------------------------------------------
namespace detail {

inline bool containsAny(const std::vector<std::string>& toks, const std::set<std::string>& s) {
    for (const auto& t : toks)
        if (has(s, t))
            return true;
    return false;
}

inline bool containsAnyBare(const std::vector<std::string>& toks, const std::set<std::string>& s) {
    for (const auto& t : toks)
        if (has(s, t) || has(s, ds::detail::stripArabicArticle(t)))
            return true;
    return false;
}

// first index where the (multi-word) alias appears as consecutive tokens, or -1
inline int findSequence(const std::vector<std::string>& toks, const std::vector<std::string>& seq) {
    if (seq.empty() || toks.size() < seq.size())
        return -1;
    for (size_t i = 0; i + seq.size() <= toks.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < seq.size(); ++j) {
            if (ds::detail::stripArabicArticle(toks[i + j]) != ds::detail::stripArabicArticle(seq[j])) {
                ok = false;
                break;
            }
        }
        if (ok)
            return static_cast<int>(i);
    }
    return -1;
}

// 1 / 2 / 3 = first / second / third, -1 = last, 0 = not a rank word. `bare` is a folded, article-stripped token.
inline int rankOfToken(const Vocab& v, const std::string& bare) {
    if (has(v.rankFirst, bare))
        return 1;
    if (has(v.rankSecond, bare))
        return 2;
    if (has(v.rankThird, bare))
        return 3;
    if (has(v.rankLast, bare))
        return -1;
    return 0;
}

struct AppHit {
    const AppAlias* app = nullptr;
    int start           = -1;
    size_t len          = 0;
};

inline AppHit findApp(const std::vector<std::string>& toks) {
    AppHit best;
    for (const auto& a : appTable())
        for (const auto& name : a.names) {
            const auto seq = ds::detail::tokenize(name);
            const int at   = findSequence(toks, seq);
            if (at >= 0 && seq.size() > best.len)
                best = {&a, at, seq.size()};
        }
    return best;
}

inline const char* knownFolderFor(const std::vector<std::string>& toks) {
    static const std::vector<std::pair<const char*, std::vector<std::string>>> kf = {
        {"desktop", {"desktop", "ديسكتوب", "ديسكتوبي", "سطح المكتب", "المكتب"}},
        {"downloads", {"downloads", "download", "تنزيلات", "تحميلات"}},
        {"documents", {"documents", "مستندات", "docs"}},
        {"pictures", {"pictures", "photos", "images", "صور"}},
        {"music", {"music", "اغاني", "موسيقى"}},
        {"videos", {"videos", "فيديوهات", "افلام"}},
    };
    for (const auto& e : kf)
        for (const auto& name : e.second)
            if (findSequence(toks, ds::detail::tokenize(name)) >= 0)
                return e.first;
    return "";
}

inline std::string detectDrive(const std::string& rawFolded, const std::vector<std::string>& toks,
                               std::vector<bool>& consumed) {
    // "d:" or "d:\" in the text
    for (size_t i = 0; i + 1 < rawFolded.size(); ++i)
        if (rawFolded[i + 1] == ':' && rawFolded[i] >= 'a' && rawFolded[i] <= 'z' &&
            (i == 0 || rawFolded[i - 1] == ' ' || rawFolded[i - 1] == '\\' || rawFolded[i - 1] == '/')) {
            for (size_t k = 0; k < toks.size(); ++k)
                if (toks[k].size() == 1 && toks[k][0] == rawFolded[i])
                    consumed[k] = true;
            return std::string(1, static_cast<char>(rawFolded[i] - 32));
        }
    const auto& v = vocab();
    for (size_t i = 0; i < toks.size(); ++i) {
        if (!has(v.driveWords, toks[i]))
            continue;
        auto single = [&](size_t k) {
            return k < toks.size() && toks[k].size() == 1 && toks[k][0] >= 'a' && toks[k][0] <= 'z';
        };
        if (single(i + 1)) {
            consumed[i + 1] = true;
            consumed[i]     = true;
            return std::string(1, static_cast<char>(toks[i + 1][0] - 32));
        }
        // Arabic letter names: "درايف دي" / "قرص سي" / "هارد اف"  (only AFTER the drive word, so "الدرايف دي" = D
        // drive)
        if (i + 1 < toks.size()) {
            static const std::map<std::string, char> arLetters = {
                {ds::detail::normalizeKey("سي"), 'C'}, {ds::detail::normalizeKey("دي"), 'D'},
                {ds::detail::normalizeKey("اي"), 'E'}, {ds::detail::normalizeKey("اف"), 'F'},
                {ds::detail::normalizeKey("جي"), 'G'}, {ds::detail::normalizeKey("اتش"), 'H'}};
            const auto it = arLetters.find(toks[i + 1]);
            if (it != arLetters.end()) {
                consumed[i + 1] = true;
                consumed[i]     = true;
                return std::string(1, it->second);
            }
        }
        if (i > 0 && single(i - 1)) {
            consumed[i - 1] = true;
            consumed[i]     = true;
            return std::string(1, static_cast<char>(toks[i - 1][0] - 32));
        }
    }
    return "";
}

} // namespace detail

// ---------------------------------------------------------------------------
//  Screen-vision trigger (Wave 1): "بص على الشاشة", "اشرحلي اللي قدامي", "اقرا الشاشة", "ترجم الشاشة",
//  "look at my screen", "what's on my screen", "explain this screen", Franco "bos 3ala el shasha".
//  Self-contained: it folds the text itself (Arabic spelling variants, case, punctuation) and requires a SCREEN
//  word plus a seeing/reading verb, so ordinary chat and every existing OS command are never captured.
// ---------------------------------------------------------------------------
namespace detail {

inline void visionAppendUtf8(std::string& o, uint32_t cp) {
    if (cp < 0x80)
        o.push_back(static_cast<char>(cp));
    else if (cp < 0x800) {
        o.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        o.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// lower-case ASCII, Arabic letters folded (alef variants, ta marbuta, alef maksura, hamza carriers),
// diacritics/tatweel dropped, apostrophes dropped (what's -> whats), everything else -> single spaces.
inline std::string visionFold(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool space = true;
    auto put   = [&](uint32_t cp) {
        if (cp == ' ') {
            if (!space) {
                out.push_back(' ');
                space = true;
            }
            return;
        }
        visionAppendUtf8(out, cp);
        space = false;
    };
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp           = 0;
        size_t len            = 1;
        if (c < 0x80)
            cp = c;
        else if ((c >> 5) == 6) {
            cp  = c & 0x1Fu;
            len = 2;
        } else if ((c >> 4) == 14) {
            cp  = c & 0x0Fu;
            len = 3;
        } else if ((c >> 3) == 30) {
            cp  = c & 0x07u;
            len = 4;
        } else {
            ++i;
            put(' ');
            continue;
        }
        if (i + len > s.size())
            break;
        for (size_t k = 1; k < len; ++k)
            cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3Fu);
        i += len;
        if (cp < 0x80) {
            if (cp >= 'A' && cp <= 'Z')
                put(cp + 32);
            else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9'))
                put(cp);
            else if (cp == '\'')
                continue;
            else
                put(' ');
        } else if (cp == 0x2019 || cp == 0x2018) {
            continue;
        } else if ((cp >= 0x064B && cp <= 0x065F) || cp == 0x0670 || cp == 0x0640 ||
                   (cp >= 0x200B && cp <= 0x200F)) {
            continue;
        } else if (cp == 0x0623 || cp == 0x0625 || cp == 0x0622 || cp == 0x0671)
            put(0x0627);
        else if (cp == 0x0629)
            put(0x0647);
        else if (cp == 0x0649 || cp == 0x0626)
            put(0x064A);
        else if (cp == 0x0624)
            put(0x0648);
        else if (cp >= 0x0621 && cp <= 0x064A)
            put(cp);
        else if (cp >= 0x0660 && cp <= 0x0669)
            put(cp);
        else
            put(' ');
    }
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

inline bool visionStartsWithAny(const std::string& t, std::initializer_list<const char*> roots) {
    for (const char* r : roots) {
        const std::string f = visionFold(r);
        if (t.size() >= f.size() && t.compare(0, f.size(), f) == 0)
            return true;
    }
    return false;
}

inline bool isScreenVisionRequest(const std::string& utf8) {
    const std::string f = visionFold(utf8);
    if (f.empty())
        return false;
    std::vector<std::string> toks;
    for (size_t i = 0; i < f.size();) {
        const size_t j = f.find(' ', i);
        toks.push_back(f.substr(i, j == std::string::npos ? std::string::npos : j - i));
        if (j == std::string::npos)
            break;
        i = j + 1;
    }
    auto isOneOf = [&](const std::string& t, std::initializer_list<const char*> l) {
        for (const char* w : l)
            if (t == visionFold(w))
                return true;
        return false;
    };
    bool screen = false, verb = false, blocked = false, infront = false;
    for (size_t i = 0; i < toks.size(); ++i) {
        const std::string& t = toks[i];
        // screen nouns: Arabic any form containing شاش (الشاشة، شاشتي، للشاشة، بالشاشة)، English "screen", Franco
        // "shasha"
        if (t.find(visionFold("شاش")) != std::string::npos || t == "screen" || t == "screens" || t == "shasha" ||
            t == "shashty" || t == "shashti" || t == "shashet" || t == "shashit")
            screen = true;
        // "اللي قدامي" / "الي قدامي" / "اللي قدامك": what is in front of me (the screen)
        if ((t == visionFold("قدامي") || t == visionFold("قدامى")) && i > 0 &&
            (toks[i - 1] == visionFold("اللي") || toks[i - 1] == visionFold("الي") ||
             toks[i - 1] == visionFold("ده")))
            infront = true;
        if (visionStartsWithAny(t, {"بص", "شوف", "اقر", "ترجم", "اشرح", "حلل", "وصف", "لخص", "فسر", "انظر", "شاهد",
                                    "وضح", "ايه", "ايش", "مكتوب", "فهمني"}) ||
            isOneOf(t, {"look",      "see",       "read", "explain", "translate", "describe", "analyze", "analyse",
                        "summarize", "summarise", "what", "whats",   "check",     "tell",     "bos",     "boss",
                        "shoof",     "shouf",     "shof", "ashrah",  "ashrahly",  "ashrahli", "eshrah",  "eqra",
                        "e2ra",      "iqra",      "2ra",  "tarjem",  "tarjim",    "ta2rem"}))
            verb = true;
        if (isOneOf(t, {"اقفل",       "قفل",         "اطفي",      "طفي",    "سطوع",      "brightness",
                        "resolution", "saver",       "lock",      "record", "recording", "share",
                        "sharing",    "timeout",     "off",       "صور",    "سجل",       "شارك",
                        "screenshot", "screenshots", "protector", "turn",   "mirror",    "extend"}))
            blocked = true;
    }
    if (infront && verb)
        return true;
    return screen && verb && !blocked;
}

} // namespace detail

inline std::string detail_joinTokens(const std::vector<std::string>& t) {
    std::string s;
    for (const auto& x : t)
        s += (s.empty() ? "" : " ") + x;
    return s;
}

inline ParsedIntent parse(const std::string& utf8) {
    using namespace detail;
    const Vocab& v = vocab();
    ParsedIntent r;
    r.raw   = utf8;
    r.style = detectStyle(utf8);

    // Screen vision first: it needs a screen word AND a see/read verb, so no existing command can be captured by
    // it.
    if (detail::isScreenVisionRequest(utf8)) {
        r.kind       = Kind::ScreenVision;
        r.confidence = 0.95f;
        return r;
    }

    const std::string folded = ds::detail::normalizeKey(utf8);
    const std::vector<std::string> toks =
        detail::canonicalize(ds::detail::tokenize(utf8)); // Franco / phonetic words -> vocabulary
    if (toks.empty())
        return r;

    // ---- assistant name / greeting words are noise unless they ARE the command -------------------
    std::vector<bool> consumed(toks.size(), false);
    auto isVerbToken = [&](const std::string& t) {
        return has(v.openVerbs, t) || has(v.closeVerbs, t) || has(v.cleanVerbs, t) || has(v.organizeVerbs, t) ||
               has(v.scanVerbs, t) || has(v.undoVerbs, t) || has(v.freezeVerbs, t) ||
               startsWithAny(t, v.openPrefixes) || startsWithAny(t, v.cleanPrefixes) ||
               startsWithAny(t, v.organizePrefixes) || startsWithAny(t, v.closePrefixes);
    };
    for (size_t i = 0; i < toks.size(); ++i) {
        if (!has(v.hiWords, toks[i]))
            continue;
        const bool addressed =
            (i == 0 && toks.size() > 1 &&
             (isVerbToken(toks[1]) || has(v.stopWords, toks[1]) || has(v.greetings, toks[1]))) ||
            (i > 0 &&
             (toks[i - 1] == ds::detail::normalizeKey("يا") || toks[i - 1] == "hey" || toks[i - 1] == "ok" ||
              toks[i - 1] == "okay" || toks[i - 1] == "hi" || toks[i - 1] == "yo" || toks[i - 1] == "hello"));
        if (addressed)
            consumed[i] = true;
    }

    const std::string drive = detectDrive(folded, toks, consumed);
    const AppHit app        = findApp(toks);
    const char* kfolder     = knownFolderFor(toks);

    bool hasOpen = false, hasClose = false, hasClean = false, hasOrganize = false, hasScan = false,
         hasUndo = false, hasFreeze = false, hasUnfreeze = false;
    int verbIndex = -1;
    bool findUsed = false, hasRemove = false;
    for (size_t i = 0; i < toks.size(); ++i) {
        const std::string& t = toks[i];
        const bool early =
            i < 4; // verbs appear at the start of a request; later words are usually nouns ("الشغل")
        if (consumed[i])
            continue;
        if (early && (has(v.openVerbs, t) || startsWithAny(t, v.openPrefixes))) {
            hasOpen = true;
            if (verbIndex < 0)
                verbIndex = (int)i;
        }
        if (early && has(v.findVerbs, t)) {
            hasOpen  = true;
            findUsed = true;
            if (verbIndex < 0)
                verbIndex = (int)i;
        }
        if (early && has(v.removeVerbs, t))
            hasRemove = true;
        if (early && (has(v.closeVerbs, t) || startsWithAny(t, v.closePrefixes)))
            hasClose = true;
        if (early && (has(v.cleanVerbs, t) || startsWithAny(t, v.cleanPrefixes)))
            hasClean = true;
        if (early && (has(v.organizeVerbs, t) || startsWithAny(t, v.organizePrefixes)))
            hasOrganize = true;
        if (has(v.scanVerbs, t))
            hasScan = true;
        if (early && has(v.undoVerbs, t))
            hasUndo = true;
        if (early && has(v.freezeVerbs, t))
            hasFreeze = true;
    }
    for (size_t i = 0; i < toks.size(); ++i)
        if (has(v.unfreezeWords, toks[i])) {
            // "unfreeze"/"unprotect"/"unlock" outright, or "الغي/فك" + protection noun
            if (toks[i] == "unfreeze" || toks[i] == "unprotect" || toks[i] == "unlock" || toks[i] == "unblacklist")
                hasUnfreeze = true;
            else if (containsAny(toks, v.protectNouns))
                hasUnfreeze = true;
        }

    const bool wantsFolder =
        containsAnyBare(toks, v.folderWords); // "الملفات" / "الفولدر" count too (article-insensitive)
    const bool wantsFile = containsAnyBare(toks, v.fileWords);
    r.wantsFolder        = wantsFolder;
    r.wantsFile          = wantsFile;
    r.driveLetter        = drive;
    r.knownFolder        = kfolder;
    if (hasUnfreeze)
        hasUndo = false;

    // ---- Phase-2 context words (article-insensitive) ---------------------------------------------------
    auto anyIn = [&](const std::set<std::string>& s) {
        for (size_t i = 0; i < toks.size(); ++i) {
            if (consumed[i])
                continue;
            if (has(s, toks[i]) || has(s, ds::detail::stripArabicArticle(toks[i])))
                return true;
        }
        return false;
    };
    const bool wantsApp       = anyIn(v.appWords);
    const bool ramWord        = anyIn(v.ramWords);
    const bool cpuWord        = anyIn(v.cpuWords);
    const bool countAsk       = anyIn(v.countWords);
    const bool consumeW       = anyIn(v.consumeWords);
    const bool allWordPresent = anyIn(v.allWords);
    bool negated              = false;
    for (size_t i = 0; i < toks.size() && i < 4; ++i)
        if (has(v.negWords, toks[i]))
            negated = true;
    r.wantsApp = wantsApp;

    // ---- query words = everything that is not a verb / stop word / folder word ---------------------
    auto buildQuery = [&](bool /*unused*/) {
        std::vector<std::string> q;
        for (size_t i = 0; i < toks.size(); ++i) {
            if (consumed[i])
                continue;
            const std::string& t = toks[i];
            const bool inApp     = app.app && static_cast<int>(i) >= app.start &&
                                   static_cast<int>(i) < app.start + static_cast<int>(app.len);
            if (inApp)
                continue;
            if (i < 4 && (has(v.openVerbs, t) || startsWithAny(t, v.openPrefixes) || has(v.closeVerbs, t) ||
                          startsWithAny(t, v.closePrefixes) || has(v.cleanVerbs, t) || has(v.organizeVerbs, t) ||
                          startsWithAny(t, v.organizePrefixes) || has(v.freezeVerbs, t) || has(v.undoVerbs, t) ||
                          has(v.findVerbs, t)))
                continue;
            {
                const std::string bareT = ds::detail::stripArabicArticle(t);
                if (has(v.stopWords, t) || has(v.folderWords, t) || has(v.fileWords, t) || has(v.driveWords, t) ||
                    has(v.appWords, t) || has(v.folderWords, bareT) || has(v.fileWords, bareT) ||
                    has(v.driveWords, bareT) || has(v.appWords, bareT) || has(v.allWords, t) ||
                    has(v.allWords, bareT) || (hasClose && rankOfToken(v, bareT) != 0))
                    continue;
            }
            if (has(v.hiWords, t) && i == 0)
                continue;
            if (t.size() == 1 && t[0] >= 'a' && t[0] <= 'z')
                continue;
            q.push_back(ds::detail::stripArabicArticle(t));
        }
        return q;
    };

    // ---- volume: "ارفع الصوت" / "وطي الصوت 20" / "mute" / "volume down" (offline, instant) ----------------
    {
        auto anyStripped = [&](const std::set<std::string>& set) {
            for (const auto& t : toks)
                if (has(set, t) || has(set, ds::detail::stripArabicArticle(t)))
                    return true;
            return false;
        };
        const bool noun = anyStripped(v.volumeNouns);
        const bool up = anyStripped(v.volUp), down = anyStripped(v.volDown), mute = anyStripped(v.volMute);
        const bool standalone = anyStripped(v.volStandalone);
        if ((noun && (up || down || mute)) || standalone) {
            std::string action;
            if (mute)
                action = "mute";
            else if (up && !down)
                action = "up";
            else if (down && !up)
                action = "down";
            else if (standalone)
                action = anyStripped(toSet({"louder"})) ? "up" : "down";
            if (!action.empty()) {
                r.kind         = Kind::Volume;
                r.volumeAction = action;
                for (const auto& t : toks) {
                    if (!t.empty() && t.size() <= 3 &&
                        std::all_of(t.begin(), t.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
                        r.amount = std::min(100, std::atoi(t.c_str()));
                }
                r.confidence = 0.95f;
                return r;
            }
        }
    }
    // ---- time: "كام الساعة" / "what time is it"
    // -----------------------------------------------------------------
    {
        bool timeW = false, ask = false;
        for (const auto& t : toks) {
            const std::string bare = ds::detail::stripArabicArticle(t);
            if (has(v.timeWords, t) || has(v.timeWords, bare))
                timeW = true;
            if (has(v.timeAsk, t))
                ask = true;
        }
        if (timeW && !app.app && !wantsFolder && toks.size() <= 6 && (ask || toks.size() <= 2) && !hasOrganize &&
            !hasClean) {
            r.kind       = Kind::Time;
            r.confidence = 0.9f;
            return r;
        }
    }

    // ---- Phase-2 guards and new intents ------------------------------------------------------------------
    // explicit negation of a destructive verb: "don't clean my pc" / "لا ترتب" -> never executed
    if (negated && (hasClean || hasOrganize || hasUndo || hasClose)) {
        r.missing = "negated";
        return r;
    }
    // "امسح كروم" / "uninstall chrome": this is NOT a cache clean and SWAN does not uninstall programs
    if (app.app && (hasRemove || hasClean) && !containsAny(toks, v.cleanObjects)) {
        r.missing = "uninstall";
        return r;
    }
    // "عندي كام برنامج" / "عدد البرامج الموجودة كام" / "how many programs are installed"
    if (wantsApp && countAsk && !hasOpen && !hasClose && !hasClean && !hasOrganize && !app.app) {
        r.kind       = Kind::AppCount;
        r.confidence = 0.97f;
        return r;
    }
    // "مستخدم كام رام" / "الرامات كام" / "استهلاك الرام" / "أكتر برنامج بياكل الرام"
    if ((ramWord || (consumeW && wantsApp)) && !cpuWord && !hasOpen && !hasClean && !hasClose && !hasOrganize &&
        !app.app) {
        r.kind       = Kind::RamStatus;
        r.confidence = 0.97f;
        return r;
    }

    // ---- decision order (most specific / most dangerous first) -------------------------------------
    // 0. stop listening: only when the whole utterance is short
    if (toks.size() <= 3 && containsAny(toks, v.stopListening) && !hasOpen && !hasClean && !hasOrganize) {
        r.kind       = Kind::StopListening;
        r.confidence = 0.9f;
        return r;
    }
    if (hasUnfreeze) {
        r.kind       = Kind::UnfreezeRefused;
        r.confidence = 1.0f;
        return r;
    }
    if (hasFreeze) {
        r.kind       = Kind::FreezePath;
        r.tokens     = buildQuery(false);
        r.confidence = r.tokens.empty() && drive.empty() ? 0.4f : 0.95f;
        return r;
    }
    if (hasUndo) {
        r.kind       = Kind::UndoLast;
        r.confidence = 1.0f;
        return r;
    }
    if (hasOrganize) {
        r.tokens = buildQuery(true);
        if (!r.knownFolder.empty())
            r.tokens.clear();
        r.kind = Kind::OrganizeFolder;
        if (r.knownFolder.empty() && r.tokens.empty() && drive.empty())
            r.knownFolder = "all";
        r.confidence = 0.95f;
        return r;
    }
    if (hasClean && (containsAny(toks, v.cleanObjects) || toks.size() <= 3 || !app.app)) {
        r.kind       = Kind::CleanCache;
        r.confidence = containsAny(toks, v.cleanObjects) ? 1.0f : 0.8f;
        return r;
    }
    if (hasScan && !hasOpen) {
        r.kind       = Kind::ScanPc;
        r.confidence = 0.95f;
        return r;
    }
    if (containsAny(toks, v.codingWords) && (containsAny(toks, v.modeWords) || hasOpen) && !app.app) {
        r.kind       = Kind::PrepCoding;
        r.confidence = 0.95f;
        return r;
    }
    if (hasClose && app.app) {
        r.kind       = Kind::CloseApp;
        r.appId      = app.app->id;
        r.confidence = 1.0f;
        return r;
    }
    if (hasClose && !wantsFolder && drive.empty() && r.knownFolder.empty() && !containsAny(toks, v.pcWords)) {
        // "اقفل أول برنامج" / "close the second one" (rank of the RAM top list) or "اقفل فوتوشوب" (any running
        // program by name)
        int rank = 0;
        for (const auto& t : toks) {
            const int rk = rankOfToken(v, ds::detail::stripArabicArticle(t));
            if (rk != 0)
                rank = rk;
        }
        if (rank != 0) {
            r.kind       = Kind::CloseApp;
            r.rank       = rank;
            r.confidence = 0.95f;
            return r;
        }
        r.tokens = buildQuery(false);
        if (!r.tokens.empty()) {
            r.kind       = Kind::CloseApp;
            r.appQuery   = detail_joinTokens(r.tokens);
            r.confidence = 0.85f;
            return r;
        }
        r.missing = "close";
        return r;
    }
    if (containsAny(toks, v.driveListWords) && !hasClose) {
        r.kind       = Kind::ListDrives;
        r.confidence = 0.9f;
        return r;
    }
    if (containsAny(toks, v.statusWords) &&
        (!hasOpen || (!wantsFolder && !app.app && r.knownFolder.empty() && drive.empty()))) {
        r.kind       = Kind::PcStatus;
        r.confidence = 0.9f;
        return r;
    }
    // "الجهاز عامل ايه" / "how's my pc"
    {
        const bool pcWord  = has(v.cleanObjects, ds::detail::normalizeKey("الجهاز")) &&
                             containsAny(toks, toSet({"الجهاز", "اللاب", "pc", "laptop", "computer"}));
        const bool howWord = containsAny(toks, toSet({"عامل", "ايه", "how", "hows", "doing", "ازاي"}));
        if (pcWord && howWord && !hasOpen && !hasClean) {
            r.kind       = Kind::PcStatus;
            r.confidence = 0.8f;
            return r;
        }
    }
    if (containsAny(toks, v.slowWords) && !hasOpen && !hasClean &&
        (containsAny(toks, v.pcWords) || toks.size() <= 3)) { // "الجهاز بطيء ليه" / "why is my pc slow"
        r.kind       = Kind::PcStatus;
        r.confidence = 0.75f;
        return r;
    }
    {
        static const std::vector<std::vector<std::string>> helpPhrases = {
            ds::detail::tokenize("مين انت"),        ds::detail::tokenize("انت مين"),
            ds::detail::tokenize("who are you"),    ds::detail::tokenize("what can you do"),
            ds::detail::tokenize("بتعمل ايه"),      ds::detail::tokenize("تعمل ايه"),
            ds::detail::tokenize("بتعرف تعمل ايه"), ds::detail::tokenize("تقدر تعمل ايه"),
            ds::detail::tokenize("عرفني بنفسك")};
        for (const auto& ph : helpPhrases)
            if (findSequence(toks, ph) >= 0 && !hasOpen) {
                r.kind       = Kind::Help;
                r.confidence = 0.8f;
                return r;
            }
    }
    if (hasOpen || wantsFolder || !drive.empty()) {
        if (app.app && !wantsFolder) {
            r.kind       = Kind::LaunchApp;
            r.appId      = app.app->id;
            r.confidence = 1.0f;
            return r;
        }
        r.tokens = buildQuery(true);
        if (wantsApp && !wantsFolder && drive.empty() && r.knownFolder.empty() &&
            !r.tokens.empty()) { // "شغل برنامج ديسكورد"
            r.kind       = Kind::LaunchApp;
            r.appQuery   = detail_joinTokens(r.tokens);
            r.confidence = 0.9f;
            return r;
        }
        if (!drive.empty() && r.tokens.empty() && r.knownFolder.empty()) {
            r.kind       = Kind::OpenTarget;
            r.confidence = 1.0f;
            return r;
        }
        if (!r.knownFolder.empty() || !r.tokens.empty()) {
            r.kind       = Kind::OpenTarget;
            r.confidence = r.knownFolder.empty() ? 0.85f : 1.0f;
            return r;
        }
        if (hasOpen && app.app) {
            r.kind       = Kind::LaunchApp;
            r.appId      = app.app->id;
            r.confidence = 0.9f;
            return r;
        }
        if (hasOpen && r.tokens.empty() && r.knownFolder.empty() && drive.empty())
            r.missing = findUsed
                            ? "find"
                            : (wantsApp ? "launch_app" : "open"); // bare verb: the agent asks what, and remembers
        return r;
    }
    if (app.app && toks.size() <= 3) { // bare "chrome" / "كروم"
        r.kind       = Kind::LaunchApp;
        r.appId      = app.app->id;
        r.confidence = 0.7f;
        return r;
    }
    if (containsAny(toks, v.greetings) || (containsAny(toks, v.hiWords) && toks.size() <= 2)) {
        r.kind       = Kind::Greeting;
        r.confidence = 0.8f;
        return r;
    }
    if (containsAny(toks, v.helpWords) && toks.size() <= 5) {
        r.kind       = Kind::Help;
        r.confidence = 0.7f;
        return r;
    }
    return r;
}

inline const char* kindName(Kind k) {
    switch (k) {
    case Kind::None:
        return "none";
    case Kind::OpenTarget:
        return "open_target";
    case Kind::LaunchApp:
        return "launch_app";
    case Kind::CloseApp:
        return "close_app";
    case Kind::OrganizeFolder:
        return "organize_folder";
    case Kind::CleanCache:
        return "clean_cache";
    case Kind::ScanPc:
        return "scan_pc";
    case Kind::UndoLast:
        return "undo_last";
    case Kind::PcStatus:
        return "pc_status";
    case Kind::PrepCoding:
        return "prep_coding";
    case Kind::ListDrives:
        return "list_drives";
    case Kind::FreezePath:
        return "freeze_path";
    case Kind::UnfreezeRefused:
        return "unfreeze_refused";
    case Kind::StopListening:
        return "stop_listening";
    case Kind::Greeting:
        return "greeting";
    case Kind::Help:
        return "help";
    case Kind::Volume:
        return "volume";
    case Kind::Time:
        return "time";
    case Kind::ScreenVision:
        return "screen_vision";
    case Kind::AppCount:
        return "app_count";
    case Kind::RamStatus:
        return "ram_status";
    }
    return "none";
}

// ===========================================================================
//  Follow-up helpers (multi-turn context): "لا" / "cancel", "ايوه" / "yes", and "الأول" / "second" answers
// ===========================================================================
inline bool tokensAllIn(const std::vector<std::string>& toks, const std::set<std::string>& s) {
    if (toks.empty())
        return false;
    for (const auto& t : toks)
        if (!detail::has(s, t) && !detail::has(s, ds::detail::stripArabicArticle(t)))
            return false;
    return true;
}
inline bool anyTokenIn(const std::vector<std::string>& toks, const std::set<std::string>& s) {
    for (const auto& t : toks)
        if (detail::has(s, t) || detail::has(s, ds::detail::stripArabicArticle(t)))
            return true;
    return false;
}
// "لا" / "خلاص" / "cancel" / "never mind": the user abandons the pending question
inline bool isCancelUtterance(const std::string& utf8) {
    const auto toks = ds::detail::tokenize(utf8);
    if (toks.empty() || toks.size() > 4)
        return false;
    const Vocab& v = vocab();
    return anyTokenIn(toks, v.cancelWords) && !anyTokenIn(toks, v.yesWords);
}
// "ايوه" / "اه" / "yes" / "اقفله" / "sure": a short confirmation
inline bool isAffirmativeUtterance(const std::string& utf8) {
    const auto toks = ds::detail::tokenize(utf8);
    if (toks.empty() || toks.size() > 4)
        return false;
    const Vocab& v = vocab();
    return anyTokenIn(toks, v.yesWords) && !anyTokenIn(toks, v.cancelWords);
}
// 1..3 / -1 when the utterance contains an ordinal ("الأول", "التاني", "number 2", "last"), else 0
inline int rankFromUtterance(const std::string& utf8) {
    const Vocab& v = vocab();
    int rank       = 0;
    for (const auto& t : ds::detail::tokenize(utf8)) {
        const int rk = detail::rankOfToken(v, ds::detail::stripArabicArticle(t));
        if (rk != 0)
            rank = rk;
    }
    return rank;
}

// ===========================================================================
//  Installed-programs index
//
//   * FileHashTable  : O(1) lookup by the normalised program name (key "app:<folded name>").
//   * FileTrie       : instant prefix / word completion for English names AND the Arabic spellings of well-known
//                      programs ("فوتوشوب" -> Adobe Photoshop, "ديسكورد" -> Discord, "تليجرام" -> Telegram ...).
//   * phonetic skeleton : a consonant skeleton shared by Arabic and Latin spelling ("فوتوشوب" == "photoshop" ==
//   "ftsb"),
//                      so a program is found even when its Arabic name is not in the alias table or Whisper
//                      mis-spelled it.
//   Pure C++ (no Windows): the OS scanners (Start Menu, registry, Program Files) live in SwanAgent.h and call
//   add().
// ===========================================================================
struct AppAliasName {
    const char* latin;               // lower-case English words that appear in the program's name
    std::vector<const char*> arabic; // Arabic spellings people say / Whisper writes
};

inline const std::vector<AppAliasName>& installedAppAliases() {
    static const std::vector<AppAliasName> t = {
        {"photoshop", {"فوتوشوب", "فوتوشب", "فوتو شوب"}},
        {"illustrator", {"اليستريتور", "اليستراتور", "اللستريتور", "ايلستريتور"}},
        {"premiere", {"بريمير", "بريميير", "بريمييرو"}},
        {"after effects", {"افتر افكتس", "افتر ايفكتس"}},
        {"lightroom", {"لايت روم", "لايتروم"}},
        {"acrobat", {"اكروبات", "اكروبات ريدر"}},
        {"adobe", {"ادوبي", "أدوبي"}},
        {"discord", {"ديسكورد", "ديسكرد"}},
        {"telegram", {"تيليجرام", "تليجرام", "تلجرام", "تيلجرام"}},
        {"whatsapp", {"واتساب", "واتس اب", "واتس", "واتسب"}},
        {"skype", {"سكايب", "اسكايب"}},
        {"zoom", {"زووم", "زوم"}},
        {"teams", {"تيمز", "تيمس"}},
        {"outlook", {"اوتلوك", "اوت لوك"}},
        {"onenote", {"ون نوت", "وان نوت"}},
        {"teamviewer", {"تيم فيور", "تيمفيور", "تيم فيوير"}},
        {"anydesk", {"اني ديسك", "اني دسك"}},
        {"obs", {"اوبس", "او بي اس"}},
        {"vlc", {"في ال سي"}},
        {"winrar", {"وينرار", "وين رار"}},
        {"7-zip", {"سفن زيب", "7 زيب"}},
        {"notepad++", {"نوت باد بلس", "نوتباد بلس"}},
        {"sublime", {"سابلايم", "سبلايم"}},
        {"pycharm", {"باي تشارم", "بايتشارم"}},
        {"intellij", {"انتليج", "انتيلي جيه"}},
        {"android studio", {"اندرويد ستوديو"}},
        {"visual studio", {"فيجوال ستوديو", "فيجول ستوديو"}},
        {"visual studio code", {"فيجوال ستوديو كود", "في اس كود", "vscode"}},
        {"eclipse", {"اكليبس", "ايكليبس"}},
        {"blender", {"بلندر", "بلاندر"}},
        {"unity", {"يونيتي", "يونتي"}},
        {"unreal", {"انريال", "انرييل"}},
        {"steam", {"ستيم"}},
        {"epic games", {"ايبك جيمز", "ابيك جيمز"}},
        {"battle.net", {"باتل نت"}},
        {"minecraft", {"ماين كرافت", "ماينكرافت"}},
        {"fortnite", {"فورتنايت", "فورت نايت"}},
        {"valorant", {"فالورانت", "فالورنت"}},
        {"roblox", {"روبلوكس", "روبلكس"}},
        {"spotify", {"سبوتيفاي", "سبوتفاي"}},
        {"itunes", {"ايتيونز", "ايتونز"}},
        {"nordvpn", {"نورد في بي ان"}},
        {"malwarebytes", {"مالوير بايتس"}},
        {"avast", {"افاست", "أفاست"}},
        {"kaspersky", {"كاسبرسكي", "كاسبر سكاي"}},
        {"ccleaner", {"سي كلينر", "سيكلينر"}},
        {"internet download manager", {"اي دي ام", "داونلود مانجر", "انترنت داونلود مانجر"}},
        {"utorrent", {"يو تورنت", "يوتورنت"}},
        {"qbittorrent", {"كيو بيت تورنت"}},
        {"filezilla", {"فايل زيلا", "فايلزيلا"}},
        {"putty", {"باتي"}},
        {"postman", {"بوستمان"}},
        {"docker", {"دوكر", "دوكير"}},
        {"git", {"جيت"}},
        {"python", {"بايثون", "بايتون"}},
        {"xampp", {"اكس امب", "اكسامب"}},
        {"figma", {"فيجما", "فيغما"}},
        {"canva", {"كانفا"}},
        {"slack", {"سلاك"}},
        {"notion", {"نوشن"}},
        {"dropbox", {"دروب بوكس", "دروبوكس"}},
        {"onedrive", {"ون درايف", "وان درايف"}},
        {"google drive", {"جوجل درايف"}},
        {"chrome", {"كروم", "جوجل كروم"}},
        {"edge", {"ايدج"}},
        {"firefox", {"فايرفوكس", "فاير فوكس"}},
        {"opera", {"اوبرا"}},
        {"brave", {"بريف"}},
        {"camtasia", {"كامتاسيا"}},
        {"filmora", {"فيلمورا"}},
        {"davinci resolve", {"دافنشي", "دافينشي"}},
        {"audacity", {"اوداسيتي", "اوداسيتى"}},
        {"fl studio", {"اف ال ستوديو"}},
        {"word", {"ورد"}},
        {"excel", {"اكسل", "اكسيل"}},
        {"powerpoint", {"باوربوينت", "بوربوينت"}},
        {"access", {"اكسس"}},
        {"calculator", {"الة حاسبة", "حاسبة"}},
        {"paint", {"بينت", "الرسام"}},
        {"notepad", {"نوت باد", "نوتباد", "مفكرة"}},
        {"anki", {"انكي"}},
        {"mysql", {"ماي اس كيو ال"}},
        {"matlab", {"ماتلاب"}},
        {"autocad", {"اوتوكاد", "أوتوكاد"}},
        {"solidworks", {"سوليد ووركس", "سوليدوركس"}},
        {"revit", {"ريفيت"}},
        {"sketchup", {"سكتش اب", "سكيتش اب"}},
    };
    return t;
}

namespace detail {

// Consonant skeleton shared by Arabic and Latin spelling. Vowels, h, ayn, y and inner w are dropped; p->b, v->f,
// z/ث/ذ/ص->s ...
inline std::string phoneticSkeleton(const std::string& utf8) {
    std::string out;
    auto emit = [&](char c) {
        if (out.empty() || out.back() != c)
            out.push_back(c);
    };
    const std::vector<uint32_t> cps = ds::detail::decodeUtf8(ds::detail::normalizeKey(utf8));
    bool wordStart                  = true;
    for (size_t i = 0; i < cps.size(); ++i) {
        const uint32_t c  = cps[i];
        const uint32_t n  = i + 1 < cps.size() ? cps[i + 1] : 0;
        const uint32_t n2 = i + 2 < cps.size() ? cps[i + 2] : 0;
        if (c < 0x80) {
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
                wordStart = true;
                continue;
            }
            const char ch = static_cast<char>(c);
            switch (ch) {
            case 'p':
                if (n == 'h') {
                    emit('f');
                    ++i;
                } else
                    emit('b');
                break;
            case 'c':
                if (n == 'h') {
                    emit(n2 == 'r' ? 'k' : 's');
                    ++i;
                } else if (n == 'e' || n == 'i' || n == 'y')
                    emit('s');
                else
                    emit('k');
                break;
            case 's':
                if (n == 'h')
                    ++i;
                emit('s');
                break;
            case 't':
                if (n == 'h')
                    ++i;
                emit('t');
                break;
            case 'k':
                if (n == 'h')
                    ++i;
                emit('k');
                break;
            case 'g':
            case 'j':
                emit('g');
                break;
            case 'q':
                emit('k');
                break;
            case 'v':
            case 'f':
                emit('f');
                break;
            case 'z':
                emit('s');
                break;
            case 'x':
                emit('k');
                emit('s');
                break;
            case 'w':
                if (wordStart)
                    emit('w');
                break;
            case 'b':
            case 'd':
            case 'l':
            case 'm':
            case 'n':
            case 'r':
                emit(ch);
                break;
            default:
                break; // vowels, y, h, digits
            }
        } else {
            switch (c) {
            case 0x0628:
                emit('b');
                break;
            case 0x062A:
            case 0x0637:
                emit('t');
                break;
            case 0x062B:
            case 0x0630:
            case 0x0632:
            case 0x0633:
            case 0x0634:
            case 0x0635:
            case 0x0638:
                emit('s');
                break;
            case 0x062C:
            case 0x063A:
                emit('g');
                break;
            case 0x062E:
            case 0x0642:
            case 0x0643:
                emit('k');
                break;
            case 0x062F:
            case 0x0636:
                emit('d');
                break;
            case 0x0631:
                emit('r');
                break;
            case 0x0641:
                emit('f');
                break;
            case 0x0644:
                emit('l');
                break;
            case 0x0645:
                emit('m');
                break;
            case 0x0646:
                emit('n');
                break;
            case 0x0648:
                if (wordStart)
                    emit('w');
                break;
            case 0x06AF:
                emit('g');
                break;
            case 0x067E:
                emit('b');
                break;
            case 0x06A4:
                emit('f');
                break;
            case 0x0686:
                emit('s');
                break;
            default:
                break; // alef, hamza, ya, ha, ha-hae, ayn ...
            }
        }
        wordStart = false;
    }
    return out;
}

inline double editSimilarity(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty())
        return 0.0;
    std::vector<size_t> prev(b.size() + 1), cur(b.size() + 1);
    for (size_t j = 0; j <= b.size(); ++j)
        prev[j] = j;
    for (size_t i = 1; i <= a.size(); ++i) {
        cur[0] = i;
        for (size_t j = 1; j <= b.size(); ++j)
            cur[j] = (std::min)({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (a[i - 1] == b[j - 1] ? 0u : 1u)});
        std::swap(prev, cur);
    }
    return 1.0 - static_cast<double>(prev[b.size()]) / static_cast<double>((std::max)(a.size(), b.size()));
}

} // namespace detail

// Entries that are in the registry / Start Menu but are not programs the user would ask for.
inline bool isNoiseAppName(const std::string& utf8) {
    const std::string n = ds::detail::normalizeKey(utf8);
    if (n.empty())
        return true;
    static const char* contains[] = {
        "uninstall",       "readme",    "read me",    "release notes",        "documentation",   "web site",
        "website",         "changelog", "user guide", "getting started",      "redistributable", "update for",
        "security update", "hotfix",    "vcredist",   "microsoft visual c++", "driver package",  "(kb"};
    for (const char* c : contains)
        if (n.find(c) != std::string::npos)
            return true;
    return n == "help" || n == "manual" || n == "license" || n == "support" || n == "setup" || n == "install" ||
           n == "update";
}

struct AppMatch {
    std::string name;
    std::wstring launch; // exe / lnk path to ShellExecute (empty = listed but no launch target was found)
    std::string source;  // "lnk" | "reg" | "dir"
    double score = 0.0;
};

class InstalledAppIndex {
  public:
    InstalledAppIndex() : table_(2048) {}
    InstalledAppIndex(const InstalledAppIndex&)            = delete;
    InstalledAppIndex& operator=(const InstalledAppIndex&) = delete;

    // Adds a program; the same program coming from the Start Menu, the registry and Program Files is stored once.
    // O(L).
    bool add(const std::string& displayName, const std::wstring& launch, const std::string& source) {
        std::string disp = displayName;
        while (!disp.empty() && (disp.back() == ' ' || disp.back() == '\t'))
            disp.pop_back();
        size_t s = 0;
        while (s < disp.size() && (disp[s] == ' ' || disp[s] == '\t'))
            ++s;
        disp.erase(0, s);
        if (disp.empty() || isNoiseAppName(disp))
            return false;
        const auto toks = ds::detail::tokenize(disp);
        if (toks.empty())
            return false;
        std::string key;
        for (const auto& t : toks)
            key += (key.empty() ? "" : " ") + t;
        const std::wstring wkey = L"app:" + ds::detail::utf8ToWide(key);
        if (ds::FileRecord* old = table_.find(wkey)) {
            if (launchOf(*old).empty() && !launch.empty())
                old->origin = source + "|" + ds::detail::wideToUtf8(launch); // upgrade a bare entry
            return false;
        }
        ds::FileRecord rec;
        rec.fullPath      = wkey;
        rec.category      = disp;
        rec.origin        = source + "|" + ds::detail::wideToUtf8(launch);
        rec.vertexKind    = ds::VertexKind::App;
        bool isNew        = false;
        ds::FileRecord* p = table_.upsert(rec, &isNew);
        trie_.insert(disp, p);
        for (const auto& al :
             installedAppAliases()) { // Arabic spellings of well-known programs also point to this record
            const auto lt = ds::detail::tokenize(al.latin);
            bool all      = !lt.empty();
            for (const auto& w : lt)
                if (std::find(toks.begin(), toks.end(), w) == toks.end() && key.find(w) == std::string::npos) {
                    all = false;
                    break;
                }
            if (!all)
                continue;
            for (const char* ar : al.arabic)
                trie_.insert(ar, p);
        }
        Entry e;
        e.name     = disp;
        e.key      = key;
        e.skeleton = detail::phoneticSkeleton(disp);
        for (const auto& t : toks)
            e.tokenSkeletons.push_back(detail::phoneticSkeleton(t));
        e.rec = p;
        entries_.push_back(std::move(e));
        return true;
    }

    size_t size() const { return entries_.size(); }
    size_t launchableCount() const {
        size_t n = 0;
        for (const auto& e : entries_)
            if (!launchOf(*e.rec).empty())
                ++n;
        return n;
    }

    // Best matches for what the user said ("photoshop", "فوتوشوب", "ديسكورد", "visual studio"). Highest score
    // first.
    // >= 0.9 : exact name / exact word / same pronunciation  ->  safe to launch immediately
    // 0.7-0.9: partial or phonetic match                      ->  ask "تقصد ...؟"
    std::vector<AppMatch> find(const std::string& query, size_t maxResults = 5) const {
        std::vector<AppMatch> out;
        const Vocab& v = vocab();
        std::vector<std::string> qt;
        for (const auto& t : ds::detail::tokenize(query)) {
            const std::string bare = ds::detail::stripArabicArticle(t);
            if (detail::has(v.appWords, t) || detail::has(v.appWords, bare) || detail::has(v.openVerbs, t) ||
                detail::has(v.findVerbs, t) || detail::has(v.stopWords, t))
                continue;
            qt.push_back(bare);
        }
        if (qt.empty() || entries_.empty())
            return out;
        std::string qKey;
        for (const auto& t : qt)
            qKey += (qKey.empty() ? "" : " ") + t;

        std::map<const ds::FileRecord*, double> best;
        auto bump = [&](const ds::FileRecord* r, double s) {
            auto it = best.find(r);
            if (it == best.end() || it->second < s)
                best[r] = s;
        };
        if (const ds::FileRecord* r = table_.find(L"app:" + ds::detail::utf8ToWide(qKey)))
            bump(r, 1.0); // O(1) exact

        std::map<const ds::FileRecord*, std::pair<size_t, double>>
            credit; // record -> (words matched, summed credit)
        for (const auto& t : qt) {
            std::set<const ds::FileRecord*> exact, pref;
            for (const ds::FileRecord* r : trie_.searchExact(t))
                exact.insert(r);
            const bool ascii = std::all_of(t.begin(), t.end(), [](unsigned char c) { return c < 0x80; });
            if (t.size() >=
                (ascii ? 4u : 6u)) // >= 4 Latin / 3 Arabic letters: prefix completion ("photosh", "ديسك")
                for (const ds::FileRecord* r : trie_.searchPrefix(t, 40))
                    if (!exact.count(r))
                        pref.insert(r);
            for (const ds::FileRecord* r : exact) {
                credit[r].first += 1;
                credit[r].second += 1.0;
            }
            for (const ds::FileRecord* r : pref) {
                credit[r].first += 1;
                credit[r].second += 0.8;
            }
        }
        for (const auto& kv : credit) {
            double s = 0.0;
            if (kv.second.first >= qt.size())
                s = kv.second.second >= static_cast<double>(qt.size()) - 0.001 ? 0.97 : 0.84;
            else
                s = 0.5 * kv.second.second / static_cast<double>(qt.size());
            const Entry* e = entryFor(kv.first);
            if (e && s >= 0.84) {
                // prefer the shortest name, and the full product over "Elements / Lite / Trial" editions
                const size_t extra =
                    e->tokenSkeletons.size() > qt.size() ? e->tokenSkeletons.size() - qt.size() : 0;
                s -= 0.01 * static_cast<double>((std::min)(extra, static_cast<size_t>(5)));
                static const char* editions[] = {"elements", "express", "lite",      "trial",
                                                 "beta",     "preview", "installer", "updater"};
                for (const char* w : editions)
                    if (e->key.find(w) != std::string::npos) {
                        s -= 0.03;
                        break;
                    }
            }
            bump(kv.first, s);
        }

        std::string qSk;
        for (const auto& t : qt)
            qSk += detail::phoneticSkeleton(t);
        if (qSk.size() >= 3) { // same pronunciation across Arabic / English spelling
            for (const auto& e : entries_) {
                double sim = detail::editSimilarity(qSk, e.skeleton);
                if (qt.size() == 1)
                    for (const auto& ts : e.tokenSkeletons)
                        sim = (std::max)(sim, ts.size() >= 3 ? detail::editSimilarity(qSk, ts) : 0.0);
                if (sim >= 0.84)
                    bump(e.rec, 0.9 * sim);
            }
        }
        std::vector<std::pair<double, const Entry*>> ranked;
        for (const auto& kv : best)
            if (const Entry* e = entryFor(kv.first))
                ranked.push_back({kv.second, e});
        std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
            if (std::fabs(a.first - b.first) > 1e-9)
                return a.first > b.first;
            return a.second->name.size() < b.second->name.size();
        });
        for (size_t i = 0; i < ranked.size() && out.size() < maxResults; ++i) {
            AppMatch m;
            m.name   = ranked[i].second->name;
            m.launch = launchOf(*ranked[i].second->rec);
            m.source = sourceOf(*ranked[i].second->rec);
            m.score  = ranked[i].first;
            out.push_back(std::move(m));
        }
        return out;
    }

    // Autocomplete names for a typed / spoken prefix.
    std::vector<std::string> complete(const std::string& prefix, size_t maxResults = 8) const {
        std::vector<std::string> out;
        for (const ds::FileRecord* r : trie_.searchPrefix(prefix, maxResults * 3)) {
            out.push_back(r->category);
            if (out.size() >= maxResults)
                break;
        }
        return out;
    }

    std::vector<std::string> names() const {
        std::vector<std::string> n;
        n.reserve(entries_.size());
        for (const auto& e : entries_)
            n.push_back(e.name);
        return n;
    }

  private:
    struct Entry {
        std::string name, key, skeleton;
        std::vector<std::string> tokenSkeletons;
        ds::FileRecord* rec = nullptr;
    };
    static std::wstring launchOf(const ds::FileRecord& r) {
        const size_t bar = r.origin.find('|');
        return bar == std::string::npos ? std::wstring() : ds::detail::utf8ToWide(r.origin.substr(bar + 1));
    }
    static std::string sourceOf(const ds::FileRecord& r) {
        const size_t bar = r.origin.find('|');
        return bar == std::string::npos ? r.origin : r.origin.substr(0, bar);
    }
    const Entry* entryFor(const ds::FileRecord* r) const {
        for (const auto& e : entries_)
            if (e.rec == r)
                return &e;
        return nullptr;
    }
    ds::FileHashTable table_;
    ds::FileTrie trie_;
    std::vector<Entry> entries_;
};

} // namespace swan::intent
