// ============================================================================
//  SwanDataStructures.h  -  Project SWAN (Cygnus Constellation)
//
//  The five CORE DATA STRUCTURES, written from scratch with raw pointers/nodes
//  (no STL containers for the structures themselves; std::string / std::vector
//  appear only as payload types or as caller-facing result lists).
//
//    1. DependencyGraph  adjacency list + BFS / DFS      (apps, projects, categories, drives)
//    2. FileHashTable    separate chaining, DJB2, auto-resizing
//    3. FileTrie         prefix tree on normalised UTF-8 bytes (Arabic-safe)
//    4. CleanupMaxHeap   binary max-heap, heaviest junk first
//    5. RollbackStack<T> linked-list LIFO for one-click Undo
//
//  This header has NO Windows dependency, so it is unit-tested natively
//  (tests/swan_structures_test.cpp). Persistence + locking live in SwanMemory.h.
//
//  Notation: n = elements stored, L = key length (bytes), V/E = graph vertices/edges,
//  d = vertex degree, B = bucket count, K = number of results requested.
// ============================================================================
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace swan::ds {

// ============================================================================
//  Text helpers: UTF-8, case/Arabic folding
// ============================================================================
namespace detail {

inline void appendUtf8(std::string& out, uint32_t cp) {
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

// Lenient decoder: invalid bytes are skipped. O(L).
inline std::vector<uint32_t> decodeUtf8(const std::string& s) {
    std::vector<uint32_t> out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const uint8_t c = static_cast<uint8_t>(s[i]);
        auto cont = [&](size_t k) { return i + k < s.size() && (static_cast<uint8_t>(s[i + k]) & 0xC0) == 0x80; };
        if (c < 0x80) {
            out.push_back(c);
            ++i;
        } else if ((c >> 5) == 0x6 && cont(1)) {
            out.push_back(((c & 0x1Fu) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3Fu));
            i += 2;
        } else if ((c >> 4) == 0xE && cont(1) && cont(2)) {
            out.push_back(((c & 0x0Fu) << 12) | ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 6) |
                          (static_cast<uint8_t>(s[i + 2]) & 0x3Fu));
            i += 3;
        } else if ((c >> 3) == 0x1E && cont(1) && cont(2) && cont(3)) {
            out.push_back(((c & 0x07u) << 18) | ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 12) |
                          ((static_cast<uint8_t>(s[i + 2]) & 0x3Fu) << 6) |
                          (static_cast<uint8_t>(s[i + 3]) & 0x3Fu));
            i += 4;
        } else
            ++i;
    }
    return out;
}

inline std::string wideToUtf8(const std::wstring& w) {
    std::string out;
    out.reserve(w.size());
    for (size_t i = 0; i < w.size(); ++i) {
        uint32_t cp = static_cast<uint32_t>(w[i]);
        if (sizeof(wchar_t) == 2 && cp >= 0xD800 && cp <= 0xDBFF && i + 1 < w.size()) {
            const uint32_t lo = static_cast<uint32_t>(w[i + 1]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            }
        }
        appendUtf8(out, cp);
    }
    return out;
}

inline std::wstring utf8ToWide(const std::string& s) {
    std::wstring out;
    for (uint32_t cp : decodeUtf8(s)) {
        if (sizeof(wchar_t) == 2 && cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<wchar_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<wchar_t>(0xDC00 + (cp & 0x3FF)));
        } else
            out.push_back(static_cast<wchar_t>(cp));
    }
    return out;
}

// Folds a code point for matching. Returns 0 to DROP it (Arabic diacritics / tatweel).
//   ASCII + Latin-1 upper -> lower;  Arabic alef variants -> alef;  alef-maqsura -> ya;
//   ta-marbuta -> ha;  Persian ya/kaf -> Arabic;  Arabic-Indic digits -> ASCII digits.
inline uint32_t foldCp(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z')
        return cp + 32;
    if (cp < 0x80)
        return cp;
    if (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7)
        return cp + 32;
    if ((cp >= 0x064B && cp <= 0x065F) || cp == 0x0670 || cp == 0x0640)
        return 0;
    switch (cp) {
    case 0x0622:
    case 0x0623:
    case 0x0625:
    case 0x0671:
        return 0x0627;
    case 0x0649:
    case 0x06CC:
        return 0x064A;
    case 0x0629:
        return 0x0647;
    case 0x06A9:
        return 0x0643;
    default:
        break;
    }
    if (cp >= 0x0660 && cp <= 0x0669)
        return '0' + (cp - 0x0660);
    if (cp >= 0x06F0 && cp <= 0x06F9)
        return '0' + (cp - 0x06F0);
    return cp;
}

// Normalised matching key (UTF-8). O(L).
inline std::string normalizeKey(const std::string& utf8) {
    std::string out;
    out.reserve(utf8.size());
    for (uint32_t cp : decodeUtf8(utf8)) {
        const uint32_t f = foldCp(cp);
        if (f)
            appendUtf8(out, f);
    }
    return out;
}

// Case-fold only (exact-path keys keep Arabic diacritics distinct). O(L).
inline std::wstring foldWide(const std::wstring& w) {
    std::wstring r = w;
    for (auto& c : r) {
        const uint32_t cp = static_cast<uint32_t>(c);
        if (cp >= 'A' && cp <= 'Z')
            c = static_cast<wchar_t>(cp + 32);
        else if (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7)
            c = static_cast<wchar_t>(cp + 32);
    }
    return r;
}

// True for characters that belong INSIDE a word token.
inline bool isWordCp(uint32_t cp) {
    if (cp < 0x80)
        return (cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z');
    if (cp >= 0x00A0 && cp <= 0x00BF)
        return false;
    if (cp >= 0x2000 && cp <= 0x206F)
        return false;
    if (cp == 0x060C || cp == 0x061B || cp == 0x061F)
        return false; // Arabic punctuation
    return true;
}

// Drops the Arabic definite article "ال" from a NORMALISED token ("الكليه" -> "كليه"). O(L).
inline std::string stripArabicArticle(const std::string& tok) {
    // U+0627 U+0644 = D8 A7 D9 84 ; require at least 2 letters (4 bytes) to remain
    if (tok.size() >= 8 && static_cast<unsigned char>(tok[0]) == 0xD8 &&
        static_cast<unsigned char>(tok[1]) == 0xA7 && static_cast<unsigned char>(tok[2]) == 0xD9 &&
        static_cast<unsigned char>(tok[3]) == 0x84)
        return tok.substr(4);
    return tok;
}

// Splits a name into word tokens of normalised UTF-8. O(L).
inline std::vector<std::string> tokenize(const std::string& utf8) {
    std::vector<std::string> out;
    std::string cur;
    for (uint32_t cp : decodeUtf8(utf8)) {
        const uint32_t f = foldCp(cp);
        if (f == 0)
            continue;
        if (isWordCp(f))
            appendUtf8(cur, f);
        else if (!cur.empty()) {
            out.push_back(cur);
            cur.clear();
        }
    }
    if (!cur.empty())
        out.push_back(cur);
    return out;
}

} // namespace detail

// ============================================================================
//  Payload record
// ============================================================================
enum class VertexKind : uint8_t { App, Project, Category, Drive };

struct FileRecord {
    std::wstring fullPath;
    std::string category; // purpose / graph hub: "Education", "Development", "AI Downloads", ...
    std::string origin;   // "Folder", "File", "Gemini AI", "System Cache", "App Leftover", ...
    uint64_t sizeBytes    = 0;
    uint32_t daysInactive = 0;
    int64_t modifiedUnix  = 0;
    int64_t indexedAtUnix = 0;
    bool isDirectory      = false;
    bool isHiddenLeftover = false;
    bool isOrphaned       = false;
    bool queuedForCleanup = false;                // already inside the CleanupMaxHeap (prevents duplicates)
    bool gone             = false;                // lazily deleted (moved/quarantined); purged at the next scan
    VertexKind vertexKind = VertexKind::Category; // what `category` names in the DependencyGraph
    uint32_t gen          = 0;                    // scan generation that last saw this record

    // Leaf name in UTF-8. O(L).
    std::string name() const {
        const size_t i = fullPath.find_last_of(L"\\/");
        return detail::wideToUtf8(i == std::wstring::npos ? fullPath : fullPath.substr(i + 1));
    }
    // Heaviest-junk-first priority: bytes + 2 MiB per idle day (+50 MiB if orphaned). O(1).
    uint64_t priorityScore() const {
        uint64_t s = sizeBytes + static_cast<uint64_t>(daysInactive) * 2ull * 1024ull * 1024ull;
        if (isOrphaned)
            s += 50ull * 1024ull * 1024ull;
        return s;
    }
};

// ============================================================================
//  5. RollbackStack<T>  -  singly linked LIFO
// ============================================================================
template <class T> class RollbackStack {
    struct Node {
        T value;
        Node* next;
        Node(T v, Node* n) : value(std::move(v)), next(n) {}
    };
    Node* top_    = nullptr;
    size_t count_ = 0;

  public:
    RollbackStack() = default;
    ~RollbackStack() { clear(); }
    RollbackStack(const RollbackStack&)            = delete;
    RollbackStack& operator=(const RollbackStack&) = delete;

    // O(1) time, O(1) extra space.
    void push(T v) {
        top_ = new Node(std::move(v), top_);
        ++count_;
    }
    // O(1)
    bool pop(T& out) {
        if (!top_)
            return false;
        Node* cur = top_;
        out       = std::move(cur->value);
        top_      = cur->next;
        delete cur;
        --count_;
        return true;
    }
    // O(1)
    const T* peek() const { return top_ ? &top_->value : nullptr; }
    size_t size() const { return count_; }
    bool empty() const { return top_ == nullptr; }
    // O(n)
    void clear() {
        while (top_) {
            Node* t = top_;
            top_    = top_->next;
            delete t;
        }
        count_ = 0;
    }
    // O(n) time and space. Index 0 = top of the stack.
    std::vector<T> toTopDownVector(size_t limit = static_cast<size_t>(-1)) const {
        std::vector<T> v;
        v.reserve(std::min(count_, limit));
        for (Node* c = top_; c && v.size() < limit; c = c->next)
            v.push_back(c->value);
        return v;
    }
    // O(n): oldest first (what gets serialised so that reloading re-pushes in order).
    std::vector<T> toBottomUpVector() const {
        auto v = toTopDownVector();
        std::reverse(v.begin(), v.end());
        return v;
    }
};

// Small FIFO used by BFS. O(1) push/pop.
template <class T> class LinkedQueue {
    struct Node {
        T value;
        Node* next = nullptr;
        explicit Node(T v) : value(std::move(v)) {}
    };
    Node* head_ = nullptr;
    Node* tail_ = nullptr;

  public:
    LinkedQueue() = default;
    ~LinkedQueue() {
        T tmp;
        while (pop(tmp)) {
        }
    }
    LinkedQueue(const LinkedQueue&)            = delete;
    LinkedQueue& operator=(const LinkedQueue&) = delete;
    void push(T v) {
        Node* n = new Node(std::move(v));
        if (tail_)
            tail_->next = n;
        else
            head_ = n;
        tail_ = n;
    }
    bool pop(T& out) {
        if (!head_)
            return false;
        Node* n = head_;
        out     = std::move(n->value);
        head_   = n->next;
        if (!head_)
            tail_ = nullptr;
        delete n;
        return true;
    }
    bool empty() const { return head_ == nullptr; }
};

// ============================================================================
//  2. FileHashTable  -  separate chaining + DJB2, doubles when load > 0.75
// ============================================================================
class FileHashTable {
    struct Entry {
        std::wstring key; // folded (case-insensitive) full path
        FileRecord record;
        Entry* next;
        Entry(std::wstring k, FileRecord r, Entry* n) : key(std::move(k)), record(std::move(r)), next(n) {}
    };
    Entry** buckets_    = nullptr;
    size_t bucketCount_ = 0;
    size_t count_       = 0;

    // DJB2 (h = h*33 + c), then a final avalanche so power-of-two masks stay well distributed. O(L).
    static uint64_t djb2(const std::wstring& k) {
        uint64_t h = 5381;
        for (wchar_t c : k)
            h = ((h << 5) + h) + static_cast<uint32_t>(c);
        h ^= h >> 29;
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= h >> 32;
        return h;
    }
    size_t indexFor(const std::wstring& k) const { return static_cast<size_t>(djb2(k)) & (bucketCount_ - 1); }

    void allocate(size_t n) {
        buckets_     = new Entry*[n]();
        bucketCount_ = n;
    }
    // O(n): relinks nodes only, no record copies.
    void grow() {
        Entry** old           = buckets_;
        const size_t oldCount = bucketCount_;
        allocate(oldCount * 2);
        for (size_t i = 0; i < oldCount; ++i) {
            Entry* e = old[i];
            while (e) {
                Entry* nx        = e->next;
                const size_t idx = indexFor(e->key);
                e->next          = buckets_[idx];
                buckets_[idx]    = e;
                e                = nx;
            }
        }
        delete[] old;
    }

  public:
    explicit FileHashTable(size_t initialBuckets = 1024) {
        size_t b = 16;
        while (b < initialBuckets)
            b <<= 1;
        allocate(b);
    }
    ~FileHashTable() {
        clear();
        delete[] buckets_;
    }
    FileHashTable(const FileHashTable&)            = delete;
    FileHashTable& operator=(const FileHashTable&) = delete;

    // Insert or overwrite. Returns a pointer that stays valid until the entry is erased
    // (nodes never move, even when the table grows). O(1) average, O(n) worst case.
    FileRecord* upsert(const FileRecord& rec, bool* isNew = nullptr) {
        const std::wstring k = detail::foldWide(rec.fullPath);
        size_t idx           = indexFor(k);
        for (Entry* e = buckets_[idx]; e; e = e->next)
            if (e->key == k) {
                e->record = rec;
                if (isNew)
                    *isNew = false;
                return &e->record;
            }
        if (count_ + 1 > bucketCount_ * 3 / 4) {
            grow();
            idx = indexFor(k);
        }
        buckets_[idx] = new Entry(k, rec, buckets_[idx]);
        ++count_;
        if (isNew)
            *isNew = true;
        return &buckets_[idx]->record;
    }
    // O(1) average.
    FileRecord* find(const std::wstring& fullPath) const {
        const std::wstring k = detail::foldWide(fullPath);
        for (Entry* e = buckets_[indexFor(k)]; e; e = e->next)
            if (e->key == k)
                return &e->record;
        return nullptr;
    }
    // O(1) average.
    bool erase(const std::wstring& fullPath) {
        const std::wstring k = detail::foldWide(fullPath);
        Entry** link         = &buckets_[indexFor(k)];
        while (*link) {
            if ((*link)->key == k) {
                Entry* v = *link;
                *link    = v->next;
                delete v;
                --count_;
                return true;
            }
            link = &(*link)->next;
        }
        return false;
    }
    // Removes every entry for which pred(record) is true. O(n). Invalidates pointers to erased records.
    template <class Pred> size_t eraseIf(Pred pred) {
        size_t removed = 0;
        for (size_t i = 0; i < bucketCount_; ++i) {
            Entry** link = &buckets_[i];
            while (*link) {
                if (pred((*link)->record)) {
                    Entry* v = *link;
                    *link    = v->next;
                    delete v;
                    --count_;
                    ++removed;
                } else
                    link = &(*link)->next;
            }
        }
        return removed;
    }
    // O(n)
    template <class Fn> void forEach(Fn fn) const {
        for (size_t i = 0; i < bucketCount_; ++i)
            for (Entry* e = buckets_[i]; e; e = e->next)
                fn(e->record);
    }
    template <class Fn> void forEachMutable(Fn fn) {
        for (size_t i = 0; i < bucketCount_; ++i)
            for (Entry* e = buckets_[i]; e; e = e->next)
                fn(e->record);
    }
    size_t size() const { return count_; }
    size_t bucketCount() const { return bucketCount_; }
    double loadFactor() const { return bucketCount_ ? static_cast<double>(count_) / bucketCount_ : 0.0; }
    // O(B + n). Diagnostic for the HUD ("how well is DJB2 spreading my files?").
    size_t longestChain() const {
        size_t best = 0;
        for (size_t i = 0; i < bucketCount_; ++i) {
            size_t len = 0;
            for (Entry* e = buckets_[i]; e; e = e->next)
                ++len;
            best = std::max(best, len);
        }
        return best;
    }
    // O(n)
    void clear() {
        for (size_t i = 0; i < bucketCount_; ++i) {
            Entry* e = buckets_[i];
            while (e) {
                Entry* t = e;
                e        = e->next;
                delete t;
            }
            buckets_[i] = nullptr;
        }
        count_ = 0;
    }
};

// ============================================================================
//  3. FileTrie  -  first-child / next-sibling prefix tree over normalised UTF-8 bytes
//
//  Every record is reachable by its WHOLE NAME and by each WORD of its name, so
//  "university" finds "My University Files" and "الكلية" finds "ملفات الكلية".
//  Keys are folded (case, Arabic alef/ya/ta-marbuta variants, diacritics), and
//  every byte value is a distinct edge: Arabic names no longer collapse together.
//  A node costs ~32 bytes (no 128/256-wide child arrays), which keeps whole-PC
//  indexes affordable.
// ============================================================================
class FileTrie {
    struct Ref {
        FileRecord* rec;
        Ref* next;
    };
    struct Node {
        Node* firstChild  = nullptr;
        Node* nextSibling = nullptr;
        Ref* refs         = nullptr;
        unsigned char ch  = 0;
    };
    Node* root_       = new Node();
    size_t nodeCount_ = 0;

    static void destroy(Node* n) { // iterative: deep names must not overflow the stack
        if (!n)
            return;
        Node* work     = n; // nextSibling doubles as an intrusive worklist link
        n->nextSibling = nullptr;
        while (work) {
            Node* cur = work;
            work      = work->nextSibling;
            for (Node* c = cur->firstChild; c;) {
                Node* nx       = c->nextSibling;
                c->nextSibling = work;
                work           = c;
                c              = nx;
            }
            for (Ref* r = cur->refs; r;) {
                Ref* t = r;
                r      = r->next;
                delete t;
            }
            delete cur;
        }
    }

    Node* childFor(Node* parent, unsigned char ch, bool create) {
        for (Node* c = parent->firstChild; c; c = c->nextSibling)
            if (c->ch == ch)
                return c;
        if (!create)
            return nullptr;
        Node* n            = new Node();
        n->ch              = ch;
        n->nextSibling     = parent->firstChild;
        parent->firstChild = n;
        ++nodeCount_;
        return n;
    }

    void insertKey(const std::string& key, FileRecord* rec) {
        if (key.empty())
            return;
        Node* cur = root_;
        for (unsigned char ch : key)
            cur = childFor(cur, ch, true);
        for (Ref* r = cur->refs; r; r = r->next)
            if (r->rec == rec)
                return;
        cur->refs = new Ref{rec, cur->refs};
    }

    const Node* walk(const std::string& key) const {
        const Node* cur = root_;
        for (unsigned char ch : key) {
            const Node* nx = nullptr;
            for (const Node* c = cur->firstChild; c; c = c->nextSibling)
                if (c->ch == ch) {
                    nx = c;
                    break;
                }
            if (!nx)
                return nullptr;
            cur = nx;
        }
        return cur;
    }

  public:
    FileTrie() = default;
    ~FileTrie() { destroy(root_); }
    FileTrie(const FileTrie&)            = delete;
    FileTrie& operator=(const FileTrie&) = delete;

    // Indexes `name` (whole) plus each of its words. O(L * sigma) where sigma = siblings scanned (<= ~60).
    void insert(const std::string& name, FileRecord* rec) {
        const std::string whole = detail::normalizeKey(name);
        insertKey(whole, rec);
        for (const auto& t : detail::tokenize(name)) {
            if (t.size() < 2)
                continue;
            insertKey(t, rec); // insertKey de-duplicates, so single-word names cost nothing extra
            const std::string bare = detail::stripArabicArticle(t);
            if (bare != t)
                insertKey(bare, rec);
        }
    }

    // Autocomplete: every record whose name or any word starts with `prefix`.
    // O(L + visited nodes); `maxVisit` bounds the subtree walk on huge prefixes ("a").
    std::vector<FileRecord*> searchPrefix(const std::string& prefix, size_t maxResults = 25,
                                          size_t maxVisit = 40000) const {
        std::vector<FileRecord*> out;
        const std::string key = detail::normalizeKey(prefix);
        if (key.empty())
            return out;
        const Node* start = walk(key);
        if (!start)
            return out;
        // iterative DFS with an explicit vector stack
        std::vector<const Node*> stack{start};
        size_t visited = 0;
        while (!stack.empty() && out.size() < maxResults && visited < maxVisit) {
            const Node* n = stack.back();
            stack.pop_back();
            ++visited;
            for (const Ref* r = n->refs; r && out.size() < maxResults; r = r->next)
                if (std::find(out.begin(), out.end(), r->rec) == out.end())
                    out.push_back(r->rec);
            for (const Node* c = n->firstChild; c; c = c->nextSibling)
                stack.push_back(c);
        }
        return out;
    }

    // Records whose whole name or word equals `word` exactly. O(L).
    std::vector<FileRecord*> searchExact(const std::string& word) const {
        std::vector<FileRecord*> out;
        const Node* n = walk(detail::normalizeKey(word));
        if (n)
            for (const Ref* r = n->refs; r; r = r->next)
                out.push_back(r->rec);
        return out;
    }

    size_t nodeCount() const { return nodeCount_; }
    // O(nodes)
    void clear() {
        destroy(root_);
        root_      = new Node();
        nodeCount_ = 0;
    }
};

// ============================================================================
//  4. CleanupMaxHeap  -  binary max-heap on FileRecord::priorityScore()
// ============================================================================
class CleanupMaxHeap {
    FileRecord* arr_ = nullptr;
    size_t size_     = 0;
    size_t cap_      = 0;

    void grow() { // O(n) amortised O(1) per push
        const size_t nc  = cap_ == 0 ? 64 : cap_ * 2;
        FileRecord* next = new FileRecord[nc];
        for (size_t i = 0; i < size_; ++i)
            next[i] = std::move(arr_[i]);
        delete[] arr_;
        arr_ = next;
        cap_ = nc;
    }
    void siftUp(size_t i) { // O(log n)
        while (i > 0) {
            const size_t p = (i - 1) / 2;
            if (arr_[i].priorityScore() > arr_[p].priorityScore()) {
                std::swap(arr_[i], arr_[p]);
                i = p;
            } else
                break;
        }
    }
    void siftDown(size_t i) { // O(log n)
        for (;;) {
            size_t best    = i;
            const size_t l = 2 * i + 1, r = 2 * i + 2;
            if (l < size_ && arr_[l].priorityScore() > arr_[best].priorityScore())
                best = l;
            if (r < size_ && arr_[r].priorityScore() > arr_[best].priorityScore())
                best = r;
            if (best == i)
                break;
            std::swap(arr_[i], arr_[best]);
            i = best;
        }
    }

  public:
    CleanupMaxHeap() = default;
    ~CleanupMaxHeap() { delete[] arr_; }
    CleanupMaxHeap(const CleanupMaxHeap&)            = delete;
    CleanupMaxHeap& operator=(const CleanupMaxHeap&) = delete;

    // O(log n)
    void push(const FileRecord& rec) {
        if (size_ == cap_)
            grow();
        arr_[size_] = rec;
        siftUp(size_);
        ++size_;
    }
    // O(log n)
    bool popMax(FileRecord& out) {
        if (size_ == 0)
            return false;
        out = std::move(arr_[0]);
        --size_;
        if (size_ > 0) {
            arr_[0] = std::move(arr_[size_]);
            siftDown(0);
        }
        return true;
    }
    // O(1)
    const FileRecord* peekMax() const { return size_ ? &arr_[0] : nullptr; }
    // O(n + k log n) - sorted copy of the k heaviest (for the HUD queue view).
    std::vector<FileRecord> topSnapshot(size_t k) const {
        std::vector<FileRecord> all(arr_, arr_ + size_);
        const size_t m = std::min(k, all.size());
        std::partial_sort(
            all.begin(), all.begin() + static_cast<std::ptrdiff_t>(m), all.end(),
            [](const FileRecord& a, const FileRecord& b) { return a.priorityScore() > b.priorityScore(); });
        all.resize(m);
        return all;
    }
    size_t size() const { return size_; }
    void clear() { size_ = 0; } // O(1): slots are overwritten on reuse
};

// ============================================================================
//  1. DependencyGraph  -  adjacency list with BFS / DFS
//
//  Vertices : applications, projects, purpose categories, drives.
//  Edges    : vertex -> files (downloads, hidden AppData leftovers) and
//             vertex <-> vertex relations ("project uses app", "drive holds category").
//  Orphans  : markUninstalled(app) flags every leftover file attached to an
//             app that is no longer installed, and DFS-finds dependent projects.
// ============================================================================
class DependencyGraph {
  public:
    struct FileEdge {
        FileRecord* file;
        FileEdge* next;
    };
    struct Vertex;
    struct LinkEdge {
        Vertex* to;
        LinkEdge* next;
    };
    struct Vertex {
        std::string name;
        VertexKind kind;
        bool uninstalled         = false;
        bool dependsOnMissingApp = false;
        FileEdge* files          = nullptr;
        size_t fileCount         = 0;
        LinkEdge* links          = nullptr;
        size_t degree            = 0;
        Vertex* nextInBucket     = nullptr;
        Vertex* nextAll          = nullptr;
        uint32_t mark            = 0;
        Vertex(std::string n, VertexKind k) : name(std::move(n)), kind(k) {}
    };

    struct VertexView {
        std::string name;
        VertexKind kind;
        bool uninstalled;
        bool dependsOnMissingApp;
        size_t fileCount;
        std::vector<std::string> neighbors;
        std::vector<std::wstring> samplePaths;
    };

  private:
    static constexpr size_t kBuckets = 512;
    Vertex* buckets_[kBuckets]{};
    Vertex* all_        = nullptr;
    size_t vertexCount_ = 0;
    size_t edgeCount_   = 0;
    uint32_t epoch_     = 0;

    static size_t hashName(const std::string& s) { // DJB2
        uint64_t h = 5381;
        for (unsigned char c : s)
            h = ((h << 5) + h) + c;
        return static_cast<size_t>(h % kBuckets);
    }

  public:
    DependencyGraph() = default;
    ~DependencyGraph() { clear(); }
    DependencyGraph(const DependencyGraph&)            = delete;
    DependencyGraph& operator=(const DependencyGraph&) = delete;

    // O(1) average
    Vertex* findVertex(const std::string& name) const {
        for (Vertex* v = buckets_[hashName(name)]; v; v = v->nextInBucket)
            if (v->name == name)
                return v;
        return nullptr;
    }
    // O(1) average
    Vertex* ensureVertex(const std::string& name, VertexKind kind) {
        if (Vertex* v = findVertex(name))
            return v;
        Vertex* v       = new Vertex(name, kind);
        const size_t b  = hashName(name);
        v->nextInBucket = buckets_[b];
        buckets_[b]     = v;
        v->nextAll      = all_;
        all_            = v;
        ++vertexCount_;
        return v;
    }
    // O(1). Caller guarantees the file is not already linked to this vertex.
    void linkFile(Vertex* v, FileRecord* f) {
        v->files = new FileEdge{f, v->files};
        ++v->fileCount;
        ++edgeCount_;
    }
    // O(E_v)
    bool unlinkFile(Vertex* v, const FileRecord* f) {
        FileEdge** link = &v->files;
        while (*link) {
            if ((*link)->file == f) {
                FileEdge* d = *link;
                *link       = d->next;
                delete d;
                --v->fileCount;
                --edgeCount_;
                return true;
            }
            link = &(*link)->next;
        }
        return false;
    }
    // Undirected relation. O(d)
    void linkVertices(Vertex* a, Vertex* b) {
        if (!a || !b || a == b)
            return;
        for (LinkEdge* e = a->links; e; e = e->next)
            if (e->to == b)
                return;
        a->links = new LinkEdge{b, a->links};
        ++a->degree;
        b->links = new LinkEdge{a, b->links};
        ++b->degree;
        ++edgeCount_;
    }

    // Breadth-first traversal. visit(Vertex&, depth) -> bool (false stops). O(V + E) bounded by maxDepth.
    template <class Visit> size_t bfs(Vertex* start, size_t maxDepth, Visit visit) {
        if (!start)
            return 0;
        const uint32_t ep = ++epoch_;
        struct Item {
            Vertex* v;
            size_t depth;
        };
        LinkedQueue<Item> q;
        start->mark = ep;
        q.push({start, 0});
        size_t visited = 0;
        Item it{nullptr, 0};
        while (q.pop(it)) {
            ++visited;
            if (!visit(*it.v, it.depth))
                break;
            if (it.depth >= maxDepth)
                continue;
            for (LinkEdge* e = it.v->links; e; e = e->next)
                if (e->to->mark != ep) {
                    e->to->mark = ep;
                    q.push({e->to, it.depth + 1});
                }
        }
        return visited;
    }

    // Depth-first traversal (explicit LIFO stack). visit(Vertex&, depth) -> bool. O(V + E).
    template <class Visit> size_t dfs(Vertex* start, Visit visit) {
        if (!start)
            return 0;
        const uint32_t ep = ++epoch_;
        struct Item {
            Vertex* v;
            size_t depth;
        };
        RollbackStack<Item> st;
        st.push({start, 0});
        size_t visited = 0;
        Item it{nullptr, 0};
        while (st.pop(it)) {
            if (it.v->mark == ep)
                continue;
            it.v->mark = ep;
            ++visited;
            if (!visit(*it.v, it.depth))
                break;
            for (LinkEdge* e = it.v->links; e; e = e->next)
                if (e->to->mark != ep)
                    st.push({e->to, it.depth + 1});
        }
        return visited;
    }

    // The app was uninstalled: every file attached to it becomes an orphaned leftover, and (DFS)
    // every project that uses it is flagged. Returns the number of leftover files. O(E_app + V + E).
    size_t markUninstalled(const std::string& appName, bool value = true) {
        Vertex* app = findVertex(appName);
        if (!app || app->kind != VertexKind::App)
            return 0;
        app->uninstalled = value;
        size_t n         = 0;
        for (FileEdge* e = app->files; e; e = e->next) {
            e->file->isOrphaned = value;
            ++n;
        }
        dfs(app, [&](Vertex& v, size_t depth) {
            if (depth > 0 && v.kind == VertexKind::Project)
                v.dependsOnMissingApp = value;
            return depth < 2 || v.kind == VertexKind::Project; // stop fanning out through hub categories
        });
        return n;
    }

    // Vertices within `maxDepth` hops of `start` (BFS order). O(V + E).
    std::vector<std::pair<std::string, size_t>> relatedTo(const std::string& name, size_t maxDepth = 2) {
        std::vector<std::pair<std::string, size_t>> out;
        bfs(findVertex(name), maxDepth, [&](Vertex& v, size_t d) {
            if (d > 0)
                out.emplace_back(v.name, d);
            return true;
        });
        return out;
    }

    // O(V + sum of neighbor names + samples)
    std::vector<VertexView> snapshot(size_t maxSamples = 5) const {
        std::vector<VertexView> out;
        for (const Vertex* v = all_; v; v = v->nextAll) {
            VertexView vv{v->name, v->kind, v->uninstalled, v->dependsOnMissingApp, v->fileCount, {}, {}};
            for (const LinkEdge* e = v->links; e; e = e->next)
                vv.neighbors.push_back(e->to->name);
            for (const FileEdge* e = v->files; e && vv.samplePaths.size() < maxSamples; e = e->next)
                vv.samplePaths.push_back(e->file->fullPath);
            out.push_back(std::move(vv));
        }
        return out;
    }

    // Drops all FILE edges but keeps vertices and vertex relations (used before a re-index). O(E).
    void clearFileEdges() {
        for (Vertex* v = all_; v; v = v->nextAll) {
            while (v->files) {
                FileEdge* d = v->files;
                v->files    = d->next;
                delete d;
            }
            v->fileCount = 0;
        }
        // vertex-vertex edges are counted once per pair
        size_t pairs = 0;
        for (Vertex* v = all_; v; v = v->nextAll)
            pairs += v->degree;
        edgeCount_ = pairs / 2;
    }

    size_t vertexCount() const { return vertexCount_; }
    size_t edgeCount() const { return edgeCount_; }

    // O(V + E)
    void clear() {
        Vertex* v = all_;
        while (v) {
            for (FileEdge* e = v->files; e;) {
                FileEdge* t = e;
                e           = e->next;
                delete t;
            }
            for (LinkEdge* e = v->links; e;) {
                LinkEdge* t = e;
                e           = e->next;
                delete t;
            }
            Vertex* t = v;
            v         = v->nextAll;
            delete t;
        }
        all_ = nullptr;
        for (size_t i = 0; i < kBuckets; ++i)
            buckets_[i] = nullptr;
        vertexCount_ = edgeCount_ = 0;
    }
};

} // namespace swan::ds
