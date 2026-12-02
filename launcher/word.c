/**
 * Word.exe — portable Word window (v5): a real app, never a browser.
 *
 * One file, zero installation, well under 1 MB. The app runs inside the
 * Windows WebView2 runtime (the engine Windows 10/11 itself ships with) in
 * a genuine native window titled "Word" with its own taskbar icon — no
 * browser window, no Edge chrome, no fallback to any browser, ever.
 *
 * v5 removes the last browser code paths: earlier versions launched Edge or
 * Chrome in an --app window whenever WebView2 was slow or failed, and that
 * degraded path kept showing the user "Microsoft Edge" instead of the app.
 * Now every failure ends in a plain error dialog (with a link to install
 * the WebView2 Runtime) — the app window or nothing. A slow WebView2 start
 * also no longer triggers anything: the readiness watchdog just waits
 * longer (30 s) and the environment is retried once on a fresh user-data
 * folder, which recovers the common "corrupt profile after an update" case.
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
 *     -Isdk -lshell32 -ladvapi32 -lole32 -lgdi32 -lws2_32 -lwinhttp -static
 *
 * Resources (word.rc): 1 = ICON, 2 = WebView2Loader.dll, 3 = start.html
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#define COBJMACROS
#define CINTERFACE

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <winhttp.h>
#include "WebView2.h"
#include <wchar.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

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

/* ------------------------------------------------------------------ */
/* small helpers                                                       */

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

/** Shown when the WebView2 runtime or the loader cannot be used at all.
 *  There is no browser fallback in this build by design: Word opens in its
 *  own app window or it does not open. OK opens the official runtime
 *  download page (a user-initiated action, only on a broken machine);
 *  Cancel just closes. */
static void showRuntimeError(void) {
    int choice;
    if (g_errorShown) return;
    g_errorShown = TRUE;
    choice = MessageBoxW(NULL,
                         L"Word could not open its app window because the Windows "
                         L"WebView2 Runtime is missing or not working.\n\n"
                         L"Click OK to get the free WebView2 Runtime from microsoft.com, "
                         L"then run Word again. Word never opens a web browser on its own.",
                         L"Word", MB_OKCANCEL | MB_ICONWARNING);
    if (choice == IDOK) {
        ShellExecuteW(NULL, L"open",
                      L"https://developer.microsoft.com/microsoft-edge/webview2/", NULL, NULL,
                      SW_SHOWNORMAL);
    }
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
            showRuntimeError();
            PostQuitMessage(2);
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
        ShowWindow(g_hwnd, SW_SHOWDEFAULT);
        UpdateWindow(g_hwnd);
        ICoreWebView2Controller_MoveFocus(g_controller, COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    } else {
        showRuntimeError();
        PostQuitMessage(2);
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
        case WM_SIZE:
            if (g_controller != NULL && wParam != SIZE_MINIMIZED) {
                RECT rc;
                GetClientRect(hwnd, &rc);
                ICoreWebView2Controller_put_Bounds(g_controller, rc);
            }
            return 0;
        case WM_TIMER:
            /* the runtime never reported back (hung or blocked): tell the
               user and exit — a browser hand-off no longer exists */
            if (wParam == 1 && g_controller == NULL) {
                showRuntimeError();
                DestroyWindow(hwnd);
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
    wchar_t loaderPath[MAX_PATH];
    HRSRC res;
    HGLOBAL handle;
    const char *htmlBytes;
    DWORD htmlSize;
    HMODULE loaderMod = NULL;
    int x, y, w, h;
    MSG msg;
    BOOL haveDirs;

    (void)hPrev;
    (void)pCmdLine;
    (void)nShow;

    SetProcessDPIAware();
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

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
        swprintf(loaderPath, MAX_PATH, L"%s\\WebView2Loader.dll", binDir);
        CreateDirectoryW(appDir, NULL);
        CreateDirectoryW(binDir, NULL);
        CreateDirectoryW(dataDir, NULL);
        writeResource(RES_LOADER_DLL, loaderPath);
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

    /* load the embedded loader dll and its one export */
    if (haveDirs) loaderMod = LoadLibraryW(loaderPath);
    if (loaderMod != NULL) {
        g_createEnv =
            (CreateEnvFn)(void *)GetProcAddress(loaderMod, "CreateCoreWebView2EnvironmentWithOptions");
    }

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
    SetTimer(g_hwnd, 1, 30000, NULL);

    if (g_createEnv == NULL) {
        /* the loader dll could not be used: plain error dialog, never a browser */
        showRuntimeError();
        DestroyWindow(g_hwnd);
    } else {
        g_envAttempts = 1;
        g_createEnv(NULL, g_dataDir[0] ? g_dataDir : NULL, NULL, &g_envHandlerObj);
    }

    /* callbacks arrive while this pumps; WM_DESTROY ends the loop */
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    CoUninitialize();
    return 0;
}
