/**
 * Word.exe — portable Word window (v6): a real app, never a browser.
 *
 * One file, zero installation, well under 1 MB. The app runs inside the
 * Windows WebView2 runtime (the engine Windows 10/11 itself ships with) in
 * a genuine native window titled "Word" with its own taskbar icon — no
 * browser window, no Edge chrome, no fallback to any browser, ever.
 *
 * v7 fixed the one-time self-setup: Microsoft retired the fwlink that v6
 * used, so the bootstrapper download silently turned into a Bing HTML page
 * and every setup failed. The setup now downloads Microsoft's full offline
 * Evergreen installer directly (hash-pinned to the official checksum, with
 * the right build per Windows version: the current runtime on Windows 10+,
 * runtime 109 on Windows 7/8.1), verifies it byte-for-byte, installs it
 * silently (Microsoft's visible installer UI as fallback, UAC when the
 * machine needs admin) and then simply opens.
 *
 * v8 makes every remaining failure self-diagnosing and more survivable:
 *   - the installer matches the machine's architecture (x64 / ARM64), and
 *     installer exit codes 3010/1641 ("success, reboot pending") count as
 *     success instead of failure
 *   - after installing, Word waits for the runtime to actually register
 *     (up to 15 s) before starting, so slow installs no longer look broken
 *   - every failure dialog carries a build stamp plus exact stage, error
 *     code, Windows version, architecture, registry runtime state and any
 *     EdgeUpdate policy that blocks installs - a screenshot is enough to
 *     diagnose a machine remotely
 *   - a broken or blocked loader file (%LOCALAPPDATA%\Word\bin) is its own
 *     stage and is re-materialized on Retry instead of dead-ending
 * Nothing browser-shaped exists in this build: every remaining failure ends
 * in a plain error dialog with Retry. No browser is ever opened.
 *
 * Local AI bridge: the app's AI runs on one fixed backend (NVIDIA Nemotron
 * on NVIDIA's NIM gateway), and that gateway refuses browser calls from any
 * origin outside NVIDIA's own — so this exe hosts a tiny loopback relay the
 * page fetches instead (http://127.0.0.1:8791/v1/chat/completions, ports
 * 8791-8799):
 *
 *   - the relay injects the API key (compiled in here, never shipped in the
 *     web bundle) and streams the upstream response straight through
 *   - the page probes /ai/health once and routes AI traffic to the bridge;
 *     without the exe running, the app says AI is unavailable instead of
 *     failing on a network error
 *   - the WebView2Loader.dll (~190 KB) is embedded in this exe as a
 *     resource and written to %LOCALAPPDATA%\Word\bin on first launch
 *   - the start page (also embedded) shows "Starting Word...", checks the
 *     connection against the app origin and opens the editor when online;
 *     offline it shows a clear error card with Try again — inside the
 *     same Word window
 *
 * Build (cross-compile from Linux CI):
 *   x86_64-w64-mingw32-windres --use-temp-file word.rc wordres.o
 *   x86_64-w64-mingw32-gcc -Os -s -mwindows -o Word.exe word.c wordres.o \
 *     -Isdk -lshell32 -ladvapi32 -lole32 -lgdi32 -lws2_32 -lwinhttp -lbcrypt -lurlmon -static
 *
 * Resources (word.rc): 1 = ICON, 2 = WebView2Loader.dll, 3 = start.html
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

/* registry diagnostics use RegGetValueW (Vista+); every supported target
   (Win7+) has it, but the headers only declare it when this is set */
#ifdef _WIN32_WINNT
#undef _WIN32_WINNT
#endif
#define _WIN32_WINNT 0x0601
#ifdef WINVER
#undef WINVER
#endif
#define WINVER 0x0601

#define COBJMACROS
#define CINTERFACE

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <winhttp.h>
#include <urlmon.h>
#include <bcrypt.h>
#include "WebView2.h"
#include <wchar.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>

/* older mingw headers may not carry the TLS 1.2 flag */
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1 0x00000080
#endif
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_1
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_1 0x00000200
#endif
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 0x00000800
#endif

/** where the loader dll, the start page and the WebView2 user-data folders live */
static const wchar_t APP_DIR[] = L"Word";

/** resource ids in word.rc */
#define RES_ICON      1
#define RES_LOADER_DLL 2
#define RES_START_PAGE 3

/* window size the editor feels right at */
#define WIN_W 1280
#define WIN_H 832

/* ------------------------------------------------------------------ */
/* AI bridge: the fixed backend's local relay                          */

/** the API key the bridge puts on the wire (never shipped in the web
 *  bundle; the page's own key field is a placeholder this ignores) */
static const char NVIDIA_API_KEY[] =
    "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";

/** the one fixed model (must match the ai-provider fixed config) */
static const char NVIDIA_MODEL[] = "nvidia/nemotron-3.5-super-vl-120b-a12b";

/** upstream gateway (OpenAI-compatible NIM endpoint) */
static const wchar_t NVIDIA_HOST[] = L"integrate.api.nvidia.com";
static const wchar_t NVIDIA_CHAT_PATH[] = L"/v1/chat/completions";

/* ports the web app probes (keep in sync with web-shim.ts AI_BRIDGE_PORTS) */
#define BRIDGE_PORT_FIRST 8791
#define BRIDGE_PORT_LAST 8799

/* request limits: AI turn bodies carry document context, allow generous space */
#define REQ_HEAD_MAX 32768
#define REQ_BODY_MAX (16u * 1024u * 1024u)
#define BRIDGE_MAX_CONNECTIONS 12

/* ------------------------------------------------------------------ */
/* one-time runtime setup (v6): Word installs its own WebView2 runtime */

/* Microsoft's own offline Evergreen installers, pinned to the official
 * checksums (x64 and ARM64 from Microsoft's own winget manifest for the
 * current runtime, Windows 7/8.1 x64 build from the Update Catalog). The
 * old fwlink bootstrapper now redirects to bing.com — which is why v6
 * setups failed everywhere — these direct URLs are what Microsoft itself
 * ships. The x64 installer is verified byte-for-byte to be the exact file
 * Microsoft publishes today (hash confirmed against the downloaded file).
 * Each GUID URL serves one immutable build, so a pin cannot rot silently:
 * a mismatch is reported as its own failure stage. */
static const wchar_t WVR_URL_X64[] =
    L"https://msedge.sf.dl.delivery.mp.microsoft.com/filestreamingservice/files/"
    L"63f7af19-5d22-43ab-af18-239a7b23b84c/MicrosoftEdgeWebView2RuntimeInstallerX64.exe";
static const char WVR_SHA_X64[] =
    "47BC51387AFF95C1275CE38CFBBB5FBAB99B43B33214049877BBCDBCC7A970D5";
static const wchar_t WVR_URL_ARM64[] =
    L"https://msedge.sf.dl.delivery.mp.microsoft.com/filestreamingservice/files/"
    L"316cbab7-6ae8-4e78-adc2-3ea328af117b/MicrosoftEdgeWebView2RuntimeInstallerARM64.exe";
static const char WVR_SHA_ARM64[] =
    "466691372C76A980D1803F2360906835443D2A65438D0F7B2F0D4A66CB2375AD";
static const wchar_t WVR_URL_WIN7[] =
    L"https://catalog.s.download.windowsupdate.com/c/msdownload/update/software/updt/2023/09/"
    L"microsoftedgestandaloneinstallerx64_1c890b4b8dd6b7c93da98ebdc08ecdc5e30e50cb.exe";
static const char WVR_SHA_WIN7[] =
    "EAC95C8095EC5F9971EADE9827D8FB67FD251F5C16E702B5312D31067E39119B";

/** the runtime's EdgeUpdate product GUID, used for registry diagnostics */
static const wchar_t WVR_GUID[] = L"{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}";

/** the installer file lands here (deleted again after a successful install) */
static const wchar_t SETUP_EXE[] = L"WebView2RuntimeInstaller.exe";

/* status updates posted from the setup worker to the UI thread */
#define WM_APP_SETSTATUS (WM_APP + 0)
#define WM_APP_SETUP_DONE (WM_APP + 1)
#define WM_APP_SETUP_RETRY (WM_APP + 2)

/** why the setup gave up (reported in the error dialog, so a screenshot is
 *  enough to diagnose a machine remotely) */
#define SETUP_FAIL_DOWNLOAD 1
#define SETUP_FAIL_VERIFY 2
#define SETUP_FAIL_INSTALL 3
#define SETUP_FAIL_LOADER 4
#define SETUP_FAIL_ENV 5
#define SETUP_FAIL_NOSUPPORT 6
static int g_failStage = 0;
static DWORD g_failCode = 0;
static HRESULT g_envHr = 0;   /* HRESULT behind a WebView2 callback failure */
static BOOL g_envTimeout = FALSE; /* the 30 s watchdog fired */
static unsigned g_attempt = 0;

/* diagnostics shown in every failure dialog: a screenshot of it is enough
 * to tell exactly which build failed where and why on a given machine */
static wchar_t g_diag[1024];
static wchar_t g_build[64];               /* __DATE__ __TIME__ of this exe */
static wchar_t g_osVer[96];               /* real Windows version (RtlGetVersion) */
static const wchar_t *g_archName = L"x64";
static DWORD g_archId = 9;                /* GetNativeSystemInfo arch */
static wchar_t g_regMachine[80] = L"none";  /* per-machine runtime pv */
static wchar_t g_regUser[80] = L"none";     /* per-user runtime pv */
static BOOL g_policyBlock = FALSE;        /* DoNotUpdateToEdgeWithChromium */
static DWORD g_loaderErr = 0;             /* LoadLibrary failure code */

/** append one line to the running diagnostics text (best effort, bounded) */
static void diagf(const wchar_t *fmt, ...) {
    va_list ap;
    size_t len;
    int n;
    len = wcslen(g_diag);
    if (len >= 1000) return;
    va_start(ap, fmt);
    n = _vsnwprintf(g_diag + len, 1023 - len, fmt, ap);
    va_end(ap);
    if (n < 0) {
        /* truncated: close the buffer where it stopped */
        len = 1000;
        g_diag[len] = L'.';
        g_diag[len + 1] = L'\0';
        return;
    }
    len = wcslen(g_diag);
    if (len > 0 && g_diag[len - 1] != L'\n' && len < 1022) {
        g_diag[len] = L'\n';
        g_diag[len + 1] = L'\0';
    }
}

/** append a formatted fragment to a bounded text buffer (for the dialog) */
static void appf(wchar_t *buf, size_t cap, size_t *off, const wchar_t *fmt, ...) {
    va_list ap;
    int n;
    if (*off + 1 >= cap) return;
    va_start(ap, fmt);
    n = _vsnwprintf(buf + *off, cap - *off - 1, fmt, ap);
    va_end(ap);
    if (n < 0) {
        *off = cap - 1;
    } else {
        *off += (size_t)n;
        if (*off > cap - 1) *off = cap - 1;
    }
    buf[*off] = L'\0';
}

#define STATUS_MAX 384
static wchar_t g_statusText[STATUS_MAX]; /* drawn in the window until the editor covers it */
static BOOL g_setupRunning = FALSE;      /* one setup worker at a time */

static const wchar_t SETUP_STATUS_START[] =
    L"Setting up Word...\n\nOne-time setup: Word will download and install a Windows component it "
    L"needs (a few hundred MB). No browser is used.";
static const wchar_t SETUP_STATUS_DOWNLOAD[] =
    L"Setting up Word (1 of 3)...\n\nDownloading a Windows component Word needs (one time, a few "
    L"hundred MB).";
static const wchar_t SETUP_STATUS_INSTALL[] =
    L"Setting up Word (2 of 3)...\n\nInstalling. This can take a couple of minutes; Windows may ask "
    L"for permission once.";

static volatile LONG g_bridgeConnections = 0;

/* ------------------------------------------------------------------ */
/* globals                                                             */

static HWND g_hwnd = NULL;
static ICoreWebView2Environment *g_env = NULL;
static ICoreWebView2Controller *g_controller = NULL;
static ICoreWebView2 *g_webview = NULL;
static wchar_t *g_startHtmlW = NULL; /* widened start page, process-lifetime */

/** the loader export, kept global so the environment can be retried from the
 *  completion callback (a corrupt user-data folder is retried on a fresh one) */
typedef HRESULT(STDAPICALLTYPE *CreateEnvFn)(PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions *,
                                             ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *);
static CreateEnvFn g_createEnv = NULL;
static wchar_t g_dataDir[MAX_PATH]; /* WebView2 user-data folder, may be swapped for the retry */
static int g_envAttempts = 0;       /* 1 = first try, 2 = retry on a fresh profile */
static BOOL g_errorShown = FALSE;   /* only one failure dialog, whatever races */

static ICoreWebView2CreateCoreWebView2ControllerCompletedHandler g_controllerHandlerObj;
static ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler g_envHandlerObj;

/** the embedded WebView2Loader.dll module (kept global so setup and the
 *  failure dialog can re-check what Windows reports about the runtime) */
static HMODULE g_loaderMod = NULL;
static wchar_t g_loaderPath[MAX_PATH]; /* where the loader dll was written */

/* ------------------------------------------------------------------ */
/* environment diagnostics: what Windows itself says about the machine */

/** ask the loader (and therefore Windows) for the usable runtime version;
 *  TRUE when a runtime is installed and usable right now */
static BOOL runtimeVersionText(wchar_t *out, DWORD cap) {
    typedef HRESULT(STDAPICALLTYPE *GetVersionFn)(PCWSTR, LPWSTR *);
    GetVersionFn getVer;
    LPWSTR version = NULL;
    BOOL present = FALSE;

    if (out != NULL && cap > 0) out[0] = L'\0';
    if (g_loaderMod == NULL) return FALSE;
    getVer = (GetVersionFn)(void *)GetProcAddress(
        g_loaderMod, "GetAvailableCoreWebView2BrowserVersionString");
    if (getVer == NULL) return FALSE;
    if (SUCCEEDED(getVer(NULL, &version)) && version != NULL && version[0] != L'\0') {
        present = TRUE;
        if (out != NULL && cap > 0) lstrcpynW(out, version, (int)cap);
    }
    if (version != NULL) CoTaskMemFree(version);
    return present;
}

/** TRUE when Windows is 10 or newer (runtime 109 is the last one for 7/8.1);
 *  also records the true (manifest-independent) version for the dialog */
static BOOL windowsAtLeast10(void) {
    typedef struct {
        ULONG size;
        ULONG major;
        ULONG minor;
        ULONG build;
        ULONG platform;
        wchar_t csd[128];
    } OsInfo;
    typedef LONG(WINAPI *RtlGetVersionFn)(OsInfo *);
    RtlGetVersionFn fn;
    OsInfo info;

    fn = (RtlGetVersionFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    if (fn == NULL) {
        lstrcpynW(g_osVer, L"Windows (version unknown)", 96);
        return TRUE; /* assume a modern Windows */
    }
    ZeroMemory(&info, sizeof info);
    info.size = sizeof info;
    if (fn(&info) != 0) {
        lstrcpynW(g_osVer, L"Windows (version unknown)", 96);
        return TRUE;
    }
    swprintf(g_osVer, 96, L"Windows %lu.%lu build %lu", (unsigned long)info.major,
             (unsigned long)info.minor, (unsigned long)info.build);
    return info.major >= 10;
}

/** remember the real CPU architecture (x64 exe, but may run under emulation) */
static void detectArch(void) {
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    g_archId = si.wProcessorArchitecture;
    switch (g_archId) {
        case PROCESSOR_ARCHITECTURE_AMD64: g_archName = L"x64"; break;
        case PROCESSOR_ARCHITECTURE_ARM64: g_archName = L"ARM64"; break;
        case PROCESSOR_ARCHITECTURE_INTEL: g_archName = L"x86"; break;
        case PROCESSOR_ARCHITECTURE_IA64: g_archName = L"Itanium"; break;
        default: g_archName = L"unknown"; break;
    }
}

/** read what the EdgeUpdate registry says about installed runtimes and any
 *  policy that blocks installing/updating the WebView2 runtime; these keys
 *  are what Microsoft documents for exactly this purpose */
static void readRuntimeRegistry(void) {
    wchar_t sub[160];
    wchar_t pv[80];
    DWORD cb;
    DWORD policy = 0, cbPolicy = sizeof policy;
    BOOL haveMachine = FALSE, haveUser = FALSE;

    /* per-machine: the runtime registers under the 32-bit node on x64 Windows */
    swprintf(sub, 160, L"SOFTWARE\\WOW6432Node\\Microsoft\\EdgeUpdate\\Clients\\%s", WVR_GUID);
    cb = sizeof pv;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, sub, L"pv", RRF_RT_REG_SZ, NULL, pv, &cb) == ERROR_SUCCESS &&
        pv[0] != L'\0' && lstrcmpW(pv, L"0.0.0.0") != 0) {
        lstrcpynW(g_regMachine, pv, 80);
        haveMachine = TRUE;
    }
    if (!haveMachine) {
        swprintf(sub, 160, L"SOFTWARE\\Microsoft\\EdgeUpdate\\Clients\\%s", WVR_GUID);
        cb = sizeof pv;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, sub, L"pv", RRF_RT_REG_SZ, NULL, pv, &cb) ==
                ERROR_SUCCESS &&
            pv[0] != L'\0' && lstrcmpW(pv, L"0.0.0.0") != 0) {
            lstrcpynW(g_regMachine, pv, 80);
            haveMachine = TRUE;
        }
    }
    if (!haveMachine) lstrcpynW(g_regMachine, L"none", 80);

    /* per-user installs register under HKCU */
    swprintf(sub, 160, L"Software\\Microsoft\\EdgeUpdate\\Clients\\%s", WVR_GUID);
    cb = sizeof pv;
    if (RegGetValueW(HKEY_CURRENT_USER, sub, L"pv", RRF_RT_REG_SZ, NULL, pv, &cb) == ERROR_SUCCESS &&
        pv[0] != L'\0' && lstrcmpW(pv, L"0.0.0.0") != 0) {
        lstrcpynW(g_regUser, pv, 80);
        haveUser = TRUE;
    }
    if (!haveUser) lstrcpynW(g_regUser, L"none", 80);

    /* policy: group policy can forbid installing/updating Edge + WebView2 */
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\EdgeUpdate",
                     L"DoNotUpdateToEdgeWithChromium", RRF_RT_REG_DWORD, NULL, &policy,
                     &cbPolicy) == ERROR_SUCCESS &&
        policy == 1) {
        g_policyBlock = TRUE;
    }
    cbPolicy = sizeof policy;
    if (!g_policyBlock &&
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Policies\\Microsoft\\EdgeUpdate",
                     L"DoNotUpdateToEdgeWithChromium", RRF_RT_REG_DWORD, NULL, &policy,
                     &cbPolicy) == ERROR_SUCCESS &&
        policy == 1) {
        g_policyBlock = TRUE;
    }
}

/** a human hint for the installer exit codes that actually occur in the wild */
static const wchar_t *installerHint(DWORD code) {
    switch (code) {
        case 216: /* ERROR_EXE_MACHINE_TYPE_MISMATCH */
            return L"The installer does not match this Windows architecture.";
        case 1223: /* ERROR_CANCELLED */
            return L"The Windows permission prompt (UAC) was declined or never confirmed.";
        case 740: /* ERROR_ELEVATION_REQUIRED */
            return L"Admin approval is required; approve the prompt once.";
        case 1168: /* ERROR_NOT_FOUND, common EdgeUpdate failure */
            return L"Microsoft's EdgeUpdate service could not process the install; a Windows "
                    L"restart often clears this.";
        case 1602:
            return L"The installer was cancelled inside Windows Installer.";
        case 1603:
            return L"Windows Installer refused the install (disk space or permissions).";
        case 87:
            return L"The installer rejected the command line.";
        default:
            return L"";
    }
}

/** write an embedded RCDATA resource to path; TRUE on success */
static BOOL writeResource(int id, const wchar_t *path);

/** write the embedded loader dll to %LOCALAPPDATA%\Word\bin and load it;
 *  sets g_createEnv on success. Called at startup and re-run on every
 *  Retry, so an AV-quarantined or truncated file can heal itself. */
static BOOL ensureLoader(void) {
    DWORD err;

    g_loaderErr = 0;
    if (g_loaderPath[0] == L'\0') return FALSE;
    if (g_loaderMod != NULL) {
        /* already loaded from an earlier attempt */
        if (g_createEnv != NULL) return TRUE;
        FreeLibrary(g_loaderMod);
        g_loaderMod = NULL;
    }
    writeResource(RES_LOADER_DLL, g_loaderPath);
    g_loaderMod = LoadLibraryW(g_loaderPath);
    if (g_loaderMod == NULL) {
        err = GetLastError();
        g_loaderErr = err ? err : (DWORD)-1;
        diagf(L"loader: LoadLibrary failed (error %lu)", (unsigned long)g_loaderErr);
        return FALSE;
    }
    g_createEnv = (CreateEnvFn)(void *)GetProcAddress(
        g_loaderMod, "CreateCoreWebView2EnvironmentWithOptions");
    if (g_createEnv == NULL) {
        diagf(L"loader: missing CreateCoreWebView2EnvironmentWithOptions export");
        g_loaderErr = (DWORD)127;
        return FALSE;
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* hard failure: no browser fallback, just a clear error dialog        */

/** write an embedded RCDATA resource to path; TRUE on success */
static BOOL writeResource(int id, const wchar_t *path) {
    HRSRC res = FindResourceW(NULL, MAKEINTRESOURCEW(id), RT_RCDATA);
    HGLOBAL handle;
    const void *data;
    DWORD size, written;
    BOOL ok = FALSE;
    HANDLE file;
    if (res == NULL) return FALSE;
    handle = LoadResource(NULL, res);
    if (handle == NULL) return FALSE;
    data = LockResource(handle);
    size = SizeofResource(NULL, res);
    if (data == NULL || size == 0) return FALSE;
    file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    ok = WriteFile(file, data, size, &written, NULL) && written == size;
    CloseHandle(file);
    return ok;
}

/** widen an ASCII/UTF-8 byte string (the embedded HTML is ASCII) */
static wchar_t *widenAscii(const char *text, DWORD size) {
    wchar_t *out = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, (size + 1) * sizeof(wchar_t));
    DWORD i;
    if (out == NULL) return NULL;
    for (i = 0; i < size; i++) {
        wchar_t c = (unsigned char)text[i];
        if (c >= 0x80) c = L'?'; /* non-ASCII never occurs in the start page */
        out[i] = c;
    }
    out[size] = L'\0';
    return out;
}

/* ------------------------------------------------------------------ */
/* AI bridge implementation                                            */

/** send a full buffer, partial writes included */
static void sendAll(SOCKET s, const char *buf, int len) {
    while (len > 0) {
        int sent = send(s, buf, len, 0);
        if (sent == SOCKET_ERROR) return;
        buf += sent;
        len -= sent;
    }
}

static const char *statusTextOf(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 413: return "Payload Too Large";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return "Error";
    }
}

/** CORS headers every response carries; the page origin is the GitHub
 *  Pages site and the bridge is loopback-only */
static const char BRIDGE_CORS_HEADERS[] =
    "Access-Control-Allow-Origin: *\r\n"
    "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
    "Access-Control-Allow-Headers: Authorization, Content-Type\r\n";

/** bounded response with a known length (health, models, errors) */
static void sendSimple(SOCKET s, int status, const char *contentType, const char *body,
                       size_t bodyLen) {
    char head[640];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "%s"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n"
                     "Content-Length: %lu\r\n"
                     "\r\n",
                     status, statusTextOf(status), contentType, BRIDGE_CORS_HEADERS,
                     (unsigned long)bodyLen);
    sendAll(s, head, n);
    if (body != NULL && bodyLen > 0) sendAll(s, body, (int)bodyLen);
}

/** streaming response head: no Content-Length — the body is close-delimited,
 *  so SSE chunks flow through as the upstream produces them */
static void sendStreamHead(SOCKET s, int status, const char *contentType) {
    char head[640];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "%s"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     status, statusTextOf(status), contentType, BRIDGE_CORS_HEADERS);
    sendAll(s, head, n);
}

/**
 * Read one HTTP request: head (up to CRLFCRLF) plus a Content-Length body.
 * Returns 0 on success. The body is HeapAlloc'd; the caller frees it.
 */
static int readRequest(SOCKET s, char *method, size_t methodCap, char *target, size_t targetCap,
                       char **bodyOut, size_t *bodyLenOut) {
    char buf[REQ_HEAD_MAX + 1];
    size_t total = 0;
    char carry[REQ_HEAD_MAX];
    size_t carryLen = 0;
    unsigned long contentLen = 0;
    size_t headLen = 0;
    char *headEnd;
    char *sp, *sp2;
    const char *h;
    char *body;
    size_t have;

    *bodyOut = NULL;
    *bodyLenOut = 0;

    /* 1. receive until the head terminator shows up (keep any body bytes) */
    for (;;) {
        int n;
        if (total >= REQ_HEAD_MAX) return -1;
        n = recv(s, buf + total, (int)(REQ_HEAD_MAX - total), 0);
        if (n <= 0) return -1;
        total += (size_t)n;
        buf[total] = '\0';
        headEnd = strstr(buf, "\r\n\r\n");
        if (headEnd != NULL) break;
    }
    headLen = (size_t)(headEnd - buf) + 4;
    carryLen = total - headLen;
    memcpy(carry, buf + headLen, carryLen);
    buf[headLen] = '\0';

    /* 2. request line: METHOD SP TARGET SP VERSION */
    sp = strchr(buf, ' ');
    if (sp == NULL) return -1;
    if ((size_t)(sp - buf) >= methodCap) return -1;
    memcpy(method, buf, (size_t)(sp - buf));
    method[sp - buf] = '\0';
    sp2 = strchr(sp + 1, ' ');
    if (sp2 == NULL) return -1;
    if ((size_t)(sp2 - sp - 1) >= targetCap) return -1;
    memcpy(target, sp + 1, (size_t)(sp2 - sp - 1));
    target[sp2 - sp - 1] = '\0';

    /* 3. Content-Length (case-insensitive header scan) */
    for (h = buf; h != NULL && h < buf + headLen;) {
        const char *eol = strstr(h, "\r\n");
        if (eol == NULL) break;
        if (_strnicmp(h, "content-length:", 15) == 0) {
            contentLen = strtoul(h + 15, NULL, 10);
            break;
        }
        h = eol + 2;
    }
    if (contentLen > REQ_BODY_MAX) return -1;
    if (contentLen == 0) return 0;

    /* 4. assemble the body: buffered carry first, then recv the rest */
    body = (char *)HeapAlloc(GetProcessHeap(), 0, contentLen + 1);
    if (body == NULL) return -1;
    have = carryLen < contentLen ? carryLen : contentLen;
    memcpy(body, carry, have);
    while (have < contentLen) {
        int n = recv(s, body + have, (int)(contentLen - have), 0);
        if (n <= 0) {
            HeapFree(GetProcessHeap(), 0, body);
            return -1;
        }
        have += (size_t)n;
    }
    body[contentLen] = '\0';
    *bodyOut = body;
    *bodyLenOut = contentLen;
    return 0;
}

/** forward one chat-completions call upstream and stream the answer back */
static void proxyChat(SOCKET s, const char *body, size_t bodyLen) {
    HINTERNET session = NULL, connect = NULL, request = NULL;
    int responded = 0;
    char asciiHeaders[768];
    wchar_t wHeaders[768];
    wchar_t contentTypeW[128];
    DWORD ctSize = sizeof contentTypeW;
    char contentType[128] = "application/json";
    DWORD status = 0, statusSize = sizeof status;

    snprintf(asciiHeaders, sizeof asciiHeaders,
             "Content-Type: application/json\r\n"
             "Authorization: Bearer %s\r\n",
             NVIDIA_API_KEY);
    MultiByteToWideChar(CP_UTF8, 0, asciiHeaders, -1, wHeaders, (int)(sizeof wHeaders / sizeof(wchar_t)));

    /* honor the user's proxy setup when one is configured */
    session = WinHttpOpen(L"Word/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session == NULL)
        session = WinHttpOpen(L"Word/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session == NULL) goto fail;
    /* reasoning models think before answering and long generations stream for
       minutes; the receive budget has to survive both */
    WinHttpSetTimeouts(session, 15000, 15000, 120000, 600000);
    connect = WinHttpConnect(session, NVIDIA_HOST, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (connect == NULL) goto fail;
    request = WinHttpOpenRequest(connect, L"POST", NVIDIA_CHAT_PATH, NULL, WINHTTP_NO_REFERER,
                                 WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (request == NULL) goto fail;
    if (!WinHttpSendRequest(request, wHeaders, (DWORD)-1, (LPVOID)body, (DWORD)bodyLen,
                            (DWORD)bodyLen, 0))
        goto fail;
    if (!WinHttpReceiveResponse(request, NULL)) goto fail;
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL,
                             &status, &statusSize, NULL))
        goto fail;
    if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_TYPE, NULL, contentTypeW, &ctSize, NULL)) {
        WideCharToMultiByte(CP_UTF8, 0, contentTypeW, -1, contentType, (int)sizeof contentType,
                            NULL, NULL);
    }
    sendStreamHead(s, (int)status, contentType);
    responded = 1;
    for (;;) {
        DWORD available = 0, readBytes = 0, toRead;
        char chunk[16384];
        if (!WinHttpQueryDataAvailable(request, &available)) break;
        if (available == 0) break;
        toRead = available < sizeof chunk ? available : sizeof chunk;
        if (!WinHttpReadData(request, chunk, toRead, &readBytes) || readBytes == 0) break;
        sendAll(s, chunk, (int)readBytes);
    }
    goto done;

fail:
    if (!responded) {
        static const char errBody[] =
            "{\"error\":{\"message\":\"Word could not reach the AI service\",\"type\":\"bridge_error\"}}";
        sendSimple(s, 502, "application/json", errBody, sizeof errBody - 1);
    }
done:
    if (request != NULL) WinHttpCloseHandle(request);
    if (connect != NULL) WinHttpCloseHandle(connect);
    if (session != NULL) WinHttpCloseHandle(session);
}

/** one HTTP connection, one thread */
static void handleConnection(SOCKET s) {
    char method[16], target[1024];
    char *body = NULL;
    size_t bodyLen = 0;

    if (readRequest(s, method, sizeof method, target, sizeof target, &body, &bodyLen) == 0) {
        if (strcmp(method, "OPTIONS") == 0) {
            /* CORS preflight; also answers Chromium's private-network check */
            char head[] =
                "HTTP/1.1 204 No Content\r\n"
                "Access-Control-Allow-Origin: *\r\n"
                "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                "Access-Control-Allow-Headers: Authorization, Content-Type\r\n"
                "Access-Control-Allow-Private-Network: true\r\n"
                "Access-Control-Max-Age: 86400\r\n"
                "Connection: close\r\n"
                "Content-Length: 0\r\n"
                "\r\n";
            sendAll(s, head, (int)sizeof head - 1);
        } else if (strcmp(method, "GET") == 0 && strcmp(target, "/ai/health") == 0) {
            char health[160];
            int n = snprintf(health, sizeof health,
                             "{\"ok\":true,\"bridge\":\"word\",\"model\":\"%s\"}", NVIDIA_MODEL);
            sendSimple(s, 200, "application/json", health, (size_t)n);
        } else if (strcmp(method, "GET") == 0 && strcmp(target, "/v1/models") == 0) {
            char catalog[256];
            int n = snprintf(catalog, sizeof catalog,
                             "{\"object\":\"list\",\"data\":[{\"id\":\"%s\",\"object\":\"model\","
                             "\"owned_by\":\"nvidia\"}]}",
                             NVIDIA_MODEL);
            sendSimple(s, 200, "application/json", catalog, (size_t)n);
        } else if (strcmp(method, "POST") == 0 && strcmp(target, "/v1/chat/completions") == 0) {
            if (body != NULL && bodyLen > 0) {
                proxyChat(s, body, bodyLen);
            } else {
                static const char errBody[] =
                    "{\"error\":{\"message\":\"empty request body\",\"type\":\"bridge_error\"}}";
                sendSimple(s, 400, "application/json", errBody, sizeof errBody - 1);
            }
        } else {
            static const char errBody[] = "{\"error\":{\"message\":\"not found\"}}";
            sendSimple(s, 404, "application/json", errBody, sizeof errBody - 1);
        }
    }
    if (body != NULL) HeapFree(GetProcessHeap(), 0, body);
    shutdown(s, SD_BOTH);
    closesocket(s);
}

typedef struct {
    SOCKET s;
} ConnArg;

static DWORD WINAPI connectionThread(LPVOID arg) {
    SOCKET s = ((ConnArg *)arg)->s;
    HeapFree(GetProcessHeap(), 0, arg);
    handleConnection(s);
    InterlockedDecrement(&g_bridgeConnections);
    return 0;
}

/** bind the first free port in the probe range, then serve forever */
static DWORD WINAPI bridgeThread(LPVOID arg) {
    WSADATA wsa;
    SOCKET listener = INVALID_SOCKET;
    int port;

    (void)arg;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;
    for (port = BRIDGE_PORT_FIRST; port <= BRIDGE_PORT_LAST; port++) {
        struct sockaddr_in addr;
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return 0;
        ZeroMemory(&addr, sizeof addr);
        addr.sin_family = AF_INET;
        /* loopback only: nothing outside this machine can reach the relay */
        addr.sin_addr.s_addr = htonl(0x7F000001ul);
        addr.sin_port = htons((u_short)port);
        if (bind(s, (struct sockaddr *)&addr, sizeof addr) == 0 && listen(s, 8) == 0) {
            listener = s;
            break;
        }
        closesocket(s);
    }
    if (listener == INVALID_SOCKET) return 0;

    for (;;) {
        ConnArg *conn;
        HANDLE thread;
        SOCKET client = accept(listener, NULL, NULL);
        if (client == INVALID_SOCKET) continue;
        if (InterlockedIncrement(&g_bridgeConnections) > BRIDGE_MAX_CONNECTIONS) {
            InterlockedDecrement(&g_bridgeConnections);
            closesocket(client);
            continue;
        }
        conn = (ConnArg *)HeapAlloc(GetProcessHeap(), 0, sizeof *conn);
        if (conn == NULL) {
            InterlockedDecrement(&g_bridgeConnections);
            closesocket(client);
            continue;
        }
        conn->s = client;
        thread = CreateThread(NULL, 0, connectionThread, conn, 0, NULL);
        if (thread == NULL) {
            InterlockedDecrement(&g_bridgeConnections);
            HeapFree(GetProcessHeap(), 0, conn);
            closesocket(client);
            continue;
        }
        CloseHandle(thread);
    }
}

/* ------------------------------------------------------------------ */
/* hard failure: no browser fallback, just a clear error dialog        */

/** Shown when the WebView2 runtime still cannot be used after the one-time
 *  setup attempted to install it (or when setup itself was impossible).
 *  There is no browser fallback in this build by design — Word opens in its
 *  own app window or it does not open, and nothing here opens a browser
 *  either (v5's OK button did: that link is gone). Returns TRUE when the
 *  user chose Retry — the setup + start sequence then runs again.
 *
 *  The dialog is fully self-diagnosing: build stamp, failure stage, error
 *  code, Windows version, architecture, registry runtime state, blocking
 *  policies and a running log of the setup steps. One screenshot of this
 *  dialog is enough to tell any machine's story. */
static BOOL showRuntimeError(void) {
    static wchar_t text[2048];
    static wchar_t title[96];
    wchar_t ver[80];
    size_t off = 0;
    int choice;
    BOOL haveVer;

    if (g_errorShown) return FALSE;
    g_errorShown = TRUE;
    swprintf(title, 96, L"Word - setup problem (build %s)", g_build);
    haveVer = runtimeVersionText(ver, 80);

    appf(text, 2048, &off,
         L"Word cannot open its document window yet: the Windows component it needs "
         L"(Microsoft's WebView2 Runtime) is not working, and one-time setup could not "
         L"fix it.\n\n");
    switch (g_failStage) {
        case SETUP_FAIL_DOWNLOAD:
            appf(text, 2048, &off,
                 L"Stage: downloading Microsoft's installer failed (error 0x%08X).\n"
                 L"Likely cause: a network, proxy or security program is blocking the "
                 L"download - see the host in the details below.\n",
                 (unsigned)g_failCode);
            break;
        case SETUP_FAIL_VERIFY:
            appf(text, 2048, &off,
                 L"Stage: the downloaded installer did not match Microsoft's official "
                 L"checksum, so Word refused to run it.\n"
                 L"Likely cause: a security program altered or truncated the download. "
                 L"Retry usually fixes this.\n");
            break;
        case SETUP_FAIL_INSTALL:
            appf(text, 2048, &off,
                 L"Stage: Microsoft's installer failed (exit code 0x%08X).%s%s\n",
                 (unsigned)g_failCode, installerHint(g_failCode)[0] ? L" " : L"",
                 installerHint(g_failCode));
            break;
        case SETUP_FAIL_LOADER:
            appf(text, 2048, &off,
                 L"Stage: Word's own helper file (%%LOCALAPPDATA%%\\Word\\bin\\WebView2Loader.dll) "
                 L"could not be written or loaded (error %lu).\n"
                 L"Likely cause: antivirus is blocking new files there. Allow Word, then Retry.\n",
                 (unsigned long)g_loaderErr);
            break;
        case SETUP_FAIL_ENV:
            appf(text, 2048, &off,
                 g_envTimeout ? L"Stage: the WebView2 runtime is installed but did not respond "
                                L"within 30 seconds.\n"
                              : L"Stage: the WebView2 runtime is installed but could not be "
                                L"started (error 0x%08X).\n",
                 (unsigned)g_envHr);
            appf(text, 2048, &off,
                 L"Likely cause: a damaged runtime or profile. Repairing 'Microsoft Edge "
                 L"WebView2 Runtime' in Settings > Apps fixes this.\n");
            break;
        case SETUP_FAIL_NOSUPPORT:
            appf(text, 2048, &off,
                 L"Stage: this build of Word has no installer for %s on %s.\n",
                 g_archName, g_osVer);
            break;
        default:
            appf(text, 2048, &off,
                 L"Stage: WebView2 was reported missing or unusable (error 0x%08X).\n",
                 (unsigned)g_failCode);
            break;
    }

    if (g_diag[0] != L'\0') appf(text, 2048, &off, L"\n%s", g_diag);
    appf(text, 2048, &off, L"\nDetails: %s, %s process. ", g_osVer, g_archName);
    appf(text, 2048, &off, haveVer ? L"Runtime usable: %s. " : L"Runtime usable: none. ", ver);
    appf(text, 2048, &off, L"Registry runtime: machine %s, user %s. ", g_regMachine, g_regUser);
    if (g_policyBlock)
        appf(text, 2048, &off,
             L"A group policy (DoNotUpdateToEdgeWithChromium) blocks installing the WebView2 "
             L"runtime on this machine. ");
    appf(text, 2048, &off,
         L"\n\nClick Retry to run setup again, or Cancel to close Word. Word never opens a "
         L"web browser.");

    choice = MessageBoxW(NULL, text, title, MB_RETRYCANCEL | MB_ICONWARNING);
    if (choice == IDRETRY) {
        g_errorShown = FALSE;
        PostMessage(g_hwnd, WM_APP_SETUP_RETRY, 0, 0);
        return TRUE;
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* one-time setup: fetch + install the WebView2 runtime, then start    */

/** TRUE when a WebView2 runtime is installed and usable right now */
static BOOL webView2RuntimePresent(void) {
    return runtimeVersionText(NULL, 0);
}

/** SHA-256 of a file via Windows CNG, compared (case-insensitive) against a
 *  hex string; a NULL/empty expectation accepts any file */
static BOOL sha256FileMatches(const wchar_t *path, const char *hexExpected) {
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    DWORD objLen = 0, digestLen = 0, cb = 0, read = 0;
    unsigned char digest[32];
    unsigned char chunk[65536];
    char hex[65];
    NTSTATUS st = 0;
    HANDLE file;
    unsigned char *obj = NULL;
    int i;

    if (hexExpected == NULL || hexExpected[0] == '\0') return TRUE;
    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    st = BCryptOpenAlgorithmProvider(&alg, L"SHA256", NULL, 0);
    if (st == 0)
        st = BCryptGetProperty(alg, L"ObjectLength", (PUCHAR)&objLen, sizeof objLen, &cb, 0);
    if (st == 0)
        st = BCryptGetProperty(alg, L"HashDigestLength", (PUCHAR)&digestLen, sizeof digestLen, &cb, 0);
    if (st == 0 && digestLen != sizeof digest) st = (NTSTATUS)1;
    if (st == 0) {
        obj = (unsigned char *)HeapAlloc(GetProcessHeap(), 0, objLen);
        if (obj != NULL) {
            st = BCryptCreateHash(alg, &hash, obj, objLen, NULL, 0, 0);
            while (st == 0 && ReadFile(file, chunk, sizeof chunk, &read, NULL) && read > 0) {
                st = BCryptHashData(hash, chunk, read, 0);
            }
            if (st == 0) st = BCryptFinishHash(hash, digest, sizeof digest, 0);
        } else {
            st = (NTSTATUS)1;
        }
    }
    CloseHandle(file);
    if (hash != NULL) BCryptDestroyHash(hash);
    if (alg != NULL) BCryptCloseAlgorithmProvider(alg, 0);
    if (obj != NULL) HeapFree(GetProcessHeap(), 0, obj);
    if (st != 0) return FALSE;
    for (i = 0; i < (int)sizeof digest; i++) sprintf(hex + i * 2, "%02X", digest[i]);
    hex[64] = '\0';
    return _strnicmp(hex, hexExpected, 64) == 0;
}

/** download a full URL over HTTPS: WinHTTP (TLS 1.2 forced on, system proxy
 *  honored) first, then the IE download stack as a second proxy path, then
 *  WinHTTP once more. Only a real PE file (MZ header) counts as success.
 *  *lastErr receives the most useful failure code for the error dialog. */
static BOOL downloadToFile(const wchar_t *url, const wchar_t *destPath, DWORD *lastErr) {
    const wchar_t *path;
    wchar_t host[256];
    BOOL ok = FALSE;
    int attempt;
    DWORD err = 0;

    if (lastErr != NULL) *lastErr = 0;
    if (wcsncmp(url, L"https://", 8) != 0) return FALSE;
    path = wcschr(url + 8, L'/');
    if (path == NULL || (size_t)(path - url - 8) >= 256) return FALSE;
    lstrcpynW(host, url + 8, (int)(path - url - 8) + 1);

    for (attempt = 0; attempt < 3 && !ok; attempt++) {
        HINTERNET session = NULL, connect = NULL, request = NULL;
        BYTE *buf = NULL;
        size_t cap = 0, len = 0;
        BOOL complete = FALSE;

        DeleteFileW(destPath);
        if (attempt == 1) {
            /* second try through the IE download stack (different proxy path) */
            HRESULT hr = URLDownloadToFileW(NULL, url, destPath, 0, NULL);
            err = (DWORD)hr;
            diagf(L"download: urlmon attempt returned 0x%08X", (unsigned)err);
            if (hr == S_OK) {
                HANDLE probe =
                    CreateFileW(destPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, NULL);
                if (probe != INVALID_HANDLE_VALUE) {
                    char mz[2] = {0, 0};
                    DWORD got = 0;
                    if (ReadFile(probe, mz, 2, &got, NULL) && got == 2 && mz[0] == 'M' && mz[1] == 'Z')
                        ok = TRUE;
                    CloseHandle(probe);
                }
            }
            if (ok) break;
            DeleteFileW(destPath);
            continue;
        }

        session = WinHttpOpen(L"Word/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (session == NULL)
            session = WinHttpOpen(L"Word/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0);
        if (session == NULL) {
            err = GetLastError();
            diagf(L"download: WinHttpOpen failed (error %lu), host %s", (unsigned long)err, host);
            goto next;
        }
        WinHttpSetTimeouts(session, 15000, 15000, 30000, 30000);
        {
            DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_1 |
                              WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
            WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof protocols);
        }
        connect = WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (connect == NULL) {
            err = GetLastError();
            diagf(L"download: connect to %s failed (error %lu)", host, (unsigned long)err);
            goto next;
        }
        request = WinHttpOpenRequest(connect, L"GET", path, NULL, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (request == NULL) {
            err = GetLastError();
            goto next;
        }
        if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0,
                                0, 0)) {
            err = GetLastError();
            diagf(L"download: send to %s failed (error %lu)", host, (unsigned long)err);
            goto next;
        }
        if (!WinHttpReceiveResponse(request, NULL)) {
            err = GetLastError();
            diagf(L"download: receive from %s failed (error %lu)", host, (unsigned long)err);
            goto next;
        }

        cap = 262144;
        buf = (BYTE *)HeapAlloc(GetProcessHeap(), 0, cap);
        if (buf == NULL) {
            err = ERROR_NOT_ENOUGH_MEMORY;
            goto next;
        }
        for (;;) {
            DWORD avail = 0, got = 0;
            if (!WinHttpQueryDataAvailable(request, &avail)) {
                err = GetLastError();
                break;
            }
            if (avail == 0) {
                complete = TRUE;
                break;
            }
            if (len + avail + 1 > cap) {
                size_t ncap = cap;
                BYTE *nb;
                while (ncap < len + avail + 1) ncap *= 2;
                nb = (BYTE *)HeapReAlloc(GetProcessHeap(), 0, buf, ncap);
                if (nb == NULL) {
                    err = ERROR_NOT_ENOUGH_MEMORY;
                    break;
                }
                buf = nb;
                cap = ncap;
            }
            if (!WinHttpReadData(request, buf + len, avail, &got) || got == 0) {
                err = GetLastError();
                break;
            }
            len += (size_t)got;
            if (len > 512u * 1024u * 1024u) break; /* hard ceiling */
        }

        if (complete && len >= 2 && buf[0] == 'M' && buf[1] == 'Z') {
            HANDLE file = CreateFileW(destPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, NULL);
            if (file != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                ok = WriteFile(file, buf, (DWORD)len, &written, NULL) && written == len;
                CloseHandle(file);
            } else {
                err = GetLastError();
            }
        } else if (err == 0) {
            err = ERROR_INVALID_DATA;
        }

    next:
        if (buf != NULL) HeapFree(GetProcessHeap(), 0, buf);
        if (request != NULL) WinHttpCloseHandle(request);
        if (connect != NULL) WinHttpCloseHandle(connect);
        if (session != NULL) WinHttpCloseHandle(session);
        if (!ok) DeleteFileW(destPath);
        if (err != 0 && lastErr != NULL) *lastErr = err;
        if (!ok && err != 0 && attempt != 1)
            diagf(L"download: attempt %d from %s failed (error %lu)", attempt + 1, host,
                  (unsigned long)err);
        if (!ok && attempt < 2) Sleep(1500);
    }
    if (ok) diagf(L"download: installer received from %s", host);
    return ok;
}

/** run the installer and wait for it to finish; TRUE means it ran and the
 *  exit code is known. The machine-wide install may need admin rights: when
 *  the direct launch is blocked (ERROR_ELEVATION_REQUIRED), relaunch through
 *  the UAC prompt. */
static BOOL runInstaller(const wchar_t *exePath, BOOL visible, DWORD *exitCode) {
    wchar_t cmdline[MAX_PATH + 48];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;

    swprintf(cmdline, MAX_PATH + 48, L"\"%s\" %s", exePath,
             visible ? L"/install" : L"/silent /install");
    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = visible ? SW_SHOWNORMAL : SW_HIDE;
    ZeroMemory(&pi, sizeof pi);
    if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE, visible ? 0 : CREATE_NO_WINDOW, NULL, NULL,
                        &si, &pi)) {
        if (GetLastError() == ERROR_ELEVATION_REQUIRED) {
            SHELLEXECUTEINFOW sei;
            ZeroMemory(&sei, sizeof sei);
            sei.cbSize = sizeof sei;
            sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb = L"runas";
            sei.lpFile = exePath;
            sei.lpParameters = visible ? L"/install" : L"/silent /install";
            sei.nShow = visible ? SW_SHOWNORMAL : SW_HIDE;
            if (!ShellExecuteExW(&sei) || sei.hProcess == NULL) return FALSE;
            WaitForSingleObject(sei.hProcess, 20 * 60 * 1000);
            GetExitCodeProcess(sei.hProcess, exitCode);
            CloseHandle(sei.hProcess);
            return TRUE;
        }
        return FALSE;
    }
    WaitForSingleObject(pi.hProcess, 20 * 60 * 1000);
    GetExitCodeProcess(pi.hProcess, exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return TRUE;
}

/** worker: download (hash-verified) -> silent install (visible fallback) ->
 *  wait for registration -> report back; the window stays responsive
 *  because this runs off the UI thread */
static DWORD WINAPI setupThread(LPVOID arg) {
    wchar_t base[MAX_PATH];
    wchar_t setupPath[MAX_PATH];
    const wchar_t *url;
    const char *sha;
    BOOL done = FALSE;
    DWORD exitCode = 1;
    BOOL ran;
    int i;

    (void)arg;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    diagf(L"--- setup attempt %u (%s, %s) ---", ++g_attempt, g_osVer, g_archName);
    if (SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, base) == S_OK) {
        swprintf(setupPath, MAX_PATH, L"%s\\%s\\%s", base, APP_DIR, SETUP_EXE);

        /* pick Microsoft's installer for this exact machine: x64/ARM64 on
         * Windows 10+, the last supporting build on Windows 7/8.1 */
        if (windowsAtLeast10()) {
            if (g_archId == PROCESSOR_ARCHITECTURE_ARM64) {
                url = WVR_URL_ARM64;
                sha = WVR_SHA_ARM64;
            } else {
                url = WVR_URL_X64;
                sha = WVR_SHA_X64;
            }
        } else if (g_archId == PROCESSOR_ARCHITECTURE_AMD64) {
            url = WVR_URL_WIN7;
            sha = WVR_SHA_WIN7;
        } else {
            url = NULL;
            sha = NULL;
        }

        if (url == NULL) {
            g_failStage = SETUP_FAIL_NOSUPPORT;
            g_failCode = ERROR_NOT_SUPPORTED;
            diagf(L"no Microsoft installer exists for this Windows/arch combination");
        } else {
            PostMessage(g_hwnd, WM_APP_SETSTATUS, 1, 0);
            if (downloadToFile(url, setupPath, &g_failCode)) {
                if (!sha256FileMatches(setupPath, sha)) {
                    g_failStage = SETUP_FAIL_VERIFY;
                    diagf(L"checksum: downloaded installer did not match the pinned official one");
                } else {
                    diagf(L"checksum: official Microsoft installer verified");
                    PostMessage(g_hwnd, WM_APP_SETSTATUS, 2, 0);
                    ran = runInstaller(setupPath, FALSE, &exitCode);
                    diagf(L"install: silent run exit %lu", (unsigned long)exitCode);
                    /* 3010/1641 = installed, reboot pending: the runtime files
                     * are in place, so this counts as success */
                    if (!ran || (exitCode != 0 && exitCode != 3010 && exitCode != 1641)) {
                        /* silent path failed: Microsoft's own installer UI once */
                        g_failCode = ran ? exitCode : GetLastError();
                        diagf(L"install: falling back to visible installer (code %lu)",
                              (unsigned long)g_failCode);
                        ran = runInstaller(setupPath, TRUE, &exitCode);
                        if (ran) g_failCode = exitCode;
                        diagf(L"install: visible run exit %lu", (unsigned long)exitCode);
                    }
                    if (ran && (exitCode == 0 || exitCode == 3010 || exitCode == 1641)) {
                        done = TRUE;
                    } else {
                        g_failStage = SETUP_FAIL_INSTALL;
                    }
                }
            } else if (g_failStage == 0) {
                g_failStage = SETUP_FAIL_DOWNLOAD;
            }
        }

        if (done) {
            /* let the freshly installed runtime finish registering; the
             * Evergreen installer can lag a few seconds behind its own
             * exit code, and a wrong "installed but unusable" report here
             * would put the user on the failure path for nothing */
            BOOL present = FALSE;
            for (i = 0; i < 5; i++) {
                Sleep(3000);
                present = webView2RuntimePresent();
                if (present) break;
            }
            if (present) {
                diagf(L"post-install: runtime registered and usable");
            } else if (g_loaderMod != NULL) {
                /* loader is fine but Windows still reports nothing: EdgeUpdate
                 * registration is blocked or AV interfered */
                done = FALSE;
                g_failStage = SETUP_FAIL_ENV;
                g_envHr = (HRESULT)0x80004005; /* E_FAIL: nothing more specific exists */
                diagf(L"post-install: installer exited 0 but no runtime after 15 s "
                      L"(check EdgeUpdate policy / antivirus)");
            } else {
                /* the loader itself is broken; the runtime may be fine */
                done = FALSE;
                g_failStage = SETUP_FAIL_LOADER;
                diagf(L"post-install: loader dll unusable, runtime check impossible");
            }
            DeleteFileW(setupPath);
        }
    } else {
        g_failStage = SETUP_FAIL_DOWNLOAD;
        g_failCode = (DWORD)E_FAIL;
        diagf(L"setup: could not resolve the %%LOCALAPPDATA%% folder");
    }
    PostMessage(g_hwnd, WM_APP_SETUP_DONE, done ? 1 : 0, 0);
    CoUninitialize();
    return 0;
}

/** kick off (or retry) the one-time setup; the Word window becomes visible
 *  with a status card while the worker downloads and installs */
static void startSetup(void) {
    HANDLE t;
    if (g_hwnd == NULL || g_setupRunning) return;
    g_setupRunning = TRUE;
    g_failStage = 0;
    g_failCode = 0;
    lstrcpynW(g_statusText, SETUP_STATUS_START, STATUS_MAX);
    ShowWindow(g_hwnd, SW_SHOWDEFAULT);
    UpdateWindow(g_hwnd);
    InvalidateRect(g_hwnd, NULL, TRUE);
    t = CreateThread(NULL, 0, setupThread, NULL, 0, NULL);
    if (t != NULL) {
        CloseHandle(t);
        return;
    }
    g_setupRunning = FALSE;
    if (!showRuntimeError()) PostQuitMessage(2);
}

/** (re)create the WebView2 environment; each attempt gets a fresh 30 s watchdog.
 *  If the loader is unusable (AV quarantine, blocked write), retry it here —
 *  a bare return would leave the window stuck on "Starting Word..." forever. */
static void startEnvironment(void) {
    if (g_createEnv == NULL) {
        g_failStage = SETUP_FAIL_LOADER;
        if (ensureLoader()) g_failStage = 0;
    }
    if (g_createEnv == NULL) {
        if (!showRuntimeError()) PostQuitMessage(2);
        return;
    }
    SetTimer(g_hwnd, 1, 30000, NULL);
    g_createEnv(NULL, g_dataDir[0] ? g_dataDir : NULL, NULL, &g_envHandlerObj);
}

/* ------------------------------------------------------------------ */
/* WebView2 event handlers (C COM objects)                             */

static HRESULT STDMETHODCALLTYPE envHandler_QueryInterface(
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This, REFIID riid, void **ppvObject) {
    static const IID myIID_Unknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
    if (IsEqualGUID(riid, &myIID_Unknown) ||
        IsEqualGUID(riid, &IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)) {
        *ppvObject = This;
        return S_OK;
    }
    *ppvObject = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE envHandler_AddRef(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This) {
    (void)This;
    return 1;
}
static ULONG STDMETHODCALLTYPE envHandler_Release(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This) {
    (void)This;
    return 1;
}
static HRESULT STDMETHODCALLTYPE envHandler_Invoke(
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This, HRESULT errorCode,
    ICoreWebView2Environment *createdEnvironment) {
    (void)This;
    if (SUCCEEDED(errorCode) && createdEnvironment != NULL) {
        g_env = createdEnvironment;
        ICoreWebView2Environment_AddRef(g_env);
        ICoreWebView2Environment_CreateCoreWebView2Controller(g_env, g_hwnd,
                                                              &g_controllerHandlerObj);
    } else {
        /* environment creation failed (missing runtime, corrupt profile):
           retry once on a fresh user-data folder, then tell the user — no
           browser hand-off exists in this build */
        if (g_createEnv != NULL && g_envAttempts == 1) {
            wchar_t base[MAX_PATH];
            g_envAttempts = 2;
            if (SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, base) == S_OK) {
                swprintf(g_dataDir, MAX_PATH, L"%s\\%s\\WebData2", base, APP_DIR);
                CreateDirectoryW(g_dataDir, NULL);
            }
            g_createEnv(NULL, g_dataDir[0] ? g_dataDir : NULL, NULL, &g_envHandlerObj);
        } else {
            /* final failure: record the exact HRESULT so the dialog can show it */
            g_failStage = SETUP_FAIL_ENV;
            g_envHr = errorCode;
            if (showRuntimeError()) {
                g_envAttempts = 1;
                startSetup(); /* user chose Retry: run the setup sequence again */
            } else {
                PostQuitMessage(2);
            }
        }
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE permHandler_QueryInterface(
    ICoreWebView2PermissionRequestedEventHandler *This, REFIID riid, void **ppvObject) {
    static const IID myIID_Unknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
    if (IsEqualGUID(riid, &myIID_Unknown) ||
        IsEqualGUID(riid, &IID_ICoreWebView2PermissionRequestedEventHandler)) {
        *ppvObject = This;
        return S_OK;
    }
    *ppvObject = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE permHandler_AddRef(ICoreWebView2PermissionRequestedEventHandler *This) {
    (void)This;
    return 1;
}
static ULONG STDMETHODCALLTYPE permHandler_Release(ICoreWebView2PermissionRequestedEventHandler *This) {
    (void)This;
    return 1;
}
static HRESULT STDMETHODCALLTYPE permHandler_Invoke(
    ICoreWebView2PermissionRequestedEventHandler *This, ICoreWebView2 *sender,
    ICoreWebView2PermissionRequestedEventArgs *args) {
    COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
    (void)This;
    (void)sender;
    ICoreWebView2PermissionRequestedEventArgs_get_PermissionKind(args, &kind);
    switch (kind) {
        case COREWEBVIEW2_PERMISSION_KIND_MICROPHONE:
        case COREWEBVIEW2_PERMISSION_KIND_CAMERA:
        case COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION:
        case COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS:
        case COREWEBVIEW2_PERMISSION_KIND_CLIPBOARD_READ:
            /* device/sensor capabilities a word processor has no use for */
            ICoreWebView2PermissionRequestedEventArgs_put_State(args, COREWEBVIEW2_PERMISSION_STATE_DENY);
            break;
        default:
            /* everything else — local network access (the loopback AI bridge),
               window management, autoplay — is part of how the app works */
            ICoreWebView2PermissionRequestedEventArgs_put_State(args, COREWEBVIEW2_PERMISSION_STATE_ALLOW);
            break;
    }
    return S_OK;
}

static CONST_VTBL struct ICoreWebView2PermissionRequestedEventHandlerVtbl g_permHandlerVtbl = {
    permHandler_QueryInterface,
    permHandler_AddRef,
    permHandler_Release,
    permHandler_Invoke,
};
static ICoreWebView2PermissionRequestedEventHandler g_permHandlerObj = {&g_permHandlerVtbl};

static HRESULT STDMETHODCALLTYPE ctlHandler_QueryInterface(
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This, REFIID riid, void **ppvObject) {
    static const IID myIID_Unknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
    if (IsEqualGUID(riid, &myIID_Unknown) ||
        IsEqualGUID(riid, &IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)) {
        *ppvObject = This;
        return S_OK;
    }
    *ppvObject = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE ctlHandler_AddRef(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This) {
    (void)This;
    return 1;
}
static ULONG STDMETHODCALLTYPE ctlHandler_Release(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This) {
    (void)This;
    return 1;
}
static HRESULT STDMETHODCALLTYPE ctlHandler_Invoke(
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This, HRESULT errorCode,
    ICoreWebView2Controller *createdController) {
    RECT rc;
    EventRegistrationToken permToken;
    (void)This;
    if (SUCCEEDED(errorCode) && createdController != NULL) {
        g_controller = createdController;
        ICoreWebView2Controller_AddRef(g_controller);
        ICoreWebView2Controller_get_CoreWebView2(g_controller, &g_webview);
        GetClientRect(g_hwnd, &rc);
        ICoreWebView2Controller_put_Bounds(g_controller, rc);
        ICoreWebView2Controller_put_IsVisible(g_controller, TRUE);
        if (g_webview != NULL) {
            /* newer runtimes gate the page's loopback AI-bridge requests behind
               a local-network permission that would be denied by default: grant
               everything that is not a device/sensor capability */
            ICoreWebView2_add_PermissionRequested(g_webview, &g_permHandlerObj, &permToken);
        }
        if (g_webview != NULL && g_startHtmlW != NULL) {
            ICoreWebView2_NavigateToString(g_webview, g_startHtmlW);
        }
        KillTimer(g_hwnd, 1);
        g_statusText[0] = L'\0';
        ShowWindow(g_hwnd, SW_SHOWDEFAULT);
        UpdateWindow(g_hwnd);
        ICoreWebView2Controller_MoveFocus(g_controller, COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    } else {
        /* controller failure while the environment exists: same diagnostics path */
        g_failStage = SETUP_FAIL_ENV;
        g_envHr = errorCode;
        if (showRuntimeError()) {
            g_envAttempts = 1;
            startSetup();
        } else {
            PostQuitMessage(2);
        }
    }
    return S_OK;
}

/* vtables (their shapes come from the official WebView2.h) */
static CONST_VTBL struct ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandlerVtbl g_envHandlerVtbl = {
    envHandler_QueryInterface,
    envHandler_AddRef,
    envHandler_Release,
    envHandler_Invoke,
};
static ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler g_envHandlerObj = {&g_envHandlerVtbl};

static CONST_VTBL struct ICoreWebView2CreateCoreWebView2ControllerCompletedHandlerVtbl g_controllerHandlerVtbl = {
    ctlHandler_QueryInterface,
    ctlHandler_AddRef,
    ctlHandler_Release,
    ctlHandler_Invoke,
};
static ICoreWebView2CreateCoreWebView2ControllerCompletedHandler g_controllerHandlerObj = {&g_controllerHandlerVtbl};

/* ------------------------------------------------------------------ */
/* window procedure                                                    */

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_PAINT: {
            /* while the editor is not up yet the window can show the one-time
               setup status (white card, plain text) — a native GDI draw, no
               browser involved anywhere */
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc, tr;
            int th;
            HFONT font, oldFont;
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
            if (g_controller == NULL && g_statusText[0] != L'\0') {
                font = CreateFontW(
                    -MulDiv(15, GetDeviceCaps(hdc, LOGPIXELSY), 96), 0, 0, 0, FW_NORMAL, FALSE,
                    FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                    CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
                oldFont = (HFONT)SelectObject(hdc, font);
                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(hdc, RGB(64, 64, 64));
                tr = rc;
                tr.left += 48;
                tr.right -= 48;
                tr.top = 0;
                tr.bottom = 0;
                DrawTextW(hdc, g_statusText, -1, &tr,
                          DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
                th = tr.bottom - tr.top;
                tr.top = (rc.top + rc.bottom - th) / 2;
                tr.bottom = tr.top + th;
                DrawTextW(hdc, g_statusText, -1, &tr, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
                SelectObject(hdc, oldFont);
                DeleteObject(font);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SIZE:
            if (g_controller != NULL && wParam != SIZE_MINIMIZED) {
                RECT rc;
                GetClientRect(hwnd, &rc);
                ICoreWebView2Controller_put_Bounds(g_controller, rc);
            }
            return 0;
        case WM_APP_SETSTATUS: {
            static const wchar_t *const statuses[] = {
                SETUP_STATUS_START, SETUP_STATUS_DOWNLOAD, SETUP_STATUS_INSTALL,
            };
            if (wParam < 3) {
                size_t len;
                lstrcpynW(g_statusText, statuses[wParam], STATUS_MAX);
                len = wcslen(g_statusText);
                if (len + 40 < STATUS_MAX) {
                    _snwprintf(g_statusText + len, STATUS_MAX - len - 1, L"\n\nbuild %s",
                               g_build);
                    g_statusText[STATUS_MAX - 1] = L'\0';
                }
                InvalidateRect(hwnd, NULL, TRUE);
                UpdateWindow(hwnd);
            }
            return 0;
        }
        case WM_APP_SETUP_DONE:
            g_setupRunning = FALSE;
            if (wParam == 1) {
                /* runtime installed: straight into the normal start sequence */
                lstrcpynW(g_statusText, L"Starting Word...", STATUS_MAX);
                InvalidateRect(hwnd, NULL, TRUE);
                UpdateWindow(hwnd);
                g_envAttempts = 1;
                startEnvironment();
            } else if (showRuntimeError()) {
                startSetup();
            } else {
                DestroyWindow(hwnd);
            }
            return 0;
        case WM_APP_SETUP_RETRY:
            startSetup();
            return 0;
        case WM_TIMER:
            /* the runtime never reported back (hung or blocked): offer retry */
            if (wParam == 1 && g_controller == NULL) {
                KillTimer(hwnd, 1);
                g_failStage = SETUP_FAIL_ENV;
                g_envTimeout = TRUE;
                g_envHr = (HRESULT)0x80004005;
                if (showRuntimeError()) {
                    g_envAttempts = 1;
                    g_envTimeout = FALSE;
                    startSetup();
                } else {
                    DestroyWindow(hwnd);
                }
            }
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, 1);
            if (g_webview != NULL) {
                ICoreWebView2_Release(g_webview);
                g_webview = NULL;
            }
            if (g_controller != NULL) {
                ICoreWebView2Controller_Close(g_controller);
                ICoreWebView2Controller_Release(g_controller);
                g_controller = NULL;
            }
            if (g_env != NULL) {
                ICoreWebView2Environment_Release(g_env);
                g_env = NULL;
            }
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

/* ------------------------------------------------------------------ */

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR pCmdLine, int nShow) {
    WNDCLASSEXW wc;
    RECT wr;
    wchar_t base[MAX_PATH];
    wchar_t appDir[MAX_PATH];
    wchar_t binDir[MAX_PATH];
    wchar_t dataDir[MAX_PATH];
    HRSRC res;
    HGLOBAL handle;
    const char *htmlBytes;
    DWORD htmlSize;
    char stamp[48];
    int x, y, w, h;
    MSG msg;
    BOOL haveDirs;

    (void)hPrev;
    (void)pCmdLine;
    (void)nShow;

    SetProcessDPIAware();
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    /* identify this exact build in every status card and failure dialog:
       a screenshot of either proves which exe the user is actually running */
    sprintf(stamp, "%s %s", __DATE__, __TIME__);
    MultiByteToWideChar(CP_UTF8, 0, stamp, -1, g_build, (int)(sizeof g_build / sizeof(wchar_t)));
    detectArch();
    windowsAtLeast10();
    readRuntimeRegistry();

    /* the local AI bridge runs for the whole process lifetime; the web app
       inside the WebView2 window probes it and routes AI calls through it */
    {
        HANDLE bridge = CreateThread(NULL, 0, bridgeThread, NULL, 0, NULL);
        if (bridge != NULL) CloseHandle(bridge);
    }

    /* %LOCALAPPDATA%\Word\{bin, WebData}: loader dll + WebView2 user data */
    haveDirs = SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, base) == S_OK;
    if (haveDirs) {
        swprintf(appDir, MAX_PATH, L"%s\\%s", base, APP_DIR);
        swprintf(binDir, MAX_PATH, L"%s\\bin", appDir);
        swprintf(dataDir, MAX_PATH, L"%s\\WebData", appDir);
        swprintf(g_loaderPath, MAX_PATH, L"%s\\WebView2Loader.dll", binDir);
        CreateDirectoryW(appDir, NULL);
        CreateDirectoryW(binDir, NULL);
        CreateDirectoryW(dataDir, NULL);
        lstrcpynW(g_dataDir, dataDir, MAX_PATH);
    }

    /* widen the embedded start page for NavigateToString */
    res = FindResourceW(NULL, MAKEINTRESOURCEW(RES_START_PAGE), RT_RCDATA);
    if (res != NULL) {
        handle = LoadResource(NULL, res);
        if (handle != NULL) {
            htmlBytes = (const char *)LockResource(handle);
            htmlSize = SizeofResource(NULL, res);
            if (htmlBytes != NULL && htmlSize > 0) g_startHtmlW = widenAscii(htmlBytes, htmlSize);
        }
    }

    /* write + load the embedded loader dll and its one export */
    if (haveDirs) ensureLoader();
    if (g_loaderMod == NULL)
        diagf(L"startup: loader dll unavailable%s", g_loaderErr ? L"" : L" (write failed)");

    /* the window (created hidden; shown once the webview is ready) */
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(RES_ICON));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    wc.lpszClassName = L"Word";
    if (!RegisterClassExW(&wc)) {
        MessageBoxW(NULL, L"Word could not start: window registration failed.", L"Word",
                    MB_OK | MB_ICONERROR);
        return 0;
    }

    wr.left = 0;
    wr.top = 0;
    wr.right = WIN_W;
    wr.bottom = WIN_H;
    AdjustWindowRectEx(&wr, WS_OVERLAPPEDWINDOW, FALSE, 0);
    w = wr.right - wr.left;
    h = wr.bottom - wr.top;
    x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    g_hwnd = CreateWindowExW(0, L"Word", L"Word", WS_OVERLAPPEDWINDOW, x, y, w, h,
                             NULL, NULL, hInst, NULL);
    if (g_hwnd == NULL) {
        MessageBoxW(NULL, L"Word could not start: the app window could not be created.", L"Word",
                    MB_OK | MB_ICONERROR);
        return 0;
    }
    if (g_createEnv == NULL) {
        /* the loader dll could not be used: plain error dialog, never a browser;
           if the user picks Retry, WM_APP_SETUP_RETRY re-runs the loader first */
        g_failStage = SETUP_FAIL_LOADER;
        if (!showRuntimeError()) DestroyWindow(g_hwnd);
    } else if (webView2RuntimePresent()) {
        /* runtime is there: straight to the normal start sequence */
        g_envAttempts = 1;
        startEnvironment();
    } else {
        /* the runtime itself is missing: Word sets it up by itself, once,
           then opens — the user never leaves the app */
        startSetup();
    }

    /* callbacks arrive while this pumps; WM_DESTROY ends the loop */
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    CoUninitialize();
    return 0;
}
