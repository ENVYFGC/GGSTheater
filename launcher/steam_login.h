#pragma once
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include <filesystem>
#include <fstream>
#include "ggst_api.h"

namespace steamlogin {

namespace fs = std::filesystem;

struct CallbackMsg {
    int32_t user;
    int32_t id;
    uint8_t* param;
    int32_t size;
};

struct WebApiTicket {
    uint32_t handle;
    int32_t result;
    int32_t size;
    uint8_t data[2560];
};

using InitFn = bool (*)();
using VoidFn = void (*)();
using PipeFn = int32_t (*)();
using UserFn = void* (*)();
using SteamIdFn = uint64_t (*)(void*);
using TicketFn = uint32_t (*)(void*, const char*);
using RunFrameFn = void (*)(int32_t);
using NextFn = bool (*)(int32_t, CallbackMsg*);
using FreeFn = void (*)(int32_t);

inline bool WebApiTicketHex(const fs::path& steamDll, uint64_t& steamId, std::string& ticketHex, std::string& err)
{
    SetEnvironmentVariableW(L"SteamAppId", L"1384160");
    SetEnvironmentVariableW(L"SteamGameId", L"1384160");
    HMODULE m = LoadLibraryExW(steamDll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) { err = "cannot load the game's steam_api64.dll"; return false; }
    auto dispatchInit = reinterpret_cast<VoidFn>(GetProcAddress(m, "SteamAPI_ManualDispatch_Init"));
    auto init = reinterpret_cast<InitFn>(GetProcAddress(m, "SteamAPI_Init"));
    auto shutdown = reinterpret_cast<VoidFn>(GetProcAddress(m, "SteamAPI_Shutdown"));
    auto pipe = reinterpret_cast<PipeFn>(GetProcAddress(m, "SteamAPI_GetHSteamPipe"));
    auto user = reinterpret_cast<UserFn>(GetProcAddress(m, "SteamAPI_SteamUser_v023"));
    auto getId = reinterpret_cast<SteamIdFn>(GetProcAddress(m, "SteamAPI_ISteamUser_GetSteamID"));
    auto ticket = reinterpret_cast<TicketFn>(GetProcAddress(m, "SteamAPI_ISteamUser_GetAuthTicketForWebApi"));
    auto runFrame = reinterpret_cast<RunFrameFn>(GetProcAddress(m, "SteamAPI_ManualDispatch_RunFrame"));
    auto next = reinterpret_cast<NextFn>(GetProcAddress(m, "SteamAPI_ManualDispatch_GetNextCallback"));
    auto freeLast = reinterpret_cast<FreeFn>(GetProcAddress(m, "SteamAPI_ManualDispatch_FreeLastCallback"));
    if (!dispatchInit || !init || !shutdown || !pipe || !user || !getId || !ticket || !runFrame || !next || !freeLast) {
        err = "the game's steam_api64.dll lacks a needed function";
        return false;
    }
    if (!init()) { err = "Steam is not running or not logged in"; return false; }
    dispatchInit();
    void* u = user();
    steamId = getId(u);
    const uint32_t h = ticket(u, "ggst-game.guiltygear.com");
    const int32_t p = pipe();
    bool done = false;
    for (int i = 0; i < 100 && !done; ++i) {
        runFrame(p);
        CallbackMsg msg{};
        while (next(p, &msg)) {
            if (msg.id == 168 && msg.param && static_cast<size_t>(msg.size) >= offsetof(WebApiTicket, data)) {
                const auto* t = reinterpret_cast<const WebApiTicket*>(msg.param);
                if (t->handle == h) {
                    if (t->result != 1 || t->size <= 0) {
                        err = "Steam refused the ticket (result " + std::to_string(t->result) + ")";
                    } else {
                        static const char* hx = "0123456789ABCDEF";
                        ticketHex.clear();
                        for (int k = 0; k < t->size; ++k) {
                            ticketHex += hx[t->data[k] >> 4];
                            ticketHex += hx[t->data[k] & 15];
                        }
                    }
                    done = true;
                }
            }
            freeLast(p);
        }
        if (!done) Sleep(100);
    }
    if (!done && err.empty()) err = "Steam did not answer the ticket request";
    return !ticketHex.empty();
}

inline bool Login(const fs::path& steamDll, const std::string& version, api::Session& out, std::string& err)
{
    uint64_t sid = 0;
    std::string ticket;
    if (!WebApiTicketHex(steamDll, sid, ticket, err)) return false;
    char lower[32], upper[32];
    sprintf_s(lower, "%llx", static_cast<unsigned long long>(sid));
    sprintf_s(upper, "%llX", static_cast<unsigned long long>(sid));
    api::Session blank;
    blank.version = version;
    blank.userId = "";
    blank.token = "";
    blank.ok = true;
    for (const char* hex : {lower, upper}) {
        const mp::Value body = mp::Value::Arr({mp::Value::Int(1), mp::Value::Str(std::to_string(sid)), mp::Value::Str(hex), mp::Value::Int(256),
                                               mp::Value::Str(ticket)});
        mp::Value reply;
        std::string e;
        if (api::Call(blank, "user/login", body, reply, e)) {
            out.token = reply[0][0].AsStr();
            out.userId = reply[1][1][0].AsStr();
            out.version = version;
            out.platform = 3;
            out.language = 2;
            out.ok = !out.token.empty() && !out.userId.empty();
            if (!out.ok) err = "login reply had no session";
            return out.ok;
        }
        err = e;
    }
    return false;
}

inline bool SaveSession(const fs::path& path, const api::Session& s)
{
    const fs::path tmp = path.wstring() + L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << "{\"user_id\":\"" << s.userId << "\",\"token\":\"" << s.token << "\",\"version\":\"" << s.version << "\",\"platform\":" << s.platform
          << ",\"language\":" << s.language << "}";
        if (!f) return false;
    }
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

}
