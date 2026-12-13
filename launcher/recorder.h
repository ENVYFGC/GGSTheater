#pragma once
#include <windows.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <fstream>
#include <filesystem>
#include <memory>
#include <functional>
#include <random>
#include "obs_client.h"

namespace rec {

namespace fs = std::filesystem;

const char kProfile[] = "GGST Replays";
const char kCollection[] = "GGST Replays";
const char kCapture[] = "Replay Game Capture";

inline std::string Narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

inline bool ProcessRunning(const wchar_t* exeName)
{
    bool found = false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (_wcsicmp(pe.szExeFile, exeName) == 0) { found = true; break; }
    CloseHandle(snap);
    return found;
}

inline std::string ReadText(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

struct Recorder {
    std::unique_ptr<ObsClient> obs;
    std::string oldProfile, oldCollection;
    bool ready = false;

    bool Req(const std::string& type, const std::string& data, std::string& resp) { return obs && obs->Request(type, data, resp); }
};

inline std::wstring Widen(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

inline fs::path KnownFolder(REFKNOWNFOLDERID id)
{
    wchar_t* p = nullptr;
    fs::path out;
    if (SHGetKnownFolderPath(id, 0, nullptr, &p) == S_OK) out = p;
    CoTaskMemFree(p);
    return out;
}

inline fs::path ObsInstallDir()
{
    wchar_t buf[MAX_PATH]{};
    DWORD n = sizeof(buf);
    std::wstring dir = L"C:\\Program Files\\obs-studio";
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\OBS Studio", nullptr, RRF_RT_REG_SZ, nullptr, buf, &n) == ERROR_SUCCESS && buf[0])
        dir = buf;
    return fs::path(dir) / L"bin" / L"64bit";
}

inline fs::path ObsConfigDir()
{
    const fs::path def = KnownFolder(FOLDERID_RoamingAppData) / L"obs-studio";
    const std::string ini = ReadText(def / L"global.ini");
    const size_t sec = ini.find("[Locations]");
    if (sec == std::string::npos) return def;
    const size_t k = ini.find("\nConfiguration=", sec);
    if (k == std::string::npos) return def;
    const size_t v = k + 15;
    std::string val = ini.substr(v, ini.find_first_of("\r\n", v) - v);
    for (size_t i; (i = val.find("\\\\")) != std::string::npos;) val.replace(i, 2, "\\");
    if (val.empty()) return def;
    return fs::path(Widen(val)) / L"obs-studio";
}

inline bool EnableWebSocket(const fs::path& cfgPath)
{
    const std::string cfg = ReadText(cfgPath);
    std::string pw = ObsClient::Field(cfg, "\"server_password\"");
    std::string port = ObsClient::Field(cfg, "\"server_port\"");
    if (port.empty()) port = "4455";
    if (pw.empty()) {
        static const char chars[] = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnpqrstuvwxyz23456789";
        std::random_device rd;
        for (int i = 0; i < 16; ++i) pw += chars[rd() % (sizeof(chars) - 1)];
    }
    const std::string out = "{\n  \"alerts_enabled\": false,\n  \"auth_required\": true,\n  \"first_load\": false,\n  \"server_enabled\": true,\n"
                            "  \"server_password\": \"" + ObsClient::Escape(pw) + "\",\n  \"server_port\": " + port + "\n}";
    std::error_code ec;
    fs::create_directories(cfgPath.parent_path(), ec);
    std::ofstream f(cfgPath, std::ios::binary | std::ios::trunc);
    f << out;
    return static_cast<bool>(f);
}

inline bool ListHas(const std::string& resp, const char* listKey, const std::string& name)
{
    const size_t p = resp.find(listKey);
    return p != std::string::npos && resp.find("\"" + ObsClient::Escape(name) + "\"", p) != std::string::npos;
}

inline void SetupNewProfile(Recorder& r)
{
    std::string resp;
    fs::path folder = KnownFolder(FOLDERID_Videos);
    if (folder.empty()) folder = KnownFolder(FOLDERID_Profile) / L"Videos";
    folder /= L"GGST Replays";
    std::error_code ec;
    fs::create_directories(folder, ec);
    std::string format = "mp4";
    if (r.Req("GetVersion", "", resp)) {
        const std::string v = ObsClient::Field(resp, "\"obsVersion\"");
        const int major = std::atoi(v.c_str());
        const size_t dot = v.find('.');
        const int minor = dot == std::string::npos ? 0 : std::atoi(v.c_str() + dot + 1);
        if (major > 30 || (major == 30 && minor >= 2)) format = "hybrid_mp4";
    }
    auto param = [&](const char* cat, const char* name, const std::string& value) {
        r.Req("SetProfileParameter", std::string("{\"parameterCategory\":\"") + cat + "\",\"parameterName\":\"" + name +
                                         "\",\"parameterValue\":\"" + ObsClient::Escape(value) + "\"}", resp);
    };
    param("Output", "Mode", "Simple");
    param("SimpleOutput", "FilePath", Narrow(folder.wstring()));
    param("SimpleOutput", "RecFormat2", format);
    param("SimpleOutput", "RecQuality", "HQ");
    r.Req("SetVideoSettings", "{\"baseWidth\":1920,\"baseHeight\":1080,\"outputWidth\":1920,\"outputHeight\":1080,\"fpsNumerator\":60,\"fpsDenominator\":1}", resp);
    if (!r.oldProfile.empty() && r.oldProfile != kProfile) {
        r.Req("SetCurrentProfile", "{\"profileName\":\"" + ObsClient::Escape(r.oldProfile) + "\"}", resp);
        Sleep(1000);
        r.Req("SetCurrentProfile", std::string("{\"profileName\":\"") + kProfile + "\"}", resp);
        Sleep(1000);
    }
    printf("OBS: made profile \"%s\", videos go to %s.\n", kProfile, Narrow(folder.wstring()).c_str());
}

inline void MuteOtherAudio(Recorder& r)
{
    std::string resp;
    if (!r.Req("GetSpecialInputs", "", resp)) return;
    for (const char* key : {"\"desktop1\"", "\"desktop2\"", "\"mic1\"", "\"mic2\"", "\"mic3\"", "\"mic4\""}) {
        const std::string name = ObsClient::Field(resp, key);
        if (name.empty() || name == "null") continue;
        std::string r2;
        r.Req("SetInputMute", "{\"inputName\":\"" + ObsClient::Escape(name) + "\",\"inputMuted\":true}", r2);
    }
}

inline bool AddCapture(Recorder& r)
{
    std::string resp;
    if (!r.Req("GetCurrentProgramScene", "", resp)) return false;
    const std::string scene = ObsClient::Field(resp, "\"currentProgramSceneName\"");
    if (!r.Req("CreateInput", "{\"sceneName\":\"" + ObsClient::Escape(scene) + "\",\"inputName\":\"" + kCapture +
                                  "\",\"inputKind\":\"game_capture\",\"inputSettings\":{\"capture_mode\":\"window\",\"capture_audio\":true,\"capture_cursor\":false}}",
               resp))
        return false;
    printf("OBS: added source \"%s\" to scene \"%s\".\n", kCapture, scene.c_str());
    return true;
}

inline void FitCaptureToCanvas(Recorder& r)
{
    std::string resp;
    if (!r.Req("GetCurrentProgramScene", "", resp)) return;
    const std::string scene = ObsClient::Field(resp, "\"currentProgramSceneName\"");
    if (!r.Req("GetSceneItemId", "{\"sceneName\":\"" + ObsClient::Escape(scene) + "\",\"sourceName\":\"" + kCapture + "\"}", resp)) return;
    const std::string item = ObsClient::Field(resp, "\"sceneItemId\"");
    std::string w = "1920", h = "1080";
    if (r.Req("GetVideoSettings", "", resp)) {
        w = ObsClient::Field(resp, "\"baseWidth\"");
        h = ObsClient::Field(resp, "\"baseHeight\"");
    }
    r.Req("SetSceneItemTransform", "{\"sceneName\":\"" + ObsClient::Escape(scene) + "\",\"sceneItemId\":" + item +
                                       ",\"sceneItemTransform\":{\"positionX\":0,\"positionY\":0,\"alignment\":5,\"rotation\":0,"
                                       "\"cropLeft\":0,\"cropRight\":0,\"cropTop\":0,\"cropBottom\":0,\"boundsType\":\"OBS_BOUNDS_SCALE_INNER\","
                                       "\"boundsAlignment\":0,\"boundsWidth\":" + w + ",\"boundsHeight\":" + h + "}}",
          resp);
}

inline void Restore(Recorder& r);

inline bool Prepare(Recorder& r)
{
    const fs::path cfgPath = ObsConfigDir() / L"plugin_config" / L"obs-websocket" / L"config.json";
    const bool running = ProcessRunning(L"obs64.exe");
    std::string cfg = ReadText(cfgPath);
    if (ObsClient::Field(cfg, "\"server_enabled\"") != "true") {
        if (running) {
            printf("Recording off: in OBS turn on Tools > WebSocket Server Settings > Enable WebSocket server, or close OBS and the player turns it on.\n");
            return false;
        }
        if (!EnableWebSocket(cfgPath)) { printf("Recording off: cannot write the OBS WebSocket settings.\n"); return false; }
        printf("OBS: turned on the WebSocket server.\n");
        cfg = ReadText(cfgPath);
    }
    const int port = std::atoi(ObsClient::Field(cfg, "\"server_port\"").c_str());
    const std::string password = ObsClient::Field(cfg, "\"server_password\"");
    if (!running) {
        const fs::path obsDir = ObsInstallDir();
        if (!fs::exists(obsDir / L"obs64.exe")) { printf("Recording off: OBS Studio is not installed.\n"); return false; }
        std::wstring cmd = L"\"" + (obsDir / L"obs64.exe").wstring() + L"\" --minimize-to-tray --disable-shutdown-check --disable-updater";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, obsDir.c_str(), &si, &pi)) {
            printf("Recording off: cannot start OBS.\n");
            return false;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        printf("Started OBS.\n");
    }
    std::string err;
    for (int i = 0; i < 60; ++i) {
        r.obs = std::make_unique<ObsClient>();
        if (r.obs->Connect(port, password, err)) break;
        r.obs.reset();
        Sleep(500);
    }
    if (!r.obs) { printf("Recording off: %s.\n", err.c_str()); return false; }
    std::string resp;
    for (const char* status : {"GetStreamStatus", "GetRecordStatus", "GetVirtualCamStatus", "GetReplayBufferStatus"}) {
        if (r.Req(status, "", resp) && ObsClient::Field(resp, "\"outputActive\"") == "true") {
            printf("Recording off: OBS is busy (streaming, recording, virtual camera or replay buffer); the player leaves it alone.\n");
            r.obs.reset();
            return false;
        }
    }
    bool listed = false;
    for (int i = 0; i < 60 && !(listed = r.Req("GetProfileList", "", resp)); ++i) Sleep(500);
    if (!listed) { printf("Recording off: OBS did not answer for 30 s after starting.\n"); return false; }
    r.oldProfile = ObsClient::Field(resp, "\"currentProfileName\"");
    if (!ListHas(resp, "\"profiles\"", kProfile)) {
        if (!r.Req("CreateProfile", std::string("{\"profileName\":\"") + kProfile + "\"}", resp)) {
            printf("Recording off: OBS could not make profile \"%s\".\n", kProfile);
            return false;
        }
        Sleep(1000);
        SetupNewProfile(r);
    } else if (r.oldProfile != kProfile && !r.Req("SetCurrentProfile", std::string("{\"profileName\":\"") + kProfile + "\"}", resp)) {
        printf("Recording off: OBS did not switch to profile \"%s\".\n", kProfile);
        return false;
    }
    if (!r.Req("GetSceneCollectionList", "", resp)) { printf("Recording off: OBS did not list its scene collections.\n"); Restore(r); return false; }
    r.oldCollection = ObsClient::Field(resp, "\"currentSceneCollectionName\"");
    if (!ListHas(resp, "\"sceneCollections\"", kCollection)) {
        if (!r.Req("CreateSceneCollection", std::string("{\"sceneCollectionName\":\"") + kCollection + "\"}", resp)) {
            printf("Recording off: OBS could not make scene collection \"%s\".\n", kCollection);
            Restore(r);
            return false;
        }
        Sleep(2000);
        MuteOtherAudio(r);
        printf("OBS: made scene collection \"%s\".\n", kCollection);
    } else if (r.oldCollection != kCollection) {
        if (!r.Req("SetCurrentSceneCollection", std::string("{\"sceneCollectionName\":\"") + kCollection + "\"}", resp)) {
            printf("Recording off: OBS did not switch to scene collection \"%s\".\n", kCollection);
            Restore(r);
            return false;
        }
        Sleep(2000);
    }
    if (!r.Req("GetInputSettings", std::string("{\"inputName\":\"") + kCapture + "\"}", resp) && !AddCapture(r)) {
        printf("Recording off: OBS could not add source \"%s\".\n", kCapture);
        Restore(r);
        return false;
    }
    FitCaptureToCanvas(r);
    r.ready = true;
    printf("OBS ready (profile \"%s\").\n", kProfile);
    return true;
}

inline void Restore(Recorder& r)
{
    std::string resp;
    if (!r.oldCollection.empty() && r.oldCollection != kCollection)
        r.Req("SetCurrentSceneCollection", "{\"sceneCollectionName\":\"" + ObsClient::Escape(r.oldCollection) + "\"}", resp);
    if (!r.oldProfile.empty() && r.oldProfile != kProfile)
        r.Req("SetCurrentProfile", "{\"profileName\":\"" + ObsClient::Escape(r.oldProfile) + "\"}", resp);
}

inline HWND FindGameWindow()
{
    struct Ctx { HWND found; } ctx{nullptr};
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        wchar_t cls[64]{};
        GetClassNameW(h, cls, 64);
        if (wcscmp(cls, L"UnrealWindow") != 0 || !IsWindowVisible(h)) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!p) return TRUE;
        wchar_t path[MAX_PATH];
        DWORD n = MAX_PATH;
        const bool ok = QueryFullProcessImageNameW(p, 0, path, &n) && wcsstr(path, L"GGST-Win64-Shipping.exe");
        CloseHandle(p);
        if (ok) { reinterpret_cast<Ctx*>(l)->found = h; return FALSE; }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

inline bool PointCaptureAtGame(Recorder& r)
{
    const HWND h = FindGameWindow();
    if (!h) return false;
    wchar_t title[256]{};
    GetWindowTextW(h, title, 256);
    const std::string target = Narrow(title) + ":UnrealWindow:GGST-Win64-Shipping.exe";
    std::string resp;
    const bool ok = r.Req("SetInputSettings", std::string("{\"inputName\":\"") + kCapture +
                                                  "\",\"inputSettings\":{\"capture_mode\":\"window\",\"capture_audio\":true,\"window\":\"" + ObsClient::Escape(target) +
                                                  "\"},\"overlay\":true}", resp);
    if (!ok) printf("OBS: could not point \"%s\" at the game window.\n", kCapture);
    return ok;
}

inline std::string ReadStatus(const fs::path& statusPath)
{
    std::string all;
    HANDLE h = CreateFileW(statusPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        char buf[65536];
        DWORD got = 0;
        while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got) all.append(buf, got);
        CloseHandle(h);
    }
    return all;
}

inline bool HasStatusEvent(const std::string& all, const char* event, const char* detailPrefix = "")
{
    const size_t el = strlen(event), dl = strlen(detailPrefix);
    size_t pos = 0;
    while (pos < all.size()) {
        size_t end = all.find('\n', pos);
        if (end == std::string::npos) end = all.size();
        const size_t sp = all.find(' ', pos);
        if (sp != std::string::npos && sp < end && sp > pos && all.find_first_not_of("0123456789", pos) == sp) {
            const size_t ev = sp + 1;
            if (ev + el <= end && all.compare(ev, el, event) == 0 && (ev + el == end || all[ev + el] == ' ' || all[ev + el] == '\r')) {
                const size_t d = ev + el + 1;
                if (!dl || (d + dl <= end && all.compare(d, dl, detailPrefix) == 0)) return true;
            }
        }
        pos = end + 1;
    }
    return false;
}

inline std::wstring SafeFileName(std::wstring s)
{
    for (wchar_t& c : s)
        if (c < 32 || wcschr(L"<>:\"/\\|?*", c)) c = L'_';
    while (!s.empty() && (s.back() == L' ' || s.back() == L'.')) s.pop_back();
    return s;
}

inline std::string RenameRecording(const std::string& obsPath, const std::wstring& wanted)
{
    if (obsPath.empty() || wanted.empty()) return obsPath;
    const int n = MultiByteToWideChar(CP_UTF8, 0, obsPath.data(), static_cast<int>(obsPath.size()), nullptr, 0);
    std::wstring src(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, obsPath.data(), static_cast<int>(obsPath.size()), src.data(), n);
    const fs::path from(src);
    fs::path to = from.parent_path() / (SafeFileName(wanted) + from.extension().wstring());
    std::error_code ec;
    for (int k = 2; fs::exists(to, ec) && k < 100; ++k)
        to = from.parent_path() / (SafeFileName(wanted) + L" (" + std::to_wstring(k) + L")" + from.extension().wstring());
    for (int i = 0; i < 100; ++i) {
        if (MoveFileExW(from.c_str(), to.c_str(), 0)) return Narrow(to.wstring());
        Sleep(100);
    }
    return obsPath;
}

inline int RecordReplay(Recorder& r, const fs::path& statusPath, HANDLE game, HANDLE resumeEvent, const std::function<std::wstring()>& wantedName)
{
    size_t shown = 0;
    bool captureSet = false, recording = false;
    const ULONGLONG deadline = GetTickCount64() + 1800000;
    std::string resp;
    for (;;) {
        const std::string all = ReadStatus(statusPath);
        if (all.size() > shown) {
            fwrite(all.data() + shown, 1, all.size() - shown, stdout);
            fflush(stdout);
            shown = all.size();
        }
        if (!captureSet) captureSet = PointCaptureAtGame(r);
        if (HasStatusEvent(all, "error")) { Restore(r); return 7; }
        if (!recording && HasStatusEvent(all, "duel1")) {
            recording = true;
            if (!captureSet) captureSet = PointCaptureAtGame(r);
            bool started = false;
            if (r.Req("StartRecord", "", resp)) {
                for (int i = 0; i < 400 && !started; ++i) {
                    started = r.Req("GetRecordStatus", "", resp) && ObsClient::Field(resp, "\"outputActive\"") == "true" &&
                              std::atoll(ObsClient::Field(resp, "\"outputBytes\"").c_str()) > 0;
                    if (!started) Sleep(10);
                }
            }
            SetEvent(resumeEvent);
            if (!started) {
                printf("OBS did not start recording (OBS shows the reason in its own window).\n");
                Restore(r);
                return 10;
            }
            printf("Recording.\n");
        }
        if (!recording && HasStatusEvent(all, "left")) { Restore(r); return 7; }
        if (recording && (HasStatusEvent(all, "end") || HasStatusEvent(all, "left"))) {
            std::string path;
            if (r.Req("StopRecord", "", resp)) path = ObsClient::Field(resp, "\"outputPath\"");
            for (int i = 0; i < 300; ++i) {
                if (r.Req("GetRecordStatus", "", resp) && ObsClient::Field(resp, "\"outputActive\"") == "false") break;
                Sleep(100);
            }
            path = RenameRecording(path, wantedName());
            printf("Saved: %s\n", path.empty() ? "(OBS did not report a file)" : path.c_str());
            Restore(r);
            return 0;
        }
        if (game && WaitForSingleObject(game, 0) == WAIT_OBJECT_0) {
            if (recording) r.Req("StopRecord", "", resp);
            Restore(r);
            printf("GGST closed.\n");
            return 8;
        }
        if (GetTickCount64() > deadline) {
            Restore(r);
            printf("Gave up after 30 minutes.\n");
            return 9;
        }
        Sleep(recording ? 50 : 3);
    }
}

}
