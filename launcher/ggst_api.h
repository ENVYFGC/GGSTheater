#pragma once
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <cstdint>
#include <string>
#include <vector>
#include <fstream>
#include "msgpack_lite.h"

namespace api {

struct Session {
    std::string userId, token, version;
    int platform = 3, language = 2;
    bool ok = false;
};

inline std::string JsonText(const std::string& j, const std::string& key)
{
    const size_t k = j.find("\"" + key + "\"");
    if (k == std::string::npos) return {};
    size_t p = j.find(':', k);
    if (p == std::string::npos) return {};
    ++p;
    while (p < j.size() && j[p] == ' ') ++p;
    if (p < j.size() && j[p] == '"') {
        const size_t e = j.find('"', p + 1);
        return e == std::string::npos ? std::string() : j.substr(p + 1, e - p - 1);
    }
    size_t e = p;
    while (e < j.size() && j[e] != ',' && j[e] != '}') ++e;
    return j.substr(p, e - p);
}

inline Session LoadSession(const std::wstring& path)
{
    Session s;
    std::ifstream f(path, std::ios::binary);
    if (!f) return s;
    const std::string j((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    s.userId = JsonText(j, "user_id");
    s.token = JsonText(j, "token");
    s.version = JsonText(j, "version");
    s.platform = std::atoi(JsonText(j, "platform").c_str());
    s.language = std::atoi(JsonText(j, "language").c_str());
    s.ok = !s.userId.empty() && !s.token.empty() && !s.version.empty();
    return s;
}

const uint8_t kGcmKey[32] = {0xee, 0xbc, 0x1f, 0x57, 0x48, 0x7f, 0x51, 0x92, 0x1c, 0x04, 0x65, 0x66, 0x5f, 0x8a, 0xe6, 0xd1,
                             0x65, 0x8b, 0xb2, 0x6d, 0xe6, 0xf8, 0xa0, 0x69, 0xa3, 0x52, 0x02, 0x93, 0xa5, 0x72, 0x07, 0x8f};

inline bool Gcm(bool encrypt, const uint8_t* iv, const uint8_t* in, size_t n, uint8_t* out, uint8_t* tag)
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) == 0 &&
        BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM, sizeof(BCRYPT_CHAIN_MODE_GCM), 0) == 0 &&
        BCryptGenerateSymmetricKey(alg, &key, nullptr, 0, (PUCHAR)kGcmKey, 32, 0) == 0) {
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
        BCRYPT_INIT_AUTH_MODE_INFO(info);
        info.pbNonce = const_cast<PUCHAR>(iv);
        info.cbNonce = 12;
        info.pbTag = tag;
        info.cbTag = 16;
        ULONG got = 0;
        const NTSTATUS st = encrypt ? BCryptEncrypt(key, const_cast<PUCHAR>(in), (ULONG)n, &info, nullptr, 0, out, (ULONG)n, &got, 0)
                                    : BCryptDecrypt(key, const_cast<PUCHAR>(in), (ULONG)n, &info, nullptr, 0, out, (ULONG)n, &got, 0);
        ok = st == 0 && got == n;
    }
    if (key) BCryptDestroyKey(key);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

inline std::string Base64Url(const std::vector<uint8_t>& d)
{
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string o;
    size_t i = 0;
    for (; i + 2 < d.size(); i += 3) {
        const uint32_t v = (d[i] << 16) | (d[i + 1] << 8) | d[i + 2];
        o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63]; o += t[v & 63];
    }
    if (i + 1 == d.size()) {
        const uint32_t v = d[i] << 16;
        o += t[v >> 18]; o += t[(v >> 12) & 63];
    } else if (i + 2 == d.size()) {
        const uint32_t v = (d[i] << 16) | (d[i + 1] << 8);
        o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63];
    }
    return o;
}

inline bool Post(const std::wstring& path, const std::string& body, std::vector<uint8_t>& reply, std::string& err)
{
    HINTERNET s = WinHttpOpen(L"GGST/Steam", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET c = s ? WinHttpConnect(s, L"ggst-game.guiltygear.com", INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    HINTERNET r = c ? WinHttpOpenRequest(c, L"POST", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    bool ok = false;
    if (r) {
        WinHttpSetTimeouts(r, 10000, 10000, 20000, 20000);
        const wchar_t* headers = L"Content-Type: application/x-www-form-urlencoded\r\nx-client-version: 1\r\ncache-control: no-store\r\n";
        if (WinHttpSendRequest(r, headers, static_cast<DWORD>(-1L), const_cast<char*>(body.data()), (DWORD)body.size(), (DWORD)body.size(), 0) &&
            WinHttpReceiveResponse(r, nullptr)) {
            DWORD code = 0, sz = sizeof(code);
            WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &sz, nullptr);
            uint8_t buf[8192];
            DWORD got = 0;
            while (WinHttpReadData(r, buf, sizeof(buf), &got) && got && reply.size() < (8u << 20)) reply.insert(reply.end(), buf, buf + got);
            ok = code == 200;
            if (!ok) err = "server answered HTTP " + std::to_string(code);
        } else {
            err = "no answer from the GGST server (error " + std::to_string(GetLastError()) + ")";
        }
    } else {
        err = "cannot open a connection to the GGST server";
    }
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    return ok;
}

inline bool Call(const Session& se, const char* endpoint, const mp::Value& body, mp::Value& out, std::string& err)
{
    if (!se.ok) { err = "no saved online session"; return false; }
    const mp::Value msg = mp::Value::Arr({mp::Value::Arr({mp::Value::Str(se.userId), mp::Value::Str(se.token), mp::Value::Int(se.language),
                                                         mp::Value::Str(se.version), mp::Value::Int(se.platform)}),
                                          body});
    std::vector<uint8_t> plain;
    mp::Pack(msg, plain);
    uint8_t iv[12];
    if (BCryptGenRandom(nullptr, iv, sizeof(iv), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) { err = "random IV failed"; return false; }
    std::vector<uint8_t> packet(12 + plain.size() + 16);
    memcpy(packet.data(), iv, 12);
    if (!Gcm(true, iv, plain.data(), plain.size(), packet.data() + 12, packet.data() + 12 + plain.size())) { err = "encryption failed"; return false; }
    std::vector<uint8_t> reply;
    std::wstring path = L"/api/";
    for (const char* p = endpoint; *p; ++p) path += static_cast<wchar_t>(*p);
    if (!Post(path, "data=" + Base64Url(packet), reply, err)) return false;
    if (reply.size() < 28) { err = "reply too short"; return false; }
    std::vector<uint8_t> dec(reply.size() - 28);
    uint8_t tag[16];
    memcpy(tag, reply.data() + reply.size() - 16, 16);
    if (!Gcm(false, reply.data(), reply.data() + 12, dec.size(), dec.data(), tag)) { err = "reply could not be decrypted"; return false; }
    bool parsed = false;
    try {
        mp::Reader rd(dec.data(), dec.size());
        parsed = rd.Read(out) && out.IsArr() && out.Size() >= 2;
    } catch (...) {
        parsed = false;
    }
    if (!parsed) { err = "reply could not be read"; return false; }
    const int64_t result = out[0][1].AsInt();
    if (result != 0) { err = "server refused the request (code " + std::to_string(result) + "); the session may have expired"; return false; }
    return true;
}

struct Player {
    std::string id, name;
};

inline bool SearchPlayers(const Session& se, const std::string& name, std::vector<Player>& players, std::string& err)
{
    mp::Value out;
    if (!Call(se, "user/search_player", mp::Value::Arr({mp::Value::Int(0), mp::Value::Str(name), mp::Value::Int(-1), mp::Value::Int(6)}), out, err))
        return false;
    const mp::Value& body = out[1];
    players.clear();
    for (const mp::Value& p : body[2].a) players.push_back({p[0].AsStr(), p[1].AsStr()});
    return true;
}

struct Filter {
    int sort = 1, page = 0, count = 20, chara1 = -1, chara2 = -1, control1 = -1, control2 = -1, mode = -1, rankFrom = 0, rankTo = 22, floorFrom = 0, floorTo = 99;
    std::string userId;
};

struct Side {
    std::string id, name;
    int chara = -1, control = -1, rank = 0;
    int64_t score = 0;
};

struct Replay {
    uint64_t id = 0;
    int version = 0, floor = 0, result = 0, mode = 0, plays = 0;
    Side p1, p2;
    std::string date;
};

inline bool ListReplays(const Session& se, const Filter& f, std::vector<Replay>& rows, std::string& err)
{
    using mp::Value;
    std::vector<Value> users;
    if (!f.userId.empty()) users.push_back(Value::Str(f.userId));
    const bool ranked = f.mode == 7;
    const Value search = Value::Arr({Value::Int(-1), Value::Int(0), Value::Int(ranked ? f.rankFrom : 0), Value::Int(ranked ? f.rankTo : 22),
                                     Value::Int(f.mode == 1 ? f.floorFrom : 0), Value::Int(f.mode == 1 ? f.floorTo : 99), Value::Arr(users), Value::Int(f.chara1),
                                     Value::Int(f.control1), Value::Int(f.chara2), Value::Int(f.control2), Value::Int(0), Value::Int(0), Value::Int(f.mode)});
    mp::Value out;
    if (!Call(se, "catalog/get_replay", Value::Arr({Value::Int(f.sort), Value::Int(f.page), Value::Int(f.count), search, Value::Int(6)}), out, err))
        return false;
    rows.clear();
    for (const Value& e : out[1][3].a) {
        Replay r;
        r.id = e[0].AsUInt();
        r.version = static_cast<int>(e[1].AsInt());
        r.floor = static_cast<int>(e[2].AsInt());
        const size_t pb = e[5].IsArr() ? 5 : 7;
        r.p1.chara = static_cast<int>(e[3].AsInt());
        r.p2.chara = static_cast<int>(e[pb == 7 ? 5 : 4].AsInt());
        if (pb == 7) {
            r.p1.control = static_cast<int>(e[4].AsInt());
            r.p2.control = static_cast<int>(e[6].AsInt());
        }
        for (size_t k = 0; k < 2; ++k) {
            const Value& u = e[pb + k];
            Side& s = k == 0 ? r.p1 : r.p2;
            s.id = u[0].AsStr();
            s.name = u[1].AsStr();
            s.rank = static_cast<int>(u[5].AsInt());
            s.score = u[6].AsInt();
        }
        r.result = static_cast<int>(e[pb + 2].AsInt());
        r.date = e[pb + 3].AsStr();
        r.mode = static_cast<int>(e[pb + 4].AsInt());
        r.plays = static_cast<int>(e[pb + 5].AsInt());
        rows.push_back(r);
    }
    return true;
}

inline const char* ControlName(int c)
{
    return c == 0 ? "Classic" : c == 1 ? "Nexus" : "";
}

inline const char* CharaName(int id)
{
    static const char* const k[] = {"Sol", "Ky", "May", "Axl", "Chipp", "Potemkin", "Faust", "Millia", "Zato-1", "Ramlethal", "Leo", "Nagoriyuki",
                                    "Giovanna", "Anji", "I-No", "Goldlewis", "Jack-O'", "Happy Chaos", "Baiken", "Testament", "Bridget", "Sin",
                                    "Bedman?", "Asuka", "Johnny", "Elphelt", "A.B.A", "Slayer", "Dizzy", "Venom", "Unika", "Lucy", "Jam", "Robo-Ky", "Ragna"};
    return id >= 0 && id < static_cast<int>(sizeof(k) / sizeof(k[0])) ? k[id] : "?";
}
constexpr int kCharaCount = 35;

inline std::string RankName(int r)
{
    static const char* const cat[] = {"Iron", "Bronze", "Silver", "Gold", "Platinum", "Diamond"};
    static const char* const vq[] = {"Vanquisher", "Vanquisher I Ignis", "Vanquisher II Virtus", "Vanquisher III Vindex"};
    if (r >= 1 && r <= 18) return std::string(cat[(r - 1) / 3]) + " " + std::to_string((r - 1) % 3 + 1);
    if (r >= 19 && r <= 22) return vq[r - 19];
    if (r == 0) return "Placement";
    return "rank " + std::to_string(r);
}

inline const char* CharaCode(int id)
{
    static const char* const k[] = {"SOL", "KYK", "MAY", "AXL", "CHP", "POT", "FAU", "MLL", "ZAT", "RAM", "LEO", "NAG", "GIO", "ANJ", "INO", "GLD", "JKO",
                                    "COS", "BKN", "TST", "BGT", "SIN", "BED", "ASK", "JHN", "ELP", "ABA", "SLY", "DZY", "VEN", "UNI", "LUC", "USG", "ABS", "KAO"};
    return id >= 0 && id < static_cast<int>(sizeof(k) / sizeof(k[0])) ? k[id] : "";
}

inline void AppendUtf8(std::string& o, uint32_t cp)
{
    if (cp < 0x80) o += static_cast<char>(cp);
    else if (cp < 0x800) { o += static_cast<char>(0xC0 | (cp >> 6)); o += static_cast<char>(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { o += static_cast<char>(0xE0 | (cp >> 12)); o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); o += static_cast<char>(0x80 | (cp & 0x3F)); }
    else { o += static_cast<char>(0xF0 | (cp >> 18)); o += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); o += static_cast<char>(0x80 | (cp & 0x3F)); }
}

inline std::string JsonString(const std::string& j, const std::string& key)
{
    const size_t k = j.find("\"" + key + "\"");
    if (k == std::string::npos) return {};
    size_t p = j.find(':', k);
    if (p == std::string::npos) return {};
    p = j.find('"', p);
    if (p == std::string::npos) return {};
    std::string o;
    for (size_t i = p + 1; i < j.size(); ++i) {
        const char c = j[i];
        if (c == '"') break;
        if (c != '\\' || i + 1 >= j.size()) { o += c; continue; }
        const char e = j[++i];
        if (e == 'n') o += '\n';
        else if (e == 't') o += '\t';
        else if (e == 'r') continue;
        else if (e == 'u' && i + 4 < j.size()) {
            uint32_t cp = std::strtoul(j.substr(i + 1, 4).c_str(), nullptr, 16);
            i += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && i + 6 < j.size() && j[i + 1] == '\\' && j[i + 2] == 'u') {
                const uint32_t lo = std::strtoul(j.substr(i + 3, 4).c_str(), nullptr, 16);
                if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); i += 6; }
            }
            AppendUtf8(o, cp);
        } else o += e;
    }
    return o;
}

inline long long JsonInt(const std::string& j, const std::string& key)
{
    return std::atoll(JsonText(j, key).c_str());
}

inline bool GetProfile(const Session& se, const std::string& playerId, std::string& json, std::string& err)
{
    mp::Value out;
    if (!Call(se, "statistics/get",
              mp::Value::Arr({mp::Value::Str(playerId), mp::Value::Int(7), mp::Value::Int(-1), mp::Value::Int(-1), mp::Value::Int(-1), mp::Value::Int(-1),
                              mp::Value::Int(1)}),
              out, err))
        return false;
    json = out[1][1].AsStr();
    return !json.empty();
}

inline bool GetAvatarPng(const Session& se, const std::string& playerId, std::vector<uint8_t>& png, std::string& err)
{
    mp::Value out;
    if (!Call(se, "tus/read", mp::Value::Arr({mp::Value::Str(playerId), mp::Value::Int(1)}), out, err)) return false;
    const std::string t = out[1][1].AsStr();
    png.clear();
    uint32_t acc = 0;
    int bits = 0;
    for (char c : t) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '-' || c == '+') v = 62;
        else if (c == '_' || c == '/') v = 63;
        else continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) { bits -= 8; png.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF)); }
    }
    if (png.empty()) { err = "no avatar"; return false; }
    return true;
}

inline std::string FullRankName(int rank, long long dr)
{
    if (rank == 19 && dr > 0) return dr >= 1800 ? "Vanquisher III Vindex" : dr >= 1700 ? "Vanquisher II Virtus" : dr >= 1600 ? "Vanquisher I Ignis" : "Vanquisher";
    return RankName(rank);
}

inline std::string FloorName(int f)
{
    return f >= 99 ? std::string("Celestial") : std::to_string(f) + "F";
}

inline std::string MatchType(int mode, int floor)
{
    if (mode == 7) return "Ranked";
    if (mode == 1) return "Duel Tower " + FloorName(floor);
    return "type " + std::to_string(mode);
}

inline std::string ScoreText(int64_t v)
{
    return v >= 10000000 ? std::to_string(v - 10000000) + " DR" : std::to_string(v) + " RP";
}

}
