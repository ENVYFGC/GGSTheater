#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <filesystem>
#include "zlib.h"

namespace save {

namespace fs = std::filesystem;

inline const char kSaveKey[] = "uzJnRV7u5P0JOnIzSmXExWOd83vpm9am";

inline bool ReadAll(const fs::path& p, std::vector<uint8_t>& out)
{
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

inline bool WriteAll(const fs::path& p, const uint8_t* data, size_t n)
{
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(n));
    return static_cast<bool>(f);
}

inline bool AesEcbDecrypt(std::vector<uint8_t>& buf)
{
    if (buf.size() % 16) buf.resize((buf.size() + 15) / 16 * 16, 0);
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) == 0 &&
        BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0) == 0 &&
        BCryptGenerateSymmetricKey(alg, &key, nullptr, 0, (PUCHAR)kSaveKey, 32, 0) == 0) {
        ULONG got = 0;
        ok = BCryptDecrypt(key, buf.data(), (ULONG)buf.size(), nullptr, nullptr, 0, buf.data(), (ULONG)buf.size(), &got, 0) == 0;
    }
    if (key) BCryptDestroyKey(key);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

inline bool Inflate(const std::vector<uint8_t>& in, std::vector<uint8_t>& out)
{
    z_stream s{};
    if (inflateInit(&s) != Z_OK) return false;
    s.next_in = const_cast<Bytef*>(in.data());
    s.avail_in = (uInt)in.size();
    out.clear();
    uint8_t chunk[1 << 16];
    int r = Z_OK;
    while (r != Z_STREAM_END) {
        s.next_out = chunk;
        s.avail_out = sizeof(chunk);
        r = inflate(&s, Z_NO_FLUSH);
        if (r != Z_OK && r != Z_STREAM_END) { inflateEnd(&s); return false; }
        out.insert(out.end(), chunk, chunk + (sizeof(chunk) - s.avail_out));
        if (out.size() > (8u << 20)) { inflateEnd(&s); return false; }
        if (r == Z_OK && s.avail_in == 0 && s.avail_out != 0) break;
    }
    inflateEnd(&s);
    return !out.empty();
}

inline bool DecryptReplaySave(const fs::path& sav, std::vector<uint8_t>& raw, std::string& err)
{
    std::vector<uint8_t> a;
    std::error_code sizeErr;
    const auto fileSize = fs::file_size(sav, sizeErr);
    if (!sizeErr && fileSize > (8u << 20)) { err = "file too large for a replay save"; return false; }
    if (!ReadAll(sav, a)) { err = "cannot read file"; return false; }
    if (a.size() > (8u << 20)) { err = "file too large for a replay save"; return false; }
    if (a.size() >= 16 && memcmp(a.data(), "REPL", 4) == 0) { raw.assign(a.begin() + 16, a.end()); return true; }
    if (!AesEcbDecrypt(a)) { err = "AES step 1 failed"; return false; }
    std::vector<uint8_t> z;
    if (!Inflate(a, z)) { err = "zlib step failed (not a replay save?)"; return false; }
    const size_t n = z.size();
    if (!AesEcbDecrypt(z)) { err = "AES step 2 failed"; return false; }
    z.resize(n);
    if (n < 16 || memcmp(z.data(), "REPL", 4) != 0) { err = "decrypted data does not start with REPL"; return false; }
    raw.assign(z.begin() + 16, z.end());
    return true;
}

constexpr size_t kReplayInfoSize = 0x2B8;

inline bool FindReplayInfo(const fs::path& sav, const fs::path& out)
{
    const std::wstring name = sav.filename().wstring();
    if (name.size() < 7 || _wcsnicmp(name.c_str(), L"REP", 3) != 0) return false;
    const int fileId = _wtoi(name.c_str() + 3);
    std::vector<uint8_t> list;
    std::string err;
    if (!DecryptReplaySave(sav.parent_path() / L"REPLAY.sav", list, err)) return false;
    for (size_t o = 0; o + kReplayInfoSize <= list.size(); o += kReplayInfoSize) {
        const int32_t id = *reinterpret_cast<const int32_t*>(list.data() + o + 0x10);
        const bool valid = list[o + 0x14] != 0;
        if (valid && id == fileId) return WriteAll(out, list.data() + o, kReplayInfoSize);
    }
    return false;
}


inline fs::path NewestSaveFolder()
{
    wchar_t* local = nullptr;
    if (SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local) != S_OK) return {};
    const fs::path saves = fs::path(local) / "GGST" / "Saved" / "SaveGames";
    CoTaskMemFree(local);
    fs::path best;
    fs::file_time_type bestTime{};
    std::error_code ec;
    for (const auto& d : fs::directory_iterator(saves, ec)) {
        const fs::path list = d.path() / L"REPLAY.sav";
        if (!fs::exists(list, ec)) continue;
        const auto t = fs::last_write_time(list, ec);
        if (best.empty() || t > bestTime) { best = d.path(); bestTime = t; }
    }
    return best;
}

struct LocalReplay {
    int slot = 0;
    std::wstring p1, p2;
    int chara1 = -1, chara2 = -1;
    std::string date;
};

inline std::wstring InfoName(const std::vector<uint8_t>& e, size_t off)
{
    std::wstring n;
    for (size_t i = off; i + 1 < e.size() && i < off + 80; i += 2) {
        const wchar_t c = static_cast<wchar_t>(e[i] | (e[i + 1] << 8));
        if (!c) break;
        n += c;
    }
    return n;
}

inline std::string TicksToDate(int64_t ticks)
{
    if (ticks <= 0) return {};
    const int64_t secs = ticks / 10000000;
    int64_t days = secs / 86400 - 719162;
    const int64_t rem = secs % 86400;
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const int64_t doe = days - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const int64_t m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) ++y;
    char buf[32];
    sprintf_s(buf, "%04lld-%02lld-%02lld %02lld:%02lld", y, m, d, rem / 3600, (rem / 60) % 60);
    return buf;
}

inline std::vector<LocalReplay> ListLocalReplays(const fs::path& folder)
{
    std::vector<LocalReplay> out;
    std::vector<uint8_t> list;
    std::string err;
    if (!DecryptReplaySave(folder / L"REPLAY.sav", list, err)) return out;
    for (size_t o = 0; o + kReplayInfoSize <= list.size(); o += kReplayInfoSize) {
        if (!list[o + 0x14]) continue;
        const std::vector<uint8_t> e(list.begin() + o, list.begin() + o + kReplayInfoSize);
        LocalReplay r;
        r.slot = *reinterpret_cast<const int32_t*>(e.data() + 0x10);
        r.p1 = InfoName(e, 0x64);
        r.p2 = InfoName(e, 0x14C);
        r.date = TicksToDate(*reinterpret_cast<const int64_t*>(e.data() + 0x1F8));
        wchar_t name[32];
        swprintf_s(name, L"REP%03d.sav", r.slot);
        std::vector<uint8_t> raw;
        if (DecryptReplaySave(folder / name, raw, err) && raw.size() > 0x58) {
            r.chara1 = raw[0x10];
            r.chara2 = raw[0x58];
        }
        out.push_back(r);
    }
    return out;
}

}
