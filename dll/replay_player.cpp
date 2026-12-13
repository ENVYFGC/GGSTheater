#include <windows.h>
#include <psapi.h>
#include <sddl.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <map>
#include <set>
#include <algorithm>

namespace {

std::wstring g_statusPath;
std::wstring g_replayPath;
std::wstring g_infoPath;
int32_t g_totalFrames = 0;
uint64_t g_onlineId = 0;
bool g_listOnly = false;
HMODULE g_module = nullptr;
std::string g_searchName;
struct ListFilter {
    int sort = 1, page = 0, count = 10, chara1 = -1, chara2 = -1, mode = -1, rankFrom = 0, rankTo = 22;
    std::string userId;
};
ListFilter g_listFilter;
bool g_record = false;
std::wstring g_resumeEvent;
CRITICAL_SECTION g_logLock;
CRITICAL_SECTION g_jobLock;
std::wstring g_pendingJob;
volatile LONG g_hasPending = 0;
volatile LONG g_windowMode = 2;
volatile LONG g_minimizedDone = 0;
volatile LONG g_fightLive = 0;
ULONGLONG g_t0 = 0;

void Status(const char* event, const std::string& detail = {})
{
    std::string line = std::to_string(GetTickCount64() - g_t0) + " " + event + " ";
    for (size_t i = 0; i < detail.size() && i < 4000; ++i) {
        const unsigned char c = static_cast<unsigned char>(detail[i]);
        line += (c < 0x20 || c == 0x7F) ? ' ' : static_cast<char>(c);
    }
    line += "\n";
    const size_t n = line.size();
    EnterCriticalSection(&g_logLock);
    for (int tries = 0; tries < 50; ++tries) {
        HANDLE h = CreateFileW(g_statusPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(h, line.data(), static_cast<DWORD>(n), &written, nullptr);
            CloseHandle(h);
            break;
        }
        Sleep(20);
    }
    LeaveCriticalSection(&g_logLock);
}

std::string Hex(uintptr_t v)
{
    char b[32];
    sprintf_s(b, "%llX", static_cast<unsigned long long>(v));
    return b;
}

struct Module {
    uintptr_t base = 0;
    size_t size = 0;
};

Module MainModule()
{
    Module m;
    HMODULE h = GetModuleHandleW(nullptr);
    MODULEINFO mi{};
    if (h && GetModuleInformation(GetCurrentProcess(), h, &mi, sizeof(mi))) {
        m.base = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll);
        m.size = mi.SizeOfImage;
    }
    return m;
}

std::vector<int> ParsePattern(const char* p)
{
    std::vector<int> out;
    while (*p) {
        if (*p == ' ') { ++p; continue; }
        if (p[0] == '?') { out.push_back(-1); p += (p[1] == '?') ? 2 : 1; continue; }
        out.push_back(static_cast<int>(strtoul(std::string(p, 2).c_str(), nullptr, 16)));
        p += 2;
    }
    return out;
}

bool Readable(uintptr_t a, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return a + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

uintptr_t FindUnique(const Module& m, const char* pattern, int* hits)
{
    const std::vector<int> pat = ParsePattern(pattern);
    *hits = 0;
    uintptr_t found = 0;
    const uint8_t* start = reinterpret_cast<const uint8_t*>(m.base);
    const size_t n = pat.size();
    uintptr_t region = m.base;
    while (region < m.base + m.size) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(region), &mbi, sizeof(mbi))) break;
        const uintptr_t rb = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t re = rb + mbi.RegionSize;
        const bool exec = (mbi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE)) != 0;
        if (mbi.State == MEM_COMMIT && exec && !(mbi.Protect & PAGE_GUARD)) {
            for (uintptr_t a = rb; a + n <= re && a + n <= m.base + m.size; ++a) {
                const uint8_t* p = reinterpret_cast<const uint8_t*>(a);
                size_t k = 0;
                for (; k < n; ++k) {
                    if (pat[k] >= 0 && p[k] != static_cast<uint8_t>(pat[k])) break;
                }
                if (k == n) {
                    ++*hits;
                    found = a;
                    if (*hits > 1) return 0;
                }
            }
        }
        region = re;
    }
    (void)start;
    return *hits == 1 ? found : 0;
}

uintptr_t RipTarget(uintptr_t instr, int dispOffset, int instrLen)
{
    const int32_t rel = *reinterpret_cast<const int32_t*>(instr + dispOffset);
    return instr + instrLen + rel;
}

bool SafeCopy(void* dst, uintptr_t src, size_t n)
{
    __try {
        memcpy(dst, reinterpret_cast<const void*>(src), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <typename T> T Read(uintptr_t a)
{
    if (!a || !Readable(a, sizeof(T))) return T{};
    return *reinterpret_cast<const T*>(a);
}

struct Game {
    using Fn0 = void(__fastcall*)();
    using FnReq = void(__fastcall*)(void*);
    using FnSubmit = uint64_t(__fastcall*)(void*);
    using FnCpu = void(__fastcall*)(void*, int, int);
    using FnSetup = void(__fastcall*)(void*);
    using FnSoftReset = bool(__fastcall*)(int, int, bool, bool);
    using FnGetPtr = uintptr_t(__fastcall*)();
    using FnRsDownload = bool(__fastcall*)(uintptr_t, uint64_t, bool);
    using FnRsUpdate = void(__fastcall*)(uintptr_t);
    using FnRsData = uint8_t*(__fastcall*)(uintptr_t);

    Fn0 allocReplayLoadBuffer = nullptr;
    FnSetup replaySetupStartPlaying = nullptr;
    FnCpu setBattleCPU = nullptr;
    FnReq sceneRequestCtor = nullptr;
    FnSubmit submitSceneRequest = nullptr;
    FnSoftReset softReset = nullptr;
    FnGetPtr getReplayStore = nullptr, getServerApi = nullptr;
    FnRsDownload rsDownload = nullptr;
    FnRsUpdate rsUpdate = nullptr;
    FnRsData rsData = nullptr;
    using FnRsList = void(__fastcall*)(uintptr_t, const void*);
    FnRsList rsList = nullptr;
    using FnListCount = int(__fastcall*)(uintptr_t);
    using FnListItem = const uint8_t*(__fastcall*)(uintptr_t, int);
    FnListCount listCount = nullptr;
    FnListItem listItem = nullptr;
    using FnSearchPlayer = bool(__fastcall*)(uintptr_t, void*, void*);
    FnSearchPlayer searchPlayer = nullptr;
    using FnPtrArg = uintptr_t(__fastcall*)(uintptr_t);
    using FnStartNet = void(__fastcall*)(uintptr_t, int);
    using FnIntArg = int(__fastcall*)(uintptr_t);
    FnGetPtr netMenuMgr = nullptr;
    FnStartNet netStart = nullptr;
    FnPtrArg netUpdate = nullptr;
    FnIntArg netSeqRes = nullptr, netState = nullptr;
    uintptr_t gameCommonGlobal = 0;
    uintptr_t replayLoadBufferGlobal = 0;
    uintptr_t gworldGlobal = 0;
    uintptr_t replayManager = 0;
    uintptr_t saveNoticeJump = 0;
    uint32_t logoShownOffset = 0;
    uint32_t rcodeDoneOffset = 0;
    int32_t emptySlotChara = -1;
    uint32_t frameOffset = 0;
    uint32_t actionOffset = 0;
    uintptr_t saveGlobal = 0;
    uint32_t busyOffset = 0;
    uint32_t cpuFlagOffset = 0;
    uint32_t hideGaugeOffset = 0;
    uint32_t hideInputOffset = 0;

    uintptr_t GameCommon() const { return Read<uintptr_t>(gameCommonGlobal); }
    uint8_t Mode() const { const uintptr_t gc = GameCommon(); return gc ? Read<uint8_t>(gc + 0x2F0) : 0xFF; }
    uintptr_t Engine() const
    {
        const uintptr_t w = Read<uintptr_t>(gworldGlobal);
        const uintptr_t gs = w ? Read<uintptr_t>(w + 0x130) : 0;
        return gs ? Read<uintptr_t>(gs + 0xC38) : 0;
    }
};

bool Resolve(Game& g)
{
    const Module m = MainModule();
    if (!m.base) { Status("error", "main module not found"); return false; }
    struct Item { const char* name; const char* pat; uintptr_t* out; int kind; };
    uintptr_t a1 = 0, a2 = 0, a3 = 0, a4 = 0, a5 = 0, a6 = 0, a7 = 0, a8 = 0, a9 = 0, a10 = 0, a11 = 0, a12 = 0, a13 = 0, a14 = 0, a15 = 0, a16 = 0, a17 = 0, a18 = 0, a19 = 0, a20 = 0, a21 = 0, a22 = 0, a23 = 0, a24 = 0, a25 = 0, a26 = 0;
    Item items[] = {
        {"AllocReplayLoadBuffer", "48 83 EC 28 48 83 3D ?? ?? ?? ?? 00 75 78 B9 F0 56 0D 00", &a1, 0},
        {"ReplaySetupStartPlaying", "40 56 48 83 EC 20 48 8B F1 E8 ?? ?? ?? ?? 84 C0 0F 84 ?? ?? ?? ?? 48 89 5C 24 30 48 89 7C 24 38", &a2, 0},
        {"SetBattleCPU", "48 63 C2 48 8D 14 C1 48 8B 82 D0 04 00 00 44 88 40 ?? 48 8B 82 D0 04 00 00 44 88 40", &a3, 0},
        {"SceneRequestCtor", "48 89 5C 24 08 57 48 83 EC 20 48 8D 41 0C 33 FF", &a4, 0},
        {"SubmitSceneRequest", "40 53 48 83 EC 20 80 3D ?? ?? ?? ?? 00 48 8B D9 74 3D E8 ?? ?? ?? ?? 84 C0", &a5, 0},
        {"GameCommonRef", "4C 8B 35 ?? ?? ?? ?? C7 85 ?? ?? 00 00 00 00 00 00 C7 85 ?? ?? 00 00 17 00 00 00 C7 85 ?? ?? 00 00 25 00 00 00", &a6, 0},
        {"ReplayLoadBufferRef", "48 83 3D ?? ?? ?? ?? 00 75 78 B9 F0 56 0D 00 48 89 7C 24 20", &a7, 0},
        {"GWorldRef", "0F 2E ?? 74 ?? 48 8B 1D ?? ?? ?? ?? 48 85 DB 74", &a8, 0},
        {"GetReplayManager", "48 8D 05 ?? ?? ?? ?? C3 CC CC CC CC CC CC CC CC 48 63 C1", &a9, 0},
        {"SaveNoticeWait", "F3 0F 10 05 ?? ?? ?? ?? 0F 2F 43 68 0F 83", &a10, 0},
        {"SoftReset", "40 53 55 56 57 48 81 EC 18 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 00 01 00 00 41 0F B6 E9 41 0F B6 F0 8B FA 8B D9 E8", &a12, 0},
        {"ReplayStoreCaller", "48 8B D9 E8 ?? ?? ?? ?? 44 0F B6 83 98 00 00 00 48 8B C8 48 8B 93 90 00 00 00 E8", &a13, 0},
        {"RsDownload", "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 30 41 0F B6 F0", &a14, 0},
        {"RsUpdate", "40 53 56 57 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ?? 83 3B 00 48 8B F0 BF 0F 00 00 00", &a15, 0},
        {"RsData", "48 8B 81 D0 0B 00 00 C3 CC CC CC CC", &a16, 0},
        {"NetWaitStep", "C6 81 84 12 00 00 01 E8 ?? ?? ?? ?? 48 8B C8 48 8B D8 E8 ?? ?? ?? ?? 48 8B 5B 18 48 8B CB E8 ?? ?? ?? ?? 48 8B CB 8B F0 E8", &a17, 0},
        {"NetStartStep", "84 D2 74 3C 53 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ?? 48 8B C8 BA 01 00 00 00 E8", &a18, 0},
        {"RsDownloadList", "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 ?? FF FF FF 48 81 EC ?? ?? 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 ?? ?? 00 00 4C 8B F2", &a19, 0},
        {"ListCount", "48 83 EC 28 E8 ?? ?? ?? ?? 33 C9 4C 8B C0", &a20, 0},
        {"ListItem", "40 53 48 83 EC 20 48 63 DA E8 ?? ?? ?? ?? 48 8D 14 5B 48 05 ?? ?? ?? ?? 48 C1 E2 07", &a21, 0},
        {"SearchPlayer", "40 55 53 57 41 54 41 56 48 8D 6C 24 C9 48 81 EC B0 00 00 00 83 B9 ?? ?? 2F 00 00 4D 8B F0 4C 8B E2 48 8B D9 74 23 48 8D 91 C0 4F 2F 00", &a22, 0},
        {"LogoShownFlag", "48 8B 05 ?? ?? ?? ?? C6 80 ?? ?? ?? ?? 01 C7 83 ?? ?? 00 00 05 00 00 00 C6 83", &a11, 0},
        {"EngineFrameInc", "5D C3 CC CC CC CC CC CC CC CC CC CC CC CC FF 81 ?? ?? 00 00 C3", &a24, 0},
        {"PlayerActionCmp", "48 83 F9 10 7C 93 E9 ?? ?? 00 00 83 BB ?? ?? 00 00 27 0F 85", &a25, 0},
        {"ReplayDisplayFlags", "48 8B 05 ?? ?? ?? ?? 83 B8 ?? ?? ?? ?? 00 0F 94 C0 88 41 02 48 8B 05 ?? ?? ?? ?? 83 B8 ?? ?? ?? ?? 00 0F 94 C0 88 41 03 48 8B 05 ?? ?? ?? ?? 83 B8 ?? ?? ?? ?? 00 66 C7 41 05 00 00 0F 94 C0 88 41 04", &a26, 1},
        {"RCodeDoneFlag", "B8 1D 00 00 00 75 05 B8 14 00 00 00 89 46 10 48 8B 05 ?? ?? ?? ?? C6 80 ?? ?? ?? ?? 01 C6 86 98 00 00 00 01", &a23, 1},
    };
    bool ok = true;
    for (auto& it : items) {
        int hits = 0;
        *it.out = FindUnique(m, it.pat, &hits);
        Status("sig", std::string(it.name) + " hits=" + std::to_string(hits) + " at=" + Hex(*it.out ? *it.out - m.base : 0));
        if (!*it.out && it.kind == 0) ok = false;
    }
    if (!ok) { Status("error", "a game function was not found; the game build may have changed"); return false; }
    g.allocReplayLoadBuffer = reinterpret_cast<Game::Fn0>(a1);
    g.replaySetupStartPlaying = reinterpret_cast<Game::FnSetup>(a2);
    g.setBattleCPU = reinterpret_cast<Game::FnCpu>(a3);
    g.sceneRequestCtor = reinterpret_cast<Game::FnReq>(a4);
    g.submitSceneRequest = reinterpret_cast<Game::FnSubmit>(a5);
    g.gameCommonGlobal = RipTarget(a6, 3, 7);
    g.replayLoadBufferGlobal = RipTarget(a7, 3, 8);
    g.gworldGlobal = RipTarget(a8 + 5, 3, 7);
    g.replayManager = RipTarget(a9, 3, 7);
    g.saveNoticeJump = a10 + 12;
    g.softReset = reinterpret_cast<Game::FnSoftReset>(a12);
    g.getReplayStore = reinterpret_cast<Game::FnGetPtr>(RipTarget(a13 + 3, 1, 5));
    g.rsDownload = reinterpret_cast<Game::FnRsDownload>(a14);
    g.rsUpdate = reinterpret_cast<Game::FnRsUpdate>(a15);
    g.getServerApi = reinterpret_cast<Game::FnGetPtr>(RipTarget(a15 + 0xB, 1, 5));
    g.rsData = reinterpret_cast<Game::FnRsData>(a16);
    g.netMenuMgr = reinterpret_cast<Game::FnGetPtr>(RipTarget(a17 + 7, 1, 5));
    g.netUpdate = reinterpret_cast<Game::FnPtrArg>(RipTarget(a17 + 0x12, 1, 5));
    g.netSeqRes = reinterpret_cast<Game::FnIntArg>(RipTarget(a17 + 0x1E, 1, 5));
    g.netState = reinterpret_cast<Game::FnIntArg>(RipTarget(a17 + 0x28, 1, 5));
    g.netStart = reinterpret_cast<Game::FnStartNet>(RipTarget(a18 + 0x19, 1, 5));
    g.rsList = reinterpret_cast<Game::FnRsList>(a19);
    g.listCount = reinterpret_cast<Game::FnListCount>(a20);
    g.listItem = reinterpret_cast<Game::FnListItem>(a21);
    g.searchPlayer = reinterpret_cast<Game::FnSearchPlayer>(a22);
    g.logoShownOffset = *reinterpret_cast<const uint32_t*>(a11 + 9);
    if (a23 && RipTarget(a23 + 15, 3, 7) == g.gameCommonGlobal) g.rcodeDoneOffset = *reinterpret_cast<const uint32_t*>(a23 + 0x18);
    g.frameOffset = *reinterpret_cast<const uint32_t*>(a24 + 0x10);
    g.actionOffset = *reinterpret_cast<const uint32_t*>(a25 + 0xD);
    if (a26 && RipTarget(a26, 3, 7) == RipTarget(a26 + 20, 3, 7) && RipTarget(a26, 3, 7) == RipTarget(a26 + 40, 3, 7)) {
        g.saveGlobal = RipTarget(a26, 3, 7);
        g.hideGaugeOffset = *reinterpret_cast<const uint32_t*>(a26 + 9);
        g.hideInputOffset = *reinterpret_cast<const uint32_t*>(a26 + 49);
    }
    g.busyOffset = *reinterpret_cast<const uint32_t*>(a22 + 22);
    g.cpuFlagOffset = reinterpret_cast<const uint8_t*>(a3)[17];
    for (uintptr_t p = a6; p < a6 + 0x200 && Readable(p, 15); ++p) {
        const uint8_t* b = reinterpret_cast<const uint8_t*>(p);
        if (b[0] == 0x3C && b[1] == 0x3F && b[2] == 0x75 && b[4] == 0x45 && b[5] == 0x33 && b[6] == 0xC0 && b[7] == 0xBA && b[9] == 0 && b[10] == 0 && b[11] == 0 &&
            b[12] == 0x45 && b[13] == 0x33 && b[14] == 0xC9) {
            g.emptySlotChara = b[8];
            break;
        }
    }
    if (!g.saveGlobal) Status("sig", "replay display settings not resolved; HUD and input display are left as they are");
    if (!g.rcodeDoneOffset) Status("sig", "R-Code flag not resolved; the game's own R-Code sync runs at launch");
    if (g.emptySlotChara < 0) { Status("error", "empty team slot id not found; the game build may have changed"); return false; }
    Status("resolved", "gc=" + Hex(g.gameCommonGlobal - m.base) + " loadbuf=" + Hex(g.replayLoadBufferGlobal - m.base) + " gworld=" + Hex(g.gworldGlobal - m.base) +
                           " emptyslot=" + Hex(static_cast<uint32_t>(g.emptySlotChara)) + " frame=" + Hex(g.frameOffset) + " action=" + Hex(g.actionOffset));
    return true;
}

bool ReadFileBytes(const std::wstring& path, std::vector<uint8_t>& out)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

constexpr size_t kReplayDataSize = 0xD542C;

struct CVarTable {
    uintptr_t data = 0;
    int32_t num = 0;
    bool searched = false;
};
CVarTable g_cvars;

bool InModule(uintptr_t a)
{
    static const Module m = MainModule();
    return a >= m.base && a < m.base + m.size;
}

bool CVarElement(uintptr_t data, int32_t i, std::wstring* name, uintptr_t* obj)
{
    uint8_t e[32];
    if (!SafeCopy(e, data + static_cast<uintptr_t>(i) * 32, sizeof(e))) return false;
    const uintptr_t str = *reinterpret_cast<uintptr_t*>(e);
    const int32_t len = *reinterpret_cast<int32_t*>(e + 8);
    const uintptr_t value = *reinterpret_cast<uintptr_t*>(e + 16);
    if (!str || len < 2 || len > 128 || !value) return false;
    uintptr_t vt = 0;
    if (!SafeCopy(&vt, value, 8) || !InModule(vt)) return false;
    if (name) {
        name->resize(static_cast<size_t>(len));
        if (!SafeCopy(name->data(), str, static_cast<size_t>(len) * 2)) return false;
        if (!name->empty() && name->back() == 0) name->pop_back();
    }
    if (obj) *obj = value;
    return true;
}

bool LooksLikeCVarTable(uintptr_t obj, uintptr_t* data, int32_t* num)
{
    uint8_t h[0x18];
    if (!SafeCopy(h, obj, sizeof(h))) return false;
    const uintptr_t vt = *reinterpret_cast<uintptr_t*>(h);
    const uintptr_t d = *reinterpret_cast<uintptr_t*>(h + 8);
    const int32_t n = *reinterpret_cast<int32_t*>(h + 0x10), mx = *reinterpret_cast<int32_t*>(h + 0x14);
    if (!InModule(vt) || !d || n < 2000 || n > 100000 || mx < n || mx > 400000) return false;
    int good = 0;
    for (int32_t i = 0; i < 8; ++i) {
        std::wstring s;
        if (CVarElement(d, i, &s, nullptr) && !s.empty() && iswalpha(s[0])) ++good;
    }
    if (good < 6) return false;
    *data = d;
    *num = n;
    return true;
}

bool FindCVarTable()
{
    if (g_cvars.searched) return g_cvars.data != 0;
    g_cvars.searched = true;
    const Module m = MainModule();
    uintptr_t region = m.base;
    while (region < m.base + m.size && !g_cvars.data) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(region), &mbi, sizeof(mbi))) break;
        const uintptr_t rb = reinterpret_cast<uintptr_t>(mbi.BaseAddress), re = rb + mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) && !(mbi.Protect & PAGE_GUARD)) {
            for (uintptr_t a = rb; a + 8 <= re; a += 8) {
                const uintptr_t v = *reinterpret_cast<const uintptr_t*>(a);
                if (v < 0x10000 || v > 0x7FFFFFFFFFFFull || (v & 7) || InModule(v)) continue;
                uintptr_t d = 0;
                int32_t n = 0;
                if (LooksLikeCVarTable(v, &d, &n)) {
                    g_cvars.data = d;
                    g_cvars.num = n;
                    Status("cvars", "table found via " + Hex(a - m.base) + ", " + std::to_string(n) + " entries");
                    break;
                }
            }
        }
        region = re;
    }
    if (!g_cvars.data) Status("cvars", "table not found; launch settings not applied");
    return g_cvars.data != 0;
}

uintptr_t FindCVar(const wchar_t* name)
{
    if (!FindCVarTable()) return 0;
    for (int32_t i = 0; i < g_cvars.num; ++i) {
        std::wstring s;
        uintptr_t obj = 0;
        if (CVarElement(g_cvars.data, i, &s, &obj) && _wcsicmp(s.c_str(), name) == 0) return obj;
    }
    return 0;
}

bool VtableReturns(uintptr_t obj, int index, bool value)
{
    uintptr_t vt = 0, fn = 0;
    uint8_t code[3]{};
    if (!SafeCopy(&vt, obj, 8) || !SafeCopy(&fn, vt + index * 8, 8) || !SafeCopy(code, fn, 3)) return false;
    return value ? (code[0] == 0xB0 && code[1] == 0x01 && code[2] == 0xC3) : (code[0] == 0x32 && code[1] == 0xC0 && code[2] == 0xC3);
}

bool CVarSet(const wchar_t* name, const std::wstring& value)
{
    const uintptr_t obj = FindCVar(name);
    const std::string n8(name, name + wcslen(name)), v8(value.begin(), value.end());
    if (!obj) { Status("cvars", n8 + " not found"); return false; }
    const bool isBool = VtableReturns(obj, 6, true), isInt = VtableReturns(obj, 7, true), isFloat = VtableReturns(obj, 8, true),
               isString = VtableReturns(obj, 9, true);
    if (isBool + isInt + isFloat + isString != 1) { Status("cvars", n8 + " has an unexpected layout; not changed"); return false; }
    using SetFn = void(__fastcall*)(void*, const wchar_t*, uint32_t);
    using DataFn = uintptr_t(__fastcall*)(void*);
    const uintptr_t vt = Read<uintptr_t>(obj);
    reinterpret_cast<SetFn>(Read<uintptr_t>(vt + 16 * 8))(reinterpret_cast<void*>(obj), value.c_str(), 0x09000000);
    std::string now;
    if (isInt || isFloat || isBool) {
        const uintptr_t d = reinterpret_cast<DataFn>(Read<uintptr_t>(vt + (isBool ? 10 : isInt ? 11 : 12) * 8))(reinterpret_cast<void*>(obj));
        if (isInt) now = std::to_string(Read<int32_t>(d));
        else if (isFloat) now = std::to_string(Read<float>(d));
        else now = Read<uint8_t>(d) ? "true" : "false";
    }
    Status("cvars", n8 + " set to " + v8 + (now.empty() ? "" : " (game value " + now + ")"));
    return true;
}

std::vector<std::pair<std::wstring, std::wstring>> g_launchSettings;

void ApplyLaunchSettings()
{
    if (g_launchSettings.empty()) return;
    for (const auto& [k, v] : g_launchSettings) {
        CVarSet(k.c_str(), v);
    }
}

bool StartReplay(Game& g)
{
    ApplyLaunchSettings();
    std::vector<uint8_t> data;
    if (!ReadFileBytes(g_replayPath, data) || data.size() < kReplayDataSize) {
        Status("error", "replay data missing or too small: " + std::to_string(data.size()));
        return false;
    }
    g.allocReplayLoadBuffer();
    const uintptr_t lb = Read<uintptr_t>(g.replayLoadBufferGlobal);
    if (!lb) { Status("error", "replay load buffer not allocated"); return false; }
    uint8_t* d = reinterpret_cast<uint8_t*>(lb + 0x2C0);
    memcpy(d, data.data(), kReplayDataSize);
    std::vector<uint8_t> info;
    if (!g_infoPath.empty() && ReadFileBytes(g_infoPath, info) && info.size() == 0x2B8) {
        memcpy(reinterpret_cast<void*>(lb + 8), info.data(), info.size());
        Status("info", "player info copied");
    } else {
        Status("info", "no player info");
    }
    const int version = *reinterpret_cast<int32_t*>(d + 0xA0);
    g_totalFrames = 0;
    for (size_t i = 0; i < 36000; ++i) {
        const uint16_t key = *reinterpret_cast<const uint16_t*>(d + 0x252C + i * 4);
        const uint16_t cnt = *reinterpret_cast<const uint16_t*>(d + 0x252C + i * 4 + 2);
        if (key == 0 && cnt == 0) break;
        g_totalFrames += cnt;
    }
    Status("length", "frames=" + std::to_string(g_totalFrames));
    Status("loaded", "version=" + std::to_string(version) + " p1=" + std::to_string(d[0x10]) + " p2=" + std::to_string(d[0x58]) +
                         " stage=" + std::to_string(d[1]));

    alignas(16) static uint8_t req[0x200];
    memset(req, 0, sizeof(req));
    g.sceneRequestCtor(req);
    *reinterpret_cast<int32_t*>(req + 0x8) = 0x25;
    *reinterpret_cast<int32_t*>(req + 0xB8) = 0x17;
    req[0xC0] = 0;
    *reinterpret_cast<int32_t*>(req + 0xC4) = 0;
    *reinterpret_cast<int32_t*>(req + 0xA0) = d[1];
    *reinterpret_cast<int32_t*>(req + 0x9C) = *reinterpret_cast<uint16_t*>(d + 4);
    for (int side = 0; side < 2; ++side) {
        for (int mem = 0; mem < 3; ++mem) {
            const uint8_t* pi = d + 0x10 + side * 0x48 + mem * 0x18;
            uint8_t* slot = req + 0xC + side * 0x48 + mem * 0x18;
            if (mem == 0 && pi[0] != 0x3F) {
                *reinterpret_cast<int32_t*>(slot + 0) = pi[0];
                *reinterpret_cast<int32_t*>(slot + 4) = static_cast<int8_t>(pi[1]);
                *reinterpret_cast<int32_t*>(slot + 0xC) = pi[4];
            } else {
                *reinterpret_cast<int32_t*>(slot + 0) = g.emptySlotChara;
                *reinterpret_cast<int32_t*>(slot + 4) = 0;
                *reinterpret_cast<int32_t*>(slot + 0xC) = 0;
            }
            *reinterpret_cast<int32_t*>(slot + 8) = 0;
            *reinterpret_cast<int32_t*>(slot + 0x10) = pi[6];
            slot[0x14] = pi[8];
        }
    }
    const uintptr_t gc = g.GameCommon();
    uint8_t* mode = reinterpret_cast<uint8_t*>(gc + 0x2F0);
    const uint8_t old = *mode;
    if (old != 0x17) *reinterpret_cast<uint8_t*>(gc + 0x2F2) = old;
    *mode = 0x17;
    for (int side = 0; side < 2; ++side) g.setBattleCPU(reinterpret_cast<void*>(gc), side, 0);
    const uintptr_t save = g.saveGlobal ? Read<uintptr_t>(g.saveGlobal) : 0;
    if (save && Readable(save + g.hideGaugeOffset, 4) && Readable(save + g.hideInputOffset, 4)) {
        *reinterpret_cast<volatile int32_t*>(save + g.hideGaugeOffset) = 0;
        *reinterpret_cast<volatile int32_t*>(save + g.hideInputOffset) = 1;
        Status("display", "gauge display on, input display off");
    } else {
        Status("display", "replay display settings not readable; left as they are");
    }
    g.replaySetupStartPlaying(d);
    for (int tries = 0; tries < 200; ++tries) {
        if (g.submitSceneRequest(req) & 0xFF) {
            Status("requested", "old mode=" + std::to_string(old) + " tries=" + std::to_string(tries + 1));
            return true;
        }
        Sleep(50);
    }
    Status("error", "scene request was not accepted");
    return false;
}

HWND GameWindow();

void HoldForRecorder(int32_t frame)
{
    if (!g_record || g_resumeEvent.empty()) { Status("duel1", "frame=" + std::to_string(frame)); return; }
    HANDLE resume = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, g_resumeEvent.c_str());
    const HWND w = GameWindow();
    const DWORD tid = w ? GetWindowThreadProcessId(w, nullptr) : 0;
    HANDLE th = tid ? OpenThread(THREAD_SUSPEND_RESUME, FALSE, tid) : nullptr;
    if (!resume || !th) {
        if (resume) CloseHandle(resume);
        if (th) CloseHandle(th);
        Status("duel1", "frame=" + std::to_string(frame) + " hold=unavailable");
        return;
    }
    ResetEvent(resume);
    Status("duel1", "frame=" + std::to_string(frame) + " hold=on");
    SuspendThread(th);
    const DWORD r = WaitForSingleObject(resume, 5000);
    ResumeThread(th);
    CloseHandle(th);
    CloseHandle(resume);
    Status("hold", r == WAIT_OBJECT_0 ? "released by recorder" : "released after timeout");
}

bool EnsureWindowed();

void Monitor(Game& g)
{
    uintptr_t lastEngine = 0;
    int32_t lastFrame = -1;
    int64_t frameBase = 0;
    int32_t lastPositive = 0;
    uintptr_t positiveEngine = 0;
    bool fight = false;
    ULONGLONG nextProbe = 0;
    const uintptr_t w0 = Read<uintptr_t>(g.gworldGlobal);
    bool vsSkipped = false;
    bool sawIntro = false, duelMarked = false, cpuFixLogged = false, endMarked = false, leftLogged = false;
    int lastMode = -1;
    while (!g_hasPending) {
        {
            const int m = g.Mode();
            if (m != lastMode) {
                Status("mode", std::to_string(lastMode) + " -> " + std::to_string(m));
                if (fight && !leftLogged && m != 0x17) {
                    leftLogged = true;
                    Status("left", "the game left the replay (mode " + std::to_string(m) + ")" + (endMarked ? " after the last frame" : " before the last frame"));
                }
                lastMode = m;
            }
        }
        if (!duelMarked) {
            const uintptr_t gc = g.GameCommon();
            for (int sd = 0; sd < 2; ++sd) {
                const uintptr_t pinfo = gc ? Read<uintptr_t>(gc + 0x4D0 + sd * 8) : 0;
                if (pinfo && Read<uint8_t>(pinfo + g.cpuFlagOffset) != 0) {
                    g.setBattleCPU(reinterpret_cast<void*>(gc), sd, 0);
                    if (!cpuFixLogged) { Status("cpu", "player flags cleared again, side " + std::to_string(sd)); cpuFixLogged = true; }
                }
            }
        }
        if (!vsSkipped && !fight) {
            const uintptr_t w = Read<uintptr_t>(g.gworldGlobal);
            const uintptr_t gs = (w && w != w0) ? Read<uintptr_t>(w + 0x130) : 0;
            if (gs && Readable(gs + 0xAF8, 4)) {
                const int32_t c1 = Read<int32_t>(gs + 0x324), c2 = Read<int32_t>(gs + 0xAF8);
                if (c1 == c2 && c1 >= 2 && c1 < 300) {
                    *reinterpret_cast<volatile int32_t*>(gs + 0x324) = 301;
                    *reinterpret_cast<volatile int32_t*>(gs + 0xAF8) = 301;
                    vsSkipped = true;
                    Status("vs", "minimum time skipped at frame " + std::to_string(c1));
                }
            }
        }
        const uintptr_t e = g.Engine();
        const int32_t frame = e ? Read<int32_t>(e + g.frameOffset) : -1;
        if (fight && frame > 0) {
            if (e != positiveEngine) {
                positiveEngine = e;
                lastPositive = 0;
            }
            if (frame < lastPositive) {
                frameBase += lastPositive;
                Status("round", "frame counter restarted after " + std::to_string(lastPositive) + ", played " + std::to_string(frameBase));
            }
            lastPositive = frame;
        }
        const int64_t played = frameBase + (frame > 0 ? frame : 0);
        if (e != lastEngine) {
            Status("engine", Hex(e));
            lastEngine = e;
        }
        if (!fight && e && frame > 0 && lastFrame >= 0 && frame > lastFrame) {
            fight = true;
            Status("fight", "frame=" + std::to_string(frame));
            InterlockedExchange(&g_fightLive, 1);
            EnsureWindowed();
        }
        if (fight && e) {
            const uintptr_t p1 = Read<uintptr_t>(e + 0x8), p2 = Read<uintptr_t>(e + 0x198 + 0x8);
            const int32_t a1 = p1 ? Read<int32_t>(p1 + g.actionOffset) : -1, a2 = p2 ? Read<int32_t>(p2 + g.actionOffset) : -1;
            if (a1 == 0x6F || a2 == 0x6F || a1 == 0x69 || a2 == 0x69) sawIntro = true;
            if (!duelMarked && sawIntro && a1 == 0 && a2 == 0) {
                duelMarked = true;
                HoldForRecorder(frame);
            }
        }
        if (fight && duelMarked && !endMarked && g_totalFrames > 0 && played >= g_totalFrames) {
            endMarked = true;
            Status("end", "frame=" + std::to_string(played) + " of " + std::to_string(g_totalFrames) + " engine=" + Hex(e));
        }
        lastFrame = frame;
        {
            static ULONGLONG nextFrameLog = 0;
            if (fight && GetTickCount64() >= nextFrameLog) {
                nextFrameLog = GetTickCount64() + 5000;
                const uintptr_t p1 = e ? Read<uintptr_t>(e + 0x8) : 0, p2 = e ? Read<uintptr_t>(e + 0x198 + 0x8) : 0;
                Status("frame", std::to_string(played) + " of " + std::to_string(g_totalFrames) + " round frame " + std::to_string(frame) + " act " +
                                    std::to_string(p1 ? Read<int32_t>(p1 + g.actionOffset) : -1) + "/" + std::to_string(p2 ? Read<int32_t>(p2 + g.actionOffset) : -1) +
                                    " mode " + std::to_string(g.Mode()) + " client " + [] { RECT r{}; const HWND h = GameWindow(); if (h) GetClientRect(h, &r); return std::to_string(r.right) + "x" + std::to_string(r.bottom); }());
            }
        }
        if (GetTickCount64() >= nextProbe) {
            nextProbe = GetTickCount64() + 1000;
            EnsureWindowed();
        }
        Sleep(2);
    }
}

HWND GameWindow()
{
    struct Ctx { DWORD pid; HWND found; } ctx{GetCurrentProcessId(), nullptr};
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(l);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        wchar_t cls[64]{};
        GetClassNameW(h, cls, 64);
        if (pid == c->pid && IsWindowVisible(h) && wcscmp(cls, L"UnrealWindow") == 0) { c->found = h; return FALSE; }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

bool EnsureWindowed()
{
    const HWND h = GameWindow();
    if (!h) return false;
    const LONG mode = g_windowMode;
    const bool minimizeNow = mode == 1 && g_fightLive;
    if (minimizeNow) {
        if (g_minimizedDone) return true;
        ShowWindow(h, SW_SHOWMINNOACTIVE);
        InterlockedExchange(&g_minimizedDone, 1);
        Status("window", "minimized");
        return true;
    }
    if (IsIconic(h)) ShowWindow(h, SW_SHOWNOACTIVATE);
    RECT wr{};
    GetWindowRect(h, &wr);
    const int w = wr.right - wr.left, hgt = wr.bottom - wr.top;
    if (mode != 0) {
        const int x = GetSystemMetrics(SM_XVIRTUALSCREEN) - w - 400, y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        if (wr.left == x && wr.top == y) return true;
        SetWindowPos(h, HWND_BOTTOM, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        Status("window", std::string(mode == 2 ? "off-screen (headless) " : "off-screen until the fight, then minimized ") + std::to_string(w) + "x" + std::to_string(hgt));
        return true;
    }
    if (MonitorFromWindow(h, MONITOR_DEFAULTTONULL)) return true;
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
    const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - hgt) / 2;
    SetWindowPos(h, HWND_TOP, x < mi.rcMonitor.left ? mi.rcMonitor.left : x, y < mi.rcMonitor.top ? mi.rcMonitor.top : y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    Status("window", "shown " + std::to_string(w) + "x" + std::to_string(hgt));
    return true;
}

bool SkipSaveNoticeWait(const Game& g)
{
    uint8_t* p = reinterpret_cast<uint8_t*>(g.saveNoticeJump);
    if (p[0] != 0x0F || p[1] != 0x83) return p[0] == 0x90;
    DWORD old = 0;
    if (!VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &old)) return false;
    memset(p, 0x90, 6);
    VirtualProtect(p, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 6);
    return true;
}

void MarkLogosShown(const Game& g)
{
    const uintptr_t gc = g.GameCommon();
    if (gc && Readable(gc + g.logoShownOffset, 1)) *reinterpret_cast<volatile uint8_t*>(gc + g.logoShownOffset) = 1;
}

bool LoggedIn(Game& g);
void SaveSession(Game& g);

bool WaitForTitle(Game& g, ULONGLONG timeoutMs, bool boot = false)
{
    const ULONGLONG start = GetTickCount64();
    ULONGLONG stableSince = 0, mode31Since = 0, nextPress = 0;
    uint8_t lastMode = 0xFE;
    int presses = 0;
    for (;;) {
        MarkLogosShown(g);
        const uint8_t m = g.Mode();
        if (m != lastMode) { Status("boot", "mode=" + std::to_string(m)); lastMode = m; }
        EnsureWindowed();
        {
            static int32_t lastReq = -2;
            const uintptr_t api = g.getServerApi();
            const int32_t req = api ? Read<int32_t>(api + g.busyOffset) : -1;
            if (req != lastReq) { Status("request", std::to_string(lastReq) + " -> " + std::to_string(req) + " (mode " + std::to_string(m) + ")"); lastReq = req; }
        }
        if (m == 31) {
            const uintptr_t gcx = g.GameCommon();
            if (gcx && g.rcodeDoneOffset && Read<uint8_t>(gcx + g.rcodeDoneOffset) == 0) {
                *reinterpret_cast<volatile uint8_t*>(gcx + g.rcodeDoneOffset) = 1;
                Status("boot", "R-Code sync marked done (gc+" + Hex(g.rcodeDoneOffset) + ")");
            }
        }
        if (m == 31) {
            if (!mode31Since) mode31Since = GetTickCount64();
            const HWND h = GameWindow();
            if (h && GetTickCount64() - mode31Since > 2000 && GetTickCount64() >= nextPress) {
                PostMessageW(h, WM_KEYDOWN, VK_RETURN, 0x001C0001);
                Sleep(80);
                PostMessageW(h, WM_KEYUP, VK_RETURN, 0xC01C0001);
                nextPress = GetTickCount64() + 1500;
                Status("boot", "pressed Enter in mode 31 (" + std::to_string(++presses) + ")");
            }
        }
        if (boot && LoggedIn(g)) { Status("boot", "logged in, starting without the main menu (mode " + std::to_string(m) + ")"); SaveSession(g); return true; }
        if (m == 1 || m == 14) {
            if (!stableSince) stableSince = GetTickCount64();
            if (GetTickCount64() - stableSince > 300) return true;
        } else {
            stableSince = 0;
        }
        if (timeoutMs && GetTickCount64() - start > timeoutMs) return false;
        Sleep(20);
    }
}

bool LoggedIn(Game& g);
void SaveSession(Game& g);
HWND GameWindow();

bool PassTitle(Game& g)
{
    const ULONGLONG start = GetTickCount64();
    int presses = 0;
    ULONGLONG nextPress = 0;
    uint8_t lastMode = g.Mode();
    while (g.Mode() == 1 && GetTickCount64() - start < 30000) {
        MarkLogosShown(g);
        EnsureWindowed();
        const HWND h = GameWindow();
        if (h && GetTickCount64() >= nextPress) {
            PostMessageW(h, WM_KEYDOWN, VK_RETURN, 0x001C0001);
            Sleep(80);
            PostMessageW(h, WM_KEYUP, VK_RETURN, 0xC01C0001);
            ++presses;
            nextPress = GetTickCount64() + 700;
        }
        Sleep(20);
    }
    Status("title", "pressed " + std::to_string(presses) + " times, mode " + std::to_string(g.Mode()) + " after " +
                        std::to_string(GetTickCount64() - start) + " ms");
    ULONGLONG stableSince = 0;
    while (GetTickCount64() - start < 90000) {
        MarkLogosShown(g);
        EnsureWindowed();
        const uint8_t m = g.Mode();
        if (m != lastMode) { Status("title", "mode " + std::to_string(lastMode) + " -> " + std::to_string(m)); lastMode = m; }
        if (m == 14 && LoggedIn(g)) {
            if (!stableSince) stableSince = GetTickCount64();
            if (GetTickCount64() - stableSince > 500) break;
        } else {
            stableSince = 0;
        }
        Sleep(20);
    }
    const bool ok = g.Mode() == 14 && LoggedIn(g);
    Status("title", std::string(ok ? "main menu and logged in" : "not at a logged-in main menu") + " after " + std::to_string(GetTickCount64() - start) +
                        " ms, mode " + std::to_string(g.Mode()));
    if (LoggedIn(g)) SaveSession(g);
    return ok;
}

std::wstring BinPath(const wchar_t* name);

bool UnderWorkDir(const std::wstring& path)
{
    if (path.empty()) return true;
    wchar_t full[MAX_PATH], root[MAX_PATH];
    const std::wstring work = BinPath(L"work\\");
    const DWORD a = GetFullPathNameW(path.c_str(), MAX_PATH, full, nullptr);
    const DWORD b = GetFullPathNameW(work.c_str(), MAX_PATH, root, nullptr);
    if (!a || a >= MAX_PATH || !b || b >= MAX_PATH) return false;
    const size_t rl = wcslen(root);
    return wcslen(full) > rl && _wcsnicmp(full, root, rl) == 0;
}

bool LoadJobFile(const std::wstring& path)
{
    if (!UnderWorkDir(path)) return false;
    std::wifstream f(path);
    if (!f) return false;
    std::wstring replay, status, info, line;
    bool record = false;
    uint64_t onlineId = 0;
    bool listOnly = false;
    std::string searchName;
    ListFilter lf;
    std::wstring resumeEvent;
    LONG windowMode = -1;
    std::vector<std::pair<std::wstring, std::wstring>> cvars;
    while (std::getline(f, line)) {
        const size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        const std::wstring k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == L"replay") replay = v;
        else if (k == L"status") status = v;
        else if (k == L"info") info = v;
        else if (k == L"record") record = v == L"1";
        else if (k == L"online_id") onlineId = _wcstoui64(v.c_str(), nullptr, 10);
        else if (k == L"list") listOnly = v == L"1";
        else if (k == L"search_name") {
            const int n = WideCharToMultiByte(CP_UTF8, 0, v.c_str(), static_cast<int>(v.size()), nullptr, 0, nullptr, nullptr);
            searchName.assign(n, '\0');
            WideCharToMultiByte(CP_UTF8, 0, v.c_str(), static_cast<int>(v.size()), searchName.data(), n, nullptr, nullptr);
        }
        else if (k == L"list_sort") lf.sort = _wtoi(v.c_str());
        else if (k == L"list_page") lf.page = _wtoi(v.c_str());
        else if (k == L"list_count") lf.count = _wtoi(v.c_str());
        else if (k == L"list_chara1") lf.chara1 = _wtoi(v.c_str());
        else if (k == L"list_chara2") lf.chara2 = _wtoi(v.c_str());
        else if (k == L"list_mode") lf.mode = _wtoi(v.c_str());
        else if (k == L"list_rank_from") lf.rankFrom = _wtoi(v.c_str());
        else if (k == L"list_rank_to") lf.rankTo = _wtoi(v.c_str());
        else if (k == L"list_user") lf.userId.assign(v.begin(), v.end());
        else if (k == L"resume_event") resumeEvent = v;
        else if (k == L"window") windowMode = v == L"normal" ? 0 : v == L"minimized" ? 1 : 2;
        else if (k == L"cvar" && v.find(L'=') != std::wstring::npos) cvars.push_back({v.substr(0, v.find(L'=')), v.substr(v.find(L'=') + 1)});
    }
    if (replay.empty() || status.empty()) return false;
    if (!UnderWorkDir(replay) || !UnderWorkDir(status) || !UnderWorkDir(info)) return false;
    g_launchSettings = cvars;
    EnterCriticalSection(&g_logLock);
    g_replayPath = replay;
    g_statusPath = status;
    g_infoPath = info;
    g_record = record;
    g_onlineId = onlineId;
    g_listOnly = listOnly;
    g_searchName = searchName;
    g_listFilter = lf;
    g_resumeEvent = resumeEvent;
    if (windowMode >= 0) {
        InterlockedExchange(&g_windowMode, windowMode);
    }
    InterlockedExchange(&g_minimizedDone, 0);
    InterlockedExchange(&g_fightLive, 0);
    LeaveCriticalSection(&g_logLock);
    return true;
}

std::wstring CurrentUserSid()
{
    std::wstring out;
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return out;
    DWORD need = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &need);
    std::vector<uint8_t> buf(need);
    LPWSTR str = nullptr;
    if (need && GetTokenInformation(tok, TokenUser, buf.data(), need, &need) &&
        ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &str)) {
        out = str;
        LocalFree(str);
    }
    CloseHandle(tok);
    return out;
}

bool FileId(const wchar_t* path, BY_HANDLE_FILE_INFORMATION& info)
{
    HANDLE f = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    const bool ok = GetFileInformationByHandle(f, &info) != 0;
    CloseHandle(f);
    return ok;
}

bool ClientIsLauncher(HANDLE pipe)
{
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid) || !pid) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[MAX_PATH];
    DWORD n = MAX_PATH;
    const bool ok = QueryFullProcessImageNameW(h, 0, path, &n) != 0;
    CloseHandle(h);
    if (!ok) return false;
    BY_HANDLE_FILE_INFORMATION a{}, b{};
    if (!FileId(path, a) || !FileId(BinPath(L"GGSTheater.exe").c_str(), b)) return false;
    return a.dwVolumeSerialNumber == b.dwVolumeSerialNumber && a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow;
}

DWORD WINAPI PipeServer(LPVOID)
{
    const std::wstring sid = CurrentUserSid();
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (sid.empty() || !ConvertStringSecurityDescriptorToSecurityDescriptorW((L"D:P(A;;GA;;;" + sid + L")").c_str(), SDDL_REVISION_1, &sd, nullptr)) {
        Status("pipe", "security setup failed " + std::to_string(GetLastError()) + "; replays can't be sent to this game");
        return 0;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    HANDLE p = CreateNamedPipeW(L"\\\\.\\pipe\\GGSTheater", PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 8192, 0, &sa);
    LocalFree(sd);
    if (p == INVALID_HANDLE_VALUE) { Status("pipe", "create failed " + std::to_string(GetLastError()) + "; replays can't be sent to this game"); return 0; }
    for (;;) {
        const BOOL connected = ConnectNamedPipe(p, nullptr);
        const DWORD connectErr = connected ? 0 : GetLastError();
        if (!connected && connectErr != ERROR_PIPE_CONNECTED && connectErr != ERROR_NO_DATA) Sleep(100);
        if ((connected || connectErr == ERROR_PIPE_CONNECTED) && ClientIsLauncher(p)) {
            std::wstring msg;
            wchar_t buf[2048];
            DWORD got = 0;
            while (msg.size() < 4096 && ReadFile(p, buf, sizeof(buf), &got, nullptr) && got) msg.append(buf, got / sizeof(wchar_t));
            if (!msg.empty() && msg.size() < 4096) {
                EnterCriticalSection(&g_jobLock);
                g_pendingJob = msg;
                LeaveCriticalSection(&g_jobLock);
                InterlockedExchange(&g_hasPending, 1);
            }
        }
        DisconnectNamedPipe(p);
    }
}

bool WriteFileBytes(const std::wstring& path, const uint8_t* p, size_t n);

std::wstring BinPath(const wchar_t* name)
{
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(g_module, path, MAX_PATH);
    std::wstring p(path);
    return p.substr(0, p.find_last_of(L"\\/") + 1) + name;
}

std::string FixedText(uintptr_t a, size_t max)
{
    std::string out;
    for (size_t i = 0; i < max; ++i) {
        const char c = Read<char>(a + i);
        if (!c) break;
        out += c;
    }
    return out;
}

void SaveSession(Game& g)
{
    const uintptr_t api = g.getServerApi();
    if (!api) return;
    const std::string user = FixedText(api + 0x2F4185, 0x20), token = FixedText(api + 0x2F41A5, 0x40), version = FixedText(api + 0x2F420C, 0x40);
    const int32_t platform = Read<int32_t>(api + 0x2F4180), language = Read<int32_t>(api + 0x2F4208);
    if (user.empty() || token.empty()) { Status("session", "not available yet"); return; }
    std::ostringstream j;
    j << "{\"user_id\":\"" << user << "\",\"token\":\"" << token << "\",\"version\":\"" << version << "\",\"platform\":" << platform
      << ",\"language\":" << language << "}";
    const std::string text = j.str();
    WriteFileBytes(BinPath(L"session.json"), reinterpret_cast<const uint8_t*>(text.data()), text.size());
    Status("session", "saved (user " + user + ", token " + std::to_string(token.size()) + " chars, version " + version + ", platform " +
                          std::to_string(platform) + ", language " + std::to_string(language) + ")");
}

bool LoggedIn(Game& g)
{
    const uintptr_t api = g.getServerApi();
    return api && Read<uint8_t>(api + 0x2F4184) != 0;
}

bool EnsureOnline(Game& g)
{
    if (LoggedIn(g)) return true;
    const uintptr_t mgr = g.netMenuMgr();
    if (!mgr) { Status("error", "network menu manager not found"); return false; }
    Status("online", "connecting");
    g.netStart(mgr, 1);
    const ULONGLONG deadline = GetTickCount64() + 90000;
    int res = -1, state = -1;
    while (GetTickCount64() < deadline) {
        g.netUpdate(mgr);
        const uintptr_t inst = Read<uintptr_t>(mgr + 0x18);
        if (inst) {
            res = g.netSeqRes(inst);
            state = g.netState(inst);
        }
        if (res == 6) { Status("error", "the game wants a new online user first; start GGST once normally"); return false; }
        if (res == 1 || res == 2) { Status("error", "online login failed (offline or error), code " + std::to_string(res)); return false; }
        if (res == 4) { Status("error", "the game servers are in maintenance"); return false; }
        if (state == 0x13 || state == 0x25 || state == 0) break;
        Sleep(16);
    }
    for (int i = 0; i < 100 && !LoggedIn(g); ++i) Sleep(50);
    Status(LoggedIn(g) ? "online" : "error", std::string(LoggedIn(g) ? "logged in" : "login finished without a session") + " res=" + std::to_string(res) +
                                                  " state=" + std::to_string(state));
    if (LoggedIn(g)) SaveSession(g);
    return LoggedIn(g);
}

bool WriteFileBytes(const std::wstring& path, const uint8_t* p, size_t n)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(p), static_cast<std::streamsize>(n));
    return static_cast<bool>(f);
}

bool DownloadOnlineOnce(Game& g, uint64_t id, bool& noData)
{
    noData = false;
    const uintptr_t mgr = g.getReplayStore();
    if (!mgr) { Status("error", "replay storage manager not found"); return false; }
    Status("online", "downloading replay " + std::to_string(id));
    bool accepted = false;
    for (int i = 0; i < 40 && !(accepted = g.rsDownload(mgr, id, false)); ++i) Sleep(250);
    if (!accepted) { Status("error", "the game refused the download request for 10 s"); return false; }
    const ULONGLONG deadline = GetTickCount64() + 60000;
    int32_t state = Read<int32_t>(mgr);
    while (GetTickCount64() < deadline) {
        g.rsUpdate(mgr);
        state = Read<int32_t>(mgr);
        if (state == 0 || state == 15) break;
        Sleep(16);
    }
    if (state != 0) { Status("error", "download failed, state=" + std::to_string(state)); return false; }
    const uint8_t* up = g.rsData(mgr);
    if (!up) { noData = true; return false; }
    size_t header = 0;
    for (size_t cand : {size_t(0x270), size_t(0x274)}) {
        const int32_t v = *reinterpret_cast<const int32_t*>(up + cand + 0xA0);
        if (v > 0 && v < 1000) { header = cand; break; }
    }
    if (!header) { Status("error", "downloaded data has no readable battle version"); return false; }
    const uint8_t* data = up + header;
    std::vector<uint8_t> info(0x2B8, 0);
    memcpy(info.data() + 0x18, up, 0x1D0);
    memcpy(info.data() + 0x04, up + 0x1E0, 4);
    memcpy(info.data() + 0x08, up + 0x1E4, 4);
    memcpy(info.data() + 0x0C, up + 0x1E8, 4);
    memcpy(info.data() + 0x1E8, up + 0x1D0, 8);
    memcpy(info.data() + 0x1F0, up + 0x1D8, 8);
    memcpy(info.data() + 0x200, up + 0x1F0, 0x68);
    memcpy(info.data() + 0x268, data + 0xA0, 4);
    info[0x14] = 1;
    Status("online", "downloaded: header=" + Hex(header) + " version=" + std::to_string(*reinterpret_cast<const int32_t*>(data + 0xA0)) +
                         " vsMode=" + std::to_string(*reinterpret_cast<const int32_t*>(up + 0x1E0)) + " winner=" +
                         std::to_string(*reinterpret_cast<const int32_t*>(up + 0x1E8)) + " p1=" + std::to_string(data[0x10]) + " p2=" + std::to_string(data[0x58]));
    const bool ok = WriteFileBytes(g_replayPath, data, kReplayDataSize) && WriteFileBytes(g_infoPath, info.data(), info.size());
    if (!ok) Status("error", "could not write the downloaded replay to the job folder");
    return ok;
}

std::string RankName(int r)
{
    static const char* const kCat[] = {"Iron", "Bronze", "Silver", "Gold", "Platinum", "Diamond"};
    static const char* const kVanq[] = {"Vanquisher", "Vanquisher I Ignis", "Vanquisher II Virtus", "Vanquisher III Vindex"};
    if (r >= 1 && r <= 18) return std::string(kCat[(r - 1) / 3]) + " " + std::to_string((r - 1) % 3 + 1);
    if (r >= 19 && r <= 22) return kVanq[r - 19];
    if (r == 0) return "Placement";
    return "rank " + std::to_string(r);
}

std::string RankScore(int v)
{
    if (v >= 10000000) return "DR " + std::to_string(v - 10000000);
    return "RP " + std::to_string(v);
}

bool DownloadList(Game& g)
{
    const uintptr_t mgr = g.getReplayStore();
    if (!mgr) { Status("error", "replay storage manager not found"); return false; }
    alignas(16) uint8_t req[0x70] = {};
    auto put = [&](size_t off, int32_t v) { *reinterpret_cast<int32_t*>(req + off) = v; };
    const ListFilter& f = g_listFilter;
    put(0x00, -1);
    put(0x08, f.sort);
    put(0x0C, f.page);
    put(0x10, f.count);
    put(0x14, f.chara1);
    put(0x18, -1);
    put(0x1C, f.chara1 >= 0 ? f.chara2 : -1);
    put(0x20, -1);
    put(0x2C, f.mode);
    put(0x30, f.mode == 7 ? f.rankFrom : 0);
    put(0x34, f.mode == 7 ? f.rankTo : 22);
    put(0x38, 0);
    put(0x3C, 99);
    put(0x48, -1);
    put(0x68, 6);
    std::vector<std::string> users;
    if (!f.userId.empty()) {
        users.push_back(f.userId);
        *reinterpret_cast<std::string**>(req + 0x50) = users.data();
        *reinterpret_cast<std::string**>(req + 0x58) = users.data() + users.size();
        *reinterpret_cast<std::string**>(req + 0x60) = users.data() + users.capacity();
    }
    Status("online", "list filter: user=" + (f.userId.empty() ? std::string("any") : f.userId) + " sort=" + std::to_string(f.sort) + " page=" + std::to_string(f.page) + " count=" + std::to_string(f.count) +
                         " chara1=" + std::to_string(f.chara1) + " chara2=" + std::to_string(f.chara2) + " mode=" + std::to_string(f.mode) +
                         " ranks=" + std::to_string(f.rankFrom) + "-" + std::to_string(f.rankTo));
    const uintptr_t apiBusy = g.getServerApi();
    for (int i = 0; i < 200 && apiBusy && Read<int32_t>(apiBusy + g.busyOffset) != 0; ++i) Sleep(50);
    Status("online", "requesting the replay list (server busy flag " + std::to_string(apiBusy ? Read<int32_t>(apiBusy + g.busyOffset) : -1) + ")");
    g.rsList(mgr, req);
    const ULONGLONG deadline = GetTickCount64() + 60000;
    int32_t state = Read<int32_t>(mgr);
    while (state != 15 && GetTickCount64() < deadline) {
        g.rsUpdate(mgr);
        state = Read<int32_t>(mgr);
        if (state == 0) break;
        Sleep(16);
    }
    if (state != 0) { Status("error", "replay list failed, state=" + std::to_string(state)); return false; }
    auto gameString = [](const uint8_t* str) -> std::string {
        if (!Readable(reinterpret_cast<uintptr_t>(str), 0x20)) return {};
        const size_t size = *reinterpret_cast<const size_t*>(str + 0x10);
        const size_t cap = *reinterpret_cast<const size_t*>(str + 0x18);
        if (size > 512) return {};
        const char* text = cap >= 16 ? *reinterpret_cast<const char* const*>(str) : reinterpret_cast<const char*>(str);
        if (!text || (size && !Readable(reinterpret_cast<uintptr_t>(text), size))) return {};
        return std::string(text, size);
    };
    const int count = g.listCount(mgr);
    std::ostringstream out;
    int shown = 0;
    for (int i = 0; i < count && i < 50; ++i) {
        const uint8_t* it = g.listItem(mgr, i);
        if (!it || !it[0x178]) continue;
        const uint64_t id = *reinterpret_cast<const uint64_t*>(it);
        std::ostringstream line;
        line << id << "\tver=" << *reinterpret_cast<const int32_t*>(it + 8) << "\tfloor=" << *reinterpret_cast<const int32_t*>(it + 0xC)
             << "\tp1chara=" << *reinterpret_cast<const int32_t*>(it + 0x10) << "\tp2chara=" << *reinterpret_cast<const int32_t*>(it + 0x18)
             << "\tp1controls=" << *reinterpret_cast<const int32_t*>(it + 0x14) << "\tp2controls=" << *reinterpret_cast<const int32_t*>(it + 0x1C)
             << "\tp1=" << gameString(it + 0x20 + 0x20) << "\tp2=" << gameString(it + 0xB0 + 0x20)
             << "\tp1id=" << gameString(it + 0x20) << "\tp2id=" << gameString(it + 0xB0)
             << "\tresult=" << *reinterpret_cast<const int32_t*>(it + 0x140) << "\tmode=" << *reinterpret_cast<const int32_t*>(it + 0x168)
             << "\tp1rank=" << *reinterpret_cast<const int32_t*>(it + 0x20 + 0x84) << " (" << RankName(*reinterpret_cast<const int32_t*>(it + 0x20 + 0x84)) << ")"
             << "\tp2rank=" << *reinterpret_cast<const int32_t*>(it + 0xB0 + 0x84) << " (" << RankName(*reinterpret_cast<const int32_t*>(it + 0xB0 + 0x84)) << ")"
             << "\tp1score=" << RankScore(*reinterpret_cast<const int32_t*>(it + 0x20 + 0x88))
             << "\tp2score=" << RankScore(*reinterpret_cast<const int32_t*>(it + 0xB0 + 0x88))
             << "\tdate=" << gameString(it + 0x148);
        out << line.str() << "\n";
        if (shown < 3) Status("item", line.str());
        ++shown;
    }
    const std::wstring listPath = g_statusPath.substr(0, g_statusPath.find_last_of(L"\\/") + 1) + L"list.txt";
    const std::string text = out.str();
    WriteFileBytes(listPath, reinterpret_cast<const uint8_t*>(text.data()), text.size());
    Status("list", "count=" + std::to_string(count) + " valid=" + std::to_string(shown) + " written to list.txt");
    return true;
}

bool DownloadOnline(Game& g, uint64_t id)
{
    bool noData = false;
    if (DownloadOnlineOnce(g, id, noData)) return true;
    if (!noData) return false;
    Status("online", "download finished without data; trying once more");
    Sleep(500);
    if (DownloadOnlineOnce(g, id, noData)) return true;
    if (noData) Status("error", "download finished without data, twice");
    return false;
}

bool SearchPlayers(Game& g, const std::string& name, std::string& onlyId)
{
    onlyId.clear();
    const uintptr_t api = g.getServerApi();
    if (!api) { Status("error", "server API not found"); return false; }
    for (int i = 0; i < 200 && Read<int32_t>(api + g.busyOffset) != 0; ++i) Sleep(50);
    alignas(16) uint8_t param[0x40] = {};
    std::string& nameField = *new (param + 0x10) std::string(name);
    *reinterpret_cast<int32_t*>(param + 0x30) = -1;
    *reinterpret_cast<int32_t*>(param + 0x34) = 6;
    alignas(16) uint8_t callback[0x20] = {};
    Status("search", "searching players named '" + name + "'");
    const bool sent = g.searchPlayer(api, param, callback);
    nameField.~basic_string();
    if (!sent) { Status("error", "the game refused the player search"); return false; }
    const ULONGLONG deadline = GetTickCount64() + 30000;
    Sleep(100);
    while (Read<int32_t>(api + g.busyOffset) != 0 && GetTickCount64() < deadline) Sleep(50);
    const uintptr_t resp = api + 0x2F4FC0;
    std::ostringstream o;
    for (size_t off = 0; off < 0x200; off += 8) {
        const uintptr_t str = resp + off;
        const size_t size = Read<size_t>(str + 0x10), cap = Read<size_t>(str + 0x18);
        if (size == 0 || size > 200 || cap < size || cap > 4096) continue;
        const char* text = cap >= 16 ? Read<const char*>(str) : reinterpret_cast<const char*>(str);
        if (!text || !Readable(reinterpret_cast<uintptr_t>(text), size)) continue;
        o << " +" << Hex(off) << "='" << std::string(text, size) << "'";
    }
    auto gameStr = [](uintptr_t str) -> std::string {
        const size_t size = Read<size_t>(str + 0x10), cap = Read<size_t>(str + 0x18);
        if (size > 512 || cap < size) return {};
        const char* text = cap >= 16 ? Read<const char*>(str) : reinterpret_cast<const char*>(str);
        if (!text || (size && !Readable(reinterpret_cast<uintptr_t>(text), size))) return {};
        return std::string(text, size);
    };
    const int32_t status = Read<int32_t>(resp + 0xA8);
    const uintptr_t first = Read<uintptr_t>(resp + 0xB0), last = Read<uintptr_t>(resp + 0xB8);
    const size_t count = (first && last >= first) ? (last - first) / 0x88 : 0;
    std::ostringstream out;
    for (size_t i = 0; i < count && i < 100; ++i) {
        const uintptr_t e = first + i * 0x88;
        out << gameStr(e) << "\t" << gameStr(e + 0x20) << "\n";
        if (i < 5) Status("player", gameStr(e) + " " + gameStr(e + 0x20));
    }
    const std::wstring path = g_statusPath.substr(0, g_statusPath.find_last_of(L"\\/") + 1) + L"players.txt";
    const std::string text = out.str();
    WriteFileBytes(path, reinterpret_cast<const uint8_t*>(text.data()), text.size());
    Status("search", "status=" + std::to_string(status) + " found=" + std::to_string(count) + " written to players.txt");
    if (count == 1) onlyId = gameStr(first);
    return true;
}

bool ReturnToTitle(Game& g)
{
    if (g.Mode() == 1 || g.Mode() == 14) return true;
    alignas(16) static uint8_t req[0x200];
    memset(req, 0, sizeof(req));
    g.sceneRequestCtor(req);
    *reinterpret_cast<int32_t*>(req + 0x8) = 26;
    *reinterpret_cast<int32_t*>(req + 0xB8) = 14;
    for (int tries = 0; tries < 200; ++tries) {
        if (g.submitSceneRequest(req) & 0xFF) {
            Status("reset", "scene change to main menu, tries=" + std::to_string(tries + 1));
            return WaitForTitle(g, 60000);
        }
        Sleep(50);
    }
    Status("error", "the game did not accept the change to title");
    return false;
}

void LoginAfterReplay(Game& g)
{
    if (LoggedIn(g)) return;
    Status("online", "logging in after the replay (a new game start ends the old session)");
    if (ReturnToTitle(g)) EnsureOnline(g);
}

DWORD WINAPI Worker(LPVOID)
{
    Status("dll", "loaded");
    Game g;
    if (!Resolve(g)) return 0;
    Status("skip", std::string("save notice wait ") + (SkipSaveNoticeWait(g) ? "removed" : "not removed"));
    HANDLE pt = CreateThread(nullptr, 0, PipeServer, nullptr, 0, nullptr);
    if (pt) CloseHandle(pt);
    WaitForTitle(g, 0, true);
    Status("title", "mode=" + std::to_string(g.Mode()));
    EnsureWindowed();
    if (!LoggedIn(g)) PassTitle(g);
    if (!g_searchName.empty()) {
        std::string onlyId;
        if (EnsureOnline(g) && SearchPlayers(g, g_searchName, onlyId) && !onlyId.empty()) {
            g_listFilter.userId = onlyId;
            DownloadList(g);
        } else {
            Status("list", "count=0 (pick a player ID from players.txt and use --player)");
        }
    } else if (g_listOnly) {
        if (EnsureOnline(g)) DownloadList(g);
    } else if (!g_onlineId || (EnsureOnline(g) && DownloadOnline(g, g_onlineId))) {
        if (StartReplay(g)) { Monitor(g); LoginAfterReplay(g); }
    }
    for (;;) {
        while (!g_hasPending) { EnsureWindowed(); Sleep(200); }
        EnterCriticalSection(&g_jobLock);
        const std::wstring job = g_pendingJob;
        LeaveCriticalSection(&g_jobLock);
        InterlockedExchange(&g_hasPending, 0);
        if (!LoadJobFile(job)) continue;
        Status("job", "received");
        if (g_listOnly) {
            if (EnsureOnline(g)) DownloadList(g);
            continue;
        }
        EnsureWindowed();
        if (!ReturnToTitle(g)) continue;
        Status("title", "mode=" + std::to_string(g.Mode()));
        if (g_onlineId && !(EnsureOnline(g) && DownloadOnline(g, g_onlineId))) continue;
        if (StartReplay(g)) { Monitor(g); LoginAfterReplay(g); }
    }
}

bool LoadJob()
{
    wchar_t buf[2048];
    const DWORD n = GetEnvironmentVariableW(L"GGSTRP_JOB", buf, 2048);
    if (!n || n >= 2048) return false;
    return LoadJobFile(buf);
}

}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        g_module = module;
        InitializeCriticalSection(&g_logLock);
        InitializeCriticalSection(&g_jobLock);
        g_t0 = GetTickCount64();
        if (!LoadJob()) return TRUE;
        HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
