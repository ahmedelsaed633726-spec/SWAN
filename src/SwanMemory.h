// ============================================================================
//  SwanMemory.h  -  Project SWAN : the PC's long-term memory
//
//  Thread-safe facade over the five core structures in SwanDataStructures.h:
//     FileHashTable (record store)  FileTrie (autocomplete / open-by-name)
//     DependencyGraph (apps, projects, purposes, drives)  CleanupMaxHeap  RollbackStack
//
//  * Persistence: custom binary file  swan_memory.bin  (saveMemory()/loadMemory()),
//    versioned, SHA-256 checksummed, written atomically.
//  * Frozen (Protected Zone) items are NEVER indexed: indexBatch() re-checks every
//    path with SwanSecurity, and the security module's sensitive-listener purges
//    anything that was indexed before the user froze it (or after it moved).
//  * Implements security::ITransactionSink: every organize / quarantine move lands
//    on the RollbackStack so "Undo" is one call.
// ============================================================================
#pragma once

#include <algorithm>

#include "SwanDataStructures.h"
#include "SwanIntent.h"
#include "SwanSecurity.h"

#include <map>

namespace swan::mem {

using ds::FileRecord;
using ds::VertexKind;
namespace sec   = swan::security;
namespace store = swan::security::store;
namespace fs    = std::filesystem;

struct MemoryStats {
    size_t records = 0, buckets = 0, longestChain = 0, trieNodes = 0, vertices = 0, edges = 0, heapSize = 0,
           stackSize  = 0;
    double loadFactor = 0.0;
};

struct Candidate {
    FileRecord rec;
    int score = 0;
};

struct StackItem {
    sec::MoveTransaction tx;
};

// Hard caps: swan_memory.bin can NEVER grow past kMaxFileBytes, so loading it can never stall start-up.
inline constexpr uint64_t kMaxFileBytes       = 2ull * 1024 * 1024; // whole file
inline constexpr size_t kMaxRecordBytes       = 1200ull * 1024;     // record section budget when saving
inline constexpr uint32_t kMaxLoadRecords     = 60000;              // sanity bound when loading
inline constexpr size_t kMaxSavedRelations    = 3000;
inline constexpr size_t kMaxSavedUninstalled  = 3000;
inline constexpr size_t kMaxSavedTransactions = 800; // most recent undo entries

class SwanMemory : public sec::ITransactionSink {
  public:
    static SwanMemory& instance() {
        static SwanMemory m;
        return m;
    }
    SwanMemory(const SwanMemory&)            = delete;
    SwanMemory& operator=(const SwanMemory&) = delete;

    // ------------------------------------------------------------------------
    //  Lifecycle  (call AFTER Security().initialize())
    // ------------------------------------------------------------------------
    bool initialize() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (initialized_)
                return true;
            file_ = util::dataDir() / L"swan_memory.bin";
        }
        const bool loaded = loadMemory();
        sec::Security().setTransactionSink(this);
        sec::Security().setSensitiveListener([this](const std::wstring& key) { purgePrefix(key); });
        std::lock_guard<std::mutex> lk(mu_);
        initialized_ = true;
        return loaded;
    }
    void shutdown() {
        saveMemory();
        sec::Security().setTransactionSink(nullptr);
        sec::Security().setSensitiveListener(nullptr);
    }

    // ------------------------------------------------------------------------
    //  Indexing
    // ------------------------------------------------------------------------
    // Starts a scan generation: records not seen by endScan() (and under the scanned roots) are removed.
    uint32_t beginScan() {
        std::lock_guard<std::mutex> lk(mu_);
        return ++generation_;
    }

    // Upserts a batch under one lock acquisition. Returns how many were NEW. Frozen/shielded paths are skipped.
    // O(b * (L + trie depth)) for b records.
    size_t indexBatch(const std::vector<FileRecord>& batch) {
        std::vector<const FileRecord*> ok;
        ok.reserve(batch.size());
        for (const auto& r : batch)
            if (sec::Security().authorize(r.fullPath, sec::AccessIntent::IndexMetadata) ==
                sec::AccessDecision::Allowed)
                ok.push_back(&r);
        size_t fresh = 0;
        std::lock_guard<std::mutex> lk(mu_);
        for (const FileRecord* r : ok)
            fresh += indexOneLocked(*r) ? 1 : 0;
        if (!ok.empty())
            dirty_ = true;
        return fresh;
    }
    bool indexRecord(const FileRecord& r) { return indexBatch({r}) > 0; }

    // Removes stale records below `scannedRoots` that this generation did not see, plus lazily-deleted ones.
    // `keepHunterUnder`: folders the crawler deliberately does not enter (AppData). Cleanup records created by the
    // hunters (origin "System Cache" / "App Leftover") below them are kept; everything else the crawler did not
    // see is removed.
    size_t endScan(const std::vector<std::wstring>& scannedRoots, uint32_t generation,
                   const std::vector<std::wstring>& keepHunterUnder = {}) {
        std::vector<std::wstring> rootKeys, keepKeys;
        for (const auto& r : scannedRoots)
            rootKeys.push_back(sec::pathutil::lower(r));
        for (const auto& r : keepHunterUnder)
            keepKeys.push_back(sec::pathutil::lower(r));
        std::lock_guard<std::mutex> lk(mu_);
        const size_t removed = table_.eraseIf([&](const FileRecord& rec) {
            if (rec.gone)
                return true;
            if (rec.gen == generation)
                return false;
            const std::wstring k = sec::pathutil::lower(rec.fullPath);
            if (!keepKeys.empty() && (rec.origin == "System Cache" || rec.origin == "App Leftover"))
                for (const auto& pk : keepKeys)
                    if (sec::pathutil::isUnderOrEqual(k, pk))
                        return false;
            for (const auto& rk : rootKeys)
                if (sec::pathutil::isUnderOrEqual(k, rk))
                    return true;
            return false;
        });
        if (removed)
            rebuildDerivedLocked();
        dirty_ = true;
        return removed;
    }

    // Called when a path becomes frozen / moves: forget every record under it. O(n).
    size_t purgePrefix(const std::wstring& keyPrefix) {
        std::lock_guard<std::mutex> lk(mu_);
        const size_t removed = table_.eraseIf([&](const FileRecord& rec) {
            return sec::pathutil::isUnderOrEqual(sec::pathutil::lower(rec.fullPath), keyPrefix);
        });
        if (removed) {
            rebuildDerivedLocked();
            dirty_ = true;
        }
        return removed;
    }

    // Lazy delete after a move/quarantine (a full rebuild per file would be wasteful).
    void markGone(const std::wstring& fullPath) {
        std::lock_guard<std::mutex> lk(mu_);
        if (FileRecord* r = table_.find(fullPath)) {
            r->gone = true;
            dirty_  = true;
        }
    }

    // ------------------------------------------------------------------------
    //  Queries
    // ------------------------------------------------------------------------
    bool lookup(const std::wstring& fullPath, FileRecord& out) const {
        std::lock_guard<std::mutex> lk(mu_);
        const FileRecord* r = table_.find(fullPath);
        if (!r || r->gone)
            return false;
        out = *r;
        return true;
    }

    // Autocomplete for the HUD / voice: records whose name or any word starts with `prefix`.
    std::vector<FileRecord> searchPrefix(const std::string& prefix, size_t maxResults = 12) const {
        std::vector<FileRecord> out;
        std::lock_guard<std::mutex> lk(mu_);
        for (FileRecord* r : trie_.searchPrefix(prefix, maxResults * 4)) {
            if (r->gone)
                continue;
            if (sec::Security().authorize(r->fullPath, sec::AccessIntent::IndexMetadata) !=
                sec::AccessDecision::Allowed)
                continue;
            out.push_back(*r);
            if (out.size() >= maxResults)
                break;
        }
        return out;
    }

    // "open my university folder" -> ranked candidates. Query words are expanded through synonym clusters
    // (university = college = كلية = جامعة ...). All words must match; if nothing matches every word, the best
    // partial matches are returned. O(K * visited trie nodes).
    std::vector<Candidate> resolveTarget(const std::vector<std::string>& tokens, bool preferFolder,
                                         bool preferFile, size_t maxResults = 8) const {
        std::vector<Candidate> out;
        if (tokens.empty())
            return out;
        std::lock_guard<std::mutex> lk(mu_);

        std::vector<std::map<FileRecord*, int>> perToken;
        for (const auto& tok : tokens) {
            std::map<FileRecord*, int> m;
            for (const auto& variant : intent::synonymsOf(tok)) {
                const bool original = variant == ds::detail::stripArabicArticle(tok);
                for (FileRecord* r : trie_.searchExact(variant)) {
                    int& s = m[r];
                    s      = std::max(s, original ? 100 : 80);
                }
                for (FileRecord* r : trie_.searchPrefix(variant, 300)) {
                    int& s = m[r];
                    s      = std::max(s, original ? 60 : 45);
                }
            }
            perToken.push_back(std::move(m));
        }

        std::map<FileRecord*, std::pair<int, size_t>> total; // score, tokens matched
        for (const auto& m : perToken)
            for (const auto& kv : m) {
                auto& t = total[kv.first];
                t.first += kv.second;
                t.second += 1;
            }
        size_t best = 0;
        for (const auto& kv : total)
            best = std::max(best, kv.second.second);

        const std::string joined = [&] {
            std::string j;
            for (const auto& t : tokens)
                j += (j.empty() ? "" : " ") + t;
            return j;
        }();
        for (const auto& kv : total) {
            FileRecord* r = kv.first;
            if (r->gone || kv.second.second < best)
                continue; // keep only the records matching the MOST words
            int score = kv.second.first;
            if (best == tokens.size())
                score += 100;
            if (r->isDirectory && preferFolder)
                score += 40;
            if (!r->isDirectory && preferFile)
                score += 30;
            if (r->isDirectory && !preferFile)
                score += 10;
            if (ds::detail::normalizeKey(r->name()) == ds::detail::normalizeKey(joined))
                score += 150;
            const size_t depth = static_cast<size_t>(std::count(r->fullPath.begin(), r->fullPath.end(), L'\\'));
            score -= static_cast<int>(depth) * 3;
            if (r->category == "System Cache")
                score -= 200;
            out.push_back({*r, score});
        }
        std::sort(out.begin(), out.end(),
                  [](const Candidate& a, const Candidate& b) { return a.score > b.score; });
        std::vector<Candidate> allowed;
        for (auto& c : out) {
            if (allowed.size() >= maxResults)
                break;
            if (sec::Security().authorize(c.rec.fullPath, sec::AccessIntent::Enumerate) !=
                sec::AccessDecision::Allowed)
                continue;
            allowed.push_back(std::move(c));
        }
        return allowed;
    }

    // ------------------------------------------------------------------------
    //  Graph / cleanup queue
    // ------------------------------------------------------------------------
    // "Project <-> App" relation (e.g. SWAN_Project uses Visual Studio Code). Re-applied after every rebuild.
    void relate(const std::string& a, VertexKind ka, const std::string& b, VertexKind kb) {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& r : relations_)
            if (r.a == a && r.b == b)
                return;
        relations_.push_back({a, ka, b, kb});
        graph_.linkVertices(graph_.ensureVertex(a, ka), graph_.ensureVertex(b, kb));
        dirty_ = true;
    }

    // The app was uninstalled: its leftover files become orphaned. Returns leftover count.
    size_t markAppUninstalled(const std::string& app) {
        std::lock_guard<std::mutex> lk(mu_);
        uninstalled_.insert(app);
        dirty_ = true;
        return graph_.markUninstalled(app, true);
    }
    void markAppInstalled(const std::string& app) {
        std::lock_guard<std::mutex> lk(mu_);
        if (uninstalled_.erase(app))
            graph_.markUninstalled(app, false);
    }
    std::set<std::string> uninstalledApps() const {
        std::lock_guard<std::mutex> lk(mu_);
        return uninstalled_;
    }

    std::vector<ds::DependencyGraph::VertexView> graphSnapshot(size_t maxSamples = 4) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto snap = graph_.snapshot(maxSamples);
        for (auto& v : snap) { // never leak frozen names through the graph view
            v.samplePaths.erase(std::remove_if(v.samplePaths.begin(), v.samplePaths.end(),
                                               [](const std::wstring& p) {
                                                   return sec::Security().authorize(
                                                              p, sec::AccessIntent::IndexMetadata) !=
                                                          sec::AccessDecision::Allowed;
                                               }),
                                v.samplePaths.end());
        }
        return snap;
    }
    std::vector<std::pair<std::string, size_t>> relatedTo(const std::string& vertex, size_t depth = 2) {
        std::lock_guard<std::mutex> lk(mu_);
        return graph_.relatedTo(vertex, depth);
    }

    // Queue a cache / orphan for cleanup (de-duplicated through FileRecord::queuedForCleanup).
    void enqueueCleanup(FileRecord rec) {
        rec.queuedForCleanup = true;
        if (sec::Security().authorize(rec.fullPath, sec::AccessIntent::IndexMetadata) !=
            sec::AccessDecision::Allowed)
            return;
        std::lock_guard<std::mutex> lk(mu_);
        FileRecord* ex = table_.find(rec.fullPath);
        if (ex && ex->queuedForCleanup && !ex->gone) {
            ex->sizeBytes    = rec.sizeBytes;
            ex->daysInactive = rec.daysInactive;
            return;
        }
        if (!ex) {
            indexOneLocked(rec);
            ex = table_.find(rec.fullPath);
        }
        if (ex) {
            ex->queuedForCleanup = true;
            ex->gone             = false;
            ex->sizeBytes        = rec.sizeBytes;
            ex->daysInactive     = rec.daysInactive;
            ex->isOrphaned       = rec.isOrphaned;
            ex->isHiddenLeftover = rec.isHiddenLeftover;
            heap_.push(*ex);
        }
        dirty_ = true;
    }
    // Heaviest `n` items, removed from the queue (skipping ones already gone). O(n log size).
    std::vector<FileRecord> popCleanupBatch(size_t n) {
        std::vector<FileRecord> out;
        std::lock_guard<std::mutex> lk(mu_);
        FileRecord r;
        while (out.size() < n && heap_.popMax(r)) {
            FileRecord* cur = table_.find(r.fullPath);
            if (!cur || cur->gone)
                continue;
            cur->queuedForCleanup = false;
            out.push_back(r);
        }
        return out;
    }
    std::vector<FileRecord> topCleanup(size_t k) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto v = heap_.topSnapshot(k);
        v.erase(std::remove_if(v.begin(), v.end(), [](const FileRecord& r) { return r.gone; }), v.end());
        return v;
    }
    uint64_t cleanupBytesQueued() const {
        std::lock_guard<std::mutex> lk(mu_);
        uint64_t b = 0;
        for (const auto& r : heap_.topSnapshot(heap_.size()))
            b += r.sizeBytes;
        return b;
    }

    // ------------------------------------------------------------------------
    //  RollbackStack: ITransactionSink + Undo
    // ------------------------------------------------------------------------
    void onTransaction(const sec::MoveTransaction& tx) override {
        if (tx.kind == sec::MoveTransaction::Kind::RestoreFromQuarantine)
            return;
        std::lock_guard<std::mutex> lk(mu_);
        stack_.push({tx});
        dirty_ = true;
        // the item left its folder: keep the index honest without a rebuild
        if (FileRecord* r = table_.find(tx.from))
            r->gone = true;
    }

    struct UndoResult {
        bool ok            = false;
        bool nothingToUndo = false;
        Bilingual message;
        std::wstring restoredPath;
    };

    // Reverses the most recent move (skipping entries that can no longer be reversed, e.g. purged quarantine).
    UndoResult undoLast() {
        UndoResult res;
        for (int guard = 0; guard < 64; ++guard) {
            StackItem it;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (!stack_.pop(it)) {
                    res.nothingToUndo = true;
                    res.message       = {"There is nothing to undo.", "مفيش حاجة أتراجع عنها."};
                    return res;
                }
                dirty_ = true;
            }
            sec::OpResult r;
            if (it.tx.kind == sec::MoveTransaction::Kind::Quarantine)
                r = sec::Security().undoQuarantine(it.tx.id);
            else
                r = sec::Security().undoMove(it.tx.from, it.tx.to);
            if (r.ok) {
                res.ok           = true;
                res.restoredPath = it.tx.from;
                res.message      = {"Undone.", "اتراجعت."};
                std::lock_guard<std::mutex> lk(mu_);
                if (FileRecord* rec = table_.find(it.tx.from))
                    rec->gone = false;
                if (FileRecord* rec = table_.find(it.tx.to))
                    rec->gone = true;
                return res;
            }
            if (r.error == sec::SecError::DestinationExists || r.error == sec::SecError::FileInUse) {
                std::lock_guard<std::mutex> lk(mu_); // still valid, just blocked right now: put it back and report
                stack_.push(it);
                res.message = r.message;
                return res;
            }
            // UnknownItem / NotFound: that move can never be undone any more; drop it and try the previous one
        }
        res.message = {"Nothing could be undone.", "معرفتش أتراجع عن حاجة."};
        return res;
    }

    std::vector<sec::MoveTransaction> stackSnapshot(size_t limit = 12) const {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<sec::MoveTransaction> out;
        for (const auto& it : stack_.toTopDownVector(limit))
            out.push_back(it.tx);
        return out;
    }

    // ------------------------------------------------------------------------
    //  Stats
    // ------------------------------------------------------------------------
    MemoryStats stats() const {
        std::lock_guard<std::mutex> lk(mu_);
        MemoryStats s;
        s.records    = table_.size();
        s.buckets    = table_.bucketCount();
        s.loadFactor = table_.loadFactor();
        s.trieNodes  = trie_.nodeCount();
        s.vertices   = graph_.vertexCount();
        s.edges      = graph_.edgeCount();
        s.heapSize   = heap_.size();
        s.stackSize  = stack_.size();
        return s;
    }
    size_t longestChain() const {
        std::lock_guard<std::mutex> lk(mu_);
        return table_.longestChain();
    }

    // ------------------------------------------------------------------------
    //  Persistence:  swan_memory.bin
    //    "SWMM" | ver=3 | records | relations | uninstalled | rollback stack | SHA-256(body)
    // ------------------------------------------------------------------------
    bool saveMemory() {
        std::lock_guard<std::mutex> lk(mu_);
        return saveLocked();
    }
    // Saves when something changed and at least `minIntervalMs` passed since the last save. Call from a worker.
    bool flushIfDirty(ULONGLONG minIntervalMs = 60000) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!dirty_ || GetTickCount64() - lastSaveMs_ < minIntervalMs)
            return false;
        return saveLocked();
    }

    bool loadMemory() {
        try {
            return loadMemoryImpl();
        } catch (...) {
            std::lock_guard<std::mutex> lk(mu_);
            clearAllLocked();
            return false;
        }
    }

  private:
    // Moves an unusable memory file aside (millisecond rename, one backup slot) so the next start is clean.
    void quarantineFile(const wchar_t* suffix) {
        std::error_code ec;
        fs::path b = file_;
        b += suffix;
        fs::remove(b, ec);
        fs::rename(file_, b, ec);
        if (ec)
            fs::remove(file_, ec);
    }

    bool loadMemoryImpl() {
        if (file_.empty())
            return false;
        std::error_code sec_;
        const auto fsz = fs::file_size(file_, sec_);
        if (sec_)
            return false;          // no file yet
        if (fsz > kMaxFileBytes) { // bloated (e.g. 68 MB): never parse it, reset instantly
            quarantineFile(L".oversize");
            return false;
        }
        std::vector<uint8_t> bytes;
        if (!util::readWholeFile(file_, bytes, kMaxFileBytes))
            return false;
        auto bad = [&] {
            quarantineFile(L".corrupt");
            return false;
        };
        if (bytes.size() < 12 + 32)
            return bad();
        uint8_t h[32];
        if (!util::sha256(bytes.data(), bytes.size() - 32, h) ||
            !util::constantTimeEqual(h, bytes.data() + bytes.size() - 32, 32))
            return bad();
        bytes.resize(bytes.size() - 32);

        store::BinReader r(bytes);
        if (r.u32() != 0x4D4D5753u /*SWMM*/ || r.u32() != 3)
            return bad();
        std::lock_guard<std::mutex> lk(mu_);
        const uint32_t n = r.u32();
        if (!r.ok() || n > kMaxLoadRecords)
            return bad();
        for (uint32_t i = 0; i < n; ++i) {
            FileRecord rec;
            rec.fullPath         = r.wstr();
            rec.category         = r.str(256);
            rec.origin           = r.str(256);
            rec.sizeBytes        = r.u64();
            rec.daysInactive     = r.u32();
            rec.modifiedUnix     = static_cast<int64_t>(r.u64());
            rec.indexedAtUnix    = static_cast<int64_t>(r.u64());
            const uint8_t fl     = r.u8();
            rec.isDirectory      = fl & 1;
            rec.isHiddenLeftover = fl & 2;
            rec.isOrphaned       = fl & 4;
            rec.queuedForCleanup = fl & 8;
            rec.gone             = fl & 16;
            rec.vertexKind       = static_cast<VertexKind>(r.u8() & 3);
            if (!r.ok()) {
                clearAllLocked();
                return bad();
            }
            if (!rec.gone)
                table_.upsert(rec);
        }
        const uint32_t nr = r.u32();
        for (uint32_t i = 0; r.ok() && i < nr && i < 100000; ++i) {
            Relation rel;
            rel.a  = r.str(256);
            rel.ka = static_cast<VertexKind>(r.u8() & 3);
            rel.b  = r.str(256);
            rel.kb = static_cast<VertexKind>(r.u8() & 3);
            relations_.push_back(rel);
        }
        const uint32_t nu = r.u32();
        for (uint32_t i = 0; r.ok() && i < nu && i < 100000; ++i)
            uninstalled_.insert(r.str(256));
        const uint32_t ns = r.u32();
        std::vector<sec::MoveTransaction> txs;
        for (uint32_t i = 0; r.ok() && i < ns && i < 100000; ++i) {
            sec::MoveTransaction tx;
            tx.kind     = static_cast<sec::MoveTransaction::Kind>(r.u8() % 3);
            tx.id       = r.str(128);
            tx.from     = r.wstr();
            tx.to       = r.wstr();
            tx.unixTime = static_cast<int64_t>(r.u64());
            txs.push_back(std::move(tx));
        }
        if (!r.ok()) {
            clearAllLocked();
            return bad();
        }
        const size_t keep = txs.size() > 5000 ? txs.size() - 5000 : 0;
        for (size_t i = keep; i < txs.size(); ++i)
            stack_.push({txs[i]});
        rebuildDerivedLocked();
        dirty_      = false;
        lastSaveMs_ = GetTickCount64();
        return true;
    }

    SwanMemory() = default;

    struct Relation {
        std::string a;
        VertexKind ka;
        std::string b;
        VertexKind kb;
    };

    static std::wstring driveOf(const std::wstring& path) {
        return path.size() >= 2 && path[1] == L':'
                   ? std::wstring(1, static_cast<wchar_t>(std::towupper(path[0]))) + L":"
                   : L"\\\\";
    }

    void linkRecordLocked(FileRecord* p) {
        auto* hub =
            graph_.ensureVertex(p->category.empty() ? std::string("Uncategorised") : p->category, p->vertexKind);
        graph_.linkFile(hub, p);
        const std::string drive = ds::detail::wideToUtf8(driveOf(p->fullPath));
        if (hub->kind != VertexKind::Drive) {
            const std::string key = hub->name + "|" + drive;
            if (hubDrive_.insert(key).second)
                graph_.linkVertices(hub, graph_.ensureVertex(drive, VertexKind::Drive));
        }
    }

    // Returns true when the record is new. O(L)
    bool indexOneLocked(const FileRecord& in) {
        FileRecord* ex = table_.find(in.fullPath);
        if (!ex) {
            FileRecord rec    = in;
            rec.gen           = generation_;
            rec.indexedAtUnix = rec.indexedAtUnix ? rec.indexedAtUnix : static_cast<int64_t>(std::time(nullptr));
            FileRecord* p     = table_.upsert(rec);
            trie_.insert(p->name(), p);
            linkRecordLocked(p);
            if (p->queuedForCleanup)
                heap_.push(*p);
            return true;
        }
        ex->gen          = generation_;
        ex->gone         = false;
        ex->sizeBytes    = in.sizeBytes;
        ex->daysInactive = in.daysInactive;
        ex->modifiedUnix = in.modifiedUnix;
        ex->origin       = in.origin;
        if (in.category != ex->category || in.vertexKind != ex->vertexKind) {
            if (auto* old = graph_.findVertex(ex->category))
                graph_.unlinkFile(old, ex);
            ex->category   = in.category;
            ex->vertexKind = in.vertexKind;
            linkRecordLocked(ex);
        }
        return false;
    }

    // Trie, graph and heap hold raw pointers into the table, so any erase rebuilds them. O(n * L).
    void rebuildDerivedLocked() {
        trie_.clear();
        graph_.clear();
        heap_.clear();
        hubDrive_.clear();
        table_.forEachMutable([&](FileRecord& r) {
            if (r.gone)
                return;
            trie_.insert(r.name(), &r);
            linkRecordLocked(&r);
            if (r.queuedForCleanup)
                heap_.push(r);
        });
        for (const auto& rel : relations_)
            graph_.linkVertices(graph_.ensureVertex(rel.a, rel.ka), graph_.ensureVertex(rel.b, rel.kb));
        for (const auto& app : uninstalled_)
            graph_.markUninstalled(app, true);
    }

    void clearAllLocked() {
        table_.clear();
        trie_.clear();
        graph_.clear();
        heap_.clear();
        stack_.clear();
        relations_.clear();
        uninstalled_.clear();
        hubDrive_.clear();
    }

    bool saveLocked() {
        if (file_.empty())
            return false; // not initialised yet: never write to a bogus path
        store::BinWriter w;
        w.u32(0x4D4D5753u);
        w.u32(3);
        std::vector<const FileRecord*> recs;
        recs.reserve(table_.size());
        table_.forEach([&](const FileRecord& r) {
            if (!r.gone)
                recs.push_back(&r);
        });
        // cleanup-queued records are the valuable ones: keep them first if the budget cuts the tail
        std::stable_partition(recs.begin(), recs.end(), [](const FileRecord* r) { return r->queuedForCleanup; });
        store::BinWriter rw;
        uint32_t nrec = 0;
        for (const FileRecord* rp : recs) {
            if (rw.buf.size() >= kMaxRecordBytes)
                break;
            const FileRecord& r = *rp;
            rw.wstr(r.fullPath);
            rw.str(r.category);
            rw.str(r.origin);
            rw.u64(r.sizeBytes);
            rw.u32(r.daysInactive);
            rw.u64(static_cast<uint64_t>(r.modifiedUnix));
            rw.u64(static_cast<uint64_t>(r.indexedAtUnix));
            rw.u8(static_cast<uint8_t>((r.isDirectory ? 1 : 0) | (r.isHiddenLeftover ? 2 : 0) |
                                       (r.isOrphaned ? 4 : 0) | (r.queuedForCleanup ? 8 : 0) | (r.gone ? 16 : 0)));
            rw.u8(static_cast<uint8_t>(r.vertexKind));
            ++nrec;
        }
        w.u32(nrec);
        w.buf.insert(w.buf.end(), rw.buf.begin(), rw.buf.end());
        const size_t nrel = std::min(relations_.size(), kMaxSavedRelations);
        w.u32(static_cast<uint32_t>(nrel));
        for (size_t i = 0; i < nrel; ++i) {
            const auto& rel = relations_[i];
            w.str(rel.a);
            w.u8(static_cast<uint8_t>(rel.ka));
            w.str(rel.b);
            w.u8(static_cast<uint8_t>(rel.kb));
        }
        const size_t nun = std::min(uninstalled_.size(), kMaxSavedUninstalled);
        w.u32(static_cast<uint32_t>(nun));
        {
            size_t k = 0;
            for (const auto& a : uninstalled_) {
                if (k++ >= nun)
                    break;
                w.str(a);
            }
        }
        const auto txs    = stack_.toBottomUpVector();
        const size_t from = txs.size() > kMaxSavedTransactions ? txs.size() - kMaxSavedTransactions : 0;
        w.u32(static_cast<uint32_t>(txs.size() - from));
        for (size_t i = from; i < txs.size(); ++i) {
            const auto& it = txs[i];
            w.u8(static_cast<uint8_t>(it.tx.kind));
            w.str(it.tx.id);
            w.wstr(it.tx.from);
            w.wstr(it.tx.to);
            w.u64(static_cast<uint64_t>(it.tx.unixTime));
        }
        if (w.buf.size() + 32 > kMaxFileBytes)
            return false; // belt and braces: never write an oversized file
        uint8_t h[32];
        if (!util::sha256(w.buf.data(), w.buf.size(), h))
            return false;
        w.buf.insert(w.buf.end(), h, h + 32);
        const bool ok = util::atomicWriteFile(file_, w.buf);
        if (ok) {
            dirty_      = false;
            lastSaveMs_ = GetTickCount64();
        }
        return ok;
    }

    mutable std::mutex mu_;
    fs::path file_;
    bool initialized_     = false;
    bool dirty_           = false;
    ULONGLONG lastSaveMs_ = 0;
    uint32_t generation_  = 1;

    ds::FileHashTable table_;
    ds::FileTrie trie_;
    ds::DependencyGraph graph_;
    ds::CleanupMaxHeap heap_;
    ds::RollbackStack<StackItem> stack_;
    std::vector<Relation> relations_;
    std::set<std::string> uninstalled_;
    std::set<std::string> hubDrive_;
};

inline SwanMemory& Memory() {
    return SwanMemory::instance();
}

} // namespace swan::mem
