#include "pretranslate_online.hpp"
#include "http_client.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <ctime>
#include <string>
#include <vector>
#include <algorithm>
#include <sys/stat.h>
#include <zlib.h>

namespace PreTranslateOnline {

const char* kCatalogUrl = "https://www.flamecho.top/trans-games.json";
const char* kCatalogCachePath = "sdmc:/switch/TranslateNX/pretranslate_catalog.json";

namespace {

std::string jsonUnescape(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c != '\\' || i + 1 >= s.size()) { o += c; continue; }
        char e = s[++i];
        if (e == 'n') o += '\n';
        else if (e == 'r') o += '\r';
        else if (e == 't') o += '\t';
        else if (e == 'b') o += '\b';
        else if (e == 'f') o += '\f';
        else if (e == 'u' && i + 4 < s.size()) {
            unsigned cp = 0;
            bool ok = true;
            for (int k = 1; k <= 4; ++k) {
                char h = s[i + k];
                cp <<= 4;
                if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                else { ok = false; break; }
            }
            i += 4;
            if (!ok) { o += '?'; continue; }
            if (cp < 0x80) o += (char)cp;
            else if (cp < 0x800) {
                o += (char)(0xC0 | (cp >> 6));
                o += (char)(0x80 | (cp & 0x3F));
            } else {
                o += (char)(0xE0 | (cp >> 12));
                o += (char)(0x80 | ((cp >> 6) & 0x3F));
                o += (char)(0x80 | (cp & 0x3F));
            }
        } else {
            o += e;
        }
    }
    return o;
}

bool objString(const std::string& obj, const char* key, std::string& out) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = 0;
    while ((p = obj.find(pat, p)) != std::string::npos) {
        size_t after = p + pat.size();
        size_t c = obj.find(':', after);
        if (c == std::string::npos) return false;
        size_t q = c + 1;
        while (q < obj.size() && (obj[q] == ' ' || obj[q] == '\t' || obj[q] == '\r' || obj[q] == '\n' || obj[q] == ':')) ++q;
        if (q >= obj.size() || obj[q] != '"') { p = after; continue; }
        std::string raw;
        bool esc = false;
        size_t k = q + 1;
        for (; k < obj.size(); ++k) {
            char ch = obj[k];
            if (esc) { raw += '\\'; raw += ch; esc = false; continue; }
            if (ch == '\\') { esc = true; continue; }
            if (ch == '"') break;
            raw += ch;
        }
        out = jsonUnescape(raw);
        return true;
    }
    return false;
}

bool sliceBalanced(const std::string& s, size_t open, size_t& endOut) {
    if (open >= s.size()) return false;
    char openCh = s[open];
    char closeCh = (openCh == '{') ? '}' : (openCh == '[' ? ']' : 0);
    if (!closeCh) return false;
    int depth = 0;
    bool inStr = false, esc = false;
    for (size_t i = open; i < s.size(); ++i) {
        char c = s[i];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') { inStr = true; continue; }
        if (c == openCh) ++depth;
        else if (c == closeCh) {
            --depth;
            if (depth == 0) { endOut = i; return true; }
        }
    }
    return false;
}

bool extractPreUrl(const std::string& obj, std::string& url) {
    size_t d = obj.find("\"dls\"");
    if (d == std::string::npos) return false;
    size_t lb = obj.find('[', d);
    if (lb == std::string::npos) return false;
    size_t rb = 0;
    if (!sliceBalanced(obj, lb, rb)) return false;
    size_t p = lb + 1;
    while (p < rb) {
        size_t o = obj.find('{', p);
        if (o == std::string::npos || o > rb) break;
        size_t oe = 0;
        if (!sliceBalanced(obj, o, oe) || oe > rb) break;
        std::string item = obj.substr(o, oe - o + 1);
        std::string t, u;
        if (objString(item, "t", t) && t == "\xE9\xA2\x84\xE7\xBF\xBB\xE8\xAF\x91") {
            if (objString(item, "u", u) && u.rfind("http", 0) == 0) {
                url = u;
                return true;
            }
        }
        p = oe + 1;
    }
    return false;
}

uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool endsWithNoCase(const std::string& s, const char* suf) {
    size_t n = strlen(suf);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (tolower((unsigned char)s[s.size() - n + i]) != tolower((unsigned char)suf[i])) return false;
    }
    return true;
}

struct ZipEntryInfo {
    std::string name;
    uint16_t method = 0;
    uint32_t compSize = 0;
    uint32_t uncompSize = 0;
    uint32_t localOff = 0;
};

bool readZipDict(FILE* f, std::vector<ZipEntryInfo>& out, std::string& err) {
    if (fseek(f, 0, SEEK_END) != 0) { err = "zip seek failed"; return false; }
    long sz = ftell(f);
    if (sz <= 22) { err = "zip too small"; return false; }
    long tailLen = sz < 65557 ? sz : 65557;
    std::vector<uint8_t> tail((size_t)tailLen);
    fseek(f, sz - tailLen, SEEK_SET);
    if (fread(tail.data(), 1, tail.size(), f) != tail.size()) { err = "zip tail read failed"; return false; }
    long eocd = -1;
    for (long i = (long)tail.size() - 22; i >= 0; --i) {
        if (rd32(&tail[(size_t)i]) == 0x06054b50u) { eocd = i; break; }
    }
    if (eocd < 0) { err = "zip EOCD not found"; return false; }
    uint16_t entries = rd16(&tail[(size_t)eocd + 10]);
    uint32_t cdSize = rd32(&tail[(size_t)eocd + 12]);
    uint32_t cdOff = rd32(&tail[(size_t)eocd + 16]);
    if (cdSize > 16u * 1024 * 1024) { err = "zip directory too big"; return false; }
    std::vector<uint8_t> cd(cdSize);
    if (fseek(f, (long)cdOff, SEEK_SET) != 0 || fread(cd.data(), 1, cd.size(), f) != cd.size()) {
        err = "zip directory read failed";
        return false;
    }
    size_t p = 0;
    for (uint16_t i = 0; i < entries && p + 46 <= cd.size(); ++i) {
        if (rd32(&cd[p]) != 0x02014b50u) break;
        ZipEntryInfo e;
        e.method = rd16(&cd[p + 10]);
        e.compSize = rd32(&cd[p + 20]);
        e.uncompSize = rd32(&cd[p + 24]);
        uint16_t nl = rd16(&cd[p + 28]);
        uint16_t el = rd16(&cd[p + 30]);
        uint16_t cl = rd16(&cd[p + 32]);
        e.localOff = rd32(&cd[p + 42]);
        if (p + 46 + nl > cd.size()) break;
        e.name.assign((const char*)&cd[p + 46], nl);
        out.push_back(std::move(e));
        p += 46 + nl + el + cl;
    }
    return !out.empty();
}

bool inflateEntryToFile(FILE* zf, long long dataOff, uint32_t method, uint32_t compSize,
                        uint32_t uncompSize, const std::string& dest, std::string& err) {
    if (compSize > 150u * 1024 * 1024 || uncompSize > 200u * 1024 * 1024) {
        err = "zip entry too large";
        return false;
    }
    if (fseek(zf, (long)dataOff, SEEK_SET) != 0) { err = "zip seek entry failed"; return false; }
    FILE* out = fopen(dest.c_str(), "wb");
    if (!out) { err = "cannot create file"; return false; }

    std::vector<uint8_t> inBuf(16384);
    std::vector<uint8_t> outBuf(16384);
    if (method == 0) {
        uint32_t left = compSize;
        while (left > 0) {
            size_t want = left < inBuf.size() ? left : inBuf.size();
            size_t got = fread(inBuf.data(), 1, want, zf);
            if (got == 0) break;
            fwrite(inBuf.data(), 1, got, out);
            left -= (uint32_t)got;
        }
        fclose(out);
        return true;
    }
    if (method != 8) {
        fclose(out);
        remove(dest.c_str());
        err = "unsupported zip compression";
        return false;
    }
    z_stream zs{};
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
        fclose(out);
        remove(dest.c_str());
        err = "inflateInit2 failed";
        return false;
    }
    uint32_t left = compSize;
    int zres = Z_OK;
    for (;;) {
        if (zs.avail_in == 0 && left > 0) {
            size_t want = left < inBuf.size() ? left : inBuf.size();
            size_t got = fread(inBuf.data(), 1, want, zf);
            if (got == 0) break;
            zs.next_in = inBuf.data();
            zs.avail_in = (uInt)got;
            left -= (uint32_t)got;
        }
        zs.next_out = outBuf.data();
        zs.avail_out = (uInt)outBuf.size();
        zres = inflate(&zs, Z_NO_FLUSH);
        if (zres != Z_OK && zres != Z_STREAM_END && zres != Z_BUF_ERROR) break;
        size_t have = outBuf.size() - (size_t)zs.avail_out;
        if (have) {
            if (fwrite(outBuf.data(), 1, have, out) != have) { zres = Z_ERRNO; break; }
        }
        if (zres == Z_STREAM_END) break;
        if (zres == Z_BUF_ERROR && zs.avail_in == 0 && left == 0) break;
    }
    inflateEnd(&zs);
    fclose(out);
    if (zres != Z_STREAM_END) {
        remove(dest.c_str());
        err = "inflate failed";
        return false;
    }
    return true;
}

} // namespace

bool parseCatalogJson(const std::string& json, std::vector<PreTranslateGameInfo>& out, std::string& err) {
    out.clear();
    size_t a = json.find('[');
    if (a == std::string::npos) { err = "catalog is not a JSON array"; return false; }
    size_t p = a + 1;
    while (p < json.size()) {
        size_t o = json.find('{', p);
        if (o == std::string::npos) break;
        size_t oe = 0;
        if (!sliceBalanced(json, o, oe)) break;
        std::string obj = json.substr(o, oe - o + 1);
        p = oe + 1;
        if (obj.find("\xE9\xA2\x84\xE7\xBF\xBB\xE8\xAF\x91") == std::string::npos) continue;
        PreTranslateGameInfo g;
        if (!objString(obj, "name", g.name) || g.name.empty()) continue;
        if (!extractPreUrl(obj, g.url)) continue;
        objString(obj, "plat", g.platform);
        objString(obj, "transDate", g.transDate);
        out.push_back(std::move(g));
    }
    std::stable_sort(out.begin(), out.end(), [](const PreTranslateGameInfo& x, const PreTranslateGameInfo& y) {
        return x.transDate > y.transDate;
    });
    if (out.empty()) { err = "catalog has no pre-translation entries"; return false; }
    return true;
}

bool loadCatalog(std::vector<PreTranslateGameInfo>& out, std::string& err, bool forceRefresh) {
    std::string body;
    bool haveBody = false;
    if (!forceRefresh) {
        struct stat st{};
        if (stat(kCatalogCachePath, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
            (long long)time(nullptr) - (long long)st.st_mtime < 24LL * 3600LL) {
            FILE* f = fopen(kCatalogCachePath, "rb");
            if (f) {
                body.resize((size_t)st.st_size);
                size_t got = fread(&body[0], 1, body.size(), f);
                fclose(f);
                body.resize(got);
                haveBody = got > 0;
            }
        }
    }
    if (!haveBody) {
        HttpResponse resp = HttpClient::get(kCatalogUrl, {"Cache-Control: no-cache"});
        if (resp.ok() && !resp.body.empty()) {
            body = std::move(resp.body);
            haveBody = true;
            FILE* f = fopen(kCatalogCachePath, "wb");
            if (f) { fwrite(body.data(), 1, body.size(), f); fclose(f); }
        } else {
            FILE* f = fopen(kCatalogCachePath, "rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                long sz = ftell(f);
                fseek(f, 0, SEEK_SET);
                if (sz > 0) {
                    body.resize((size_t)sz);
                    body.resize(fread(&body[0], 1, body.size(), f));
                    haveBody = !body.empty();
                }
                fclose(f);
            }
            if (!haveBody) {
                err = resp.statusCode == 0 ? ("network: " + resp.errorStr) : ("HTTP " + std::to_string(resp.statusCode));
                return false;
            }
        }
    }
    return parseCatalogJson(body, out, err);
}

std::string sanitizeFileName(const std::string& name) {
    std::string o;
    for (unsigned char c : name) {
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|') continue;
        o += (char)c;
        if (o.size() >= 72) break;
    }
    while (!o.empty() && (o.back() == ' ' || o.back() == '.')) o.pop_back();
    while (!o.empty() && ((unsigned char)o.front() & 0xC0) == 0x80) o.erase(o.begin());
    if (o.empty()) o = "pre_lib";
    return o;
}

bool extractZipToJson(const std::string& zipPath, const std::string& dir,
                      const std::string& baseName, std::string& outPath, std::string& err) {
    err.clear();
    if (dir.empty()) { err = "library dir is empty"; return false; }
    FILE* zf = fopen(zipPath.c_str(), "rb");
    if (!zf) { err = "cannot open zip file"; return false; }
    std::vector<ZipEntryInfo> entries;
    if (!readZipDict(zf, entries, err)) { fclose(zf); return false; }

    int pick = -1, pri = 99;
    for (int i = 0; i < (int)entries.size(); ++i) {
        const auto& e = entries[i];
        if (e.name.empty() || e.name.back() == '/') continue;
        if (e.name[0] == '.' || e.name.find("/.") != std::string::npos) continue;
        int p = -1;
        if (endsWithNoCase(e.name, ".json") || endsWithNoCase(e.name, ".tsv")) p = 1;
        else if (endsWithNoCase(e.name, ".sqlite") || endsWithNoCase(e.name, ".db")) p = 2;
        if (p >= 0 && p < pri) { pri = p; pick = i; }
    }
    if (pick < 0) { fclose(zf); err = "zip has no json/sqlite library"; return false; }

    const ZipEntryInfo e = entries[pick];
    uint8_t lh[30];
    if (fseek(zf, (long)e.localOff, SEEK_SET) != 0 || fread(lh, 1, 30, zf) != 30 ||
        rd32(lh) != 0x04034b50u) {
        fclose(zf);
        err = "zip local header invalid";
        return false;
    }
    uint16_t lnl = rd16(lh + 26);
    uint16_t lel = rd16(lh + 28);
    long long dataOff = (long long)e.localOff + 30 + lnl + lel;

    std::string target = dir;
    if (target.back() != '/') target += '/';
    target += baseName + ".json";

    if (pri == 1) {
        std::string part = target + ".part";
        if (!inflateEntryToFile(zf, dataOff, e.method, e.compSize, e.uncompSize, part, err)) {
            fclose(zf);
            return false;
        }
        fclose(zf);
        remove(target.c_str());
        if (rename(part.c_str(), target.c_str()) != 0) {
            remove(part.c_str());
            err = "cannot finalize file";
            return false;
        }
        outPath = target;
        return true;
    }

    std::string tmpSqlite = dir;
    if (tmpSqlite.back() != '/') tmpSqlite += '/';
    tmpSqlite += "_tmp_conv.sqlite";
    if (!inflateEntryToFile(zf, dataOff, e.method, e.compSize, e.uncompSize, tmpSqlite, err)) {
        fclose(zf);
        return false;
    }
    fclose(zf);
    size_t entriesOut = 0;
    bool ok = convertSqliteToJson(tmpSqlite, target, entriesOut, err);
    remove(tmpSqlite.c_str());
    if (!ok) return false;
    outPath = target;
    return true;
}

bool downloadAndInstall(const PreTranslateGameInfo& game, const std::string& dir,
                        std::string& outPath, std::string& err) {
    err.clear();
    outPath.clear();
    if (game.url.empty()) { err = "empty url"; return false; }
#ifndef _WIN32
    mkdir("sdmc:/switch/TranslateNX", 0777);
    mkdir(dir.c_str(), 0777);
    struct stat st{};
    if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) { err = "cannot create library directory"; return false; }
#else
    if (dir.empty()) { err = "empty dir"; return false; }
#endif

    std::string zipPath = dir;
    if (zipPath.back() != '/') zipPath += '/';
    zipPath += "_dl_tmp.zip";
    if (!HttpClient::downloadToFile(game.url, zipPath, err, 300L, 150LL * 1024 * 1024)) return false;
    std::string base = sanitizeFileName(game.name);
    bool ok = extractZipToJson(zipPath, dir, base, outPath, err);
    remove(zipPath.c_str());
    return ok;
}

} // namespace PreTranslateOnline
