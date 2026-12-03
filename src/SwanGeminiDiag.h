// ============================================================================
//  SwanGeminiDiag.h  -  Project SWAN : pure (no Windows / no network) Gemini helpers
//
//   * ErrorKind + classifyHttp(): turns an HTTP status / Google error message into a category,
//     so the UI can say "your key is invalid" vs "quota used up" vs "no internet" instead of a
//     generic "can't reach".
//   * errorMessage(): the user-facing sentence in English / Egyptian Arabic / MSA (lang = 0 / 1 / 2,
//     the same order as swan::intent::Style).
//   * sanitizeKey(): accepts what people really paste (quotes, "GEMINI_API_KEY=...", BOM, trailing
//     newline) and returns the bare key, or "" when it cannot be a Gemini key.
//
//  Header-only, C++17, unit-tested natively (tools/swan_voice_test.cpp).
// ============================================================================
#pragma once

#include <cctype>
#include <cstdint>
#include <string>

namespace swan::ai {

enum class ErrorKind : uint8_t {
    None,
    NoKey,
    InvalidKey,       // 400 API_KEY_INVALID / 401
    PermissionDenied, // 403 (key rejected, API not enabled, key restricted)
    Blocked,          // region / location not supported
    Quota,            // 429
    Network,          // DNS / connect / TLS
    Timeout,
    Server,      // 5xx
    BadRequest,  // other 400
    NoModel,     // 404
    BadResponse, // not JSON / unexpected shape
    Other
};

inline std::string lowerAscii(std::string s) {
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
inline bool containsCI(const std::string& hay, const char* needle) {
    return lowerAscii(hay).find(needle) != std::string::npos;
}

inline ErrorKind classifyHttp(int status, const std::string& googleMessage) {
    const std::string m = lowerAscii(googleMessage);
    auto has            = [&](const char* n) { return m.find(n) != std::string::npos; };
    if (status == 400) {
        if (has("api key") || has("api_key"))
            return ErrorKind::InvalidKey;
        if (has("location is not supported") || has("user location"))
            return ErrorKind::Blocked;
        return ErrorKind::BadRequest;
    }
    if (status == 401)
        return ErrorKind::InvalidKey;
    if (status == 403) {
        if (has("location") || has("region") || has("country"))
            return ErrorKind::Blocked;
        if (has("api key") || has("api_key") || has("expired"))
            return ErrorKind::InvalidKey;
        return ErrorKind::PermissionDenied;
    }
    if (status == 404)
        return ErrorKind::NoModel;
    if (status == 429)
        return ErrorKind::Quota;
    if (status == 408)
        return ErrorKind::Timeout;
    if (status >= 500 && status <= 599)
        return ErrorKind::Server;
    return ErrorKind::Other;
}

// lang: 0 = English, 1 = Egyptian Arabic, 2 = Modern Standard Arabic
inline std::string errorMessage(ErrorKind k, int lang) {
    struct M {
        const char* en;
        const char* eg;
        const char* msa;
    };
    M m{"", "", ""};
    switch (k) {
    case ErrorKind::None:
        return {};
    case ErrorKind::NoKey:
        m = {"No Gemini API key is saved yet. Open Settings and paste your key once - SWAN keeps it permanently.",
             "لسه مفيش مفتاح Gemini متسجّل. افتح الإعدادات والصق المفتاح مرة واحدة وسوان هيفتكره على طول.",
             "لا يوجد مفتاح Gemini محفوظ بعد. افتح الإعدادات والصق المفتاح مرة واحدة وسيبقى محفوظًا."};
        break;
    case ErrorKind::InvalidKey:
        m = {"Google rejected the API key (invalid or expired). Create a new key at aistudio.google.com and paste "
             "it in Settings.",
             "جوجل رفضت المفتاح (غلط أو منتهي). اعمل مفتاح جديد من aistudio.google.com والصقه في الإعدادات.",
             "رفضت جوجل مفتاح API (غير صالح أو منتهي). أنشئ مفتاحًا جديدًا من aistudio.google.com والصقه في "
             "الإعدادات."};
        break;
    case ErrorKind::PermissionDenied:
        m = {"Google says this key has no permission for Gemini (the Generative Language API may be disabled or "
             "the key is restricted).",
             "جوجل بتقول إن المفتاح ده معندوش صلاحية لـ Gemini (يمكن الـ API مقفول أو المفتاح عليه قيود).",
             "تفيد جوجل بأن هذا المفتاح لا يملك صلاحية استخدام Gemini (قد تكون الواجهة معطلة أو المفتاح مقيّد)."};
        break;
    case ErrorKind::Blocked:
        m = {"Gemini isn't available from this location or network (region block). Try another network or a VPN.",
             "Gemini مش متاح من المكان أو الشبكة دي (حظر إقليمي). جرّب شبكة تانية أو VPN.",
             "خدمة Gemini غير متاحة من هذا الموقع أو الشبكة (حظر إقليمي). جرّب شبكة أخرى أو VPN."};
        break;
    case ErrorKind::Quota:
        m = {"Gemini's usage limit was reached (free-tier quota). Wait a minute, or enable billing for the key.",
             "وصلنا لحد الاستخدام المسموح في Gemini (الكوتة المجانية). استنى دقيقة أو فعّل الفوترة للمفتاح.",
             "تم بلوغ حد الاستخدام في Gemini (الحصة المجانية). انتظر دقيقة أو فعّل الفوترة للمفتاح."};
        break;
    case ErrorKind::Network:
        m = {"I can't reach Google right now - check your internet connection (or a firewall/proxy blocking "
             "generativelanguage.googleapis.com).",
             "مش قادر أوصل لجوجل دلوقتي. اتأكد من النت (أو إن فيه فايروول أو بروكسي قافل "
             "generativelanguage.googleapis.com).",
             "لا أستطيع الاتصال بجوجل الآن. تحقق من اتصال الإنترنت (أو من جدار حماية أو وكيل يحجب "
             "generativelanguage.googleapis.com)."};
        break;
    case ErrorKind::Timeout:
        m = {"Google took too long to answer. The connection may be slow - try again.",
             "جوجل اتأخرت في الرد. النت يمكن بطيء، جرّب تاني.",
             "تأخرت جوجل في الرد. قد يكون الاتصال بطيئًا، حاول مرة أخرى."};
        break;
    case ErrorKind::Server:
        m = {"Google's Gemini servers are busy right now. Try again in a moment.",
             "سيرفرات Gemini مشغولة دلوقتي. جرّب تاني بعد شوية.",
             "خوادم Gemini مشغولة حاليًا. حاول مجددًا بعد قليل."};
        break;
    case ErrorKind::BadRequest:
        m = {"Gemini couldn't process that request.", "Gemini معرفش يعالج الطلب ده.",
             "تعذر على Gemini معالجة هذا الطلب."};
        break;
    case ErrorKind::NoModel:
        m = {"The Gemini model isn't available for this key.", "موديل Gemini مش متاح للمفتاح ده.",
             "نموذج Gemini غير متاح لهذا المفتاح."};
        break;
    case ErrorKind::BadResponse:
        m = {"Gemini sent back something I couldn't read.", "Gemini رجّع رد معرفتش أقراه.",
             "أعاد Gemini ردًا لم أستطع قراءته."};
        break;
    case ErrorKind::Other:
        m = {"Gemini returned an error.", "Gemini رجّع خطأ.", "أعاد Gemini خطأً."};
        break;
    }
    return lang == 1 ? m.eg : lang == 2 ? m.msa : m.en;
}

// Returns the bare key or "" when the text cannot be a Gemini key (length 20..120; letters, digits, '_', '-',
// '.').
inline std::string sanitizeKey(const std::string& raw) {
    std::string s = raw;
    if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF && static_cast<unsigned char>(s[1]) == 0xBB &&
        static_cast<unsigned char>(s[2]) == 0xBF) {
        s.erase(0, 3);
    }
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n' || s[a] == '"' || s[a] == '\''))
        ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n' ||
                     s[b - 1] == '"' || s[b - 1] == '\''))
        --b;
    s               = s.substr(a, b - a);
    const size_t eq = s.find('=');
    if (eq != std::string::npos && eq < 20) {
        s = s.substr(eq + 1);
        while (!s.empty() && (s.front() == ' ' || s.front() == '"' || s.front() == '\''))
            s.erase(s.begin());
        while (!s.empty() && (s.back() == ' ' || s.back() == '"' || s.back() == '\''))
            s.pop_back();
    }
    if (s.size() < 25 || s.size() > 128)
        return {};
    for (unsigned char ch : s) {
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                        ch == '-' || ch == '_' || ch == '.';
        if (!ok)
            return {};
    }
    if (s.rfind("AIza", 0) != 0 && s.rfind("AQ.", 0) != 0)
        return {};
    return s;
}

} // namespace swan::ai
