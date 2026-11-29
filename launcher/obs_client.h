#pragma once
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>

class ObsClient {
public:
    ~ObsClient() { Close(); }

    bool Connect(int port, const std::string& password, std::string& err)
    {
        session_ = WinHttpOpen(L"GGSTheater", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
        if (!session_) { err = "WinHttpOpen failed"; return false; }
        connect_ = WinHttpConnect(session_, L"127.0.0.1", static_cast<INTERNET_PORT>(port), 0);
        if (!connect_) { err = "cannot reach OBS"; return false; }
        HINTERNET req = WinHttpOpenRequest(connect_, L"GET", L"/", nullptr, nullptr, nullptr, 0);
        if (!req) { err = "request failed"; return false; }
        WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0);
        const wchar_t* proto = L"Sec-WebSocket-Protocol: obswebsocket.json\r\n";
        if (!WinHttpSendRequest(req, proto, static_cast<DWORD>(-1L), nullptr, 0, 0, 0) || !WinHttpReceiveResponse(req, nullptr)) {
            WinHttpCloseHandle(req);
            err = "OBS WebSocket is not answering";
            return false;
        }
        ws_ = WinHttpWebSocketCompleteUpgrade(req, 0);
        WinHttpCloseHandle(req);
        if (!ws_) { err = "WebSocket upgrade failed"; return false; }
        std::string hello;
        if (!Receive(hello) || Field(hello, "\"op\"") != "0") { err = "no Hello from OBS"; return false; }
        std::string identify = "{\"op\":1,\"d\":{\"rpcVersion\":1,\"eventSubscriptions\":0";
        const std::string challenge = Field(hello, "\"challenge\""), salt = Field(hello, "\"salt\"");
        if (!challenge.empty()) {
            const std::string secret = B64(Sha256(password + salt));
            identify += ",\"authentication\":\"" + B64(Sha256(secret + challenge)) + "\"";
        }
        identify += "}}";
        if (!Send(identify)) { err = "send failed"; return false; }
        std::string identified;
        if (!Receive(identified) || Field(identified, "\"op\"") != "2") { err = "OBS refused the login (password?)"; return false; }
        return true;
    }

    bool Request(const std::string& type, const std::string& data, std::string& response)
    {
        const std::string id = std::to_string(++nextId_);
        std::string msg = "{\"op\":6,\"d\":{\"requestType\":\"" + type + "\",\"requestId\":\"" + id + "\"";
        if (!data.empty()) msg += ",\"requestData\":" + data;
        msg += "}}";
        if (!Send(msg)) return false;
        for (int i = 0; i < 50; ++i) {
            if (!Receive(response)) return false;
            if (Field(response, "\"op\"") == "7" && Field(response, "\"requestId\"") == id) return Field(response, "\"result\"") == "true";
        }
        return false;
    }

    static std::string Field(const std::string& json, const std::string& key)
    {
        size_t p = json.find(key);
        if (p == std::string::npos) return {};
        p = json.find(':', p + key.size());
        if (p == std::string::npos) return {};
        ++p;
        while (p < json.size() && (json[p] == ' ')) ++p;
        if (p < json.size() && json[p] == '"') {
            std::string out;
            for (size_t i = p + 1; i < json.size(); ++i) {
                if (json[i] == '\\' && i + 1 < json.size()) { out += json[++i]; continue; }
                if (json[i] == '"') break;
                out += json[i];
            }
            return out;
        }
        size_t e = p;
        while (e < json.size() && json[e] != ',' && json[e] != '}' && json[e] != ']') ++e;
        return json.substr(p, e - p);
    }

    static std::string Escape(const std::string& s)
    {
        std::string o;
        for (char c : s) {
            if (c == '"' || c == '\\') o += '\\';
            o += c;
        }
        return o;
    }

private:
    bool Send(const std::string& s)
    {
        return WinHttpWebSocketSend(ws_, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, const_cast<char*>(s.data()), static_cast<DWORD>(s.size())) == NO_ERROR;
    }

    bool Receive(std::string& out)
    {
        out.clear();
        char buf[8192];
        for (;;) {
            DWORD got = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
            if (WinHttpWebSocketReceive(ws_, buf, sizeof(buf), &got, &type) != NO_ERROR) return false;
            out.append(buf, got);
            if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE || type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) return true;
            if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) return false;
        }
    }

    static std::vector<uint8_t> Sha256(const std::string& s)
    {
        std::vector<uint8_t> out(32);
        BCRYPT_ALG_HANDLE alg = nullptr;
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
            BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(s.data())), static_cast<ULONG>(s.size()), out.data(), 32);
            BCryptCloseAlgorithmProvider(alg, 0);
        }
        return out;
    }

    static std::string B64(const std::vector<uint8_t>& d)
    {
        DWORD n = 0;
        CryptBinaryToStringA(d.data(), static_cast<DWORD>(d.size()), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &n);
        std::string s(n, '\0');
        CryptBinaryToStringA(d.data(), static_cast<DWORD>(d.size()), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, s.data(), &n);
        s.resize(n);
        return s;
    }

    void Close()
    {
        if (ws_) { WinHttpWebSocketClose(ws_, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0); WinHttpCloseHandle(ws_); ws_ = nullptr; }
        if (connect_) { WinHttpCloseHandle(connect_); connect_ = nullptr; }
        if (session_) { WinHttpCloseHandle(session_); session_ = nullptr; }
    }

    HINTERNET session_ = nullptr, connect_ = nullptr, ws_ = nullptr;
    int nextId_ = 0;
};
