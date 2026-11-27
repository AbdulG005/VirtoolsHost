// VirtoolsHost.cpp - minimal standalone host for the Virtools / 3DVIA Player ActiveX control.
//
// Opens .cmo / .vmo / .nmo files by embedding the original (32-bit) ActiveX runtime in a
// plain Win32 window. Uses the system atl.dll (loaded dynamically) as OLE container, so no
// ATL headers are needed and it builds with both MSVC and MinGW.
//
// IMPORTANT: build as 32-bit (x86). The Virtools player OCX is 32-bit only.
//
// Build (MinGW-w64, 32-bit):
//   i686-w64-mingw32-g++ -municode -mwindows -O2 VirtoolsHost.cpp -o VirtoolsHost.exe \
//       -lole32 -loleaut32 -luuid -lshlwapi -lcomdlg32 -lshell32 -luser32 -lgdi32 -lws2_32
// Build (MSVC, x86 Native Tools prompt):
//   cl /EHsc /DUNICODE /D_UNICODE VirtoolsHost.cpp /link /SUBSYSTEM:WINDOWS ole32.lib oleaut32.lib
//       shlwapi.lib comdlg32.lib shell32.lib user32.lib gdi32.lib ws2_32.lib

#ifndef __USE_MINGW_ANSI_STDIO
#define __USE_MINGW_ANSI_STDIO 1   // correct %lld in printf/sscanf on MinGW
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <ole2.h>
#include <oleauto.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <commdlg.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <ctype.h>
#include <string>
#include <vector>

#define ID_FILE_OPEN   101
#define ID_FILE_EXIT   102
#define ID_VIEW_FULL   103

// ---------------------------------------------------------------- globals
static HINSTANCE g_inst;
static HWND      g_main;
static HWND      g_host;            // AtlAxWin child that holds the control
static HMENU     g_menu;
static bool      g_full;
static WINDOWPLACEMENT g_prevPlace = { sizeof(WINDOWPLACEMENT) };
static LONG      g_prevStyle;

typedef BOOL    (WINAPI *PFN_AtlAxWinInit)(void);
typedef HRESULT (WINAPI *PFN_AtlAxGetControl)(HWND, IUnknown**);
static PFN_AtlAxGetControl pAtlAxGetControl;

// ---------------------------------------------------------------- config (VirtoolsHost.ini)
struct Config {
    std::wstring control;     // ProgID or {CLSID} of the player control
    std::wstring property;    // property to set with the file path (comma list tried in order)
    bool         fileUrl;     // pass file:/// URL instead of a plain path
    bool         htmlMode;    // host Shell.Explorer + generated <object> page instead of direct set
    bool         useServer;   // HtmlMode: serve over local HTTP (1) or old temp-file page (0)
    bool         pageBeside;  // UseServer=0: write the page into the game folder instead of %TEMP%
    bool         debug;       // write VirtoolsHost.log next to the exe
    std::wstring serverHost;  // host name used in the URL (127.0.0.1 or localhost)
    std::wstring serverRoot;  // optional: folder served over HTTP (default: the opened file's folder)
    std::wstring extraParams; // extra <param> tags for html mode, e.g. name='x' value='y' (raw HTML)
} g_cfg;

static std::wstring ExeDir() {
    wchar_t p[MAX_PATH]; GetModuleFileNameW(nullptr, p, MAX_PATH);
    PathRemoveFileSpecW(p); return p;
}

static void LoadConfig() {
    std::wstring ini = ExeDir() + L"\\VirtoolsHost.ini";
    wchar_t b[1024];
    GetPrivateProfileStringW(L"Player", L"Control", L"", b, 1024, ini.c_str());
    g_cfg.control = b;
    GetPrivateProfileStringW(L"Player", L"Property", L"src,Src,SRC,Source,FileName", b, 1024, ini.c_str());
    g_cfg.property = b;
    g_cfg.fileUrl  = GetPrivateProfileIntW(L"Player", L"UseFileUrl", 0, ini.c_str()) != 0;
    g_cfg.htmlMode = GetPrivateProfileIntW(L"Player", L"HtmlMode", 0, ini.c_str()) != 0;
    g_cfg.useServer = GetPrivateProfileIntW(L"Player", L"UseServer", 1, ini.c_str()) != 0;
    g_cfg.pageBeside = GetPrivateProfileIntW(L"Player", L"PageBesideFile", 1, ini.c_str()) != 0;
    g_cfg.debug     = GetPrivateProfileIntW(L"Player", L"Debug", 0, ini.c_str()) != 0;
    GetPrivateProfileStringW(L"Player", L"ServerHost", L"127.0.0.1", b, 1024, ini.c_str());
    g_cfg.serverHost = b;
    GetPrivateProfileStringW(L"Player", L"ServerRoot", L"", b, 1024, ini.c_str());
    g_cfg.serverRoot = b;
    GetPrivateProfileStringW(L"Player", L"ExtraParams", L"", b, 1024, ini.c_str());
    g_cfg.extraParams = b;
}

// ---------------------------------------------------------------- IDispatch helper
static HRESULT DispCall(IDispatch* d, LPCWSTR name, WORD flags, VARIANT* args, UINT nargs) {
    DISPID id; LPOLESTR nm = (LPOLESTR)name;
    HRESULT hr = d->GetIDsOfNames(IID_NULL, &nm, 1, LOCALE_USER_DEFAULT, &id);
    if (FAILED(hr)) return hr;
    DISPPARAMS dp = { args, nullptr, nargs, 0 };
    DISPID named = DISPID_PROPERTYPUT;
    if (flags & DISPATCH_PROPERTYPUT) { dp.rgdispidNamedArgs = &named; dp.cNamedArgs = 1; }
    return d->Invoke(id, IID_NULL, LOCALE_USER_DEFAULT, flags, &dp, nullptr, nullptr, nullptr);
}

static HRESULT SetStringProp(IDispatch* d, LPCWSTR name, const std::wstring& val) {
    VARIANT v; VariantInit(&v);
    v.vt = VT_BSTR; v.bstrVal = SysAllocString(val.c_str());
    HRESULT hr = DispCall(d, name, DISPATCH_PROPERTYPUT, &v, 1);
    VariantClear(&v);
    return hr;
}

// ---------------------------------------------------------------- layout
static void Layout() {
    if (!g_host) return;
    RECT rc; GetClientRect(g_main, &rc);
    MoveWindow(g_host, 0, 0, rc.right, rc.bottom, TRUE);
}

static void DestroyHost() {
    if (g_host) { DestroyWindow(g_host); g_host = nullptr; }
}

static void Fail(const wchar_t* msg, HRESULT hr = S_OK) {
    wchar_t b[512];
    if (FAILED(hr)) swprintf(b, 512, L"%s\n\nHRESULT 0x%08lX", msg, (unsigned long)hr);
    else            swprintf(b, 512, L"%s", msg);
    MessageBoxW(g_main, b, L"VirtoolsHost", MB_ICONERROR);
}

// ---------------------------------------------------------------- debug log
static void Log(const char* fmt, ...) {
    if (!g_cfg.debug) return;
    std::wstring p = ExeDir() + L"\\VirtoolsHost.log";
    FILE* f = _wfopen(p.c_str(), L"ab"); if (!f) return;
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f); fclose(f);
}

// ---------------------------------------------------------------- local HTTP server
// Serves g_root at http://127.0.0.1:g_port/ so relative asset paths behave like on a website.
static SOCKET       g_listen = INVALID_SOCKET;
static int          g_port;
static std::wstring g_root;          // folder currently being served
static std::string  g_pageUtf8;      // generated player page, served at /__player.html

static std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string r(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &r[0], n, nullptr, nullptr);
    return r;
}
static std::wstring FromUtf8(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring r(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &r[0], n);
    return r;
}
static std::string UrlDecode(const std::string& in) {
    std::string o;
    for (size_t i = 0; i < in.size(); i++) {
        if (in[i] == '%' && i + 2 < in.size() && isxdigit((unsigned char)in[i+1]) && isxdigit((unsigned char)in[i+2])) {
            o += (char)strtol(in.substr(i + 1, 2).c_str(), nullptr, 16); i += 2;
        } else o += in[i];
    }
    return o;
}
static std::string UrlEncodePath(const std::wstring& rel) {   // keeps '/' , encodes the rest
    std::string u = ToUtf8(rel), o; char b[4];
    for (unsigned char c : u) {
        if (isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
        else if (c == '\\') o += '/';
        else { sprintf(b, "%%%02X", c); o += b; }
    }
    return o;
}
static const char* MimeFor(const std::wstring& path) {
    const wchar_t* e = PathFindExtensionW(path.c_str());
    if (!_wcsicmp(e, L".html") || !_wcsicmp(e, L".htm")) return "text/html";
    if (!_wcsicmp(e, L".xml"))  return "text/xml";
    if (!_wcsicmp(e, L".txt"))  return "text/plain";
    if (!_wcsicmp(e, L".jpg") || !_wcsicmp(e, L".jpeg")) return "image/jpeg";
    if (!_wcsicmp(e, L".png"))  return "image/png";
    if (!_wcsicmp(e, L".gif"))  return "image/gif";
    return "application/octet-stream";   // cmo/vmo/nmo/nms/wav/ogg/... all fine as binary
}
static void SendAll(SOCKET s, const char* d, int n) {
    while (n > 0) { int k = send(s, d, n, 0); if (k <= 0) return; d += k; n -= k; }
}
static void SendSimple(SOCKET s, const char* status, const char* body = "") {
    char h[256];
    int n = sprintf(h, "HTTP/1.1 %s\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s", status, (int)strlen(body), body);
    SendAll(s, h, n);
}

static DWORD WINAPI ClientThread(LPVOID p) {
    SOCKET s = (SOCKET)(UINT_PTR)p;
    std::string req; char buf[2048];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
        int k = recv(s, buf, sizeof(buf), 0);
        if (k <= 0) { Log("CONN closed before a full request"); closesocket(s); return 0; }
        req.append(buf, k);
    }
    size_t e1 = req.find(' '), e2 = req.find(' ', e1 + 1);
    if (e1 == std::string::npos || e2 == std::string::npos) { closesocket(s); return 0; }
    std::string method = req.substr(0, e1), target = req.substr(e1 + 1, e2 - e1 - 1);
    if (target.compare(0, 6, "/__log") == 0) {          // diagnostics beacon from the page's JavaScript
        Log("JS  %s", UrlDecode(target.size() > 7 ? target.substr(7) : "").c_str());
        SendSimple(s, "204 No Content"); closesocket(s); return 0;
    }
    size_t q = target.find_first_of("?#"); if (q != std::string::npos) target.resize(q);
    Log("REQ %s %s", method.c_str(), target.c_str());
    bool head = (method == "HEAD");
    if (method != "GET" && !head) { SendSimple(s, "405 Method Not Allowed"); closesocket(s); return 0; }

    // Range header (Virtools may stream files)
    long long rs = -1, re = -1;
    size_t rp = req.find("\r\nRange: bytes=");
    if (rp == std::string::npos) rp = req.find("\r\nrange: bytes=");
    if (rp != std::string::npos) sscanf(req.c_str() + rp + 15, "%lld-%lld", &rs, &re);

    if (target == "/__player.html") {
        char h[256];
        int n = sprintf(h, "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %d\r\n"
                           "Cache-Control: no-store\r\nConnection: close\r\n\r\n", (int)g_pageUtf8.size());
        SendAll(s, h, n); if (!head) SendAll(s, g_pageUtf8.data(), (int)g_pageUtf8.size());
        closesocket(s); return 0;
    }

    std::wstring rel = FromUtf8(UrlDecode(target));
    for (auto& c : rel) if (c == L'/') c = L'\\';
    if (rel.find(L"..") != std::wstring::npos) { SendSimple(s, "403 Forbidden"); closesocket(s); return 0; }
    std::wstring full = g_root + rel;
    HANDLE f = CreateFileW(full.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    LARGE_INTEGER sz;
    if (f == INVALID_HANDLE_VALUE || !GetFileSizeEx(f, &sz) || (GetFileAttributesW(full.c_str()) & FILE_ATTRIBUTE_DIRECTORY)) {
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        Log("404 %s", ToUtf8(full).c_str());
        SendSimple(s, "404 Not Found", "not found");
        closesocket(s); return 0;
    }
    long long total = sz.QuadPart, from = 0, to = total - 1; bool partial = false;
    if (rs >= 0 && rs < total) { from = rs; if (re >= rs && re < total) to = re; partial = true; }
    long long len = to - from + 1; if (len < 0) len = 0;

    char h[512];
    int n = partial
        ? sprintf(h, "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes %lld-%lld/%lld\r\n", from, to, total)
        : sprintf(h, "HTTP/1.1 200 OK\r\n");
    n += sprintf(h + n, "Content-Type: %s\r\nContent-Length: %lld\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n",
                 MimeFor(full), len);
    SendAll(s, h, n);
    if (!head) {
        LARGE_INTEGER off; off.QuadPart = from; SetFilePointerEx(f, off, nullptr, FILE_BEGIN);
        std::vector<char> chunk(64 * 1024); long long left = len;
        while (left > 0) {
            DWORD want = (DWORD)(left < (long long)chunk.size() ? left : chunk.size()), got = 0;
            if (!ReadFile(f, chunk.data(), want, &got, nullptr) || !got) break;
            SendAll(s, chunk.data(), (int)got); left -= got;
        }
    }
    CloseHandle(f); closesocket(s); return 0;
}

static DWORD WINAPI AcceptThread(LPVOID) {
    for (;;) {
        SOCKET c = accept(g_listen, nullptr, nullptr);
        if (c == INVALID_SOCKET) return 0;
        HANDLE t = CreateThread(nullptr, 0, ClientThread, (LPVOID)(UINT_PTR)c, 0, nullptr);
        if (t) CloseHandle(t); else closesocket(c);
    }
}

static bool StartServer() {
    if (g_listen != INVALID_SOCKET) return true;
    WSADATA wd; if (WSAStartup(MAKEWORD(2, 2), &wd)) return false;
    g_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
    if (bind(g_listen, (sockaddr*)&a, sizeof(a)) || listen(g_listen, 16)) return false;
    int len = sizeof(a); getsockname(g_listen, (sockaddr*)&a, &len);
    g_port = ntohs(a.sin_port);
    HANDLE t = CreateThread(nullptr, 0, AcceptThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    return true;
}

// ---------------------------------------------------------------- html mode
// Decide which folder to serve and where the opened file sits inside it.
static std::wstring PrepareServedFile(const std::wstring& file) {
    std::wstring dir = file; wchar_t tmp[MAX_PATH];
    wcsncpy(tmp, file.c_str(), MAX_PATH); PathRemoveFileSpecW(tmp); dir = tmp;
    std::wstring root = dir;
    if (!g_cfg.serverRoot.empty()) {
        std::wstring r = g_cfg.serverRoot;
        while (!r.empty() && (r.back() == L'\\' || r.back() == L'/')) r.pop_back();
        if (_wcsnicmp(file.c_str(), r.c_str(), r.size()) == 0 &&
            (file.size() > r.size() && file[r.size()] == L'\\')) root = r;
    }
    g_root = root;
    return file.substr(root.size() + 1);   // relative path inside root
}

static std::string BuildPageUtf8(const std::wstring& src) {
    std::wstring clsid = g_cfg.control;
    if (!clsid.empty() && clsid[0] != L'{') {
        CLSID c; if (SUCCEEDED(CLSIDFromProgID(clsid.c_str(), &c))) {
            wchar_t b[64]; StringFromGUID2(c, b, 64); clsid = b;
        }
    }
    // No DOCTYPE on purpose: quirks mode keeps height:100% working on the <object>.
    std::wstring diag;
    if (g_cfg.debug) diag =
        L"<script>"
        L"function rep(m){try{(new Image()).src='/__log?'+encodeURIComponent(m)+'&t='+(new Date()).getTime();}catch(e){}}"
        L"window.onerror=function(m,u,l){rep('JSERR '+m+' line '+l);return true;};"
        L"rep('page start; docMode='+document.documentMode+'; href='+location.href+'; ua='+navigator.userAgent);"
        L"function chk(tag){var o=document.getElementById('vplayer');"
        L"if(!o){rep(tag+': object element missing');return;}"
        L"var r='?';try{r=o.readyState;}catch(e){r='err '+e.message;}"
        L"var has='no';try{has=o.object?'yes':'no';}catch(e){has='err '+e.message;}"
        L"var sp='?';try{sp=o.src;}catch(e){sp='err '+e.message;}"
        L"rep(tag+': readyState='+r+' hasObject='+has+' src='+sp);}"
        L"window.onload=function(){chk('onload');setTimeout(function(){chk('+3s');},3000);};"
        L"</script>";
    std::wstring html =
        L"<html><head><meta http-equiv='X-UA-Compatible' content='IE=edge'>"
        L"<style>html,body{margin:0;padding:0;width:100%;height:100%;overflow:hidden;background:#000}"
        L"object{width:100%;height:100%}</style>" + diag + L"</head><body>"
        L"<object id='vplayer' classid='clsid:" + clsid.substr(1, clsid.size() - 2) +
        L"' width='100%' height='100%'><param name='src' value='" + src + L"'>" +
        g_cfg.extraParams + L"</object></body></html>";
    return ToUtf8(html);
}

// Old behaviour (UseServer=0): file:// page with a Mark of the Web. By default it is written
// next to the game file so relative asset paths line up; falls back to %TEMP%.
static std::wstring g_pagePath;
static std::wstring WriteHtmlFile(const std::wstring& src, const std::wstring& gameDir) {
    std::string body = "\xEF\xBB\xBF<!-- saved from url=(0014)about:internet -->\r\n" + BuildPageUtf8(src);
    std::wstring path;
    FILE* f = nullptr;
    if (g_cfg.pageBeside && !gameDir.empty()) {
        path = gameDir + L"\\__VirtoolsHost_page.html";
        f = _wfopen(path.c_str(), L"wb");
    }
    if (!f) {
        wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
        path = std::wstring(tmp) + L"VirtoolsHost_page.html";
        f = _wfopen(path.c_str(), L"wb");
    }
    if (!f) return L"";
    fwrite(body.data(), 1, body.size(), f); fclose(f);
    g_pagePath = path;
    return path;
}

// ---------------------------------------------------------------- open a file
static void OpenFile(const std::wstring& file) {
    if (g_cfg.control.empty()) {
        Fail(L"No player control configured.\nEdit VirtoolsHost.ini and set [Player] Control= to the "
             L"ProgID or {CLSID} of your Virtools/3DVIA player.");
        return;
    }
    DestroyHost();

    std::wstring ref = file;
    if (g_cfg.fileUrl || g_cfg.htmlMode) {
        wchar_t url[2048]; DWORD n = 2048;
        if (SUCCEEDED(UrlCreateFromPathW(file.c_str(), url, &n, 0))) ref = url;
    }

    RECT rc; GetClientRect(g_main, &rc);
    const wchar_t* text = g_cfg.htmlMode ? L"Shell.Explorer.2" : g_cfg.control.c_str();
    g_host = CreateWindowExW(0, L"AtlAxWin", text, WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                             0, 0, rc.right, rc.bottom, g_main, nullptr, g_inst, nullptr);
    if (!g_host) { Fail(L"Could not create the control host window."); return; }

    IUnknown* unk = nullptr;
    HRESULT hr = pAtlAxGetControl(g_host, &unk);
    if (FAILED(hr) || !unk) {
        DestroyHost();
        Fail(L"The ActiveX control could not be created.\n\nCheck that the OCX is registered with the "
             L"32-bit regsvr32 (SysWOW64) and that the Control= value in the ini is correct.", hr);
        return;
    }
    IDispatch* disp = nullptr;
    unk->QueryInterface(IID_IDispatch, (void**)&disp);
    unk->Release();
    if (!disp) { DestroyHost(); Fail(L"The control does not expose IDispatch."); return; }

    if (g_cfg.htmlMode) {
        std::wstring navUrl;
        if (g_cfg.useServer) {
            if (!StartServer()) { Fail(L"Could not start the local HTTP server."); disp->Release(); return; }
            std::wstring rel = PrepareServedFile(file);
            char port[16]; sprintf(port, "%d", g_port);
            std::wstring base = L"http://" + g_cfg.serverHost + L":" + FromUtf8(port);
            g_pageUtf8 = BuildPageUtf8(base + L"/" + FromUtf8(UrlEncodePath(rel)));
            navUrl = base + L"/__player.html";
        } else {
            wchar_t gd[MAX_PATH]; wcsncpy(gd, file.c_str(), MAX_PATH); gd[MAX_PATH - 1] = 0;
            PathRemoveFileSpecW(gd);
            std::wstring page = WriteHtmlFile(ref, gd);  // ref is a file:/// URL in html mode
            wchar_t u[2048]; DWORD n = 2048;
            UrlCreateFromPathW(page.c_str(), u, &n, 0);
            navUrl = u;
        }
        Log("NAVIGATE %s", ToUtf8(navUrl).c_str());
        VARIANT v; VariantInit(&v);
        v.vt = VT_BSTR; v.bstrVal = SysAllocString(navUrl.c_str());
        hr = DispCall(disp, L"Navigate", DISPATCH_METHOD, &v, 1);
        VariantClear(&v);
        if (FAILED(hr)) Fail(L"Navigate failed.", hr);
    } else {
        // try each configured property name until one is accepted
        std::wstring list = g_cfg.property + L",";
        size_t pos = 0; bool ok = false;
        while (!ok && (pos = list.find(L',', 0)) != std::wstring::npos) {
            std::wstring name = list.substr(0, pos); list.erase(0, pos + 1);
            if (name.empty()) continue;
            ok = SUCCEEDED(SetStringProp(disp, name.c_str(), ref));
        }
        if (!ok) Fail(L"None of the configured property names ([Player] Property=) were accepted.\n"
                      L"Try HtmlMode=1, or inspect the control's type library with OleView to find "
                      L"the right property name.");
    }
    disp->Release();

    std::wstring title = L"VirtoolsHost - "; title += PathFindFileNameW(file.c_str());
    SetWindowTextW(g_main, title.c_str());
    Layout();
}

static void DoOpenDialog() {
    wchar_t buf[MAX_PATH] = L"";
    OPENFILENAMEW o = { sizeof(o) };
    o.hwndOwner = g_main;
    o.lpstrFilter = L"Virtools files (*.cmo;*.vmo;*.nmo)\0*.cmo;*.vmo;*.nmo\0All files\0*.*\0";
    o.lpstrFile = buf; o.nMaxFile = MAX_PATH;
    o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&o)) OpenFile(buf);
}

// ---------------------------------------------------------------- fullscreen
static void ToggleFullscreen() {
    if (!g_full) {
        g_prevStyle = GetWindowLongW(g_main, GWL_STYLE);
        GetWindowPlacement(g_main, &g_prevPlace);
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoW(MonitorFromWindow(g_main, MONITOR_DEFAULTTONEAREST), &mi);
        SetMenu(g_main, nullptr);
        SetWindowLongW(g_main, GWL_STYLE, g_prevStyle & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(g_main, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    } else {
        SetWindowLongW(g_main, GWL_STYLE, g_prevStyle);
        SetMenu(g_main, g_menu);
        SetWindowPlacement(g_main, &g_prevPlace);
        SetWindowPos(g_main, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    g_full = !g_full;
    Layout();
}

// ---------------------------------------------------------------- window proc
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_SIZE: Layout(); return 0;
    case WM_DROPFILES: {
        wchar_t p[MAX_PATH];
        if (DragQueryFileW((HDROP)w, 0, p, MAX_PATH)) OpenFile(p);
        DragFinish((HDROP)w); return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case ID_FILE_OPEN: DoOpenDialog(); break;
        case ID_FILE_EXIT: DestroyWindow(h); break;
        case ID_VIEW_FULL: ToggleFullscreen(); break;
        }
        return 0;
    case WM_KEYDOWN:
        if (w == VK_F11) ToggleFullscreen();
        if (w == VK_ESCAPE && g_full) ToggleFullscreen();
        return 0;
    case WM_SETFOCUS: if (g_host) SetFocus(g_host); return 0;
    case WM_DESTROY: DestroyHost(); if (!g_pagePath.empty()) DeleteFileW(g_pagePath.c_str()); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// ---------------------------------------------------------------- entry
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int show) {
    g_inst = inst;
    OleInitialize(nullptr);

    HMODULE atl = LoadLibraryW(L"atl.dll");
    PFN_AtlAxWinInit init = atl ? (PFN_AtlAxWinInit)GetProcAddress(atl, "AtlAxWinInit") : nullptr;
    pAtlAxGetControl      = atl ? (PFN_AtlAxGetControl)GetProcAddress(atl, "AtlAxGetControl") : nullptr;
    if (!init || !pAtlAxGetControl || !init()) {
        MessageBoxW(nullptr, L"Could not initialise atl.dll (ActiveX container).", L"VirtoolsHost", MB_ICONERROR);
        return 1;
    }
    LoadConfig();

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc; wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"VirtoolsHostWnd";
    wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    RegisterClassW(&wc);

    g_menu = CreateMenu();
    HMENU file = CreatePopupMenu();
    AppendMenuW(file, MF_STRING, ID_FILE_OPEN, L"&Open...");
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, ID_FILE_EXIT, L"E&xit");
    HMENU view = CreatePopupMenu();
    AppendMenuW(view, MF_STRING, ID_VIEW_FULL, L"&Full screen\tF11");
    AppendMenuW(g_menu, MF_POPUP, (UINT_PTR)file, L"&File");
    AppendMenuW(g_menu, MF_POPUP, (UINT_PTR)view, L"&View");

    g_main = CreateWindowExW(WS_EX_ACCEPTFILES, L"VirtoolsHostWnd", L"VirtoolsHost",
                             WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                             1024, 768, nullptr, g_menu, inst, nullptr);
    DragAcceptFiles(g_main, TRUE);
    ShowWindow(g_main, show);

    int argc = 0; LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 1) OpenFile(argv[1]);
    if (argv) LocalFree(argv);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        // F11 / Esc while the control has focus
        if (msg.message == WM_KEYDOWN && (msg.wParam == VK_F11 || (msg.wParam == VK_ESCAPE && g_full))) {
            ToggleFullscreen(); continue;
        }
        TranslateMessage(&msg); DispatchMessageW(&msg);
    }
    OleUninitialize();
    return (int)msg.wParam;
}
