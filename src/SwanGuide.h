// ============================================================================
//  SwanGuide.h  -  "How SWAN works" panel with safe, live "Try it yourself" demos
// ============================================================================
#pragma once

#include "SwanAgent.h"
#include "SwanLocalization.h"

#include <imgui.h>

#include <filesystem>
#include <fstream>
#include <string>

namespace swan::guide {

namespace fs = std::filesystem;

inline void paragraph(const std::string& logical, bool arabic, const ImVec4& col) {
    const std::string shaped = arabic ? loc::shapeForImGui(logical) : logical;
    if (!arabic) {
        ImGui::PushStyleColor(ImGuiCol_Text, col);
        ImGui::TextWrapped("%s", shaped.c_str());
        ImGui::PopStyleColor();
        return;
    }
    // Arabic: wrap the LOGICAL text word by word, shape each line, right-align it
    const float width = ImGui::GetContentRegionAvail().x;
    std::vector<std::string> words;
    std::string cur;
    for (char c : logical) {
        if (c == ' ') {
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
        const std::string s = loc::shapeForImGui(line);
        const float w       = ImGui::CalcTextSize(s.c_str()).x;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, width - w));
        ImGui::TextColored(col, "%s", s.c_str());
        line.clear();
    };
    for (const auto& w : words) {
        const std::string trial = line.empty() ? w : line + " " + w;
        if (!line.empty() && ImGui::CalcTextSize(loc::shapeForImGui(trial).c_str()).x > width) {
            flush();
            line = w;
        } else
            line = trial;
    }
    flush();
}

inline void renderGuidePanel(bool arabic, std::string& statusBanner) {
    const ImVec4 cyan(0.0f, 0.94f, 1.0f, 1.0f), dim(0.72f, 0.80f, 0.88f, 1.0f), crimson(1.0f, 0.0f, 0.33f, 1.0f);
    auto T  = [&](const char* en, const char* ar) { return loc::tr(en, ar, arabic); };
    auto Lg = [&](const char* en, const char* ar) {
        return std::string(arabic ? ar : en);
    }; // logical (unshaped) text for banners

    ImGui::TextColored(cyan, "%s", T("HOW SWAN WORKS", "إزاي تستخدم سوان؟").c_str());
    ImGui::Separator();
    ImGui::Spacing();

    paragraph(arabic ? "سوان (Cygnus X-1) هو مساعد ذكي بيتحكم في جهازك زي جارفيس: بتقوله بصوتك أو كتابة \"افتحلي "
                       "فولدر الكلية\" أو \"نضفلي الجهاز\" فينفذ فورًا من غير ما يسألك على كل خطوة. أي حاجة "
                       "بيحركها بترجع بكلمة \"تراجع\"."
                     : "SWAN (Cygnus X-1) is an autonomous Windows copilot. Say or type \"open my university "
                       "folder\" or \"clean my PC\" and it just does it - no step-by-step confirmations. "
                       "Everything it moves can be undone by saying \"undo\".",
              arabic, dim);
    ImGui::Spacing();
    paragraph(arabic ? "المناطق المحمية: انت بتختار فولدرات أو درايفات أو ملفات سوان ممنوع يدخلها. بتفضل مكانها "
                       "بالظبط على C: أو D: - مش بتتنقل ولا بتتخبى. وحتى لو غيّرت اسمها أو نقلتها من الـ Explorer، "
                       "التجميد بيتبعها لأن سوان بيحفظ رقم الملف في NTFS."
                     : "Protected Zones: you choose folders, drives or files SWAN may never enter. They stay "
                       "exactly where they are on C: or D: - nothing is moved or hidden. Even if you rename or "
                       "move them in Explorer, the freeze follows them because SWAN remembers their NTFS file ID.",
              arabic, dim);
    ImGui::Spacing();

    ImGui::TextColored(cyan, "%s", T("Things you can say", "جرّب تقول").c_str());
    const char* examples[][2] = {{"open my university folder", "هات ملفات الكلية"},
                                 {"organize my desktop", "رتبلي الديسكتوب"},
                                 {"clean up my junk", "نضفلي الجهاز"},
                                 {"launch Chrome", "افتح كروم"},
                                 {"how's my PC doing?", "الجهاز عامل ايه"},
                                 {"undo that", "تراجع"}};
    for (const auto& e : examples) {
        const std::string line = std::string("-  ") + (arabic ? e[1] : e[0]);
        paragraph(line, arabic, ImVec4(0.85f, 0.95f, 1.0f, 1.0f));
    }
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextColored(cyan, "%s", T("Try it live (safe demos)", "جرّب بنفسك (تجارب آمنة)").c_str());
    ImGui::Spacing();

    const ImVec2 bsz(330, 38);
    if (ImGui::Button((T("Demo 1: PC status", "تجربة 1: حالة الجهاز") + "##g1").c_str(), bsz)) {
        agent::Agent().submit(arabic ? "الجهاز عامل ايه" : "how's my pc doing", false);
        statusBanner =
            Lg("Asked SWAN for the PC status - see the chat.", "سألت سوان عن حالة الجهاز - بص على المحادثة.");
    }
    ImGui::SameLine();
    if (ImGui::Button((T("Demo 2: Open Downloads", "تجربة 2: افتح التنزيلات") + "##g2").c_str(), bsz)) {
        agent::Agent().submit(arabic ? "افتح التنزيلات" : "open downloads", false);
        statusBanner = Lg("Asked SWAN to open Downloads.", "طلبت من سوان يفتح التنزيلات.");
    }

    if (ImGui::Button((T("Demo 3: Protected Zone", "تجربة 3: منطقة محمية") + "##g3").c_str(), bsz)) {
        const fs::path demo = fs::temp_directory_path() / L"swan_guide_zone_demo";
        std::error_code ec;
        fs::create_directories(demo, ec);
        {
            std::ofstream(demo / L"private_note.txt") << "demo";
        }
        const auto added = security::Security().blacklistAdd(demo);
        const bool denied =
            security::Security().authorize(demo / L"private_note.txt", security::AccessIntent::Enumerate, true) ==
            security::AccessDecision::AccessDeniedBlacklist;
        const bool stayed = fs::exists(demo / L"private_note.txt", ec);
        security::Security().blacklistRemove(demo);
        fs::remove_all(demo, ec);
        statusBanner =
            (added.ok && denied && stayed)
                ? Lg("Demo passed: the folder was frozen, SWAN got ACCESS_DENIED, and the file never moved.",
                     "التجربة نجحت: الفولدر اتجمد، وسوان خد ACCESS_DENIED، والملف ما اتحركش من مكانه.")
                : Lg("Demo failed - check Protected Zones.", "التجربة فشلت - راجع المناطق المحمية.");
    }
    ImGui::SameLine();
    if (ImGui::Button((T("Demo 4: Move + Undo", "تجربة 4: نقل ثم تراجع") + "##g4").c_str(), bsz)) {
        const fs::path dir = fs::temp_directory_path() / L"swan_guide_undo_demo";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const fs::path src = dir / L"demo_loose.txt";
        {
            std::ofstream(src) << "demo";
        }
        const auto moved = security::Security().moveTracked(src, dir / L"Documents" / L"demo_loose.txt");
        bool movedOk     = moved.ok && !fs::exists(src, ec);
        const auto undo  = mem::Memory().undoLast();
        const bool back  = fs::exists(src, ec);
        fs::remove_all(dir, ec);
        statusBanner = (movedOk && undo.ok && back)
                           ? Lg("Demo passed: SWAN moved the file, then the RollbackStack put it back.",
                                "التجربة نجحت: سوان نقل الملف، وبعدين المكدس رجّعه مكانه.")
                           : Lg("Demo failed.", "التجربة فشلت.");
    }
    if (!statusBanner.empty()) {
        ImGui::Spacing();
        paragraph(statusBanner, arabic, crimson);
    }
}

} // namespace swan::guide
