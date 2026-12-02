/**
 * Word.exe — portable Word window (v3): a real app, not a browser.
 *
 * One file, zero installation, well under 1 MB. v3 replaces the
 * "launch Edge in app mode" approach (v1/v2), which kept showing the user
 * "Microsoft Edge" instead of the app they asked for. It now hosts the app
 * directly in the Windows WebView2 runtime — the same engine Edge is built
 * from, installed with Windows 10/11 itself:
 *
 *   - a genuine native window titled "Word" with the Word icon in the
 *     taskbar; no Edge window, tabs or profile chrome, ever
 *   - the WebView2 runtime is located automatically (the loader does the
 *     same discovery the OS does); no runtime is downloaded or installed
 *   - the WebView2Loader.dll (~190 KB) is embedded in this exe as a
 *     resource and written to %LOCALAPPDATA%\Word\bin on first launch
 *     (WebView2 does not ship the loader with Windows, apps bundle it)
 *   - the start page (also embedded) shows "Starting Word...", checks the
 *     connection against the app origin and opens the editor when online;
 *     offline it shows a clear error card with Try again — inside the
 *     same Word window, never a browser
 *   - if the WebView2 runtime or the loader cannot be used (very old
 *     Windows), the launcher falls back to the v2 behaviour: Edge/Chrome
 *     in a chromeless --app window on an isolated profile, then the
 *     default browser — a degraded path, not a dead end
 *
 * Build (cross-compile from Linux CI):
 *   x86_64-w64-mingw32-windres --use-temp-file word.rc wordres.o
 *   x86_64-w64-mingw32-gcc -Os -s -mwindows -o Word.exe word.c wordres.o \
 *     -Isdk -lshell32 -ladvapi32 -lole32 -static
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

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <objbase.h>
#include "WebView2.h"
#include <wchar.h>

/* the app this launcher opens (GitHub Pages build of apps/docs renderer) */
static const wchar_t APP_URL[] = L"https://etb190.github.io/word/";

/** where the loader dll, the start page, webview data and the fallback
 *  browser profile live */
static const wchar_t APP_DIR[] = L"Word";

/** resource ids in word.rc */
#define RES_ICON      1
#define RES_LOADER_DLL 2
#define RES_START_PAGE 3

/* window size the editor feels right at */
#define WIN_W 1280
#define WIN_H 832

/* ------------------------------------------------------------------ */
/* globals                                                             */

static HWND g_hwnd = NULL;
static ICoreWebView2Environment *g_env = NULL;
static ICoreWebView2Controller *g_controller = NULL;
static ICoreWebView2 *g_webview = NULL;
static wchar_t *g_startHtmlW = NULL; /* widened start page, process-lifetime */
static BOOL g_fellBack = FALSE;

static ICoreWebView2CreateCoreWebView2ControllerCompletedHandler g_controllerHandlerObj;
static ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler g_envHandlerObj;

/* ------------------------------------------------------------------ */
/* small helpers                                                       */

/** first existing file among candidates, or NULL */
static const wchar_t *firstExisting(const wchar_t *const *candidates, int count) {
    for (int i = 0; i < count; i++) {
        if (GetFileAttributesW(candidates[i]) != INVALID_FILE_ATTRIBUTES) return candidates[i];
    }
    return NULL;
}

/** resolve msedge.exe / chrome.exe through App Paths, verified on disk */
static BOOL resolveAppPath(const wchar_t *exe, wchar_t *out, DWORD outChars) {
    static const HKEY roots[] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
    wchar_t key[256];
    DWORD size;
    for (int i = 0; i < 2; i++) {
        swprintf(key, 256, L"SOFTWARE\\Microsoft\\Windows\\App Paths\\%s", exe);
        size = outChars * sizeof(wchar_t);
        if (RegGetValueW(roots[i], key, NULL, RRF_RT_REG_SZ, NULL, out, &size) == ERROR_SUCCESS &&
            out[0] != L'\0' &&
            GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES)
            return TRUE;
    }
    return FALSE;
}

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
/* fallback: open the app in a real browser (v2 behaviour)             */

static const wchar_t *const EDGE_PATHS[] = {
    L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
    L"C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
};
static const wchar_t *const CHROME_PATHS[] = {
    L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
    L"C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
};

/** collect candidate browsers (Edge first, then Chrome), returns count */
static int findBrowsers(wchar_t browsers[][MAX_PATH], int max) {
    int n = 0;
    const wchar_t *found;
    if (n < max && resolveAppPath(L"msedge.exe", browsers[n], MAX_PATH)) n++;
    if (n < max && (found = firstExisting(EDGE_PATHS, 2)) != NULL) {
        lstrcpynW(browsers[n++], found, MAX_PATH);
    }
    if (n < max && resolveAppPath(L"chrome.exe", browsers[n], MAX_PATH)) n++;
    if (n < max && (found = firstExisting(CHROME_PATHS, 2)) != NULL) {
        lstrcpynW(browsers[n++], found, MAX_PATH);
    }
    return n;
}

/** file:/// URL from an absolute Windows path; spaces and URL-meaningful
 *  characters are percent-encoded (non-ASCII is left as-is; Chromium
 *  normalizes it). Returns FALSE if the buffer is too small. */
static BOOL fileUrlFromPath(const wchar_t *path, wchar_t *out, DWORD outChars) {
    DWORD i = 0, o = 0;
    if (outChars < 9) return FALSE;
    lstrcpynW(out, L"file:///", 9);
    o = 8;
    for (; path[i] != L'\0'; i++) {
        wchar_t c = path[i];
        const wchar_t *esc = NULL;
        if (c == L'\\') {
            c = L'/';
        } else if (c == L' ') {
            esc = L"%20";
        } else if (c == L'%') {
            esc = L"%25";
        } else if (c == L'&') {
            esc = L"%26";
        } else if (c == L'#') {
            esc = L"%23";
        } else if (c == L'?') {
            esc = L"%3F";
        } else if (c == L'"') {
            esc = L"%22";
        }
        if (esc != NULL) {
            if (o + 3 >= outChars) return FALSE;
            lstrcpynW(out + o, esc, 4);
            o += 3;
        } else {
            if (o + 1 >= outChars) return FALSE;
            out[o++] = c;
        }
    }
    out[o] = L'\0';
    return TRUE;
}

/** last resort when WebView2 is unusable: Edge/Chrome in a chromeless app
 *  window on an isolated profile, else the default browser */
static void fallbackToBrowser(void) {
    wchar_t browsers[4][MAX_PATH];
    int count, i;
    wchar_t base[MAX_PATH];
    wchar_t appDir[MAX_PATH];
    wchar_t startPage[MAX_PATH];
    wchar_t profileDir[MAX_PATH];
    wchar_t startUrl[MAX_PATH * 4 + 16];
    BOOL haveStart = FALSE;

    if (g_fellBack) return;
    g_fellBack = TRUE;

    count = findBrowsers(browsers, 4);

    if (SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, base) == S_OK) {
        swprintf(appDir, MAX_PATH, L"%s\\%s", base, APP_DIR);
        CreateDirectoryW(appDir, NULL);
        swprintf(startPage, MAX_PATH, L"%s\\start.html", appDir);
        swprintf(profileDir, MAX_PATH, L"%s\\%s\\ShellProfile", base, APP_DIR);
        haveStart = writeResource(RES_START_PAGE, startPage);
    }

    if (haveStart && !fileUrlFromPath(startPage, startUrl, MAX_PATH * 4 + 16)) {
        haveStart = FALSE;
    }
    if (!haveStart) {
        lstrcpynW(startUrl, APP_URL, MAX_PATH * 4 + 16);
    }

    for (i = 0; i < count; i++) {
        wchar_t cmdline[2100];
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        if (haveStart) {
            swprintf(cmdline, 2100,
                     L"\"%s\" --user-data-dir=\"%s\" --no-first-run "
                     L"--no-default-browser-check --disable-session-crashed-bubble "
                     L"--disable-sync --window-size=%d,%d --app=%s",
                     browsers[i], profileDir, WIN_W, WIN_H, startUrl);
        } else {
            swprintf(cmdline, 2100, L"\"%s\" --app=%s", browsers[i], startUrl);
        }
        ZeroMemory(&si, sizeof(si));
        si.cb = sizeof(si);
        ZeroMemory(&pi, sizeof(pi));
        if (CreateProcessW(browsers[i], cmdline, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return;
        }
    }

    /* no usable browser found either — at least explain why nothing opened */
    if (count == 0) {
        MessageBoxW(NULL,
                    L"Word could not start: no suitable browser engine was found.\n\n"
                    L"Update Microsoft Edge (or install the WebView2 Runtime from\n"
                    L"https://developer.microsoft.com/microsoft-edge/webview2/) and\n"
                    L"run Word again.",
                    L"Word", MB_OK | MB_ICONWARNING);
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
        fallbackToBrowser();
        PostQuitMessage(2);
    }
    return S_OK;
}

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
    (void)This;
    if (SUCCEEDED(errorCode) && createdController != NULL) {
        g_controller = createdController;
        ICoreWebView2Controller_AddRef(g_controller);
        ICoreWebView2Controller_get_CoreWebView2(g_controller, &g_webview);
        GetClientRect(g_hwnd, &rc);
        ICoreWebView2Controller_put_Bounds(g_controller, rc);
        ICoreWebView2Controller_put_IsVisible(g_controller, TRUE);
        if (g_webview != NULL && g_startHtmlW != NULL) {
            ICoreWebView2_NavigateToString(g_webview, g_startHtmlW);
        }
        KillTimer(g_hwnd, 1);
        ShowWindow(g_hwnd, SW_SHOWDEFAULT);
        UpdateWindow(g_hwnd);
        ICoreWebView2Controller_MoveFocus(g_controller, COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    } else {
        fallbackToBrowser();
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
            /* the runtime never reported back (hung/blocked): browser path */
            if (wParam == 1 && g_controller == NULL) {
                fallbackToBrowser();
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
    wchar_t startPagePath[MAX_PATH];
    HRSRC res;
    HGLOBAL handle;
    const char *htmlBytes;
    DWORD htmlSize;
    typedef HRESULT(STDAPICALLTYPE *CreateEnvFn)(PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions *,
                                                 ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *);
    CreateEnvFn createEnv = NULL;
    HMODULE loaderMod = NULL;
    int x, y, w, h;
    MSG msg;
    BOOL haveDirs;

    (void)hPrev;
    (void)pCmdLine;
    (void)nShow;

    SetProcessDPIAware();
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    /* %LOCALAPPDATA%\Word\{bin, WebData}: loader dll + start page + web data */
    haveDirs = SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, base) == S_OK;
    if (haveDirs) {
        swprintf(appDir, MAX_PATH, L"%s\\%s", base, APP_DIR);
        swprintf(binDir, MAX_PATH, L"%s\\bin", appDir);
        swprintf(dataDir, MAX_PATH, L"%s\\WebData", appDir);
        swprintf(loaderPath, MAX_PATH, L"%s\\WebView2Loader.dll", binDir);
        swprintf(startPagePath, MAX_PATH, L"%s\\start.html", appDir);
        CreateDirectoryW(appDir, NULL);
        CreateDirectoryW(binDir, NULL);
        CreateDirectoryW(dataDir, NULL);
        writeResource(RES_LOADER_DLL, loaderPath);
        writeResource(RES_START_PAGE, startPagePath);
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
        createEnv = (CreateEnvFn)(void *)GetProcAddress(loaderMod, "CreateCoreWebView2EnvironmentWithOptions");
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
        fallbackToBrowser();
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
        fallbackToBrowser();
        return 0;
    }
    SetTimer(g_hwnd, 1, 15000, NULL);

    if (createEnv == NULL) {
        /* loader/runtime unusable: Edge/Chrome app window instead */
        fallbackToBrowser();
        DestroyWindow(g_hwnd);
    } else {
        createEnv(NULL, haveDirs ? dataDir : NULL, NULL, &g_envHandlerObj);
    }

    /* callbacks arrive while this pumps; WM_DESTROY ends the loop */
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    CoUninitialize();
    return 0;
}
