#pragma once
#include <windows.h>
#include <winhttp.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <string>
#include <vector>
#include <fstream>
#include <mutex>
#include <atomic>
#include <cstdint>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "ole32.lib")

namespace swan::audio_boost {

inline std::atomic<int> g_totalRequests{0};
inline std::atomic<int> g_estTokens{0};
inline std::atomic<int> g_activeKeyIdx{1};
inline std::atomic<int> g_totalKeys{1};
inline std::atomic<bool> g_lastRateLimited{false};

inline void recordUsage(int tokens, bool rateLimited = false) {
    g_totalRequests.fetch_add(1);
    if (tokens > 0)
        g_estTokens.fetch_add(tokens);
    g_lastRateLimited.store(rateLimited);
}

inline std::string statusSummary() {
    std::string s = "API: ";
    s += g_lastRateLimited.load() ? "429 WAIT" : "ONLINE";
    s += " | Key " + std::to_string(g_activeKeyIdx.load()) + "/" + std::to_string(g_totalKeys.load());
    s += " | Reqs: " + std::to_string(g_totalRequests.load());
    s += " | ~Tokens: " + std::to_string(g_estTokens.load());
    return s;
}

inline void forceSessionVolume100() {
    HRESULT hrCo               = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IMMDeviceEnumerator* pEnum = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), (void**)&pEnum)) &&
        pEnum) {
        IMMDevice* pDev = nullptr;
        if (SUCCEEDED(pEnum->GetDefaultAudioEndpoint(eRender, eConsole, &pDev)) && pDev) {
            IAudioSessionManager2* pMgr = nullptr;
            if (SUCCEEDED(pDev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&pMgr)) &&
                pMgr) {
                IAudioSessionEnumerator* pSessEnum = nullptr;
                if (SUCCEEDED(pMgr->GetSessionEnumerator(&pSessEnum)) && pSessEnum) {
                    int count = 0;
                    pSessEnum->GetCount(&count);
                    const DWORD myPid = GetCurrentProcessId();
                    for (int i = 0; i < count; ++i) {
                        IAudioSessionControl* pCtrl = nullptr;
                        if (SUCCEEDED(pSessEnum->GetSession(i, &pCtrl)) && pCtrl) {
                            IAudioSessionControl2* pCtrl2 = nullptr;
                            if (SUCCEEDED(
                                    pCtrl->QueryInterface(__uuidof(IAudioSessionControl2), (void**)&pCtrl2)) &&
                                pCtrl2) {
                                DWORD pid = 0;
                                pCtrl2->GetProcessId(&pid);
                                if (pid == myPid) {
                                    ISimpleAudioVolume* pVol = nullptr;
                                    if (SUCCEEDED(
                                            pCtrl->QueryInterface(__uuidof(ISimpleAudioVolume), (void**)&pVol)) &&
                                        pVol) {
                                        pVol->SetMute(FALSE, nullptr);
                                        pVol->SetMasterVolume(1.0f, nullptr);
                                        pVol->Release();
                                    }
                                }
                                pCtrl2->Release();
                            }
                            pCtrl->Release();
                        }
                    }
                    pSessEnum->Release();
                }
                pMgr->Release();
            }
            pDev->Release();
        }
        pEnum->Release();
    }
    if (SUCCEEDED(hrCo))
        CoUninitialize();
}

inline std::string loadGroqKey() {
    wchar_t* appData = nullptr;
    size_t len       = 0;
    if (_wdupenv_s(&appData, &len, L"LOCALAPPDATA") != 0 || !appData)
        return {};
    std::wstring path = std::wstring(appData) + L"\\SWAN\\groq_key.txt";
    free(appData);
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return {};
    std::string k((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    while (!k.empty() && (k.back() == '\r' || k.back() == '\n' || k.back() == ' ' || k.back() == '"'))
        k.pop_back();
    while (!k.empty() && (k.front() == ' ' || k.front() == '"'))
        k.erase(k.begin());
    if (k.rfind("gsk_", 0) == 0 && k.size() > 25)
        return k;
    return {};
}

inline std::string buildWav16k(const std::vector<int16_t>& pcm) {
    const uint32_t dataBytes = static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
    const uint32_t riffSize  = 36 + dataBytes;
    std::string wav;
    wav.resize(44 + dataBytes);
    auto put32 = [&](size_t off, uint32_t v) { memcpy(&wav[off], &v, 4); };
    auto put16 = [&](size_t off, uint16_t v) { memcpy(&wav[off], &v, 2); };
    memcpy(&wav[0], "RIFF", 4);
    put32(4, riffSize);
    memcpy(&wav[8], "WAVE", 4);
    memcpy(&wav[12], "fmt ", 4);
    put32(16, 16);
    put16(20, 1);
    put16(22, 1);
    put32(24, 16000);
    put32(28, 32000);
    put16(32, 2);
    put16(34, 16);
    memcpy(&wav[36], "data", 4);
    put32(40, dataBytes);
    if (dataBytes > 0)
        memcpy(&wav[44], pcm.data(), dataBytes);
    return wav;
}

inline std::string extractJsonTextField(const std::string& json) {
    const size_t keyPos = json.find("\"text\"");
    if (keyPos == std::string::npos)
        return {};
    const size_t colon = json.find(':', keyPos + 6);
    if (colon == std::string::npos)
        return {};
    const size_t q1 = json.find('"', colon + 1);
    if (q1 == std::string::npos)
        return {};
    std::string out;
    for (size_t i = q1 + 1; i < json.size(); ++i) {
        if (json[i] == '\\' && i + 1 < json.size()) {
            char n = json[++i];
            if (n == '"' || n == '\\' || n == '/')
                out.push_back(n);
            else if (n == 'n' || n == 'r' || n == 't')
                out.push_back(' ');
            else if (n == 'u' && i + 4 < json.size()) {
                unsigned int cp = 0;
                for (int j = 1; j <= 4; ++j) {
                    char h = json[i + j];
                    cp <<= 4;
                    if (h >= '0' && h <= '9')
                        cp |= (h - '0');
                    else if (h >= 'a' && h <= 'f')
                        cp |= (h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F')
                        cp |= (h - 'A' + 10);
                }
                i += 4;
                if (cp < 0x80)
                    out.push_back(static_cast<char>(cp));
                else if (cp < 0x800) {
                    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else {
                    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
            }
        } else if (json[i] == '"') {
            break;
        } else {
            out.push_back(json[i]);
        }
    }
    return out;
}

inline std::string transcribeGroqWhisper(const std::vector<int16_t>& pcm, std::string& outErr) {
    const std::string key = loadGroqKey();
    if (key.empty())
        return {};
    if (pcm.size() < 4000)
        return {}; // Ignore clicks/noise < 0.25s

    const std::string wav      = buildWav16k(pcm);
    const std::string boundary = "----SwanAudioBoundary987654321";
    std::string body;
    body.reserve(wav.size() + 1024);
    body +=
        "--" + boundary + "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\nwhisper-large-v3-turbo\r\n";
    body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"response_format\"\r\n\r\njson\r\n";
    body += "--" + boundary +
            "\r\nContent-Disposition: form-data; name=\"prompt\"\r\n\r\nكلام بالعامية المصرية والإنجليزية مثل: "
            "افتح جوجل كروم، إيه الأخبار، اعمل clean للـ temp\r\n";
    body += "--" + boundary +
            "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"speech.wav\"\r\nContent-Type: "
            "audio/wav\r\n\r\n";
    body += wav;
    body += "\r\n--" + boundary + "--\r\n";

    HINTERNET hSession = WinHttpOpen(L"SWAN/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        outErr = "Groq WinHttpOpen failed";
        return {};
    }
    HINTERNET hConnect = WinHttpConnect(hSession, L"api.groq.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        outErr = "Groq connect failed";
        return {};
    }
    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"POST", L"/openai/v1/audio/transcriptions", nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hReq) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        outErr = "Groq request failed";
        return {};
    }

    std::wstring authW = L"Authorization: Bearer " + std::wstring(key.begin(), key.end()) +
                         L"\r\nContent-Type: multipart/form-data; boundary=" +
                         std::wstring(boundary.begin(), boundary.end());
    WinHttpAddRequestHeaders(hReq, authW.c_str(), (ULONG)-1L, WINHTTP_ADDREQ_FLAG_ADD);

    std::string resp;
    DWORD statusCode = 0;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, (LPVOID)body.data(), (DWORD)body.size(),
                           (DWORD)body.size(), 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD sz = sizeof(statusCode);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &sz, WINHTTP_NO_HEADER_INDEX);
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
            std::string chunk(avail, '\0');
            DWORD read = 0;
            if (WinHttpReadData(hReq, &chunk[0], avail, &read) && read > 0) {
                chunk.resize(read);
                resp += chunk;
            }
        }
    }
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    if (statusCode == 200) {
        recordUsage(static_cast<int>(pcm.size() / 500), false);
        return extractJsonTextField(resp);
    }
    outErr = "Groq HTTP " + std::to_string(statusCode);
    return {};
}

} // namespace swan::audio_boost