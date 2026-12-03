#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace swan::loc {
inline std::vector<uint32_t> utf8ToCodepoints(const std::string& s) {
    std::vector<uint32_t> out;
    size_t i = 0;
    while (i < s.size()) {
        uint8_t c = static_cast<uint8_t>(s[i]);
        if (c < 0x80) {
            out.push_back(c);
            ++i;
        } else if ((c >> 5) == 0x6 && i + 1 < s.size()) {
            out.push_back(((c & 0x1F) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3F));
            i += 2;
        } else if ((c >> 4) == 0xE && i + 2 < s.size()) {
            out.push_back(((c & 0x0F) << 12) | ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 6) |
                          (static_cast<uint8_t>(s[i + 2]) & 0x3F));
            i += 3;
        } else if ((c >> 3) == 0x1E && i + 3 < s.size()) {
            out.push_back(((c & 0x07) << 18) | ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 12) |
                          ((static_cast<uint8_t>(s[i + 2]) & 0x3F) << 6) |
                          (static_cast<uint8_t>(s[i + 3]) & 0x3F));
            i += 4;
        } else
            ++i;
    }
    return out;
}
inline std::string codepointsToUtf8(const std::vector<uint32_t>& cps) {
    std::string out;
    for (uint32_t cp : cps) {
        if (cp < 0x80)
            out.push_back(static_cast<char>(cp));
        else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}
struct ArabicForms {
    uint32_t isolated, finalForm, initialForm, medialForm;
    bool connectsNext;
};
inline const std::unordered_map<uint32_t, ArabicForms>& arabicTable() {
    static const std::unordered_map<uint32_t, ArabicForms> t = {
        {0x0621, {0xFE80, 0xFE80, 0xFE80, 0xFE80, false}}, {0x0622, {0xFE81, 0xFE82, 0xFE81, 0xFE82, false}},
        {0x0623, {0xFE83, 0xFE84, 0xFE83, 0xFE84, false}}, {0x0624, {0xFE85, 0xFE86, 0xFE85, 0xFE86, false}},
        {0x0625, {0xFE87, 0xFE88, 0xFE87, 0xFE88, false}}, {0x0626, {0xFE89, 0xFE8A, 0xFE8B, 0xFE8C, true}},
        {0x0627, {0xFE8D, 0xFE8E, 0xFE8D, 0xFE8E, false}}, {0x0628, {0xFE8F, 0xFE90, 0xFE91, 0xFE92, true}},
        {0x0629, {0xFE93, 0xFE94, 0xFE93, 0xFE94, false}}, {0x062A, {0xFE95, 0xFE96, 0xFE97, 0xFE98, true}},
        {0x062B, {0xFE99, 0xFE9A, 0xFE9B, 0xFE9C, true}},  {0x062C, {0xFE9D, 0xFE9E, 0xFE9F, 0xFEA0, true}},
        {0x062D, {0xFEA1, 0xFEA2, 0xFEA3, 0xFEA4, true}},  {0x062E, {0xFEA5, 0xFEA6, 0xFEA7, 0xFEA8, true}},
        {0x062F, {0xFEA9, 0xFEAA, 0xFEA9, 0xFEAA, false}}, {0x0630, {0xFEAB, 0xFEAC, 0xFEAB, 0xFEAC, false}},
        {0x0631, {0xFEAD, 0xFEAE, 0xFEAD, 0xFEAE, false}}, {0x0632, {0xFEAF, 0xFEB0, 0xFEAF, 0xFEB0, false}},
        {0x0633, {0xFEB1, 0xFEB2, 0xFEB3, 0xFEB4, true}},  {0x0634, {0xFEB5, 0xFEB6, 0xFEB7, 0xFEB8, true}},
        {0x0635, {0xFEB9, 0xFEBA, 0xFEBB, 0xFEBC, true}},  {0x0636, {0xFEBD, 0xFEBE, 0xFEBF, 0xFEC0, true}},
        {0x0637, {0xFEC1, 0xFEC2, 0xFEC3, 0xFEC4, true}},  {0x0638, {0xFEC5, 0xFEC6, 0xFEC7, 0xFEC8, true}},
        {0x0639, {0xFEC9, 0xFECA, 0xFECB, 0xFECC, true}},  {0x063A, {0xFECD, 0xFECE, 0xFECF, 0xFED0, true}},
        {0x0641, {0xFED1, 0xFED2, 0xFED3, 0xFED4, true}},  {0x0642, {0xFED5, 0xFED6, 0xFED7, 0xFED8, true}},
        {0x0643, {0xFED9, 0xFEDA, 0xFEDB, 0xFEDC, true}},  {0x0644, {0xFEDD, 0xFEDE, 0xFEDF, 0xFEE0, true}},
        {0x0645, {0xFEE1, 0xFEE2, 0xFEE3, 0xFEE4, true}},  {0x0646, {0xFEE5, 0xFEE6, 0xFEE7, 0xFEE8, true}},
        {0x0647, {0xFEE9, 0xFEEA, 0xFEEB, 0xFEEC, true}},  {0x0648, {0xFEED, 0xFEEE, 0xFEED, 0xFEEE, false}},
        {0x0649, {0xFEEF, 0xFEF0, 0xFEEF, 0xFEF0, false}}, {0x064A, {0xFEF1, 0xFEF2, 0xFEF3, 0xFEF4, true}}};
    return t;
}
inline bool isArabicCp(uint32_t cp) {
    return (cp >= 0x0600 && cp <= 0x06FF) || (cp >= 0xFE70 && cp <= 0xFEFF);
}
inline std::string shapeForImGui(const std::string& utf8Text) {
    auto cps       = utf8ToCodepoints(utf8Text);
    bool hasArabic = false;
    for (uint32_t cp : cps)
        if (isArabicCp(cp)) {
            hasArabic = true;
            break;
        }
    if (!hasArabic)
        return utf8Text;
    const auto& tab = arabicTable();
    std::vector<uint32_t> shaped;
    shaped.reserve(cps.size());
    for (size_t i = 0; i < cps.size(); ++i) {
        uint32_t cur = cps[i];
        if (cur >= 0x064B && cur <= 0x065F)
            continue;
        auto it = tab.find(cur);
        if (it == tab.end()) {
            shaped.push_back(cur);
            continue;
        }
        bool prevConn = (i > 0 && tab.count(cps[i - 1]) && tab.at(cps[i - 1]).connectsNext);
        if (cur == 0x0644 && i + 1 < cps.size()) {
            uint32_t nxt = cps[i + 1];
            if (nxt == 0x0627) {
                shaped.push_back(prevConn ? 0xFEFC : 0xFEFB);
                ++i;
                continue;
            }
            if (nxt == 0x0623) {
                shaped.push_back(prevConn ? 0xFEF8 : 0xFEF7);
                ++i;
                continue;
            }
            if (nxt == 0x0625) {
                shaped.push_back(prevConn ? 0xFEFA : 0xFEF9);
                ++i;
                continue;
            }
            if (nxt == 0x0622) {
                shaped.push_back(prevConn ? 0xFEF6 : 0xFEF5);
                ++i;
                continue;
            }
        }
        bool nextConn = (i + 1 < cps.size() && tab.count(cps[i + 1]));
        if (prevConn && nextConn && it->second.connectsNext)
            shaped.push_back(it->second.medialForm);
        else if (prevConn)
            shaped.push_back(it->second.finalForm);
        else if (nextConn && it->second.connectsNext)
            shaped.push_back(it->second.initialForm);
        else
            shaped.push_back(it->second.isolated);
    }
    std::reverse(shaped.begin(), shaped.end());
    size_t i = 0;
    while (i < shaped.size()) {
        if (!isArabicCp(shaped[i]) && shaped[i] != ' ') {
            size_t j = i;
            while (j < shaped.size() && !isArabicCp(shaped[j]) && shaped[j] != ' ')
                ++j;
            std::reverse(shaped.begin() + (std::ptrdiff_t)i, shaped.begin() + (std::ptrdiff_t)j);
            i = j;
        } else
            ++i;
    }
    return codepointsToUtf8(shaped);
}
inline std::string tr(const std::string& en, const std::string& ar, bool arabicMode) {
    return arabicMode ? shapeForImGui(ar) : en;
}
} // namespace swan::loc
