#include <windows.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>
#include <fstream>
#include <filesystem>
#include <algorithm>
#include <map>
#include "zlib.h"
#include "recorder.h"
#include "savefile.h"
#include "ggst_api.h"
#include "steam_login.h"

namespace fs = std::filesystem;

namespace {

using namespace save;

std::wstring RegString(HKEY root, const wchar_t* path, const wchar_t* name)
{
    wchar_t buf[1024];
    DWORD sz = sizeof(buf);
    if (RegGetValueW(root, path, name, RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS) return buf;
    return {};
}

std::vector<fs::path> SteamLibraries()
{
    std::vector<fs::path> libs;
    std::wstring steam = RegString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath");
    if (steam.empty()) steam = RegString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath");
    if (steam.empty()) return libs;
    libs.push_back(fs::path(steam));
    std::ifstream vdf(fs::path(steam) / "steamapps" / "libraryfolders.vdf");
    std::string line;
    while (std::getline(vdf, line)) {
        const size_t k = line.find("\"path\"");
        if (k == std::string::npos) continue;
        const size_t a = line.find('"', k + 6), b = line.rfind('"');
        if (a == std::string::npos || b <= a) continue;
        std::string p = line.substr(a + 1, b - a - 1);
        std::string clean;
        for (size_t i = 0; i < p.size(); ++i) { if (p[i] == '\\' && i + 1 < p.size() && p[i + 1] == '\\') ++i; clean += p[i]; }
        libs.push_back(fs::path(clean));
    }
    return libs;
}

fs::path FindGameExe()
{
    for (const auto& lib : SteamLibraries()) {
        fs::path exe = lib / "steamapps" / "common" / "GUILTY GEAR STRIVE" / "RED" / "Binaries" / "Win64" / "GGST-Win64-Shipping.exe";
        std::error_code ec;
        if (fs::exists(exe, ec)) return exe;
    }
    return {};
}

std::vector<wchar_t> BuildEnv(const std::wstring& jobPath)
{
    std::vector<wchar_t> env;
    LPWCH cur = GetEnvironmentStringsW();
    for (LPWCH p = cur; *p; p += wcslen(p) + 1) {
        std::wstring kv = p;
        if (_wcsnicmp(kv.c_str(), L"SteamAppId=", 11) == 0 || _wcsnicmp(kv.c_str(), L"SteamGameId=", 12) == 0 ||
            _wcsnicmp(kv.c_str(), L"GGSTRP_JOB=", 11) == 0)
            continue;
        env.insert(env.end(), kv.begin(), kv.end());
        env.push_back(0);
    }
    FreeEnvironmentStringsW(cur);
    for (const std::wstring& kv : {std::wstring(L"SteamAppId=1384160"), std::wstring(L"SteamGameId=1384160"), L"GGSTRP_JOB=" + jobPath}) {
        env.insert(env.end(), kv.begin(), kv.end());
        env.push_back(0);
    }
    env.push_back(0);
    return env;
}

bool Inject(HANDLE proc, const fs::path& dll)
{
    const std::wstring w = dll.wstring();
    const SIZE_T bytes = (w.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) return false;
    if (!WriteProcessMemory(proc, remote, w.c_str(), bytes, nullptr)) return false;
    auto loadLib = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
    HANDLE t = CreateRemoteThread(proc, nullptr, 0, loadLib, remote, 0, nullptr);
    if (!t) return false;
    WaitForSingleObject(t, 15000);
    DWORD code = 0;
    GetExitCodeThread(t, &code);
    CloseHandle(t);
    VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
    return code != 0;
}

constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\GGSTheater";

bool ServerIsGame(ULONG pid)
{
    if (!pid) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[MAX_PATH];
    DWORD n = MAX_PATH;
    const bool ok = QueryFullProcessImageNameW(h, 0, path, &n) != 0;
    CloseHandle(h);
    return ok && _wcsicmp(fs::path(path).filename().c_str(), L"GGST-Win64-Shipping.exe") == 0;
}

bool SameFile(const wchar_t* a, const wchar_t* b)
{
    BY_HANDLE_FILE_INFORMATION ia{}, ib{};
    auto id = [](const wchar_t* path, BY_HANDLE_FILE_INFORMATION& info) {
        HANDLE f = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return false;
        const bool ok = GetFileInformationByHandle(f, &info) != 0;
        CloseHandle(f);
        return ok;
    };
    return id(a, ia) && id(b, ib) && ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber && ia.nFileIndexHigh == ib.nFileIndexHigh &&
           ia.nFileIndexLow == ib.nFileIndexLow;
}

bool GameHasOurDll(ULONG pid, const fs::path& dll)
{
    HANDLE snap = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 20 && snap == INVALID_HANDLE_VALUE; ++i) {
        snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
        if (snap == INVALID_HANDLE_VALUE && GetLastError() != ERROR_BAD_LENGTH) break;
        if (snap == INVALID_HANDLE_VALUE) Sleep(50);
    }
    if (snap == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    MODULEENTRY32W me{sizeof(me)};
    for (BOOL more = Module32FirstW(snap, &me); more && !found; more = Module32NextW(snap, &me))
        if (_wcsicmp(me.szModule, L"GGSTheater.dll") == 0) found = SameFile(me.szExePath, dll.c_str());
    CloseHandle(snap);
    return found;
}

int SendToRunningGame(const fs::path& jobPath, const fs::path& dll)
{
    for (int tries = 0; tries < 5; ++tries) {
        HANDLE h = CreateFileW(kPipeName, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            ULONG pid = 0;
            if (!GetNamedPipeServerProcessId(h, &pid) || !ServerIsGame(pid)) { CloseHandle(h); return -1; }
            if (!GameHasOurDll(pid, dll)) { CloseHandle(h); return 0; }
            const std::wstring msg = jobPath.wstring();
            DWORD written = 0;
            const bool ok = WriteFile(h, msg.data(), static_cast<DWORD>(msg.size() * sizeof(wchar_t)), &written, nullptr) != 0;
            CloseHandle(h);
            return ok ? 1 : -1;
        }
        if (GetLastError() != ERROR_PIPE_BUSY) return -1;
        WaitNamedPipeW(kPipeName, 2000);
    }
    return -1;
}

fs::path LaunchSettingsPath()
{
    wchar_t b[MAX_PATH];
    GetModuleFileNameW(nullptr, b, MAX_PATH);
    return fs::path(b).parent_path() / L"launch_settings.ini";
}

std::vector<std::wstring> LaunchSettingCVars(const fs::path& path)
{
    std::vector<std::wstring> out;
    std::wifstream f(path);
    if (!f) return out;
    std::map<std::wstring, std::wstring> v;
    std::wstring line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        const size_t eq = line.find(L'=');
        if (eq != std::wstring::npos) v[line.substr(0, eq)] = line.substr(eq + 1);
    }
    if (v[L"enabled"] != L"1") return out;
    auto level = [&](const wchar_t* key) {
        const int n = _wtoi(v[key].c_str());
        return std::to_wstring(n < 0 ? 0 : n > 3 ? 3 : n);
    };
    const std::wstring mode = v[L"display"] == L"fullscreen" ? L"f" : v[L"display"] == L"borderless" ? L"wf" : L"w";
    const int w = _wtoi(v[L"width"].c_str()), h = _wtoi(v[L"height"].c_str());
    if (w >= 640 && h >= 360) out.push_back(L"r.SetRes=" + std::to_wstring(w) + L"x" + std::to_wstring(h) + mode);
    const int scale = _wtoi(v[L"scale"].c_str());
    if (scale >= 25 && scale <= 100) out.push_back(L"sg.ResolutionQuality=" + std::to_wstring(scale));
    out.push_back(L"sg.AntiAliasingQuality=" + level(L"antialiasing"));
    out.push_back(L"sg.PostProcessQuality=" + level(L"postprocess"));
    out.push_back(L"sg.TextureQuality=" + level(L"textures"));
    out.push_back(L"sg.ShadowQuality=" + level(L"shadows"));
    out.push_back(L"sg.EffectsQuality=" + level(L"effects"));
    out.push_back(L"r.VSync=" + std::wstring(v[L"vsync"] == L"1" ? L"1" : L"0"));
    out.push_back(L"r.MotionBlurQuality=" + std::wstring(v[L"motionblur"] == L"1" ? L"4" : L"0"));
    out.push_back(L"r.AmbientOcclusionLevels=" + std::wstring(v[L"ambientocclusion"] == L"1" ? L"-1" : L"0"));
    return out;
}

int TailStatus(const fs::path& statusPath, HANDLE game)
{
    size_t shown = 0;
    const ULONGLONG deadline = GetTickCount64() + 1800000;
    for (;;) {
        std::string all;
        HANDLE h = CreateFileW(statusPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            char buf[65536];
            DWORD got = 0;
            while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got) all.append(buf, got);
            CloseHandle(h);
        }
        if (all.size() > shown) {
            fwrite(all.data() + shown, 1, all.size() - shown, stdout);
            fflush(stdout);
            shown = all.size();
        }
        if (rec::HasStatusEvent(all, "error")) return 7;
        if (rec::HasStatusEvent(all, "end")) { printf("Replay finished.\n"); return 0; }
        if (rec::HasStatusEvent(all, "left")) { printf("The game left the replay.\n"); return 0; }
        if (rec::HasStatusEvent(all, "list", "count=")) return 0;
        if (game && WaitForSingleObject(game, 0) == WAIT_OBJECT_0) { printf("GGST closed.\n"); return 8; }
        if (GetTickCount64() > deadline) { printf("Gave up after 30 minutes.\n"); return 9; }
        Sleep(500);
    }
}

void Usage()
{
    printf("GGSTheater <replay> [--no-record]\n"
           "  <replay>  a REPxxx.sav from %%LOCALAPPDATA%%\\GGST\\Saved\\SaveGames\\<id>\\, or a number (93 = REP093.sav of the newest save folder)\n");
}

fs::path ResolveReplayArg(const std::wstring& arg)
{
    bool digits = !arg.empty();
    for (wchar_t c : arg) digits = digits && iswdigit(c);
    if (!digits) return fs::path(arg);
    wchar_t* local = nullptr;
    if (SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local) != S_OK) return {};
    fs::path saves = fs::path(local) / "GGST" / "Saved" / "SaveGames";
    CoTaskMemFree(local);
    wchar_t name[32];
    swprintf_s(name, L"REP%03d.sav", _wtoi(arg.c_str()));
    fs::path best;
    fs::file_time_type bestTime{};
    std::error_code ec;
    for (const auto& d : fs::directory_iterator(saves, ec)) {
        const fs::path cand = d.path() / name;
        if (fs::exists(cand, ec)) {
            const auto t = fs::last_write_time(cand, ec);
            if (best.empty() || t > bestTime) { best = cand; bestTime = t; }
        }
    }
    return best;
}

}

int RunGui();

int wmain(int argc, wchar_t** argv)
{
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (argc < 2) {
        FreeConsole();
        return RunGui();
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (std::wstring(argv[1]) == L"--steam-login") {
        const fs::path selfDir = [] { wchar_t b[MAX_PATH]; GetModuleFileNameW(nullptr, b, MAX_PATH); return fs::path(b).parent_path(); }();
        const fs::path exe = FindGameExe();
        if (exe.empty()) { printf("GGST not found in any Steam library.\n"); return 4; }
        const fs::path root = exe.parent_path().parent_path().parent_path().parent_path();
        const fs::path steamDll = root / L"Engine" / L"Binaries" / L"ThirdParty" / L"Steamworks" / L"Steamv157" / L"Win64" / L"steam_api64.dll";
        const api::Session old = api::LoadSession((selfDir / L"session.json").wstring());
        api::Session se;
        std::string err;
        if (!steamlogin::Login(steamDll, old.version.empty() ? std::string("0.5.0") : old.version, se, err)) {
            printf("Steam login failed: %s\n", err.c_str());
            return 5;
        }
        if (!steamlogin::SaveSession(selfDir / L"session.json", se)) { printf("Logged in, but session.json could not be written.\n"); return 5; }
        printf("Logged in through Steam (user %s, token %zu chars).\n", se.userId.c_str(), se.token.size());
        return 0;
    }
    if (std::wstring(argv[1]) == L"--api-test" && argc >= 3) {
        const fs::path selfDir = [] { wchar_t b[MAX_PATH]; GetModuleFileNameW(nullptr, b, MAX_PATH); return fs::path(b).parent_path(); }();
        const api::Session se = api::LoadSession((selfDir / L"session.json").wstring());
        const int n = WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, nullptr, 0, nullptr, nullptr);
        std::string name(n > 0 ? n - 1 : 0, '\0');
        WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, name.data(), n, nullptr, nullptr);
        std::vector<api::Player> players;
        std::string err;
        if (!api::SearchPlayers(se, name, players, err)) { printf("search failed: %s\n", err.c_str()); return 2; }
        printf("players found: %zu\n", players.size());
        for (const auto& p : players) printf("  %s %s\n", p.id.c_str(), p.name.c_str());
        if (players.empty()) return 0;
        api::Filter f;
        f.userId = players[0].id;
        f.count = 5;
        std::vector<api::Replay> rows;
        if (!api::ListReplays(se, f, rows, err)) { printf("list failed: %s\n", err.c_str()); return 2; }
        for (const auto& r : rows)
            printf("  %llu %s %s (%s, %s) vs %s (%s, %s) result=%d\n", static_cast<unsigned long long>(r.id), r.date.c_str(), r.p1.name.c_str(),
                   api::CharaName(r.p1.chara), api::RankName(r.p1.rank).c_str(), r.p2.name.c_str(), api::CharaName(r.p2.chara),
                   api::RankName(r.p2.rank).c_str(), r.result);
        return 0;
    }
    const fs::path self = [] { wchar_t b[MAX_PATH]; GetModuleFileNameW(nullptr, b, MAX_PATH); return fs::path(b); }();
    const fs::path home = self.parent_path();
    const fs::path dll = home / "GGSTheater.dll";
    const fs::path work = home / "work";
    std::error_code ec;
    fs::create_directories(work, ec);

    const std::wstring arg = argv[1];
    const bool listOnly = arg == L"--list";
    const bool allDigits = !arg.empty() && arg.find_first_not_of(L"0123456789") == std::wstring::npos;
    const bool online = allDigits && arg.size() > 3;
    const fs::path jobDir = work / (L"job_" + std::to_wstring(GetTickCount64()));
    {
        std::vector<fs::path> old;
        for (const auto& e : fs::directory_iterator(work, ec)) old.push_back(e.path());
        std::sort(old.begin(), old.end(), [](const fs::path& a, const fs::path& b) {
            std::error_code e1, e2;
            return fs::last_write_time(a, e1) > fs::last_write_time(b, e2);
        });
        for (size_t i = 9; i < old.size(); ++i) fs::remove_all(old[i], ec);
    }
    fs::create_directories(jobDir, ec);
    const fs::path rawPath = jobDir / "replay.raw";
    const fs::path infoPath = jobDir / "replay.info";
    const fs::path statusPath = jobDir / "status.txt";
    const fs::path jobPath = jobDir / "job.txt";
    std::wstring tag;
    bool haveInfo = false;
    if (listOnly) {
        tag = L"list";
        printf("Online replay list.\n");
    } else if (online) {
        tag = L"online " + arg;
        wprintf(L"Online replay ID: %s\n", arg.c_str());
    } else {
        const fs::path sav = ResolveReplayArg(arg);
        if (sav.empty() || !fs::exists(sav, ec)) { fwprintf(stderr, L"Replay not found: %s\n", argv[1]); return 2; }
        std::vector<uint8_t> raw;
        std::string err;
        if (!DecryptReplaySave(sav, raw, err)) { fprintf(stderr, "Cannot read replay: %s\n", err.c_str()); return 2; }
        const int version = raw.size() > 0xA4 ? *reinterpret_cast<const int32_t*>(raw.data() + 0xA0) : -1;
        wprintf(L"Replay: %s\n", sav.c_str());
        printf("  battle version %d, P1 character %d, P2 character %d\n", version, raw.size() > 0x10 ? raw[0x10] : -1, raw.size() > 0x58 ? raw[0x58] : -1);
        if (!WriteAll(rawPath, raw.data(), raw.size())) { fprintf(stderr, "Cannot write %ls\n", rawPath.c_str()); return 3; }
        haveInfo = FindReplayInfo(sav, infoPath);
        printf("  player names: %s\n", haveInfo ? "found" : "not found (no replay list entry)");
        tag = sav.stem().wstring();
    }
    auto videoName = [rawPath, infoPath, tag]() -> std::wstring {
        static const wchar_t* const kChara[] = {L"Sol", L"Ky", L"May", L"Axl", L"Chipp", L"Potemkin", L"Faust", L"Millia", L"Zato-1", L"Ramlethal",
                                                L"Leo", L"Nagoriyuki", L"Giovanna", L"Anji", L"I-No", L"Goldlewis", L"Jack-O'", L"Happy Chaos",
                                                L"Baiken", L"Testament", L"Bridget", L"Sin", L"Bedman", L"Asuka", L"Johnny", L"Elphelt", L"A.B.A",
                                                L"Slayer", L"Dizzy", L"Venom", L"Unika", L"Lucy", L"Jam", L"Robo-Ky", L"Ragna"};
        std::vector<uint8_t> raw, info;
        ReadAll(rawPath, raw);
        ReadAll(infoPath, info);
        auto chara = [&](size_t off) -> std::wstring {
            const int id = raw.size() > off ? raw[off] : -1;
            return id >= 0 && id < static_cast<int>(sizeof(kChara) / sizeof(kChara[0])) ? kChara[id] : L"chara " + std::to_wstring(id);
        };
        auto player = [&](size_t off, const wchar_t* fallback) -> std::wstring {
            std::wstring n;
            for (size_t i = off; i + 1 < info.size() && i < off + 80; i += 2) {
                const wchar_t c = static_cast<wchar_t>(info[i] | (info[i + 1] << 8));
                if (!c) break;
                n += c;
            }
            while (!n.empty() && n.back() == L' ') n.pop_back();
            return n.empty() ? fallback : n;
        };
        return player(0x64, L"P1") + L" (" + chara(0x10) + L") vs " + player(0x14C, L"P2") + L" (" + chara(0x58) + L") - " + tag;
    };
    bool wantRecord = true;
    for (int i = 2; i < argc; ++i)
        if (_wcsicmp(argv[i], L"--no-record") == 0) wantRecord = false;
    rec::Recorder recorder;
    if (wantRecord && !listOnly && !rec::Prepare(recorder)) {
        printf("Not recorded: OBS is not ready, so this replay was not played. The next one in the list goes on.\n");
        return 6;
    }
    const std::wstring resumeName = L"Local\\GGSTRP_Resume_" + std::to_wstring(GetCurrentProcessId());
    HANDLE resumeEvent = recorder.ready ? CreateEventW(nullptr, TRUE, FALSE, resumeName.c_str()) : nullptr;
    {
        std::wofstream job(jobPath, std::ios::trunc);
        job << L"replay=" << rawPath.wstring() << L"\n" << L"status=" << statusPath.wstring() << L"\n";
        if (haveInfo || online) job << L"info=" << infoPath.wstring() << L"\n";
        if (online) job << L"online_id=" << arg << L"\n";
        if (listOnly) {
            job << L"list=1\n";
            static const wchar_t* const kNames[] = {L"sol", L"ky", L"may", L"axl", L"chipp", L"potemkin", L"faust", L"millia", L"zato", L"ramlethal",
                                                    L"leo", L"nagoriyuki", L"giovanna", L"anji", L"ino", L"goldlewis", L"jacko", L"happychaos",
                                                    L"baiken", L"testament", L"bridget", L"sin", L"bedman", L"asuka", L"johnny", L"elphelt", L"aba",
                                                    L"slayer", L"dizzy", L"venom", L"unika", L"lucy", L"jam", L"roboky", L"ragna"};
            auto charaId = [&](std::wstring v) -> int {
                std::wstring k;
                for (wchar_t c : v) if (iswalnum(c)) k += towlower(c);
                if (!k.empty() && k.find_first_not_of(L"0123456789") == std::wstring::npos) return _wtoi(k.c_str());
                for (int i = 0; i < static_cast<int>(sizeof(kNames) / sizeof(kNames[0])); ++i)
                    if (k == kNames[i] || (k.size() >= 3 && std::wstring(kNames[i]).rfind(k, 0) == 0)) return i;
                return -2;
            };
            for (int i = 2; i + 1 < argc; ++i) {
                const std::wstring o = argv[i], v = argv[i + 1];
                if (o == L"--chara" || o == L"--vs") {
                    const int id = charaId(v);
                    if (id < 0) { fwprintf(stderr, L"Unknown character: %s\n", v.c_str()); return 1; }
                    job << (o == L"--chara" ? L"list_chara1=" : L"list_chara2=") << id << L"\n";
                } else if (o == L"--ranks" || o == L"--rank-min" || o == L"--rank-max") {
                    auto rankId = [](std::wstring t) -> int {
                        std::wstring k;
                        for (wchar_t c : t) if (iswalnum(c)) k += towlower(c);
                        if (!k.empty() && k.find_first_not_of(L"0123456789") == std::wstring::npos) return _wtoi(k.c_str());
                        static const wchar_t* const kCat[] = {L"iron", L"bronze", L"silver", L"gold", L"platinum", L"diamond"};
                        for (int c = 0; c < 6; ++c) {
                            const std::wstring base = kCat[c];
                            if (k.size() == base.size() + 1 && k.compare(0, base.size(), base) == 0 && k.back() >= L'1' && k.back() <= L'3')
                                return c * 3 + (k.back() - L'0');
                        }
                        if (k == L"vanquisher") return 19;
                        if (k == L"ignis" || k == L"vanquisher1" || k == L"vanquisheri") return 20;
                        if (k == L"virtus" || k == L"vanquisher2" || k == L"vanquisherii") return 21;
                        if (k == L"vindex" || k == L"vanquisher3" || k == L"vanquisheriii") return 22;
                        return -1;
                    };
                    int lo = 1, hi = 22;
                    if (o == L"--ranks") {
                        const size_t dash = v.find(L'-');
                        lo = rankId(v.substr(0, dash));
                        hi = dash == std::wstring::npos ? lo : rankId(v.substr(dash + 1));
                    } else if (o == L"--rank-min") {
                        lo = rankId(v);
                    } else {
                        hi = rankId(v);
                    }
                    if (lo < 1 || hi < 1 || lo > 22 || hi > 22 || lo > hi) { fwprintf(stderr, L"Bad rank range: %s %s\n", o.c_str(), v.c_str()); return 1; }
                    job << L"list_mode=7\nlist_rank_from=" << lo << L"\nlist_rank_to=" << hi << L"\n";
                } else if (o == L"--search") {
                    job << L"search_name=" << v << L"\n";
                } else if (o == L"--player") {
                    job << L"list_user=" << v << L"\n";
                } else if (o == L"--page") {
                    job << L"list_page=" << _wtoi(v.c_str()) << L"\n";
                } else if (o == L"--count") {
                    job << L"list_count=" << _wtoi(v.c_str()) << L"\n";
                }
            }
            for (int i = 2; i < argc; ++i)
                if (std::wstring(argv[i]) == L"--rank-match") job << L"list_mode=7\n";
        }
        if (resumeEvent) job << L"record=1\nresume_event=" << resumeName << L"\n";
        std::wstring windowMode = resumeEvent ? L"headless" : L"normal";
        for (int i = 2; i < argc; ++i) {
            if (_wcsicmp(argv[i], L"--show") == 0) windowMode = L"normal";
            if (_wcsicmp(argv[i], L"--window") == 0 && i + 1 < argc) windowMode = argv[i + 1];
        }
        if (windowMode != L"normal" && windowMode != L"minimized") windowMode = L"headless";
        job << L"window=" << windowMode << L"\n";
        for (const std::wstring& line : LaunchSettingCVars(LaunchSettingsPath())) job << L"cvar=" << line << L"\n";
    }

    const int sent = SendToRunningGame(jobPath, dll);
    if (sent == 0) {
        printf("The open game was started by a GGSTheater in another folder. Close it and try again.\n");
        if (recorder.ready) rec::Restore(recorder);
        return 12;
    }
    if (sent == 1) {
        printf("Sent to the open game.\n");
        HANDLE open = nullptr;
        if (HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{sizeof(pe)};
            for (BOOL more = Process32FirstW(snap, &pe); more && !open; more = Process32NextW(snap, &pe))
                if (_wcsicmp(pe.szExeFile, L"GGST-Win64-Shipping.exe") == 0) open = OpenProcess(SYNCHRONIZE, FALSE, pe.th32ProcessID);
            CloseHandle(snap);
        }
        const int rc = resumeEvent ? rec::RecordReplay(recorder, statusPath, open, resumeEvent, videoName) : TailStatus(statusPath, open);
        if (open) CloseHandle(open);
        return rc;
    }

    const fs::path exe = FindGameExe();
    if (exe.empty()) { fprintf(stderr, "GGST not found in any Steam library.\n"); if (recorder.ready) rec::Restore(recorder); return 4; }
    if (!fs::exists(dll, ec)) { fprintf(stderr, "GGSTheater.dll missing next to the launcher.\n"); if (recorder.ready) rec::Restore(recorder); return 4; }

    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    wchar_t args[512];
    long winW = 1280, winH = 720;
    std::wstring resArgs;
    for (const std::wstring& line : LaunchSettingCVars(LaunchSettingsPath())) {
        long w = 0, h = 0;
        if (swscanf_s(line.c_str(), L"r.SetRes=%ldx%ld", &w, &h) == 2) {
            winW = w;
            winH = h;
            resArgs = L" -ResX=" + std::to_wstring(w) + L" -ResY=" + std::to_wstring(h);
        }
    }
    const long winX = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - winW) / 2;
    const long winY = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - winH) / 2;
    swprintf_s(args, L"\"%s\" RED -nosplash -WinX=%ld -WinY=%ld%s", exe.c_str(), winX, winY, resArgs.c_str());
    std::vector<wchar_t> env = BuildEnv(jobPath.wstring());
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), args, nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT, env.data(), exe.parent_path().c_str(), &si, &pi)) {
        fprintf(stderr, "Cannot start GGST (error %lu).\n", GetLastError());
        if (recorder.ready) rec::Restore(recorder);
        return 5;
    }
    printf("Started GGST (pid %lu).\n", pi.dwProcessId);
    Sleep(3000);
    if (!Inject(pi.hProcess, dll)) { fprintf(stderr, "Could not load GGSTheater.dll into the game.\n"); if (recorder.ready) rec::Restore(recorder); return 6; }
    printf("Loaded GGSTheater.dll.\n");

    const int rc = resumeEvent ? rec::RecordReplay(recorder, statusPath, pi.hProcess, resumeEvent, videoName) : TailStatus(statusPath, pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return rc;
}
