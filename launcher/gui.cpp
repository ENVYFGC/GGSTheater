#include <windows.h>
#include <d3d11.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "imgui.h"
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"
#include "ggst_api.h"
#include "savefile.h"
#include "player_data.h"
#include <wincodec.h>
#include <shlwapi.h>
#include <functional>
#include <cmath>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace {

namespace fs = std::filesystem;

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
IDXGISwapChain* g_swap = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;
UINT g_resizeW = 0, g_resizeH = 0;

void CreateRenderTarget()
{
    ID3D11Texture2D* back = nullptr;
    g_swap->GetBuffer(0, IID_PPV_ARGS(&back));
    if (back) {
        g_device->CreateRenderTargetView(back, nullptr, &g_rtv);
        back->Release();
    }
}

void CleanupRenderTarget()
{
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
}

bool CreateDevice(HWND hwnd)
{
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL got;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &g_swap, &g_device, &got, &g_context);
    if (hr == DXGI_ERROR_UNSUPPORTED)
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &g_swap, &g_device, &got, &g_context);
    if (FAILED(hr)) return false;
    CreateRenderTarget();
    return true;
}

void CleanupDevice()
{
    CleanupRenderTarget();
    if (g_swap) g_swap->Release();
    if (g_context) g_context->Release();
    if (g_device) g_device->Release();
}

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) { g_resizeW = LOWORD(lParam); g_resizeH = HIWORD(lParam); }
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

std::string Utf8(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Wide(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

fs::path ExeDir()
{
    wchar_t b[MAX_PATH];
    GetModuleFileNameW(nullptr, b, MAX_PATH);
    return fs::path(b).parent_path();
}

bool GameRunning()
{
    bool found = false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (_wcsicmp(pe.szExeFile, L"GGST-Win64-Shipping.exe") == 0) { found = true; break; }
    CloseHandle(snap);
    return found;
}

void CloseGame()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, L"GGST-Win64-Shipping.exe") != 0) continue;
        HANDLE p = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
        if (p) { TerminateProcess(p, 0); CloseHandle(p); }
    }
    CloseHandle(snap);
}

bool GameHidden()
{
    struct Ctx { bool found, hidden; } ctx{false, false};
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        wchar_t cls[64]{};
        GetClassNameW(h, cls, 64);
        if (wcscmp(cls, L"UnrealWindow") != 0) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!p) return TRUE;
        wchar_t path[MAX_PATH];
        DWORD n = MAX_PATH;
        const bool game = QueryFullProcessImageNameW(p, 0, path, &n) && wcsstr(path, L"GGST-Win64-Shipping.exe");
        CloseHandle(p);
        if (!game) return TRUE;
        RECT r{};
        GetWindowRect(h, &r);
        auto* c = reinterpret_cast<Ctx*>(l);
        c->found = true;
        c->hidden = r.right <= GetSystemMetrics(SM_XVIRTUALSCREEN);
        return FALSE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found && ctx.hidden;
}

struct Job {
    std::wstring args;
    std::string label, key;
};

struct State {
    std::mutex m;
    api::Session session;
    std::vector<std::string> log;
    std::deque<Job> queue;
    std::map<std::string, std::string> rowStatus;
    std::string current, lastVideo, searchMsg;
    std::vector<api::Replay> results;
    std::vector<api::Player> players;
    std::vector<save::LocalReplay> local;
    std::atomic<bool> searching{false}, working{false}, stopQueue{false}, sessionReload{false};
    std::atomic<bool> loggingIn{false}, pendingSearch{false};
    api::Filter pendingFilter;
    std::string pendingName;
};

State g;

void Log(const std::string& line)
{
    std::lock_guard<std::mutex> lk(g.m);
    {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const fs::path file = fs::path(self).parent_path() / L"app_log.txt";
        std::error_code ec;
        if (fs::file_size(file, ec) > 5u * 1024 * 1024) fs::rename(file, fs::path(file).replace_extension(L".old.txt"), ec);
        SYSTEMTIME st;
        GetLocalTime(&st);
        char stamp[32];
        sprintf_s(stamp, "%04d-%02d-%02d %02d:%02d:%02d.%03d  ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        FILE* f = nullptr;
        if (_wfopen_s(&f, file.c_str(), L"ab") == 0 && f) {
            fputs(stamp, f);
            fputs(line.c_str(), f);
            fputc('\n', f);
            fclose(f);
        }
    }
    g.log.push_back(line);
    if (g.log.size() > 400) g.log.erase(g.log.begin(), g.log.begin() + 100);
}

int RunChild(const std::wstring& args)
{
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(self) + L"\" " + args;
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, ExeDir().c_str(), &si, &pi);
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); return -1; }
    std::string pending;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got) {
        pending.append(buf, got);
        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, nl);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            pending.erase(0, nl + 1);
            if (line.find(" sig ") != std::string::npos || line.find(" window ") != std::string::npos) continue;
            if (line.rfind("Saved: ", 0) == 0) {
                std::lock_guard<std::mutex> lk(g.m);
                g.lastVideo = line.substr(7);
            }
            Log(line);
        }
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return static_cast<int>(code);
}

void Worker()
{
    for (;;) {
        Job job;
        {
            std::lock_guard<std::mutex> lk(g.m);
            if (g.queue.empty() || g.stopQueue) {
                g.queue.clear();
                g.current.clear();
                g.working = false;
                g.stopQueue = false;
                return;
            }
            job = g.queue.front();
            g.queue.pop_front();
            g.current = job.label;
            if (!job.key.empty()) g.rowStatus[job.key] = "running";
        }
        Log("== " + job.label);
        const int code = RunChild(job.args);
        if (job.key == "login") g.loggingIn = false;
        {
            std::lock_guard<std::mutex> lk(g.m);
            if (!job.key.empty()) g.rowStatus[job.key] = code == 0 ? "done" : "failed (" + std::to_string(code) + ")";
        }
        g.sessionReload = true;
    }
}

void Enqueue(const Job& job)
{
    {
        std::lock_guard<std::mutex> lk(g.m);
        g.queue.push_back(job);
        if (!job.key.empty()) g.rowStatus[job.key] = "queued";
    }
    if (!g.working.exchange(true)) std::thread(Worker).detach();
}

void QueueGameLogin()
{
    Job j;
    j.args = L"--list --count 1";
    j.label = "Starting the game in the background and logging in (about 40 s)";
    j.key = "login";
    {
        std::lock_guard<std::mutex> lk(g.m);
        g.queue.push_front(j);
    }
    if (!g.working.exchange(true)) std::thread(Worker).detach();
}

void StartLogin()
{
    if (g.loggingIn.exchange(true)) return;
    if (GameRunning()) {
        QueueGameLogin();
        return;
    }
    std::thread([] {
        Log("== Logging in through Steam");
        if (RunChild(L"--steam-login") == 0) {
            g.sessionReload = true;
            g.loggingIn = false;
            return;
        }
        Log("Steam login failed; starting the game in the background to log in instead.");
        QueueGameLogin();
    }).detach();
}

std::atomic<long long> g_lastAccepted{0};
std::atomic<bool> g_waitForGameLogin{false};
std::atomic<long long> g_waitSessionStamp{0};

long long SessionFileStamp()
{
    std::error_code ec;
    const auto mt = fs::last_write_time(ExeDir() / L"session.json", ec);
    return ec ? 0 : static_cast<long long>(mt.time_since_epoch().count());
}

void LogSession(const api::Session& used, const char* what, const char* where)
{
    const fs::path file = ExeDir() / L"session.json";
    const long long now = static_cast<long long>(time(nullptr));
    std::error_code ec;
    const auto mt = fs::last_write_time(file, ec);
    long long saved = 0;
    if (!ec) saved = static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(mt.time_since_epoch()).count()) - 11644473600LL;
    const api::Session disk = api::LoadSession(file.wstring());
    const long long last = g_lastAccepted.load();
    char stamp[32];
    const time_t t = static_cast<time_t>(now);
    tm lt{};
    localtime_s(&lt, &t);
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &lt);
    char line[512];
    snprintf(line, sizeof(line), "%s  %s (%s)  session saved %lld min ago  %s  last accepted %s  game %s\n", stamp, what, where,
             saved ? (now - saved) / 60 : -1, disk.token == used.token ? "same as session.json" : "OLDER than session.json",
             last ? (std::to_string((now - last) / 60) + " min ago").c_str() : "never this run", GameRunning() ? "running" : "closed");
    FILE* f = nullptr;
    if (_wfopen_s(&f, (ExeDir() / L"session_log.txt").c_str(), L"ab") == 0 && f) {
        fputs(line, f);
        fclose(f);
    }
}

void ReloadSession()
{
    const api::Session s = api::LoadSession((ExeDir() / L"session.json").wstring());
    std::lock_guard<std::mutex> lk(g.m);
    g.session = s;
}

void ReloadLocal()
{
    const fs::path folder = save::NewestSaveFolder();
    auto list = save::ListLocalReplays(folder);
    std::sort(list.begin(), list.end(), [](const save::LocalReplay& a, const save::LocalReplay& b) { return a.date > b.date; });
    std::lock_guard<std::mutex> lk(g.m);
    g.local = std::move(list);
}

void StartSearch(api::Filter f, std::string name, bool retry = false)
{
    if (g.searching.exchange(true)) return;
    std::thread([f, name, retry]() mutable {
        ReloadSession();
        api::Session se;
        {
            std::lock_guard<std::mutex> lk(g.m);
            se = g.session;
            g.searchMsg = "Searching...";
        }
        std::string err, msg;
        std::vector<api::Replay> rows;
        std::vector<api::Player> players;
        bool ok = true;
        if (!name.empty() && f.userId.empty()) {
            ok = api::SearchPlayers(se, name, players, err);
            if (ok && players.empty()) { ok = false; err = "no player named \"" + name + "\" (the name must match exactly)"; }
            else if (ok && players.size() > 1) {
                std::lock_guard<std::mutex> lk(g.m);
                g.players = players;
                g.searchMsg = std::to_string(players.size()) + " players match. Pick one.";
                g.searching = false;
                return;
            } else if (ok) {
                f.userId = players[0].id;
            }
        }
        if (ok) ok = api::ListReplays(se, f, rows, err);
        const bool refused = !ok && (err.find("session") != std::string::npos);
        if (ok) g_lastAccepted = static_cast<long long>(time(nullptr));
        if (refused) {
            LogSession(se, "REFUSED", "search");
            if (retry) {
                std::lock_guard<std::mutex> lk(g.m);
                g.searchMsg = "Still refused after logging in. Press Search to try again.";
                g.searching = false;
                return;
            }
            const bool gameOpen = GameRunning();
            {
                std::lock_guard<std::mutex> lk(g.m);
                g.pendingFilter = f;
                g.pendingName = name;
                g.searchMsg = gameOpen ? "The open game ended the old session. It logs in again when its replay ends; the search runs again by itself then."
                                       : "Online session expired. Logging in through Steam; the search runs again by itself.";
            }
            g_waitSessionStamp = SessionFileStamp();
            g_waitForGameLogin = gameOpen;
            g.pendingSearch = true;
            g.searching = false;
            if (!gameOpen) StartLogin();
            return;
        }
        std::lock_guard<std::mutex> lk(g.m);
        g.players.clear();
        if (ok) {
            g.results = rows;
            g.searchMsg = std::to_string(rows.size()) + " replays" + (f.userId.empty() ? std::string() : " for player " + f.userId);
        } else {
            g.searchMsg = "Search failed: " + err;
        }
        g.searching = false;
    }).detach();
}


void LoadFonts()
{
    ImGuiIO& io = ImGui::GetIO();
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    const char* latin = "C:\\Windows\\Fonts\\segoeui.ttf";
    if (GetFileAttributesA(latin) != INVALID_FILE_ATTRIBUTES)
        io.Fonts->AddFontFromFileTTF(latin, 18.0f, &cfg, io.Fonts->GetGlyphRangesDefault());
    else
        io.Fonts->AddFontDefault();
    ImFontConfig merge;
    merge.MergeMode = true;
    const char* jp = "C:\\Windows\\Fonts\\YuGothM.ttc";
    if (GetFileAttributesA(jp) == INVALID_FILE_ATTRIBUTES) jp = "C:\\Windows\\Fonts\\msgothic.ttc";
    if (GetFileAttributesA(jp) != INVALID_FILE_ATTRIBUTES) io.Fonts->AddFontFromFileTTF(jp, 18.0f, &merge, io.Fonts->GetGlyphRangesJapanese());
}

void Style()
{
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 0;
    s.FrameRounding = 3;
    s.TabRounding = 3;
    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.07f, 0.09f, 1);
    c[ImGuiCol_Header] = ImVec4(0.55f, 0.08f, 0.08f, 0.55f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.65f, 0.10f, 0.10f, 0.75f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.75f, 0.12f, 0.12f, 1);
    c[ImGuiCol_Button] = ImVec4(0.45f, 0.07f, 0.07f, 1);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.62f, 0.10f, 0.10f, 1);
    c[ImGuiCol_ButtonActive] = ImVec4(0.75f, 0.12f, 0.12f, 1);
    c[ImGuiCol_Tab] = ImVec4(0.25f, 0.05f, 0.05f, 1);
    c[ImGuiCol_TabHovered] = ImVec4(0.62f, 0.10f, 0.10f, 1);
    c[ImGuiCol_TabSelected] = ImVec4(0.55f, 0.08f, 0.08f, 1);
    c[ImGuiCol_CheckMark] = ImVec4(1, 0.35f, 0.35f, 1);
    c[ImGuiCol_FrameBg] = ImVec4(0.14f, 0.14f, 0.17f, 1);
}

bool CharaCombo(const char* label, int* value)
{
    const char* preview = *value < 0 ? "Any" : api::CharaName(*value);
    bool changed = false;
    if (ImGui::BeginCombo(label, preview)) {
        if (ImGui::Selectable("Any", *value < 0)) { *value = -1; changed = true; }
        for (int i = 0; i < api::kCharaCount; ++i)
            if (ImGui::Selectable(api::CharaName(i), *value == i)) { *value = i; changed = true; }
        ImGui::EndCombo();
    }
    return changed;
}

void RankCombo(const char* label, int* value)
{
    if (ImGui::BeginCombo(label, api::RankName(*value).c_str())) {
        for (int r = 1; r <= 22; ++r)
            if (ImGui::Selectable(api::RankName(r).c_str(), *value == r)) *value = r;
        ImGui::EndCombo();
    }
}

struct SearchUi {
    char name[64] = {};
    int chara1 = -1, chara2 = -1, control1 = 0, control2 = 0, mode = 0, rankLo = 1, rankHi = 22, floorLo = 1, floorHi = 99, page = 1, count = 20;
};

SearchUi su;

struct Picked {
    std::string key, label;
    std::wstring args;
};

std::vector<Picked> g_list;
int g_windowMode = 2;
const wchar_t* const kWindowModes[] = {L"normal", L"minimized", L"headless"};

bool InList(const std::string& key)
{
    for (const Picked& p : g_list)
        if (p.key == key) return true;
    return false;
}

void SetInList(const Picked& item, bool on)
{
    const bool has = InList(item.key);
    if (on && !has) g_list.push_back(item);
    if (!on && has)
        g_list.erase(std::remove_if(g_list.begin(), g_list.end(), [&](const Picked& p) { return p.key == item.key; }), g_list.end());
}

Picked OnlineItem(const api::Replay& r)
{
    Picked p;
    p.key = "o" + std::to_string(r.id);
    p.args = std::to_wstring(r.id);
    p.label = r.date.substr(0, 16) + "  " + r.p1.name + " (" + api::CharaName(r.p1.chara) + ") vs " + r.p2.name + " (" + api::CharaName(r.p2.chara) + ")";
    return p;
}

Picked LocalItem(const save::LocalReplay& r)
{
    Picked p;
    p.key = "l" + std::to_string(r.slot);
    p.args = std::to_wstring(r.slot);
    char slot[16];
    sprintf_s(slot, "REP%03d", r.slot);
    p.label = std::string(slot) + "  " + Utf8(r.p1) + " (" + api::CharaName(r.chara1) + ") vs " + Utf8(r.p2) + " (" + api::CharaName(r.chara2) + ")";
    return p;
}

void QueueItems(const std::vector<Picked>& items, bool record);

void QueueList(bool record)
{
    QueueItems(g_list, record);
}

void DrawListPanel()
{
    ImGui::BeginDisabled(g_list.empty());
    if (ImGui::Button(("Play list (" + std::to_string(g_list.size()) + ")").c_str(), ImVec2(170, 0))) QueueList(false);
    ImGui::SameLine();
    if (ImGui::Button(("Record list (" + std::to_string(g_list.size()) + ")").c_str(), ImVec2(170, 0))) QueueList(true);
    ImGui::SameLine();
    if (ImGui::Button("Clear list")) g_list.clear();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(130);
    ImGui::Combo("Game window", &g_windowMode, "Normal\0Minimized\0Headless\0");
    ImGui::SameLine();
    if (ImGui::TreeNode("list", "My list: %d replays (kept across pages and searches)", static_cast<int>(g_list.size()))) {
        for (size_t i = 0; i < g_list.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::SmallButton("remove")) {
                g_list.erase(g_list.begin() + static_cast<long long>(i));
                ImGui::PopID();
                break;
            }
            ImGui::SameLine();
            ImGui::TextUnformatted(g_list[i].label.c_str());
            ImGui::PopID();
        }
        ImGui::TreePop();
    }
}

void FloorCombo(const char* label, int* v)
{
    if (ImGui::BeginCombo(label, api::FloorName(*v).c_str())) {
        for (int f : {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 99})
            if (ImGui::Selectable(api::FloorName(f).c_str(), *v == f)) *v = f;
        ImGui::EndCombo();
    }
}

api::Filter BuildFilter()
{
    api::Filter f;
    f.chara1 = su.chara1;
    f.chara2 = su.chara1 >= 0 ? su.chara2 : -1;
    f.control1 = su.control1 - 1;
    f.control2 = su.chara1 >= 0 ? su.control2 - 1 : -1;
    f.mode = su.mode == 2 ? 7 : su.mode == 1 ? 1 : -1;
    f.floorFrom = su.floorLo;
    f.floorTo = su.floorHi < su.floorLo ? su.floorLo : su.floorHi;
    f.rankFrom = su.rankLo;
    f.rankTo = su.rankHi < su.rankLo ? su.rankLo : su.rankHi;
    f.page = su.page - 1;
    f.count = su.count;
    return f;
}

std::string StatusOf(const std::string& key)
{
    std::lock_guard<std::mutex> lk(g.m);
    auto it = g.rowStatus.find(key);
    return it == g.rowStatus.end() ? std::string() : it->second;
}

struct PlayerView {
    std::string id, name, msg, profile;
    std::vector<player::Game> games;
    std::vector<uint8_t> avatarPng;
    int version = 0;
    bool selectTab = false;
};

PlayerView g_pv;
std::atomic<bool> g_pvLoading{false};

struct PlayerUi {
    int version = -1;
    std::string id, name, profile, comment;
    std::vector<player::Game> games;
    std::vector<player::CharaInfo> charas;
    std::vector<std::string> aka;
    int chara = -1;
    ID3D11ShaderResourceView* avatar = nullptr;
};

PlayerUi g_pu;

void QueueItems(const std::vector<Picked>& items, bool record)
{
    for (const Picked& p : items) {
        Job j;
        j.args = p.args + std::wstring(L" --window ") + kWindowModes[g_windowMode] + (record ? L"" : L" --no-record");
        j.label = std::string(record ? "Record " : "Play ") + p.label;
        j.key = p.key;
        Enqueue(j);
    }
}

std::string LocalDate(const std::string& utc)
{
    tm t{};
    if (sscanf_s(utc.c_str(), "%d-%d-%d %d:%d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min, &t.tm_sec) != 6) return utc;
    t.tm_year -= 1900;
    t.tm_mon -= 1;
    const time_t s = _mkgmtime(&t);
    if (s == -1) return utc;
    tm lt{};
    localtime_s(&lt, &s);
    char b[32];
    strftime(b, sizeof(b), "%Y-%m-%d %H:%M", &lt);
    return b;
}

bool CallWithLogin(const std::function<bool(const api::Session&, std::string&)>& call, std::string& err)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        ReloadSession();
        api::Session se;
        {
            std::lock_guard<std::mutex> lk(g.m);
            se = g.session;
        }
        err.clear();
        if (call(se, err)) return true;
        if (attempt == 1 || err.find("session") == std::string::npos) return false;
        StartLogin();
        for (int i = 0; i < 1200 && g.loggingIn; ++i) Sleep(100);
    }
    return false;
}

void LoadPlayer(const std::string& id)
{
    if (g_pvLoading.exchange(true)) return;
    std::thread([id] {
        auto setMsg = [](const std::string& m) {
            std::lock_guard<std::mutex> lk(g.m);
            g_pv.msg = m;
            ++g_pv.version;
        };
        setMsg("Loading profile...");
        std::string err, profile;
        CallWithLogin([&](const api::Session& se, std::string& e) { return api::GetProfile(se, id, profile, e); }, err);
        std::vector<uint8_t> png;
        if (!profile.empty()) CallWithLogin([&](const api::Session& se, std::string& e) { return api::GetAvatarPng(se, id, png, e); }, err);
        {
            std::lock_guard<std::mutex> lk(g.m);
            g_pv.profile = profile;
            g_pv.avatarPng = png;
            g_pv.msg = "Loading replays...";
            ++g_pv.version;
        }
        std::vector<api::Replay> all;
        std::string listErr;
        for (int page = 0; page < 8; ++page) {
            std::vector<api::Replay> rows;
            api::Filter f;
            f.userId = id;
            f.page = page;
            f.count = 50;
            if (!CallWithLogin([&](const api::Session& se, std::string& e) { return api::ListReplays(se, f, rows, e); }, listErr)) break;
            all.insert(all.end(), rows.begin(), rows.end());
            setMsg("Loading replays... " + std::to_string(all.size()));
            if (rows.size() < 50) break;
        }
        auto games = player::BuildGames(all, id);
        {
            std::lock_guard<std::mutex> lk(g.m);
            g_pv.games = std::move(games);
            g_pv.msg = !listErr.empty() && all.empty() ? "Could not load replays: " + listErr
                                                       : std::to_string(g_pv.games.size()) + " replays on the server for this player (the server keeps about 200 per player).";
            ++g_pv.version;
        }
        g_pvLoading = false;
    }).detach();
}

void OpenPlayer(const std::string& id, const std::string& name)
{
    {
        std::lock_guard<std::mutex> lk(g.m);
        g_pv.id = id;
        g_pv.name = name;
        g_pv.profile.clear();
        g_pv.games.clear();
        g_pv.avatarPng.clear();
        g_pv.msg.clear();
        g_pv.selectTab = true;
        ++g_pv.version;
    }
    LoadPlayer(id);
}

ID3D11ShaderResourceView* MakeAvatar(const std::vector<uint8_t>& png)
{
    if (png.empty() || png.size() > (8u << 20)) return nullptr;
    static bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) || true;
    (void)com;
    IWICImagingFactory* wic = nullptr;
    IStream* stream = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    UINT w = 0, h = 0;
    std::vector<uint8_t> px;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
        (stream = SHCreateMemStream(png.data(), static_cast<UINT>(png.size()))) != nullptr &&
        SUCCEEDED(wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad, &dec)) && SUCCEEDED(dec->GetFrame(0, &frame)) &&
        SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(conv->GetSize(&w, &h)) && w && h && w <= 1024 && h <= 1024) {
        px.resize(static_cast<size_t>(w) * h * 4);
        if (FAILED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(px.size()), px.data()))) px.clear();
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    if (stream) stream->Release();
    if (wic) wic->Release();
    if (px.empty()) return nullptr;
    for (size_t i = 0; i < px.size(); i += 4) {
        for (int c = 0; c < 3; ++c) {
            const uint8_t v = px[i + c];
            if (v != 0 && v != 255) px[i + c] = static_cast<uint8_t>(std::sqrt(v / 255.0) * 255.0);
        }
        px[i + 3] = static_cast<uint8_t>(255 - px[i + 3]);
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{px.data(), w * 4, 0};
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(g_device->CreateTexture2D(&td, &sd, &tex))) {
        g_device->CreateShaderResourceView(tex, nullptr, &srv);
        tex->Release();
    }
    return srv;
}

void SyncPlayerUi()
{
    std::lock_guard<std::mutex> lk(g.m);
    if (g_pu.version == g_pv.version) return;
    const bool newPlayer = g_pu.id != g_pv.id;
    const bool avatarChanged = newPlayer || (g_pu.avatar == nullptr && !g_pv.avatarPng.empty());
    g_pu.version = g_pv.version;
    g_pu.id = g_pv.id;
    g_pu.name = g_pv.name;
    g_pu.profile = g_pv.profile;
    g_pu.games = g_pv.games;
    g_pu.comment = api::JsonString(g_pu.profile, "PublicComment");
    const std::string nick = api::JsonString(g_pu.profile, "NickName");
    if (!nick.empty()) g_pu.name = nick;
    g_pu.charas = player::BuildCharas(g_pu.profile, g_pu.games);
    g_pu.aka = player::OtherNames(g_pu.games, g_pu.name);
    if (newPlayer) g_pu.chara = -1;
    if (g_pu.chara < 0 && !g_pu.games.empty()) {
        std::map<int, int> count;
        for (const player::Game& gm : g_pu.games) ++count[gm.me.chara];
        g_pu.chara = std::max_element(count.begin(), count.end(), [](const auto& a, const auto& b) { return a.second < b.second; })->first;
    }
    if (avatarChanged) {
        if (g_pu.avatar) { g_pu.avatar->Release(); g_pu.avatar = nullptr; }
        g_pu.avatar = MakeAvatar(g_pv.avatarPng);
    }
}

void DrawPlayerTab()
{
    SyncPlayerUi();
    if (g_pu.id.empty()) {
        ImGui::TextDisabled("Click a player name in the search results to open their page.");
        return;
    }
    std::string msg;
    {
        std::lock_guard<std::mutex> lk(g.m);
        msg = g_pv.msg;
    }
    if (ImGui::BeginChild("playerScroll")) {
        if (g_pu.avatar) {
            ImGui::Image((ImTextureID)(uintptr_t)g_pu.avatar, ImVec2(96, 96));
            ImGui::SameLine();
        }
        ImGui::BeginGroup();
        ImGui::SetWindowFontScale(1.6f);
        ImGui::TextUnformatted(g_pu.name.c_str());
        ImGui::SetWindowFontScale(1.0f);
        ImGui::TextDisabled("ID %s", g_pu.id.c_str());
        if (!g_pu.comment.empty()) ImGui::TextWrapped("\"%s\"", g_pu.comment.c_str());
        if (!g_pu.aka.empty()) {
            std::string aka = "AKA: ";
            for (size_t i = 0; i < g_pu.aka.size(); ++i) aka += (i ? " · " : "") + g_pu.aka[i];
            ImGui::TextWrapped("%s", aka.c_str());
        }
        if (!g_pu.profile.empty()) {
            const long long total = api::JsonInt(g_pu.profile, "TotalRankMatch");
            const long long streak = api::JsonInt(g_pu.profile, "PlayerRankMatchWinChainMax");
            ImGui::Text("Ranked matches: %lld   ·   Best ranked win streak: %lld", total, streak);
        }
        ImGui::BeginDisabled(g_pvLoading.load());
        if (ImGui::SmallButton("Reload")) LoadPlayer(g_pu.id);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextDisabled("%s", msg.c_str());
        ImGui::EndGroup();
        ImGui::Separator();

        ImGui::TextUnformatted("Characters");
        if (ImGui::BeginTable("charas", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Character");
            ImGui::TableSetupColumn("Rank");
            ImGui::TableSetupColumn("Rating");
            ImGui::TableSetupColumn("Level");
            ImGui::TableSetupColumn("Best ranked streak");
            ImGui::TableSetupColumn("Replays on server");
            ImGui::TableHeadersRow();
            for (const player::CharaInfo& c : g_pu.charas) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(c.chara);
                if (ImGui::Selectable(api::CharaName(c.chara), g_pu.chara == c.chara, ImGuiSelectableFlags_SpanAllColumns)) g_pu.chara = c.chara;
                ImGui::PopID();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(c.rank > 0 ? api::FullRankName(c.rank, c.dr).c_str() : "-");
                ImGui::TableNextColumn();
                if (c.rank == 19 && c.dr > 0) ImGui::Text("%lld DR", c.dr);
                else if (c.rank > 0) ImGui::Text("%lld RP", c.rp);
                else ImGui::TextUnformatted("-");
                ImGui::TableNextColumn();
                if (c.level > 0) ImGui::Text("%d", c.level); else ImGui::TextUnformatted("-");
                ImGui::TableNextColumn();
                if (c.streakMax > 0) ImGui::Text("%d", c.streakMax); else ImGui::TextUnformatted("-");
                ImGui::TableNextColumn();
                ImGui::Text("%d", c.loadedGames);
            }
            ImGui::EndTable();
        }
        if (g_pu.chara < 0) {
            ImGui::EndChild();
            return;
        }
        ImGui::Separator();
        ImGui::Text("%s", api::CharaName(g_pu.chara));

        std::vector<float> chart;
        bool dr = false;
        for (size_t i = g_pu.games.size(); i-- > 0;) {
            const player::Game& gm = g_pu.games[i];
            if (gm.me.chara != g_pu.chara || !player::Ranked(gm)) continue;
            const bool isDr = gm.me.score >= 10000000;
            if (isDr != dr) { chart.clear(); dr = isDr; }
            chart.push_back(static_cast<float>(player::RatingValue(gm.me.score)));
        }
        long long top = 0, topDefeated = 0;
        std::string topDate, topDefName;
        for (const player::Game& gm : g_pu.games) {
            if (gm.me.chara != g_pu.chara || !player::Ranked(gm)) continue;
            if (gm.me.score > top) { top = gm.me.score; topDate = gm.r.date; }
            if (gm.win && gm.opp.score > topDefeated) { topDefeated = gm.opp.score; topDefName = gm.opp.name + " (" + api::CharaName(gm.opp.chara) + ")"; }
        }
        if (top) ImGui::Text("Top rating on the server: %s  (%s)", player::RatingText(top).c_str(), LocalDate(topDate).c_str());
        if (topDefeated) ImGui::Text("Top defeated: %s  %s", topDefName.c_str(), player::RatingText(topDefeated).c_str());
        if (chart.size() >= 2) {
            const auto [lo, hi] = std::minmax_element(chart.begin(), chart.end());
            const std::string title = "Rating, last " + std::to_string(chart.size()) + " ranked replays: " + std::to_string(static_cast<long long>(*lo)) + " to " +
                                      std::to_string(static_cast<long long>(*hi)) + (dr ? " DR" : " RP");
            ImGui::PlotLines("##rating", chart.data(), static_cast<int>(chart.size()), 0, title.c_str(), *lo - 10.0f, *hi + 10.0f,
                             ImVec2(ImGui::GetContentRegionAvail().x, 170));
        }

        if (ImGui::CollapsingHeader("Matchups (replays on the server)")) {
            const auto mus = player::BuildMatchups(g_pu.games, g_pu.chara);
            if (ImGui::BeginTable("mu", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Opponent character");
                ImGui::TableSetupColumn("Wins");
                ImGui::TableSetupColumn("Losses");
                ImGui::TableSetupColumn("Games");
                ImGui::TableSetupColumn("Win rate");
                ImGui::TableHeadersRow();
                for (const player::Matchup& m : mus) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(api::CharaName(m.chara));
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", m.wins);
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", m.losses);
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", m.wins + m.losses);
                    ImGui::TableNextColumn();
                    ImGui::Text("%.1f%%", 100.0 * m.wins / (std::max)(1, m.wins + m.losses));
                }
                ImGui::EndTable();
            }
        }

        ImGui::Separator();
        ImGui::TextUnformatted("Match history");
        const auto sets = player::BuildSets(g_pu.games, g_pu.chara);
        auto change = [](bool has, long long v) { return !has ? std::string("") : (v > 0 ? "+" : "") + std::to_string(v); };
        for (size_t si = 0; si < sets.size(); ++si) {
            const player::Set& s = sets[si];
            const player::Game& oldest = g_pu.games[s.games.back()];
            std::vector<Picked> items;
            for (auto it = s.games.rbegin(); it != s.games.rend(); ++it) items.push_back(OnlineItem(g_pu.games[*it].r));
            ImGui::PushID(static_cast<int>(si));
            const std::string head = LocalDate(s.date) + "   " + player::RatingText(oldest.me.score) + "   vs " + s.oppName + " (" + api::CharaName(s.oppChara) + ", " +
                                     player::RatingText(oldest.opp.score) + ")   " + std::to_string(s.wins) + " - " + std::to_string(s.losses) + "   " +
                                     change(s.hasChange, s.change) + "   " + api::MatchType(oldest.r.mode, oldest.r.floor);
            ImGui::PushStyleColor(ImGuiCol_Text, s.wins > s.losses ? ImVec4(0.55f, 0.9f, 0.55f, 1) : s.wins < s.losses ? ImVec4(0.95f, 0.55f, 0.55f, 1)
                                                                                                    : ImVec4(0.9f, 0.9f, 0.9f, 1));
            ImGui::PopStyleColor();
            if (ImGui::SmallButton("Play set")) QueueItems(items, false);
            ImGui::SameLine();
            if (ImGui::SmallButton("Record set")) QueueItems(items, true);
            ImGui::SameLine();
            if (ImGui::SmallButton("Add to list")) for (const Picked& p : items) SetInList(p, true);
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, s.wins > s.losses ? ImVec4(0.55f, 0.9f, 0.55f, 1) : s.wins < s.losses ? ImVec4(0.95f, 0.55f, 0.55f, 1)
                                                                                                    : ImVec4(0.9f, 0.9f, 0.9f, 1));
            const bool open = ImGui::TreeNodeEx("set", ImGuiTreeNodeFlags_SpanAvailWidth, "%s", head.c_str());
            ImGui::PopStyleColor();
            if (open) {
                if (ImGui::BeginTable("games", 9, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp)) {
                    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 28);
                    ImGui::TableSetupColumn("Date");
                    ImGui::TableSetupColumn("Rating");
                    ImGui::TableSetupColumn("Opponent rating");
                    ImGui::TableSetupColumn("Result");
                    ImGui::TableSetupColumn("Change");
                    ImGui::TableSetupColumn("Battle ver.");
                    ImGui::TableSetupColumn("");
                    ImGui::TableSetupColumn("Status");
                    ImGui::TableHeadersRow();
                    for (size_t gi : s.games) {
                        const player::Game& gm = g_pu.games[gi];
                        const Picked item = OnlineItem(gm.r);
                        ImGui::PushID(static_cast<int>(gi));
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        bool t = InList(item.key);
                        if (ImGui::Checkbox("##t", &t)) SetInList(item, t);
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(LocalDate(gm.r.date).c_str());
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(player::RatingText(gm.me.score).c_str());
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(player::RatingText(gm.opp.score).c_str());
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(gm.win ? "Win" : "Loss");
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(change(gm.hasChange, gm.change).c_str());
                        ImGui::TableNextColumn();
                        ImGui::Text("%d", gm.r.version);
                        ImGui::TableNextColumn();
                        if (ImGui::SmallButton("Play")) QueueItems({item}, false);
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Record")) QueueItems({item}, true);
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(StatusOf(item.key).c_str());
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
}

void DrawSearchTab()
{
    ImGui::PushItemWidth(220);
    ImGui::InputTextWithHint("Player name", "exact name (optional)", su.name, sizeof(su.name));
    ImGui::SameLine(0, 30);
    ImGui::PushItemWidth(160);
    static const char* const controls[] = {"Any controls", "Classic", "Nexus"};
    CharaCombo("Character 1", &su.chara1);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110);
    ImGui::Combo("##controls1", &su.control1, controls, 3);
    ImGui::SameLine(0, 20);
    ImGui::BeginDisabled(su.chara1 < 0);
    CharaCombo("Character 2", &su.chara2);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110);
    ImGui::Combo("##controls2", &su.control2, controls, 3);
    ImGui::EndDisabled();
    ImGui::PopItemWidth();
    const char* modes[] = {"All matches", "Duel Tower", "Ranked match"};
    ImGui::Combo("Filter", &su.mode, modes, 3);
    ImGui::SameLine(0, 30);
    ImGui::BeginDisabled(su.mode != 1);
    ImGui::PushItemWidth(120);
    FloorCombo("Floor (lower)", &su.floorLo);
    ImGui::SameLine();
    FloorCombo("Floor (upper)", &su.floorHi);
    ImGui::PopItemWidth();
    ImGui::EndDisabled();
    ImGui::SameLine(0, 30);
    ImGui::BeginDisabled(su.mode != 2);
    ImGui::PushItemWidth(200);
    RankCombo("Rank (lower)", &su.rankLo);
    ImGui::SameLine();
    RankCombo("Rank (upper)", &su.rankHi);
    ImGui::PopItemWidth();
    ImGui::EndDisabled();
    ImGui::PushItemWidth(90);
    bool pageChanged = false;
    ImGui::SetNextItemWidth(50);
    ImGui::InputInt("##page", &su.page, 0, 0);
    pageChanged = ImGui::IsItemDeactivatedAfterEdit();
    ImGui::SameLine(0, 4);
    if (ImGui::Button(" - ") && su.page > 1) { --su.page; pageChanged = true; }
    ImGui::SameLine(0, 4);
    if (ImGui::Button(" + ")) { ++su.page; pageChanged = true; }
    ImGui::SameLine(0, 6);
    ImGui::TextUnformatted("Page");
    if (su.page < 1) su.page = 1;
    ImGui::SameLine(0, 30);
    ImGui::SliderInt("Per page", &su.count, 5, 50);
    ImGui::PopItemWidth();
    ImGui::PopItemWidth();

    api::Session se;
    std::string msg;
    std::vector<api::Player> players;
    {
        std::lock_guard<std::mutex> lk(g.m);
        se = g.session;
        msg = g.searchMsg;
        players = g.players;
    }
    ImGui::BeginDisabled(g.searching || g.loggingIn);
    if (ImGui::Button("Search", ImVec2(140, 0)) || (pageChanged && !g.searching && !g.loggingIn)) StartSearch(BuildFilter(), su.name);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("%s", msg.c_str());
    if (!players.empty()) {
        ImGui::Separator();
        ImGui::TextUnformatted("Several players have this name. Pick one:");
        for (const api::Player& p : players) {
            ImGui::PushID(p.id.c_str());
            if (ImGui::Button("Show replays")) {
                api::Filter f = BuildFilter();
                f.userId = p.id;
                StartSearch(f, {});
            }
            ImGui::SameLine();
            if (ImGui::Button("Open player")) OpenPlayer(p.id, p.name);
            ImGui::SameLine();
            ImGui::Text("%s   (ID %s)", p.name.c_str(), p.id.c_str());
            ImGui::PopID();
        }
    }
    ImGui::Separator();

    std::vector<api::Replay> rows;
    {
        std::lock_guard<std::mutex> lk(g.m);
        rows = g.results;
    }
    const float tableH = ImGui::GetContentRegionAvail().y - 44;
    if (ImGui::BeginTable("results", 11, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable,
                          ImVec2(0, tableH))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 28);
        ImGui::TableSetupColumn("Date");
        ImGui::TableSetupColumn("Type");
        ImGui::TableSetupColumn("Battle ver.", ImGuiTableColumnFlags_WidthFixed, 70);
        ImGui::TableSetupColumn("Player 1");
        ImGui::TableSetupColumn("Character");
        ImGui::TableSetupColumn("Rank");
        ImGui::TableSetupColumn("Player 2");
        ImGui::TableSetupColumn("Character");
        ImGui::TableSetupColumn("Rank");
        ImGui::TableSetupColumn("Status");
        ImGui::TableHeadersRow();
        for (const api::Replay& r : rows) {
            ImGui::PushID(static_cast<int>(r.id ^ (r.id >> 32)));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const Picked item = OnlineItem(r);
            bool t = InList(item.key);
            if (ImGui::Checkbox("##t", &t)) SetInList(item, t);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.date.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(api::MatchType(r.mode, r.floor).c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%d", r.version);
            auto side = [&](const api::Side& s, bool won) {
                ImGui::TableNextColumn();
                if (won) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.85f, 0.3f, 1));
                const std::string label = s.name + (won ? " (win)" : "") + "##" + s.id;
                if (ImGui::Selectable(label.c_str(), false)) OpenPlayer(s.id, s.name);
                if (won) ImGui::PopStyleColor();
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Open player page");
                ImGui::TableNextColumn();
                if (s.control >= 0)
                    ImGui::Text("%s (%s)", api::CharaName(s.chara), api::ControlName(s.control));
                else
                    ImGui::TextUnformatted(api::CharaName(s.chara));
                ImGui::TableNextColumn();
                if (r.mode == 1)
                    ImGui::TextDisabled("-");
                else if (s.score == 0 && s.rank > 0)
                    ImGui::TextUnformatted(api::RankName(s.rank).c_str());
                else
                    ImGui::Text("%s, %s", api::RankName(s.rank).c_str(), api::ScoreText(s.score).c_str());
            };
            side(r.p1, r.result == 1);
            side(r.p2, r.result == 2);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(StatusOf("o" + std::to_string(r.id)).c_str());
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Add whole page to list")) for (const api::Replay& r : rows) SetInList(OnlineItem(r), true);
    ImGui::SameLine();
    if (ImGui::Button("Remove page from list")) for (const api::Replay& r : rows) SetInList(OnlineItem(r), false);
    ImGui::SameLine(0, 30);
    DrawListPanel();
}

struct LaunchSettings {
    bool enabled = false;
    int width = 1920, height = 1080, display = 0, preset = 3, scale = 100;
    int aa = 3, post = 3, textures = 3, shadows = 3, effects = 3;
    bool vsync = false, motionBlur = true, ambientOcclusion = true;
};

LaunchSettings g_ls;
bool g_lsLoaded = false;

fs::path LaunchSettingsFile() { return ExeDir() / L"launch_settings.ini"; }

void LoadLaunchSettings()
{
    g_lsLoaded = true;
    std::ifstream f(LaunchSettingsFile());
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const int v = std::atoi(line.c_str() + eq + 1);
        const std::string t = line.substr(eq + 1);
        if (k == "enabled") g_ls.enabled = v == 1;
        else if (k == "width") g_ls.width = v;
        else if (k == "height") g_ls.height = v;
        else if (k == "display") g_ls.display = t == "fullscreen" ? 2 : t == "borderless" ? 1 : 0;
        else if (k == "preset") g_ls.preset = v;
        else if (k == "scale") g_ls.scale = v;
        else if (k == "antialiasing") g_ls.aa = v;
        else if (k == "postprocess") g_ls.post = v;
        else if (k == "textures") g_ls.textures = v;
        else if (k == "shadows") g_ls.shadows = v;
        else if (k == "effects") g_ls.effects = v;
        else if (k == "vsync") g_ls.vsync = v == 1;
        else if (k == "motionblur") g_ls.motionBlur = v == 1;
        else if (k == "ambientocclusion") g_ls.ambientOcclusion = v == 1;
    }
}

void SaveLaunchSettings()
{
    std::ofstream f(LaunchSettingsFile(), std::ios::trunc);
    static const char* const modes[] = {"windowed", "borderless", "fullscreen"};
    f << "enabled=" << (g_ls.enabled ? 1 : 0) << "\nwidth=" << g_ls.width << "\nheight=" << g_ls.height << "\ndisplay=" << modes[g_ls.display]
      << "\npreset=" << g_ls.preset << "\nscale=" << g_ls.scale << "\nantialiasing=" << g_ls.aa << "\npostprocess=" << g_ls.post
      << "\ntextures=" << g_ls.textures << "\nshadows=" << g_ls.shadows << "\neffects=" << g_ls.effects << "\nvsync=" << (g_ls.vsync ? 1 : 0)
      << "\nmotionblur=" << (g_ls.motionBlur ? 1 : 0) << "\nambientocclusion=" << (g_ls.ambientOcclusion ? 1 : 0) << "\n";
}

void DrawLaunchTab()
{
    if (!g_lsLoaded) LoadLaunchSettings();
    bool changed = false;
    static const char* const levels = "Low\0Medium\0High\0Highest\0";
    static const int scales[] = {60, 75, 90, 100};
    changed |= ImGui::Checkbox("Apply these settings when the app starts the game", &g_ls.enabled);
    ImGui::TextDisabled("Applied inside the game for the games this app starts. Your in-game settings and save stay as they are.");
    ImGui::Separator();
    ImGui::BeginDisabled(!g_ls.enabled);
    ImGui::PushItemWidth(220);

    static const int resList[][2] = {{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
    int resIndex = 5;
    for (int i = 0; i < 5; ++i)
        if (g_ls.width == resList[i][0] && g_ls.height == resList[i][1]) resIndex = i;
    if (ImGui::Combo("Resolution", &resIndex, "1280 x 720\0" "1600 x 900\0" "1920 x 1080\0" "2560 x 1440\0" "3840 x 2160\0" "Custom\0")) {
        if (resIndex < 5) { g_ls.width = resList[resIndex][0]; g_ls.height = resList[resIndex][1]; }
        changed = true;
    }
    if (resIndex == 5) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        changed |= ImGui::InputInt("##w", &g_ls.width, 0, 0);
        ImGui::SameLine();
        ImGui::TextUnformatted("x");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        changed |= ImGui::InputInt("##h", &g_ls.height, 0, 0);
    }
    changed |= ImGui::Combo("Display mode", &g_ls.display, "Windowed\0Borderless\0Fullscreen\0");
    if (g_ls.display == 2) ImGui::TextColored(ImVec4(1, 0.75f, 0.3f, 1), "Fullscreen can't be moved off-screen: Headless and Minimized need Windowed or Borderless.");

    ImGui::Spacing();
    if (ImGui::Combo("All settings", &g_ls.preset, "Low\0Medium\0High\0Highest\0Custom\0")) {
        if (g_ls.preset < 4) {
            g_ls.aa = g_ls.post = g_ls.textures = g_ls.shadows = g_ls.effects = g_ls.preset;
            g_ls.scale = scales[g_ls.preset];
        }
        changed = true;
    }
    int scaleIndex = 3;
    for (int i = 0; i < 4; ++i)
        if (g_ls.scale == scales[i]) scaleIndex = i;
    bool custom = false;
    if (ImGui::Combo("Resolution scale", &scaleIndex, "60%\0" "75%\0" "90%\0" "100%\0")) { g_ls.scale = scales[scaleIndex]; custom = true; }
    custom |= ImGui::Combo("Anti-aliasing", &g_ls.aa, levels);
    custom |= ImGui::Combo("Post-process", &g_ls.post, levels);
    custom |= ImGui::Combo("Textures", &g_ls.textures, levels);
    custom |= ImGui::Combo("Shadows", &g_ls.shadows, levels);
    custom |= ImGui::Combo("Effects", &g_ls.effects, levels);
    if (custom) { g_ls.preset = 4; changed = true; }
    ImGui::Spacing();
    changed |= ImGui::Checkbox("VSync", &g_ls.vsync);
    changed |= ImGui::Checkbox("Motion blur", &g_ls.motionBlur);
    changed |= ImGui::Checkbox("Ambient occlusion", &g_ls.ambientOcclusion);
    ImGui::PopItemWidth();
    ImGui::EndDisabled();
    if (g_ls.width < 640) g_ls.width = 640;
    if (g_ls.height < 360) g_ls.height = 360;
    if (changed) SaveLaunchSettings();
    ImGui::Spacing();
    ImGui::TextDisabled("Takes effect at the next replay the app starts.");
}

void DrawLocalTab()
{
    std::vector<save::LocalReplay> list;
    {
        std::lock_guard<std::mutex> lk(g.m);
        list = g.local;
    }
    if (ImGui::Button("Reload")) std::thread(ReloadLocal).detach();
    ImGui::SameLine();
    ImGui::TextDisabled("%d saved replays", static_cast<int>(list.size()));
    const float tableH = ImGui::GetContentRegionAvail().y - 44;
    if (ImGui::BeginTable("local", 7, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable,
                          ImVec2(0, tableH))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 28);
        ImGui::TableSetupColumn("Slot", ImGuiTableColumnFlags_WidthFixed, 60);
        ImGui::TableSetupColumn("Date");
        ImGui::TableSetupColumn("Player 1");
        ImGui::TableSetupColumn("Player 2");
        ImGui::TableSetupColumn("Characters");
        ImGui::TableSetupColumn("Status");
        ImGui::TableHeadersRow();
        for (const save::LocalReplay& r : list) {
            ImGui::PushID(r.slot);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const Picked item = LocalItem(r);
            bool t = InList(item.key);
            if (ImGui::Checkbox("##t", &t)) SetInList(item, t);
            ImGui::TableNextColumn();
            ImGui::Text("REP%03d", r.slot);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.date.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(Utf8(r.p1).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(Utf8(r.p2).c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%s vs %s", api::CharaName(r.chara1), api::CharaName(r.chara2));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(StatusOf("l" + std::to_string(r.slot)).c_str());
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    DrawListPanel();
}

void DrawStatusBar()
{
    std::string current, lastVideo;
    api::Session se;
    std::vector<std::string> log;
    size_t queued = 0;
    {
        std::lock_guard<std::mutex> lk(g.m);
        current = g.current;
        lastVideo = g.lastVideo;
        se = g.session;
        queued = g.queue.size();
        const size_t from = g.log.size() > 200 ? g.log.size() - 200 : 0;
        log.assign(g.log.begin() + from, g.log.end());
    }
    ImGui::Separator();
    if (se.ok) ImGui::TextColored(ImVec4(0.5f, 0.9f, 0.5f, 1), "Online session: saved");
    else ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "Online session: none yet");
    ImGui::SameLine();
    ImGui::BeginDisabled(g.working);
    if (ImGui::Button(se.ok ? "Refresh session" : "Log in")) StartLogin();
    ImGui::EndDisabled();
    ImGui::SameLine(0, 30);
    const bool gameRunning = GameRunning();
    static int lastGameRunning = -1;
    if (lastGameRunning != static_cast<int>(gameRunning)) {
        api::Session cur;
        {
            std::lock_guard<std::mutex> lk(g.m);
            cur = g.session;
        }
        if (lastGameRunning >= 0) LogSession(cur, gameRunning ? "game started" : "game closed", "seen by app");
        lastGameRunning = gameRunning;
    }
    ImGui::Text("Game: %s", gameRunning ? "running" : "not running");
    ImGui::SameLine();
    if (ImGui::SmallButton("Close game")) CloseGame();
    ImGui::Text("Now: %s%s", current.empty() ? "idle" : current.c_str(), queued ? (" (+" + std::to_string(queued) + " queued)").c_str() : "");
    ImGui::SameLine();
    ImGui::BeginDisabled(!g.working);
    if (ImGui::SmallButton("Stop after this one")) g.stopQueue = true;
    ImGui::EndDisabled();
    if (!lastVideo.empty()) {
        ImGui::Text("Last video: %s", lastVideo.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Open folder")) {
            const std::wstring w = fs::path(Wide(lastVideo)).make_preferred().wstring();
            std::error_code ec;
            const bool localDrive = w.size() > 3 && iswalpha(w[0]) && w[1] == L':' && w[2] == L'\\';
            const bool clean = std::none_of(w.begin(), w.end(), [](wchar_t c) { return c < 0x20 || c == L'"'; });
            if (localDrive && clean && fs::is_regular_file(w, ec)) {
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                if (PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(w.c_str())) {
                    SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
                    ILFree(pidl);
                }
            }
        }
    }
    if (ImGui::BeginChild("log", ImVec2(0, 150), ImGuiChildFlags_Borders)) {
        for (const std::string& l : log) ImGui::TextUnformatted(l.c_str());
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 20) ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
}

}

int RunGui()
{
    ImGui_ImplWin32_EnableDpiAwareness();
    const HICON appIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    WNDCLASSEXW wc{sizeof(wc), CS_CLASSDC, WndProc, 0, 0, GetModuleHandleW(nullptr), appIcon, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, L"GGSTheater", appIcon};
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"GGSTheater", WS_OVERLAPPEDWINDOW, 100, 80, 1360, 900, nullptr, nullptr, wc.hInstance, nullptr);
    if (!CreateDevice(hwnd)) {
        CleanupDevice();
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }
    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    Style();
    LoadFonts();
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);

    ReloadSession();
    std::thread(ReloadLocal).detach();
    std::thread([]() {
        api::Session se;
        {
            std::lock_guard<std::mutex> lk(g.m);
            se = g.session;
        }
        api::Filter f;
        f.count = 1;
        std::vector<api::Replay> rows;
        std::string err;
        const bool accepted = se.ok && api::ListReplays(se, f, rows, err);
        if (se.ok) LogSession(se, accepted ? "accepted" : "REFUSED", "app start");
        if (accepted) g_lastAccepted = static_cast<long long>(time(nullptr));
        if (!accepted) {
            {
                std::lock_guard<std::mutex> lk(g.m);
                g.searchMsg = "No live online session. Logging in through Steam...";
            }
            StartLogin();
        } else {
            std::lock_guard<std::mutex> lk(g.m);
            g.searchMsg = "Online session OK. Ready to search.";
        }
    }).detach();

    bool done = false;
    while (!done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;
        if (g_resizeW) {
            CleanupRenderTarget();
            g_swap->ResizeBuffers(0, g_resizeW, g_resizeH, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeW = g_resizeH = 0;
            CreateRenderTarget();
        }
        if (g.sessionReload.exchange(false)) ReloadSession();
        bool runPending = g.pendingSearch && !g.loggingIn && !g.searching;
        if (runPending && g_waitForGameLogin) {
            if (SessionFileStamp() != g_waitSessionStamp) {
                g_waitForGameLogin = false;
            } else if (!GameRunning()) {
                g_waitForGameLogin = false;
                g_waitSessionStamp = SessionFileStamp();
                StartLogin();
                runPending = false;
            } else {
                runPending = false;
            }
        }
        if (runPending) {
            api::Filter f;
            std::string name;
            {
                std::lock_guard<std::mutex> lk(g.m);
                f = g.pendingFilter;
                name = g.pendingName;
            }
            g.pendingSearch = false;
            StartSearch(f, name, true);
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        const float statusH = 260;
        if (ImGui::BeginChild("top", ImVec2(0, ImGui::GetContentRegionAvail().y - statusH))) {
            if (ImGui::BeginTabBar("tabs")) {
                if (ImGui::BeginTabItem("Online search")) { DrawSearchTab(); ImGui::EndTabItem(); }
                if (ImGui::BeginTabItem("Local replays")) { DrawLocalTab(); ImGui::EndTabItem(); }
                bool selectPlayer = false;
                {
                    std::lock_guard<std::mutex> lk(g.m);
                    selectPlayer = g_pv.selectTab;
                    g_pv.selectTab = false;
                }
                if (ImGui::BeginTabItem("Player", nullptr, selectPlayer ? ImGuiTabItemFlags_SetSelected : 0)) { DrawPlayerTab(); ImGui::EndTabItem(); }
                if (ImGui::BeginTabItem("Launch settings")) { DrawLaunchTab(); ImGui::EndTabItem(); }
                ImGui::EndTabBar();
            }
        }
        ImGui::EndChild();
        DrawStatusBar();
        ImGui::End();
        ImGui::Render();
        const float clear[4] = {0.05f, 0.05f, 0.06f, 1};
        g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
        g_context->ClearRenderTargetView(g_rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swap->Present(1, 0);
    }
    if (GameHidden()) CloseGame();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDevice();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}
