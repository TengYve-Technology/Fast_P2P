#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>
#include <wrl.h>
#include <chrono>
#include <condition_variable>
#include "WebView2/include/WebView2.h"
#include <string>
#include <functional>
#include <thread>
#include <atomic>
#include <mutex>
#include <deque>
#include <cstdio>
#include <cstring>
#include <vector>
#include "recv.h"
#include "send.h"
#include "discovery.h"

using namespace Microsoft::WRL;

// ===================== WebView2 封装 =====================
static ComPtr<ICoreWebView2>          g_webview;
static ComPtr<ICoreWebView2Controller> g_controller;
static HWND g_hwnd = nullptr;
static DWORD g_uiThreadId = 0;
static std::function<void(const std::string&)> g_onMessage;
static std::function<void(const std::string&)> g_postJson;
static HMODULE g_webViewLoader = nullptr;
static std::mutex g_postMutex;
static std::deque<std::string> g_pendingWebMessages;
static const UINT WM_APP_POST_WEB_MESSAGE = WM_APP + 1;

class WebMessageCallback : public ICoreWebView2WebMessageReceivedEventHandler {
    ULONG m_ref{1};
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown ||
            riid == IID_ICoreWebView2WebMessageReceivedEventHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --m_ref; if (r == 0) delete this; return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        LPWSTR w = nullptr;
        if (!args || FAILED(args->get_WebMessageAsJson(&w)) || !w) return S_OK;
        int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
        std::string s(len > 0 ? len - 1 : 0, '\0');
        if (len > 0) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], len, nullptr, nullptr);
        CoTaskMemFree(w);
        if (g_onMessage) g_onMessage(s);
        return S_OK;
    }
};

class ControllerCallback
    : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
    ULONG m_ref{1};
    std::wstring m_appDir;
public:
    explicit ControllerCallback(std::wstring appDir) : m_appDir(std::move(appDir)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown ||
            riid == IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --m_ref; if (r == 0) delete this; return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Controller* ctrl) override {
        if (FAILED(errorCode) || !ctrl) return errorCode;
        g_controller = ctrl;
        g_controller->get_CoreWebView2(&g_webview);
        RECT rc; GetClientRect(g_hwnd, &rc);
        g_controller->put_Bounds(rc);

        ComPtr<ICoreWebView2_3> webview3;
        HRESULT hr = g_webview->QueryInterface(
            IID_ICoreWebView2_3, reinterpret_cast<void**>(webview3.GetAddressOf()));
        if (FAILED(hr)) {
            MessageBoxW(g_hwnd, L"当前 WebView2 Runtime 不支持本地资源映射。", L"P2P 传输", MB_ICONERROR);
            return hr;
        }
        hr = webview3->SetVirtualHostNameToFolderMapping(
            L"appassets.p2p.local", m_appDir.c_str(),
            COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);
        if (FAILED(hr)) {
            MessageBoxW(g_hwnd, L"无法初始化本地页面资源映射。", L"P2P 传输", MB_ICONERROR);
            return hr;
        }
        ComPtr<ICoreWebView2WebMessageReceivedEventHandler> h = new WebMessageCallback();
        g_webview->add_WebMessageReceived(h.Get(), nullptr);
        return g_webview->Navigate(L"https://appassets.p2p.local/web/index.html");
    }
};

class EnvironmentCallback
    : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
    ULONG m_ref{1};
    std::wstring m_appDir;
public:
    explicit EnvironmentCallback(std::wstring appDir) : m_appDir(std::move(appDir)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown ||
            riid == IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --m_ref; if (r == 0) delete this; return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT, ICoreWebView2Environment* env) override {
        if (!env) return E_FAIL;
        ComPtr<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler> h =
            new ControllerCallback(m_appDir);
        return env->CreateCoreWebView2Controller(g_hwnd, h.Get());
    }
};

static void runWebView(HWND hwnd, const std::wstring& appDir,
                       std::function<void(const std::string&)> onMessage,
                       std::function<void(const std::string&)> postJson) {
    g_hwnd = hwnd;
    g_onMessage = std::move(onMessage);
    g_postJson = std::move(postJson);

    wchar_t exePath[MAX_PATH];
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring exeDir(exePath);
    size_t pos = exeDir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) exeDir = exeDir.substr(0, pos + 1);
    std::wstring dataDir = exeDir + L"webview2data";

    g_webViewLoader = LoadLibraryW((exeDir + L"WebView2Loader.dll").c_str());
    if (!g_webViewLoader) {
        MessageBoxW(hwnd, L"无法加载 WebView2Loader.dll，请将它放在程序同目录。", L"P2P 传输", MB_ICONERROR);
        return;
    }
    typedef HRESULT (STDAPICALLTYPE *CreateEnvironmentFn)(
        PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
        ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
    CreateEnvironmentFn createEnvironment = reinterpret_cast<CreateEnvironmentFn>(
        GetProcAddress(g_webViewLoader, "CreateCoreWebView2EnvironmentWithOptions"));
    if (!createEnvironment) {
        MessageBoxW(hwnd, L"WebView2Loader.dll 中缺少所需入口函数。", L"P2P 传输", MB_ICONERROR);
        return;
    }
    ComPtr<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler> h =
        new EnvironmentCallback(appDir);
    HRESULT hr = createEnvironment(nullptr, dataDir.c_str(), nullptr, h.Get());
    if (FAILED(hr)) {
        wchar_t message[128];
        wsprintfW(message, L"创建 WebView2 环境失败 (0x%08X)。", static_cast<unsigned int>(hr));
        MessageBoxW(hwnd, message, L"P2P 传输", MB_ICONERROR);
    }
}

static void postOnUiThread(const std::string& json) {
    if (!g_webview) return;
    int len = MultiByteToWideChar(CP_UTF8, 0, json.c_str(), -1, nullptr, 0);
    if (len <= 0) return;
    std::wstring w(len, L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, json.c_str(), -1, &w[0], len) <= 0) return;
    HRESULT hr = g_webview->PostWebMessageAsJson(w.c_str());
    if (FAILED(hr))
        p2p_log::logf("app", "[app] failed to post message to WebView2: 0x%08lX\n",
                      static_cast<unsigned long>(hr));
}

static void post(const std::string& json) {
    if (GetCurrentThreadId() == g_uiThreadId) {
        postOnUiThread(json);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_postMutex);
        g_pendingWebMessages.push_back(json);
    }
    if (!g_hwnd) {
        p2p_log::logf("app", "[app] cannot deliver WebView2 message: window unavailable\n");
        return;
    }
    if (!PostMessageW(g_hwnd, WM_APP_POST_WEB_MESSAGE, 0, 0))
        p2p_log::logf("app", "[app] failed to queue WebView2 message: %lu\n",
                      GetLastError());
}

static std::string escapeJsonString(const std::string& value) {
    static const char hex[] = "0123456789abcdef";
    std::string escaped;
    for (unsigned char c : value) {
        switch (c) {
        case '"': escaped += "\\\""; break;
        case '\\': escaped += "\\\\"; break;
        case '\b': escaped += "\\b"; break;
        case '\f': escaped += "\\f"; break;
        case '\n': escaped += "\\n"; break;
        case '\r': escaped += "\\r"; break;
        case '\t': escaped += "\\t"; break;
        default:
            if (c < 0x20) {
                escaped += "\\u00";
                escaped.push_back(hex[c >> 4]);
                escaped.push_back(hex[c & 0x0f]);
            } else escaped.push_back(static_cast<char>(c));
        }
    }
    return escaped;
}

static void postDevices() {
    std::vector<discovery_ns::Device> devices = discovery_ns::get_devices();
    std::string json = "{\"type\":\"devices\",\"items\":[";
    for (size_t i = 0; i < devices.size(); ++i) {
        if (i) json += ',';
        json += "{\"name\":\"" + escapeJsonString(devices[i].name) +
                "\",\"ip\":\"" + escapeJsonString(devices[i].ip) +
                "\",\"port\":" + std::to_string(devices[i].port) + "}";
    }
    json += "]}";
    post(json);
}

// ===================== 状态与线程 =====================
static std::atomic<bool> g_listening{false};
static std::atomic<bool> g_sending{false};
static std::thread g_recvThread;
static std::thread g_sendThread;

// ==== 接收方确认机制 ====
static std::mutex g_confirmMutex;
static std::condition_variable g_confirmCv;
static bool g_confirmAnswered = false;
static bool g_confirmResult = false;

static bool onIncomingTransfer(const std::string& fromIp,
                               const std::string& fileName,
                               uint64_t fileSize) {
    {
        std::lock_guard<std::mutex> lock(g_confirmMutex);
        g_confirmAnswered = false;
        g_confirmResult = false;
    }
    std::string json = "{\"type\":\"incoming\",\"from\":\"" + escapeJsonString(fromIp) +
                       "\",\"name\":\"" + escapeJsonString(fileName) +
                       "\",\"size\":" + std::to_string(fileSize) + "}";
    post(json);

    std::unique_lock<std::mutex> lock(g_confirmMutex);
    g_confirmCv.wait(lock, [] { return g_confirmAnswered; });
    return g_confirmResult;
}

static std::string jstr(const std::string& raw, const char* key) {
    std::string k = std::string("\"") + key + "\":\"";
    size_t p = raw.find(k);
    if (p == std::string::npos) return "";
    p += k.size();
    std::string out;
    while (p < raw.size()) {
        unsigned char c = static_cast<unsigned char>(raw[p++]);
        if (c == '"') break;
        if (c != '\\') { out.push_back(static_cast<char>(c)); continue; }
        if (p >= raw.size()) break;
        char esc = raw[p++];
        switch (esc) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        default: break;
        }
    }
    return out;
}
static int jint(const std::string& raw, const char* key, int def) {
    std::string k = std::string("\"") + key + "\":";
    size_t p = raw.find(k);
    if (p == std::string::npos) return def;
    return atoi(raw.c_str() + p + k.size());
}

static void showPathPicker(bool folder) {
    const std::string target = folder ? "directory" : "file";
    ComPtr<IFileOpenDialog> dialog;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(dialog.GetAddressOf()));
    if (FAILED(hr)) {
        p2p_log::logf("app", "[app] failed to create Windows file picker: 0x%08lX\n",
                      static_cast<unsigned long>(hr));
        post("{\"type\":\"pathPickerError\",\"target\":\"" + target + "\"}");
        return;
    }
    DWORD options = 0;
    hr = dialog->GetOptions(&options);
    if (SUCCEEDED(hr)) {
        options |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST;
        options |= folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST;
        hr = dialog->SetOptions(options);
    }
    if (SUCCEEDED(hr))
        hr = dialog->SetTitle(folder ? L"选择保存文件夹" : L"选择要发送的文件");
    if (SUCCEEDED(hr)) hr = dialog->Show(g_hwnd);
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return;
    if (FAILED(hr)) {
        p2p_log::logf("app", "[app] Windows file picker failed: 0x%08lX\n",
                      static_cast<unsigned long>(hr));
        post("{\"type\":\"pathPickerError\",\"target\":\"" + target + "\"}");
        return;
    }
    ComPtr<IShellItem> item;
    hr = dialog->GetResult(item.GetAddressOf());
    PWSTR selectedPath = nullptr;
    if (SUCCEEDED(hr)) hr = item->GetDisplayName(SIGDN_FILESYSPATH, &selectedPath);
    if (FAILED(hr) || !selectedPath) {
        p2p_log::logf("app", "[app] failed to read selected filesystem path: 0x%08lX\n",
                      static_cast<unsigned long>(hr));
        post("{\"type\":\"pathPickerError\",\"target\":\"" + target + "\"}");
        CoTaskMemFree(selectedPath);
        return;
    }
    int utf8Length = WideCharToMultiByte(CP_UTF8, 0, selectedPath, -1, nullptr, 0, nullptr, nullptr);
    if (utf8Length <= 0) {
        p2p_log::logf("app", "[app] failed to convert selected path to UTF-8\n");
        post("{\"type\":\"pathPickerError\",\"target\":\"" + target + "\"}");
        CoTaskMemFree(selectedPath);
        return;
    }
    std::string path(static_cast<size_t>(utf8Length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, selectedPath, -1, &path[0], utf8Length, nullptr, nullptr);
    path.resize(static_cast<size_t>(utf8Length - 1));
    CoTaskMemFree(selectedPath);
    post("{\"type\":\"pathSelected\",\"target\":\"" + target +
         "\",\"path\":\"" + escapeJsonString(path) + "\"}");
}

static void recvLoop(int port, std::string outDir) {
    post("{\"type\":\"status\",\"role\":\"recv\",\"active\":true,\"text\":\"正在启动监听\"}");
    while (g_listening.load()) {
        uint64_t elapsedNs = 0;
        int rc = recv_ns::recv_run(port, outDir.c_str(), &g_listening,
            [port](bool active) {
                discovery_ns::set_listening(active);
                post(std::string("{\"type\":\"status\",\"role\":\"recv\",\"active\":") +
                     (active ? "true" : "false") + ",\"port\":" + std::to_string(port) +
                     (active ? ",\"text\":\"监听中，端口 " + std::to_string(port) + "\"}"
                             : ",\"text\":\"未监听\"}"));
            },
            &elapsedNs,
            [](const std::string& fromIp, const std::string& fileName, uint64_t fileSize) {
                return onIncomingTransfer(fromIp, fileName, fileSize);
            },
            [](uint64_t current, uint64_t total,
               const std::vector<uint64_t>& threadBytes,
               const std::vector<uint64_t>& threadTotals) {
                std::string json = "{\"type\":\"progress\",\"role\":\"recv\",\"current\":" +
                    std::to_string(current) + ",\"total\":" + std::to_string(total) +
                    ",\"threads\":[";
                for (size_t i = 0; i < threadBytes.size(); ++i) {
                    if (i) json += ',';
                    json += "{\"current\":" + std::to_string(threadBytes[i]) +
                            ",\"total\":" + std::to_string(threadTotals[i]) + "}";
                }
                json += "]}";
                post(json);
            });
        if (!g_listening.load()) break;
        if (rc == 4) {
            post("{\"type\":\"done\",\"role\":\"recv\",\"ok\":false,\"code\":4}");
        } else if (rc != 0) {
            post("{\"type\":\"status\",\"role\":\"recv\",\"active\":false,\"text\":\"监听暂不可用，稍后重试\"}");
            post(std::string("{\"type\":\"done\",\"role\":\"recv\",\"ok\":false,\"code\":") +
                 std::to_string(rc) + "}");
        } else {
            post("{\"type\":\"status\",\"role\":\"recv\",\"active\":false,\"text\":\"接收已完成，用时 " +
                 std::to_string(elapsedNs) + " ns，正在重新监听\"}");
            post("{\"type\":\"done\",\"role\":\"recv\",\"ok\":true,\"code\":0}");
        }
        if (rc != 0) {
            for (int i = 0; i < 30 && g_listening.load(); i++) Sleep(100);
        }
    }
    post("{\"type\":\"status\",\"role\":\"recv\",\"active\":false,\"text\":\"未监听\"}");
}

static void sendLoop(std::string ip, int port, std::string path, int conns) {
    post("{\"type\":\"status\",\"role\":\"send\",\"active\":true,\"text\":\"正在准备发送\"}");
    int connectError = 0;
    uint64_t elapsedNs = 0;
    int rc = send_ns::send_run(ip.c_str(), port, path.c_str(), conns,
        [](uint64_t current, uint64_t total,
           const std::vector<uint64_t>& threadBytes,
           const std::vector<uint64_t>& threadTotals) {
            std::string json = "{\"type\":\"progress\",\"role\":\"send\",\"current\":" +
                std::to_string(current) + ",\"total\":" + std::to_string(total) +
                ",\"threads\":[";
            for (size_t i = 0; i < threadBytes.size(); ++i) {
                if (i) json += ',';
                json += "{\"current\":" + std::to_string(threadBytes[i]) +
                        ",\"total\":" + std::to_string(threadTotals[i]) + "}";
            }
            json += "]}";
            post(json);
        },
        [&connectError, port](int error) {
            connectError = error;
            if (error == send_ns::ERR_REJECTED) {
                post("{\"type\":\"status\",\"role\":\"send\",\"active\":true,\"text\":\"对方拒绝了传输请求\"}");
            } else {
                post("{\"type\":\"status\",\"role\":\"send\",\"active\":true,\"text\":\"连接被拒绝：请在接收端先点开始监听，并核对 IP、端口 " +
                     std::to_string(port) + " 和防火墙\"}");
            }
        }, &elapsedNs);
    post(std::string("{\"type\":\"done\",\"role\":\"send\",\"ok\":") +
         (rc == 0 ? "true" : "false") + ",\"code\":" + std::to_string(rc) + "}");
    g_sending.store(false);
    post(std::string("{\"type\":\"status\",\"role\":\"send\",\"active\":false,\"text\":\"") +
         (rc == 0 ? "发送完成" :
          connectError == send_ns::ERR_REJECTED
              ? "对方拒绝接收"
              : connectError == WSAECONNREFUSED
                    ? "连接被拒绝：请先在接收端开始监听，并核对 IP、端口和防火墙"
                    : "发送失败") + " · 用时 " + std::to_string(elapsedNs) + " ns\"}");
}

static void onPageMessage(const std::string& msg) {
    std::string cmd = jstr(msg, "cmd");
    if (cmd == "browseFile") {
        showPathPicker(false);
    } else if (cmd == "browseDirectory") {
        showPathPicker(true);
    } else if (cmd == "getDevices") {
        postDevices();
    } else if (cmd == "setDisplayName") {
        std::string name = jstr(msg, "name");
        bool ok = discovery_ns::set_name(name);
        post(std::string("{\"type\":\"displayName\",\"ok\":") +
             (ok ? "true" : "false") + "}");
    } else if (cmd == "startRecv") {
        if (g_listening.load()) return;
        int port = jint(msg, "port", 9001);
        std::string dir = jstr(msg, "dir");
        if (dir.empty()) dir = ".";
        discovery_ns::set_tcp_port(port);
        g_listening.store(true);
        if (g_recvThread.joinable()) g_recvThread.join();
        g_recvThread = std::thread(recvLoop, port, dir);
    } else if (cmd == "stopRecv") {
        g_listening.store(false);
        discovery_ns::set_listening(false);
        {
            std::lock_guard<std::mutex> lock(g_confirmMutex);
            g_confirmResult = false;
            g_confirmAnswered = true;
        }
        g_confirmCv.notify_all();
    } else if (cmd == "acceptTransfer") {
        {
            std::lock_guard<std::mutex> lock(g_confirmMutex);
            g_confirmResult = true;
            g_confirmAnswered = true;
        }
        g_confirmCv.notify_all();
    } else if (cmd == "rejectTransfer") {
        {
            std::lock_guard<std::mutex> lock(g_confirmMutex);
            g_confirmResult = false;
            g_confirmAnswered = true;
        }
        g_confirmCv.notify_all();
    } else if (cmd == "startSend") {
        if (g_sending.load()) return;
        std::string ip = jstr(msg, "ip");
        int port = jint(msg, "port", 9001);
        int conns = jint(msg, "conns", 8);
        if (conns < 1) conns = 1;
        if (conns > static_cast<int>(MAX_WORKER_CONNS)) conns = MAX_WORKER_CONNS;
        std::string path = jstr(msg, "path");
        g_sending.store(true);
        if (g_sendThread.joinable()) g_sendThread.join();
        g_sendThread = std::thread(sendLoop, ip, port, path, conns);
    }
}

// ===================== 窗口 =====================
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_APP_POST_WEB_MESSAGE) {
        for (;;) {
            std::string json;
            {
                std::lock_guard<std::mutex> lock(g_postMutex);
                if (g_pendingWebMessages.empty()) break;
                json = std::move(g_pendingWebMessages.front());
                g_pendingWebMessages.pop_front();
            }
            postOnUiThread(json);
        }
        return 0;
    }
    if (msg == WM_SIZE && g_controller) {
        RECT rc; GetClientRect(hwnd, &rc);
        g_controller->put_Bounds(rc);
        return 0;
    }
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int APIENTRY WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int) {
    g_uiThreadId = GetCurrentThreadId();
    if (!AllocConsole() && GetLastError() != ERROR_ACCESS_DENIED) {
        MessageBoxW(nullptr, L"无法打开日志控制台。", L"P2P 传输", MB_ICONERROR);
    } else {
        SetConsoleTitleW(L"P2P 传输 - 运行日志");
        SetConsoleOutputCP(CP_UTF8);
        if (!std::freopen("CONOUT$", "w", stdout) ||
            !std::freopen("CONOUT$", "w", stderr)) {
            MessageBoxW(nullptr, L"无法连接日志控制台输出。", L"P2P 传输", MB_ICONERROR);
        }
        p2p_log::logf("app", "[app] P2P 传输日志控制台已启动\n");
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    discovery_ns::start(9001);

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"P2PWebView";
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    RegisterClassW(&wc);

    g_hwnd = CreateWindowW(L"P2PWebView", L"P2P 传输",
                           WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                           1100, 780, nullptr, nullptr, hInst, nullptr);
    ShowWindow(g_hwnd, SW_SHOW);

    wchar_t exePath[MAX_PATH];
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring appDir(exePath);
    size_t pos = appDir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) appDir = appDir.substr(0, pos + 1);

    runWebView(g_hwnd, appDir, onPageMessage,
               [](const std::string& j) { post(j); });

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_listening.store(false);
    g_sending.store(false);
    if (g_recvThread.joinable()) g_recvThread.detach();
    if (g_sendThread.joinable()) g_sendThread.join();
    discovery_ns::stop();
    CoUninitialize();
    return 0;
}