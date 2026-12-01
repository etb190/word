/**
 * Word.exe — portable launcher for the AI Docs web app.
 *
 * One file, zero installation, well under 1 MB: it finds a locally installed
 * Chromium-family browser (Edge ships with Windows; Chrome is the fallback),
 * opens the app in a chromeless "app window" so it feels like a native Word
 * clone, and falls back to the default browser if neither is present.
 *
 * Build (cross-compile from Linux CI):
 *   x86_64-w64-mingw32-windres --use-temp-file word.rc wordres.o
 *   x86_64-w64-mingw32-gcc -Os -s -mwindows -o Word.exe word.c wordres.o \
 *     -lshell32 -ladvapi32
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <shellapi.h>
#include <wchar.h>

/* the app this launcher opens (GitHub Pages build of apps/docs renderer) */
static const wchar_t APP_URL[] = L"https://etb190.github.io/word/";

/** absolute fallback paths tried when the registry lookup misses */
static const wchar_t *const EDGE_PATHS[] = {
    L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
    L"C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
};
static const wchar_t *const CHROME_PATHS[] = {
    L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
    L"C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
};

/** first existing file among candidates, or NULL */
static const wchar_t *firstExisting(const wchar_t *const *candidates, int count) {
    for (int i = 0; i < count; i++) {
        if (GetFileAttributesW(candidates[i]) != INVALID_FILE_ATTRIBUTES) return candidates[i];
    }
    return NULL;
}

/** resolve msedge.exe / chrome.exe through the App Paths registry keys */
static BOOL resolveAppPath(const wchar_t *exe, wchar_t *out, DWORD outChars) {
    static const HKEY roots[] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
    wchar_t key[256];
    DWORD size;
    for (int i = 0; i < 2; i++) {
        swprintf(key, 256, L"SOFTWARE\\Microsoft\\Windows\\App Paths\\%s", exe);
        size = outChars * sizeof(wchar_t);
        if (RegGetValueW(roots[i], key, NULL, RRF_RT_REG_SZ, NULL, out, &size) == ERROR_SUCCESS &&
            out[0] != L'\0')
            return TRUE;
    }
    return FALSE;
}

/** open url in a chromeless app window via browserPath */
static BOOL launchAppWindow(const wchar_t *browserPath, const wchar_t *url) {
    wchar_t cmdline[1100];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    swprintf(cmdline, 1100, L"\"%s\" --app=%s", browserPath, url);
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessW(browserPath, cmdline, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
        return FALSE;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return TRUE;
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR pCmdLine, int nShow) {
    const wchar_t *edge;
    const wchar_t *chrome;
    wchar_t browser[MAX_PATH];
    BOOL have = FALSE;

    (void)hInst;
    (void)hPrev;
    (void)pCmdLine;
    (void)nShow;

    if (resolveAppPath(L"msedge.exe", browser, MAX_PATH)) {
        have = TRUE;
    } else if ((edge = firstExisting(EDGE_PATHS, 2)) != NULL) {
        lstrcpynW(browser, edge, MAX_PATH);
        have = TRUE;
    }
    if (!have) {
        if (resolveAppPath(L"chrome.exe", browser, MAX_PATH)) {
            have = TRUE;
        } else if ((chrome = firstExisting(CHROME_PATHS, 2)) != NULL) {
            lstrcpynW(browser, chrome, MAX_PATH);
            have = TRUE;
        }
    }
    if (have && launchAppWindow(browser, APP_URL)) return 0;

    /* last resort: the default browser (still one click, still no install) */
    ShellExecuteW(NULL, L"open", APP_URL, NULL, NULL, SW_SHOWNORMAL);
    return 0;
}
