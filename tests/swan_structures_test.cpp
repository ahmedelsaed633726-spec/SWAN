// Native unit test for SwanDataStructures.h (no Windows dependency). Exit 0 = pass.
#include "SwanDataStructures.h"
#include <cstdio>
#include <set>
using namespace swan::ds;
static int g_fail = 0;
#define CHECK(c)                                                                                                  \
    do {                                                                                                          \
        if (!(c)) {                                                                                               \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                      \
            ++g_fail;                                                                                             \
        }                                                                                                         \
    } while (0)
static FileRecord rec(const wchar_t* p, uint64_t sz = 0, uint32_t days = 0) {
    FileRecord r;
    r.fullPath     = p;
    r.sizeBytes    = sz;
    r.daysInactive = days;
    return r;
}
static std::wstring W(const char* u8) {
    return detail::utf8ToWide(u8);
}

int main() {
    // ---- FileHashTable: correctness + growth + pointer stability ----
    {
        FileHashTable t(16);
        FileRecord* first = t.upsert(rec(L"C:\\a\\first.txt", 5));
        for (int i = 0; i < 50000; ++i)
            t.upsert(rec((L"C:\\data\\f" + std::to_wstring(i) + L".bin").c_str(), i));
        CHECK(t.size() == 50001);
        CHECK(first == t.find(L"c:\\A\\FIRST.txt")); // case-insensitive, pointer survived rehash
        CHECK(t.find(L"C:\\data\\f49999.bin")->sizeBytes == 49999);
        CHECK(t.bucketCount() >= 65536 && t.loadFactor() <= 0.75);
        CHECK(t.longestChain() < 12); // DJB2 spreads well
        bool isNew = true;
        t.upsert(rec(L"C:\\A\\first.txt", 9), &isNew);
        CHECK(!isNew && first->sizeBytes == 9);
        CHECK(t.erase(L"C:\\a\\first.txt") && !t.find(L"C:\\a\\first.txt"));
        size_t removed = t.eraseIf([](const FileRecord& r) { return r.sizeBytes % 2 == 0; });
        CHECK(removed == 25000 && t.size() == 25000);
        t.clear();
        CHECK(t.size() == 0);
    }
    // ---- FileTrie: ASCII, words, Arabic folding, no byte collisions ----
    {
        FileHashTable t;
        FileTrie trie;
        auto add = [&](const std::wstring& p) {
            FileRecord* r = t.upsert(rec(p.c_str()));
            trie.insert(r->name(), r);
        };
        add(L"D:\\My University Files");
        add(L"D:\\university_notes.pdf");
        add(L"D:\\Uniform.txt");
        add(W("D:\\ملفات الكلية"));
        add(W("D:\\مشاريع التخرج"));
        add(W("D:\\الكليه الفنية"));
        CHECK(trie.searchPrefix("uni").size() == 3);
        CHECK(trie.searchPrefix("univ").size() == 2);
        CHECK(trie.searchPrefix("UNIVERSITY").size() == 2); // word-level + case-insensitive
        CHECK(trie.searchPrefix("files").size() == 1);      // matches the 2nd word "Files"
        CHECK(trie.searchPrefix("الكلية").size() == 2);     // ta-marbuta/ha folding: كلية == كليه
        CHECK(trie.searchPrefix("الكليه").size() == 2);
        CHECK(trie.searchPrefix("مشاريع").size() == 1);
        CHECK(trie.searchPrefix("كليه").size() == 2); // article-less query finds "الكلية"-named entries
        CHECK(trie.searchPrefix("ملفات").size() == 1);
        CHECK(trie.searchPrefix("مش").size() == 1); // different Arabic letters must NOT collide
        CHECK(trie.searchPrefix("zzz").empty());
        CHECK(trie.searchExact("uniform").size() == 1);
        CHECK(trie.searchPrefix("u", 2).size() == 2); // result cap honoured
        CHECK(detail::normalizeKey("أَحْمَد") == detail::normalizeKey("احمد"));
        trie.clear();
        CHECK(trie.searchPrefix("uni").empty());
    }
    // ---- CleanupMaxHeap ----
    {
        CleanupMaxHeap h;
        for (int i = 0; i < 1000; ++i)
            h.push(rec((L"C:\\x" + std::to_wstring(i)).c_str(), (i * 7919u) % 10007u));
        FileRecord big = rec(L"C:\\huge", 1ull << 30);
        h.push(big);
        FileRecord o = rec(L"C:\\orphan", 1000);
        o.isOrphaned = true;
        h.push(o);
        FileRecord old = rec(L"C:\\old", 0, 400);
        h.push(old); // 400 idle days = 800 MiB
        FileRecord out;
        uint64_t prev = ~0ull;
        size_t n      = 0;
        CHECK(h.peekMax()->fullPath == L"C:\\huge");
        auto top = h.topSnapshot(3);
        CHECK(top.size() == 3 && top[0].fullPath == L"C:\\huge" && top[1].fullPath == L"C:\\old");
        while (h.popMax(out)) {
            CHECK(out.priorityScore() <= prev);
            prev = out.priorityScore();
            ++n;
        }
        CHECK(n == 1003 && h.size() == 0);
    }
    // ---- RollbackStack ----
    {
        RollbackStack<int> s;
        for (int i = 0; i < 5; ++i)
            s.push(i);
        int v;
        CHECK(s.pop(v) && v == 4 && s.size() == 4);
        CHECK(*s.peek() == 3);
        auto td = s.toTopDownVector();
        CHECK(td.size() == 4 && td[0] == 3 && td[3] == 0);
        auto bu = s.toBottomUpVector();
        CHECK(bu[0] == 0 && bu[3] == 3);
        s.clear();
        CHECK(s.empty() && !s.pop(v));
    }
    // ---- DependencyGraph: BFS / DFS / orphan detection ----
    {
        FileHashTable t;
        DependencyGraph g;
        auto file     = [&](const wchar_t* p) { return t.upsert(rec(p)); };
        auto* discord = g.ensureVertex("Discord", VertexKind::App);
        auto* chrome  = g.ensureVertex("Chrome", VertexKind::App);
        auto* proj    = g.ensureVertex("SWAN_Project", VertexKind::Project);
        auto* cat     = g.ensureVertex("Development", VertexKind::Category);
        auto* drive   = g.ensureVertex("D:", VertexKind::Drive);
        CHECK(g.ensureVertex("Discord", VertexKind::App) == discord && g.vertexCount() == 5);
        g.linkFile(discord, file(L"C:\\Users\\u\\AppData\\Local\\Discord\\cache1"));
        g.linkFile(discord, file(L"C:\\Users\\u\\AppData\\Roaming\\discord\\logs"));
        g.linkFile(chrome, file(L"C:\\Users\\u\\AppData\\Local\\Google\\Chrome\\x"));
        g.linkVertices(proj, discord);
        g.linkVertices(proj, cat);
        g.linkVertices(cat, drive);
        g.linkVertices(cat, drive);
        CHECK(discord->degree == 1 && cat->degree == 2);
        // BFS levels from the project
        std::vector<std::pair<std::string, size_t>> seen;
        g.bfs(proj, 5, [&](DependencyGraph::Vertex& v, size_t d) {
            seen.emplace_back(v.name, d);
            return true;
        });
        CHECK(seen.size() == 4 && seen[0].first == "SWAN_Project" && seen[0].second == 0);
        size_t atDepth2 = 0;
        for (auto& p : seen)
            if (p.second == 2)
                ++atDepth2;
        CHECK(atDepth2 == 1); // the drive
        CHECK(g.relatedTo("SWAN_Project", 1).size() == 2);
        // DFS visits everything reachable exactly once
        size_t dv = g.dfs(proj, [](DependencyGraph::Vertex&, size_t) { return true; });
        CHECK(dv == 4);
        CHECK(g.dfs(chrome, [](DependencyGraph::Vertex&, size_t) { return true; }) == 1); // isolated
        // uninstall Discord => its 2 leftovers orphaned, dependent project flagged, Chrome untouched
        CHECK(g.markUninstalled("Discord") == 2);
        CHECK(discord->uninstalled && proj->dependsOnMissingApp && !chrome->uninstalled);
        CHECK(t.find(L"C:\\Users\\u\\AppData\\Local\\Discord\\cache1")->isOrphaned);
        CHECK(!t.find(L"C:\\Users\\u\\AppData\\Local\\Google\\Chrome\\x")->isOrphaned);
        auto snap = g.snapshot();
        CHECK(snap.size() == 5);
        CHECK(g.unlinkFile(discord, t.find(L"C:\\Users\\u\\AppData\\Local\\Discord\\cache1")) &&
              discord->fileCount == 1);
        g.clearFileEdges();
        CHECK(discord->fileCount == 0 && g.vertexCount() == 5 && g.edgeCount() == 3);
        g.clear();
        CHECK(g.vertexCount() == 0);
    }
    // ---- scale smoke test: 300k records, 100k trie names ----
    {
        FileHashTable t;
        FileTrie trie;
        for (int i = 0; i < 300000; ++i) {
            FileRecord* r = t.upsert(
                rec((L"E:\\dir" + std::to_wstring(i / 50) + L"\\item" + std::to_wstring(i) + L".dat").c_str()));
            if (i % 3 == 0)
                trie.insert(r->name(), r);
        }
        CHECK(t.size() == 300000 && trie.searchPrefix("item29999", 50).size() >= 1);
        CHECK(t.longestChain() < 16);
        std::printf("scale: %zu records, %zu buckets, trie nodes %zu, longest chain %zu\n", t.size(),
                    t.bucketCount(), trie.nodeCount(), t.longestChain());
    }
    std::printf(g_fail ? "FAILED (%d)\n" : "swan_structures_test: ALL PASS\n", g_fail);
    return g_fail;
}
