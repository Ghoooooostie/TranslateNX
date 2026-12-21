#include "pretranslate.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <algorithm>
#include <unordered_map>
#include <mutex>

#include <sys/stat.h>
#include <dirent.h>

namespace {

// ---- 16KB buffered byte reader (streaming, never loads whole file) ----
struct FileReader {
    FILE* f = nullptr;
    unsigned char* buf = nullptr;   // 16KB heap buffer (kept off the small worker stack)
    size_t pos = 0, len = 0;
    bool eof = false;

    explicit FileReader(FILE* fp) : f(fp) {
        buf = new unsigned char[16384];
        if (!buf) eof = true;
    }
    ~FileReader() { delete[] buf; }
    FileReader(const FileReader&) = delete;
    FileReader& operator=(const FileReader&) = delete;

    inline int get() {
        if (!buf) return -1;
        if (pos >= len) {
            if (eof) return -1;
            len = fread(buf, 1, 16384, f);
            pos = 0;
            if (len == 0) { eof = true; return -1; }
        }
        return buf[pos++];
    }
};

std::string trimCopy(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

// ---- UTF-8 helpers ----
void appendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out += (char)cp;
    } else if (cp <= 0x7FF) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

uint32_t nextCp(const std::string& s, size_t& i) {
    if (i >= s.size()) return 0;
    unsigned char c = (unsigned char)s[i];
    if (c < 0x80) { ++i; return c; }
    int extra = 0;
    uint32_t cp = 0;
    if ((c & 0xE0) == 0xC0) { extra = 1; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { extra = 2; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { extra = 3; cp = c & 0x07; }
    else { ++i; return 0xFFFD; }
    if (i + (size_t)extra >= s.size()) { ++i; return 0xFFFD; }
    for (int k = 1; k <= extra; ++k) {
        unsigned char cc = (unsigned char)s[i + k];
        if ((cc & 0xC0) != 0x80) { ++i; return 0xFFFD; }
        cp = (cp << 6) | (cc & 0x3F);
    }
    i += (size_t)extra + 1;
    return cp;
}

bool isKeptCp(uint32_t cp) {
    if (cp < 0x80) return (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
    if (cp >= 0x2000 && cp <= 0x206F) return false;
    if (cp >= 0x3000 && cp <= 0x303F) return cp == 0x3005; // keep 々
    if (cp >= 0xFF00 && cp <= 0xFF0F) return false;
    if (cp >= 0xFF1A && cp <= 0xFF20) return false;
    if (cp >= 0xFF3B && cp <= 0xFF40) return false;
    if (cp >= 0xFF5B && cp <= 0xFF65) return false;
    if (cp >= 0xFFE0 && cp <= 0xFFEF) return false;
    if (cp >= 0xFE30 && cp <= 0xFE4F) return false;
    if (cp == 0x30FB) return false;
    if (cp == 0x00A0) return false;
    return true;
}

std::string normalizeText(const std::string& text) {
    std::string s = text;
    // take the part after the first Japanese opening quote
    size_t pos = s.find("\xE3\x80\x8C");
    if (pos != std::string::npos && pos + 3 < s.size()) s = s.substr(pos + 3);

    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = nextCp(s, i);
        if (!cp) continue;
        if (cp >= 0xFF01 && cp <= 0xFF5E) cp -= 0xFEE0;
        if (!isKeptCp(cp)) continue;
        if (cp < 0x80) {
            if (cp >= 'A' && cp <= 'Z') cp = cp - 'A' + 'a';
            out += (char)cp;
        } else {
            appendUtf8(out, cp);
        }
    }
    return out;
}

// ---- streaming JSON helpers ----
void skipWs(FileReader& r, int& c) {
    while (c >= 0 && (c == ' ' || c == '\t' || c == '\r' || c == '\n')) c = r.get();
}

void skipStringBody(FileReader& r) {
    for (;;) {
        int c = r.get();
        if (c < 0) return;
        if (c == '\\') { r.get(); continue; }
        if (c == '"') return;
    }
}

bool readJsonString(FileReader& r, std::string& out, size_t maxLen = 4096) {
    out.clear();
    for (;;) {
        int c = r.get();
        if (c < 0) return false;
        if (c == '"') return true;
        if (c == '\\') {
            int e = r.get();
            if (e < 0) return false;
            char ch = 0;
            switch (e) {
                case '"': ch = '"'; break;
                case '\\': ch = '\\'; break;
                case '/': ch = '/'; break;
                case 'n': ch = '\n'; break;
                case 'r': ch = '\r'; break;
                case 't': ch = '\t'; break;
                case 'b': ch = '\b'; break;
                case 'f': ch = '\f'; break;
                case 'u': {
                    uint32_t cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        int h = r.get();
                        if (h < 0) return false;
                        uint32_t v = 0;
                        if (h >= '0' && h <= '9') v = (uint32_t)(h - '0');
                        else if (h >= 'a' && h <= 'f') v = (uint32_t)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') v = (uint32_t)(h - 'A' + 10);
                        cp = (cp << 4) | v;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        int b1 = r.get(), b2 = r.get();
                        if (b1 == '\\' && b2 == 'u') {
                            uint32_t lo = 0;
                            for (int k = 0; k < 4; ++k) {
                                int h = r.get();
                                if (h < 0) return false;
                                uint32_t v = 0;
                                if (h >= '0' && h <= '9') v = (uint32_t)(h - '0');
                                else if (h >= 'a' && h <= 'f') v = (uint32_t)(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') v = (uint32_t)(h - 'A' + 10);
                                lo = (lo << 4) | v;
                            }
                            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            }
                        }
                    }
                    if (out.size() < maxLen) appendUtf8(out, cp);
                    continue;
                }
                default: ch = (char)e; break;
            }
            if (out.size() < maxLen) out += ch;
        } else {
            if (out.size() < maxLen) out += (char)c;
        }
    }
}

void skipJsonValue(FileReader& r, int c) {
    if (c == '"') { skipStringBody(r); return; }
    if (c == '{' || c == '[') {
        int depth = 0;
        for (;;) {
            if (c < 0) return;
            if (c == '"') { skipStringBody(r); c = r.get(); continue; }
            if (c == '{' || c == '[') ++depth;
            else if (c == '}' || c == ']') {
                --depth;
                if (depth <= 0) return;
            }
            c = r.get();
        }
    }
    while (c >= 0) {
        if (c == ',' || c == '}' || c == ']' || c == ' ' || c == '\t' || c == '\r' || c == '\n') return;
        c = r.get();
    }
}

// ---- matching state ----
struct QueryState {
    std::vector<std::string> queries;
    std::vector<std::string> norm;
    std::vector<float> bestScore;
    std::vector<std::string> bestTrans;
    std::vector<bool> exact;
    std::vector<std::vector<uint32_t>> qcps;
    std::string lastNormSrc;
    std::vector<uint32_t> lastSrcCps;
    int threshold = 70;
};

float similarityCps(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
    const size_t n = a.size(), m = b.size();
    if (n == 0 || m == 0) return 0.0f;
    if (n == m && std::equal(a.begin(), a.end(), b.begin())) return 1.0f;
    if (n > 255 || m > 255) return 0.0f;
    int prev[256], cur[256];
    for (size_t j = 0; j <= m; ++j) prev[j] = (int)j;
    for (size_t i = 1; i <= n; ++i) {
        cur[0] = (int)i;
        for (size_t j = 1; j <= m; ++j) {
            int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            int v1 = prev[j] + 1;
            int v2 = cur[j - 1] + 1;
            int v3 = prev[j - 1] + cost;
            int v = v1 < v2 ? v1 : v2;
            cur[j] = v < v3 ? v : v3;
        }
        for (size_t j = 0; j <= m; ++j) prev[j] = cur[j];
    }
    const size_t maxLen = n > m ? n : m;
    float sim = 1.0f - (float)prev[m] / (float)maxLen;
    return sim < 0.0f ? 0.0f : sim;
}

void considerPair(QueryState& st, const std::string& rawSrc, const std::string& rawTrans) {
    std::string src = trimCopy(rawSrc);
    std::string trans = trimCopy(rawTrans);
    if (src.empty() || trans.empty()) return;

    const int n = (int)st.queries.size();
    bool needNorm = false;
    for (int i = 0; i < n; ++i) {
        if (st.bestScore[i] >= 1.0f) continue;
        if (src == st.queries[i]) {
            st.bestScore[i] = 1.0f; st.bestTrans[i] = trans; st.exact[i] = true;
            continue;
        }
        needNorm = true;
    }
    if (!needNorm) return;

    std::string normSrc = normalizeText(src);
    if (normSrc.empty()) return;

    for (int i = 0; i < n; ++i) {
        if (st.bestScore[i] >= 1.0f) continue;
        const std::string& q = st.norm[i];

        if (q.empty()) continue;
        if (q.size() >= 6 && q == normSrc) {
            st.bestScore[i] = 1.0f; st.bestTrans[i] = trans; st.exact[i] = true;
            continue;
        }
        if (st.threshold >= 100) continue;
        const size_t la = q.size(), lb = normSrc.size();
        const size_t maxLen = la > lb ? la : lb;
        if (maxLen == 0) continue;
        const size_t diff = la > lb ? (la - lb) : (lb - la);
        const float maxDiff = 1.0f - (float)st.threshold / 100.0f;
        if ((float)diff/(float)maxLen > maxDiff) continue;
        if (q.size() > 255) continue;

        // lazy decode of candidate
        if (st.lastNormSrc != normSrc) {
            st.lastNormSrc = normSrc;
            st.lastSrcCps.clear();
            size_t k = 0;
            while (k < normSrc.size()) {
                uint32_t cp = nextCp(normSrc, k);
                if (cp) st.lastSrcCps.push_back(cp);
            }
        }
        float sim = similarityCps(st.qcps[i], st.lastSrcCps);
        if (sim * 100.0f >= (float)st.threshold && sim > st.bestScore[i]) {
            st.bestScore[i] = sim;
            st.bestTrans[i] = trans;
            st.exact[i] = false;
        }
    }
}

// ---- JSON record (array element object) ----
static const char* kSourceKeys[] = {"source", "origin", "original", "src", "jp", "raw"};
static const char* kTransKeys[] = {"userTrans", "usertrans", "machineTrans", "machinetrans",
                                    "translation", "target", "trans", "text", "zh", "result"};

std::string unwrapNestedTrans(const std::string& in) {
    std::string t = trimCopy(in);
    if (t.empty() || t[0] != '{') return t;
    size_t q1 = t.find(':');
    if (q1 == std::string::npos) return t;
    size_t a = t.find('"', q1 + 1);
    if (a == std::string::npos) return t;
    std::string v;
    bool esc = false;
    for (size_t i = a + 1; i < t.size(); ++i) {
        char ch = t[i];
        if (esc) { v += ch; esc = false; continue; }
        if (ch == '\\') { esc = true; continue; }
        if (ch == '"') break;
        v += ch;
    }
    return v.empty() ? t : v;
}

void processRecordFields(QueryState& st,
        const std::vector<std::pair<std::string, std::string>>& fields) {
    std::string source, trans;
    for (const char* k : kSourceKeys) {
        for (const auto& f : fields) {
            if (f.first == k && !f.second.empty()) { source = f.second; break; }
        }
        if (!source.empty()) break;
    }
    for (const char* k : kTransKeys) {
        for (const auto& f : fields) {
            if (f.first == k && !f.second.empty()) { trans = f.second; break; }
        }
        if (!trans.empty()) break;
    }
    if (source.empty() || trans.empty()) return;
    considerPair(st, source, unwrapNestedTrans(trans));
}

void parseRecordObject(FileReader& r,
                       QueryState& st) {
    std::vector<std::pair<std::string, std::string>> fields;
    bool done = false;
    while (!done) {
        int c = r.get();
        skipWs(r, c);
        if (c < 0) break;
        if (c == '}') { done = true; break; }
        if (c == ',') continue;
        if (c != '"') { skipJsonValue(r, c); continue; }
        std::string key, val;
        if (!readJsonString(r, key, 64)) break;
        c = r.get();
        skipWs(r, c);
        if (c != ':') { if (c >= 0) skipJsonValue(r, c); continue; }
        c = r.get();
        skipWs(r, c);
        if (c == '"') {
            if (readJsonString(r, val, 4096)) {
                if (fields.size() < 16) fields.emplace_back(key, val);
            }
        } else {
            skipJsonValue(r, c);
        }
    }
    processRecordFields(st, fields);
}

void scanFlatObject(FileReader& r, QueryState& st) {
    std::string key, val;
    int c = r.get();
    for (;;) {
        skipWs(r, c);
        if (c < 0) return;
        if (c == '}') {
            // top-level object ended; if more objects follow (JSONL), parse as records
            int p = r.get();
            if (p < 0) return;
            while (p == ' ' || p == '\t' || p == '\r' || p == '\n') {
                p = r.get();
                if (p < 0) return;
            }
            if (p == '{') {
                parseRecordObject(r, st);
                c = r.get();
                continue;
            }
            return;
        }
        if (c == ',') { c = r.get(); continue; }
        if (c != '"') { skipJsonValue(r, c); c = r.get(); continue; }
        if (!readJsonString(r, key, 512)) return;
        c = r.get();
        skipWs(r, c);
        if (c != ':') { if (c >= 0) skipJsonValue(r, c); c = r.get(); continue; }
        c = r.get();
        skipWs(r, c);
        if (c == '"') {
            if (readJsonString(r, val, 4096)) considerPair(st, key, val);
        } else {
            skipJsonValue(r, c);
        }
        c = r.get();
    }
}

void scanArray(FileReader& r, QueryState& st) {
    int c = r.get();
    for (;;) {
        skipWs(r, c);
        if (c < 0) return;
        if (c == ']') return;
        if (c == ',') { c = r.get(); continue; }
        if (c == '{') parseRecordObject(r, st);
        else skipJsonValue(r, c);
        c = r.get();
    }
}

void scanFile(const std::string& path, QueryState& st) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return;
    FileReader r(f);
    int c = r.get();
    while (c >= 0 && (c == ' ' || c == '\t' || c == '\r' || c == '\n')) c = r.get();
    if (c == '{') {
        scanFlatObject(r, st);
    } else if (c == '[') {
        scanArray(r, st);
    } else if (c >= 0) {
        // TSV / plain text: "source<TAB>translation" per line
        std::string line;
        line += (char)c;
        for (;;) {
            int ch = r.get();
            if (ch < 0 || ch == '\n') {
                std::string t = trimCopy(line);
                size_t tab = t.find('\t');
                if (tab != std::string::npos) considerPair(st, t.substr(0, tab), t.substr(tab + 1));
                line.clear();
                if (ch < 0) break;
            } else if (ch != '\r') {
                line += (char)ch;
            }
        }
    }
    fclose(f);
}

bool hasSuffixNoCase(const std::string& s, const char* suf) {
    const size_t n = strlen(suf);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (tolower((unsigned char)s[s.size() - n + i]) != tolower((unsigned char)suf[i])) return false;
    }
    return true;
}

void collectFiles(const std::string& path, std::vector<std::string>& out) {
    if (path.empty()) return;
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR* d = opendir(path.c_str());
        if (!d) return;
        std::vector<std::string> names;
        while (struct dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            std::string nm = e->d_name;
            if (hasSuffixNoCase(nm, ".json") || hasSuffixNoCase(nm, ".tsv") || hasSuffixNoCase(nm, ".txt")) {
                names.push_back(nm);
            }
        }
        closedir(d);
        std::sort(names.begin(), names.end());
        for (const auto& nm : names) {
            if (out.size() >= 16) break;
            std::string full = path;
            if (!full.empty() && full.back() != '/') full += '/';
            full += nm;
            struct stat fs{};
            if (stat(full.c_str(), &fs) == 0 && S_ISREG(fs.st_mode) &&
                (unsigned long long)fs.st_size <= 64ULL * 1024 * 1024) {
                out.push_back(full);
            }
        }
    } else if (S_ISREG(st.st_mode)) {
        out.push_back(path);
    }
}

struct CacheEntry {
    std::string trans;
    float score = 0.0f;
    bool exact = false;
};

std::mutex g_cacheMutex;
std::unordered_map<std::string, CacheEntry> g_cache;
std::string g_cachePath;
int g_cacheThreshold = -1;

} // namespace

namespace PreTranslate {

std::string normalize(const std::string& text) {
    return normalizeText(text);
}

void clearCache() {
    std::lock_guard<std::mutex> lk(g_cacheMutex);
    g_cache.clear();
}

bool available(const std::string& path) {
    if (path.empty()) return false;
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) return false;
    if (S_ISREG(st.st_mode)) return st.st_size > 0;
    if (S_ISDIR(st.st_mode)) {
        std::vector<std::string> files;
        collectFiles(path, files);
        return !files.empty();
    }
    return false;
}

std::vector<PreTranslateHit> lookup(const std::vector<std::string>& queries,
                                    const std::string& path,
                                    int thresholdPercent) {
    const size_t n = queries.size();
    std::vector<PreTranslateHit> out(n);
    if (n == 0 || path.empty()) return out;
    if (thresholdPercent < 0) thresholdPercent = 0;
    if (thresholdPercent > 100) thresholdPercent = 100;

    QueryState st;
    st.threshold = thresholdPercent;
    st.queries.resize(n);
    st.norm.resize(n);
    st.bestScore.assign(n, -1.0f);
    st.bestTrans.resize(n);
    st.exact.assign(n, false);
    st.qcps.resize(n);

    std::vector<size_t> pending;
    {
        std::lock_guard<std::mutex> lk(g_cacheMutex);
        if (g_cachePath != path || g_cacheThreshold != thresholdPercent) {
            g_cache.clear();
            g_cachePath = path;
            g_cacheThreshold = thresholdPercent;
        }
        for (size_t i = 0; i < n; ++i) {
            std::string q = trimCopy(queries[i]);
            st.queries[i] = q;
            if (q.empty()) continue;
            auto it = g_cache.find(q);
            if (it != g_cache.end()) {
                out[i].translation = it->second.trans;
                out[i].score = it->second.score;
                out[i].exact = it->second.exact;
                continue;
            }
            st.norm[i] = normalize(q);
            size_t k = 0;
            while (k < st.norm[i].size()) {
                uint32_t cp = nextCp(st.norm[i], k);
                if (cp) st.qcps[i].push_back(cp);
            }
            pending.push_back(i);
        }
    }
    if (pending.empty()) return out;

    std::vector<std::string> files;
    collectFiles(path, files);
    for (const auto& f : files) scanFile(f, st);

    std::lock_guard<std::mutex> lk(g_cacheMutex);
    if (g_cachePath != path || g_cacheThreshold != thresholdPercent) {
        g_cache.clear();
        g_cachePath = path;
        g_cacheThreshold = thresholdPercent;
    }
    if (g_cache.size() > 512) g_cache.clear();
    for (size_t i : pending) {
        if (!st.queries[i].empty()) {
            CacheEntry ce;
            if (st.bestScore[i] > 0.0f) {
                ce.trans = st.bestTrans[i];
                ce.score = st.bestScore[i];
                ce.exact = st.exact[i];
            }
            if (g_cache.size() < 512) g_cache[st.queries[i]] = ce;
            out[i].translation = ce.trans;
            out[i].score = ce.score;
            out[i].exact = ce.exact;
        }
    }
    return out;
}

} // namespace PreTranslate
