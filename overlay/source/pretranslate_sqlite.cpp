#include "pretranslate_online.hpp"

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <cctype>
#include <string>
#include <vector>
#include <algorithm>

// Minimal read-only SQLite table scanner.
// Reads page by page (no whole-DB load), walks one table B-tree, decodes records
// (varint / serial types / overflow pages) and writes {"source":"translation"} JSON.

namespace {

struct SqliteDb {
    FILE* f = nullptr;
    uint32_t pageSize = 4096;
    uint32_t usable = 4096;

    ~SqliteDb() { if (f) fclose(f); }
};

bool readPageAt(SqliteDb& db, uint32_t pgno, std::vector<uint8_t>& dst) {
    if (pgno == 0) return false;
    long long off = (long long)(pgno - 1) * (long long)db.pageSize;
    if (fseek(db.f, (long)off, SEEK_SET) != 0) return false;
    dst.resize(db.pageSize);
    return fread(dst.data(), 1, db.pageSize, db.f) == db.pageSize;
}

uint32_t be16(const uint8_t* p) { return ((uint32_t)p[0] << 8) | p[1]; }
uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

size_t readVarint(const uint8_t* p, size_t avail, uint64_t& out) {
    out = 0;
    for (int i = 0; i < 8 && i < (int)avail; ++i) {
        out = (out << 7) | (uint64_t)(p[i] & 0x7F);
        if (!(p[i] & 0x80)) return (size_t)i + 1;
    }
    if (avail >= 9) {
        out = (out << 8) | (uint64_t)p[8];
        return 9;
    }
    return avail;
}

struct Col {
    int kind = 0;   // 0 other/null, 1 text, 2 int
    std::string text;
    long long ival = 0;
};

bool parseRecord(const uint8_t* data, size_t len, std::vector<Col>& cols) {
    cols.clear();
    if (!len) return false;
    uint64_t headerSize = 0;
    size_t n = readVarint(data, len, headerSize);
    if (headerSize > len || headerSize < n) return false;

    std::vector<uint64_t> serials;
    size_t pos = n;
    while (pos < (size_t)headerSize) {
        uint64_t st = 0;
        size_t used = readVarint(data + pos, (size_t)headerSize - pos, st);
        if (!used) return false;
        serials.push_back(st);
        pos += used;
    }
    pos = (size_t)headerSize;
    for (uint64_t st : serials) {
        Col c;
        if (st == 8) { c.kind = 2; c.ival = 0; }
        else if (st == 9) { c.kind = 2; c.ival = 1; }
        else if (st >= 1 && st <= 6) {
            static const size_t lens[] = {0, 1, 2, 3, 4, 6, 8};
            size_t l = lens[st];
            if (pos + l > len) return false;
            long long v = (data[pos] & 0x80) ? -1 : 0;
            for (size_t k = 0; k < l; ++k) v = (v << 8) | data[pos + k];
            pos += l;
            c.kind = 2; c.ival = v;
        } else if (st == 7) {
            if (pos + 8 > len) return false;
            pos += 8;
        } else if (st >= 12) {
            size_t l = (size_t)((st - 12) / 2);
            if (pos + l > len) return false;
            if (st & 1) {
                c.kind = 1;
                c.text.assign((const char*)data + pos, l);
            }
            pos += l;
        }
        if (pos > len) return false;
        cols.push_back(std::move(c));
    }
    return true;
}

bool readPayload(SqliteDb& db, const uint8_t* cell, size_t avail,
                 std::string& out, size_t& consumed) {
    uint64_t payloadSize = 0;
    size_t n1 = readVarint(cell, avail, payloadSize);
    if (!n1 || n1 >= avail) return false;
    uint64_t rowid = 0;
    size_t n2 = readVarint(cell + n1, avail - n1, rowid);
    if (!n2) return false;
    size_t hdr = n1 + n2;
    if (payloadSize == 0) { out.clear(); consumed = hdr; return true; }

    const uint32_t U = db.usable;
    uint32_t maxLocal = U - 35;
    uint32_t local = 0;
    if (payloadSize <= maxLocal) {
        local = (uint32_t)payloadSize;
    } else {
        uint32_t minLocal = ((U - 12) * 32 / 255) - 23;
        if (payloadSize <= minLocal) local = (uint32_t)payloadSize;
        else {
            local = minLocal + (uint32_t)((payloadSize - minLocal) % (U - 4));
            if (local > maxLocal) local = minLocal;
        }
    }
    if (hdr + local > avail) return false;
    out.assign((const char*)(cell + hdr), local);
    consumed = hdr + local;

    uint32_t remaining = (uint32_t)payloadSize - local;
    if (remaining == 0) return true;

    if (hdr + local + 4 > avail) return false;
    uint32_t next = be32(cell + hdr + local);
    consumed = hdr + local + 4;
    std::vector<uint8_t> ov;
    int guard = 0;
    while (remaining != 0 && next != 0 && ++guard < 100000) {
        if (!readPageAt(db, next, ov)) return false;
        uint32_t chunk = remaining < (U - 4) ? remaining : (U - 4);
        out.append((const char*)ov.data() + 4, chunk);
        remaining -= chunk;
        next = be32(ov.data());
    }
    return remaining == 0;
}

void appendJsonEscaped(FILE* out, const std::string& s) {
    fputc('"', out);
    for (unsigned char c : s) {
        switch (c) {
            case '"': fputs("\\\"", out); break;
            case '\\': fputs("\\\\", out); break;
            case '\n': fputs("\\n", out); break;
            case '\r': fputs("\\r", out); break;
            case '\t': fputs("\\t", out); break;
            default:
                if (c < 0x20) fprintf(out, "\\u%04x", (unsigned)c);
                else fputc(c, out);
        }
    }
    fputc('"', out);
}

std::string trimStr(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

std::string unwrapTrans(const std::string& raw) {
    std::string t = trimStr(raw);
    if (t.empty() || t[0] != '{') return t;
    size_t i = 1;
    std::string best;
    int bestPri = 99;
    static const char* keys[] = {"userTrans", "usertrans", "machineTrans", "machinetrans",
                                 "translation", "target", "trans", "text", "zh", "result"};
    while (i < t.size()) {
        size_t q1 = t.find('"', i);
        if (q1 == std::string::npos) break;
        size_t q2 = t.find('"', q1 + 1);
        if (q2 == std::string::npos) break;
        std::string key = t.substr(q1 + 1, q2 - q1 - 1);
        size_t colon = t.find(':', q2 + 1);
        if (colon == std::string::npos) break;
        size_t p = colon + 1;
        while (p < t.size() && (t[p] == ' ' || t[p] == '\t')) ++p;
        if (p < t.size() && t[p] == '"') {
            std::string val;
            bool esc = false;
            size_t k = p + 1;
            for (; k < t.size(); ++k) {
                char ch = t[k];
                if (esc) { val += ch; esc = false; continue; }
                if (ch == '\\') { esc = true; continue; }
                if (ch == '"') break;
                val += ch;
            }
            int pri = 50;
            for (int ki = 0; ki < 10; ++ki) {
                if (key == keys[ki]) { pri = ki; break; }
            }
            if (!val.empty() && pri < bestPri) { best = val; bestPri = pri; }
            i = (k < t.size()) ? k + 1 : t.size();
        } else {
            break;
        }
    }
    return best.empty() ? t : best;
}

std::string normalizeCol(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (c == '_' || c == ' ') continue;
        o += (char)tolower(c);
    }
    return o;
}

void splitTopLevel(const std::string& s, std::vector<std::string>& parts) {
    int depth = 0;
    char quote = 0;
    std::string cur;
    for (char c : s) {
        if (quote) {
            cur += c;
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') {
            quote = c;
            cur += c;
            continue;
        }
        if (c == '[') {
            quote = ']';
            cur += c;
            continue;
        }
        if (c == '(') ++depth;
        else if (c == ')') --depth;
        if (c == ',' && depth == 0) {
            parts.push_back(cur);
            cur.clear();
            continue;
        }
        cur += c;
    }
    if (!cur.empty()) parts.push_back(cur);
}

std::string firstToken(std::string s) {
    s = trimStr(s);
    if (s.empty()) return {};
    if (s[0] == '"' || s[0] == '`' || s[0] == '[') {
        char close = (s[0] == '[') ? ']' : s[0];
        size_t e = s.find(close, 1);
        if (e == std::string::npos) e = s.size();
        return s.substr(1, e - 1);
    }
    size_t e = 0;
    while (e < s.size() && !isspace((unsigned char)s[e]) && s[e] != '(') ++e;
    return s.substr(0, e);
}

bool matchesAny(const std::string& col, const char* const* candidates, int n) {
    for (int i = 0; i < n; ++i) {
        if (col == candidates[i]) return true;
    }
    return false;
}

struct TablePick {
    std::string name;
    uint32_t rootp = 0;
    int sourceCol = -1;
    int transCol = -1;
    int score = -1;
};

bool findSchemaTable(SqliteDb& db, TablePick& best, std::string& err) {
    const char* srcKeys[] = {"source", "origin", "original", "src", "jp", "raw"};
    const char* trKeys[] = {"machinetrans", "usertrans", "translation", "target", "trans", "zh", "text", "result"};

    std::vector<uint32_t> stack;
    stack.push_back(1);
    std::vector<uint8_t> pg;
    int visited = 0;
    while (!stack.empty()) {
        if (++visited > 10000) break;
        uint32_t pgno = stack.back();
        stack.pop_back();
        if (!readPageAt(db, pgno, pg)) continue;
        size_t hdr = (pgno == 1) ? 100 : 0;
        if (pg.size() < hdr + 8) continue;
        uint8_t ptype = pg[hdr];
        uint32_t ncells = be16(&pg[hdr + 3]);
        if (ptype == 0x05) {
            if (hdr + 12 > pg.size()) continue;
            uint32_t right = be32(&pg[hdr + 8]);
            for (uint32_t i = 0; i < ncells; ++i) {
                size_t ptrOff = hdr + 12 + i * 2;
                if (ptrOff + 2 > pg.size()) break;
                uint32_t cellOff = be16(&pg[ptrOff]);
                if (cellOff + 4 > pg.size()) continue;
                stack.push_back(be32(&pg[cellOff]));
            }
            if (right) stack.push_back(right);
        } else if (ptype == 0x0D) {
            for (uint32_t i = 0; i < ncells; ++i) {
                size_t ptrOff = hdr + 8 + i * 2;
                if (ptrOff + 2 > pg.size()) break;
                uint32_t cellOff = be16(&pg[ptrOff]);
                if (cellOff >= pg.size()) continue;
                std::string payload;
                size_t consumed = 0;
                if (!readPayload(db, &pg[cellOff], pg.size() - cellOff, payload, consumed)) continue;
                std::vector<Col> cols;
                if (!parseRecord((const uint8_t*)payload.data(), payload.size(), cols)) continue;
                if (cols.size() < 5) continue;
                if (cols[0].kind != 1 || cols[0].text != "table") continue;
                if (cols[1].kind != 1 || cols[4].kind != 1) continue;
                std::string name = cols[1].text;
                uint32_t rootp = (cols[3].kind == 2) ? (uint32_t)cols[3].ival : 0;
                if (rootp == 0) continue;
                const std::string& sql = cols[4].text;
                size_t lp = sql.find('(');
                size_t rp = sql.rfind(')');
                if (lp == std::string::npos || rp == std::string::npos || rp <= lp) continue;
                std::vector<std::string> parts;
                splitTopLevel(sql.substr(lp + 1, rp - lp - 1), parts);
                std::vector<std::string> colNames;
                for (const auto& part : parts) {
                    std::string t = trimStr(part);
                    if (t.empty()) continue;
                    std::string low = t;
                    for (auto& c : low) c = (char)tolower((unsigned char)c);
                    if (low.rfind("constraint", 0) == 0 || low.rfind("primary", 0) == 0 ||
                        low.rfind("unique", 0) == 0 || low.rfind("check", 0) == 0 ||
                        low.rfind("foreign", 0) == 0) continue;
                    std::string nm = normalizeCol(firstToken(t));
                    if (!nm.empty()) colNames.push_back(nm);
                }
                int sci = -1, tci = -1;
                for (size_t ci = 0; ci < colNames.size(); ++ci) {
                    if (sci < 0 && matchesAny(colNames[ci], srcKeys, 6)) sci = (int)ci;
                    if (tci < 0 && matchesAny(colNames[ci], trKeys, 8)) tci = (int)ci;
                }
                if (sci < 0 || tci < 0 || sci == tci) continue;
                int score = (name == "artificialtrans") ? 2 : 1;
                if (score > best.score) {
                    best.name = name;
                    best.rootp = rootp;
                    best.sourceCol = sci;
                    best.transCol = tci;
                    best.score = score;
                }
            }
        }
    }
    if (best.score < 0) { err = "no table with source/translation columns"; return false; }
    return true;
}

bool walkTableRows(SqliteDb& db, uint32_t rootp, int srcCol, int trCol,
                   FILE* out, size_t& entries) {
    std::vector<uint32_t> stack;
    stack.push_back(rootp);
    std::vector<uint8_t> pg;
    int visited = 0;
    while (!stack.empty()) {
        if (++visited > 200000) return false;
        uint32_t pgno = stack.back();
        stack.pop_back();
        if (!readPageAt(db, pgno, pg)) return false;
        if (pg.size() < 8) continue;
        uint8_t ptype = pg[0];
        uint32_t ncells = be16(&pg[3]);
        if (ptype == 0x05) {
            if (12 > pg.size()) continue;
            uint32_t right = be32(&pg[8]);
            for (uint32_t i = 0; i < ncells; ++i) {
                size_t ptrOff = 12 + i * 2;
                if (ptrOff + 2 > pg.size()) break;
                uint32_t co = be16(&pg[ptrOff]);
                if (co + 4 > pg.size()) continue;
                stack.push_back(be32(&pg[co]));
            }
            if (right) stack.push_back(right);
        } else if (ptype == 0x0D) {
            for (uint32_t i = 0; i < ncells; ++i) {
                size_t ptrOff = 8 + i * 2;
                if (ptrOff + 2 > pg.size()) break;
                uint32_t co = be16(&pg[ptrOff]);
                if (co >= pg.size()) continue;
                std::string pl;
                size_t consumed = 0;
                if (!readPayload(db, &pg[co], pg.size() - co, pl, consumed)) continue;
                std::vector<Col> cols;
                if (!parseRecord((const uint8_t*)pl.data(), pl.size(), cols)) continue;
                if (srcCol >= (int)cols.size() || trCol >= (int)cols.size()) continue;
                if (cols[srcCol].kind != 1 || cols[trCol].kind != 1) continue;
                std::string src = trimStr(cols[srcCol].text);
                std::string tr = unwrapTrans(cols[trCol].text);
                if (src.empty() || tr.empty()) continue;
                if (entries) fputc(',', out);
                appendJsonEscaped(out, src);
                fputc(':', out);
                appendJsonEscaped(out, tr);
                ++entries;
            }
        }
    }
    return true;
}

} // namespace

namespace PreTranslateOnline {

bool convertSqliteToJson(const std::string& sqlitePath, const std::string& jsonPath,
                         size_t& outEntries, std::string& err) {
    outEntries = 0;
    SqliteDb db;
    db.f = fopen(sqlitePath.c_str(), "rb");
    if (!db.f) { err = "cannot open sqlite file"; return false; }
    uint8_t hdr[100];
    if (fread(hdr, 1, 100, db.f) != 100) { err = "sqlite header too short"; return false; }
    if (memcmp(hdr, "SQLite format 3", 15) != 0) { err = "not a sqlite file"; return false; }
    uint32_t ps = be16(hdr + 16);
    if (ps == 1) ps = 65536;
    if (ps < 512 || ps > 65536) { err = "bad page size"; return false; }
    uint32_t reserved = hdr[20];
    db.pageSize = ps;
    db.usable = ps - reserved;

    TablePick pick;
    if (!findSchemaTable(db, pick, err)) return false;

    FILE* out = fopen(jsonPath.c_str(), "wb");
    if (!out) { err = "cannot create json file"; return false; }
    fputc('{', out);
    size_t entries = 0;
    bool ok = walkTableRows(db, pick.rootp, pick.sourceCol, pick.transCol, out, entries);
    fputc('}', out);
    fclose(out);
    if (!ok) {
        err = "failed while walking table btree";
        remove(jsonPath.c_str());
        return false;
    }
    outEntries = entries;
    if (entries == 0) {
        remove(jsonPath.c_str());
        err = "table has no usable rows";
        return false;
    }
    return true;
}

} // namespace PreTranslateOnline
