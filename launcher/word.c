/**
 * Word.exe — portable launcher (v2) for the AI Docs web app.
 *
 * One file, zero installation, well under 1 MB. v2 fixes "Edge opens and
 * nothing else happens":
 *
 *   1. A DEDICATED user-data-dir under %LOCALAPPDATA%\Word\ShellProfile.
 *      Launching msedge.exe --app=URL on the default profile can be hijacked
 *      by Edge itself: profile picker, first-run wizard, crash-restore bubble
 *      or startup page — the user sees "Edge opens" but never the app. An
 *      isolated profile starts a separate browser instance that goes straight
 *      to the app window, every time, without touching the user's Edge setup.
 *
 *   2. A locally-written start page (embedded in this exe as RCDATA).
 *      If the machine is offline, an app window pointed straight at the web
 *      app is an empty grey rectangle with no explanation. The start page
 *      shows "Starting Word...", actively checks connectivity against the app
 *      origin (tiny probe image), redirects into the app when online, and on
 *      failure shows a clear "no internet" card with a Retry button instead
 *      of nothing at all.
 *
 * Browser resolution: Edge (registry App Paths validated on disk, then the
 * usual install locations), Chrome as fallback, default browser as the last
 * resort — it opens the start page, which still guides the user.
 *
 * Build (cross-compile from Linux CI):
 *   x86_64-w64-mingw32-windres --use-temp-file word.rc wordres.o
 *   x86_64-w64-mingw32-gcc -Os -s -mwindows -o Word.exe word.c wordres.o \
 *     -lshell32 -ladvapi32 -static
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wchar.h>

/* the app this launcher opens (GitHub Pages build of apps/docs renderer) */
static const wchar_t APP_URL[] = L"https://etb190.github.io/word/";

/** where the isolated browser profile and the start page live */
static const wchar_t APP_DIR[] = L"Word";

/** absolute fallback paths tried when the registry lookup misses */
static const wchar_t *const EDGE_PATHS[] = {
    L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
    L"C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
};
static const wchar_t *const CHROME_PATHS[] = {
    L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
    L"C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
};

/* ------------------------------------------------------------------ */
/* browser discovery                                                   */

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

/* ------------------------------------------------------------------ */
/* start page                                                          */

/** write the embedded start.html resource to path; TRUE on success */
static BOOL writeStartPage(const wchar_t *path) {
    HRSRC res = FindResourceW(NULL, MAKEINTRESOURCEW(1), RT_RCDATA);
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

/* ------------------------------------------------------------------ */

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR pCmdLine, int nShow) {
    wchar_t browsers[4][MAX_PATH];
    int count, i;
    wchar_t base[MAX_PATH];
    wchar_t appDir[MAX_PATH];
    wchar_t startPage[MAX_PATH];
    wchar_t profileDir[MAX_PATH];
    wchar_t startUrl[MAX_PATH * 4 + 16];
    BOOL haveStart = FALSE;

    (void)hInst;
    (void)hPrev;
    (void)pCmdLine;
    (void)nShow;

    count = findBrowsers(browsers, 4);

    /* prepare %LOCALAPPDATA%\Word\<start.html, ShellProfile> */
    if (SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, base) == S_OK) {
        swprintf(appDir, MAX_PATH, L"%s\\%s", base, APP_DIR);
        CreateDirectoryW(appDir, NULL); /* ok if it already exists */
        swprintf(startPage, MAX_PATH, L"%s\\start.html", appDir);
        swprintf(profileDir, MAX_PATH, L"%s\\%s\\ShellProfile", base, APP_DIR);
        haveStart = writeStartPage(startPage);
    }

    /* the page to open: our start page when available, the app otherwise */
    if (haveStart && !fileUrlFromPath(startPage, startUrl, MAX_PATH * 4 + 16)) {
        lstrcpynW(startUrl, APP_URL, MAX_PATH * 4 + 16);
    } else if (!haveStart) {
        lstrcpynW(startUrl, APP_URL, MAX_PATH * 4 + 16);
    }

    /* try each browser: isolated profile, no first-run friction, app window */
    for (i = 0; i < count; i++) {
        wchar_t cmdline[2100];
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        if (haveStart) {
            swprintf(cmdline, 2100,
                     L"\"%s\" --user-data-dir=\"%s\" --no-first-run "
                     L"--no-default-browser-check --disable-session-crashed-bubble "
                     L"--disable-sync --window-size=1280,832 --app=%s",
                     browsers[i], profileDir, startUrl);
        } else {
            swprintf(cmdline, 2100, L"\"%s\" --app=%s", browsers[i], startUrl);
        }
        ZeroMemory(&si, sizeof(si));
        si.cb = sizeof(si);
        ZeroMemory(&pi, sizeof(pi));
        if (CreateProcessW(browsers[i], cmdline, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return 0;
        }
    }

    /* last resort: the default browser (the start page still guides the user) */
    ShellExecuteW(NULL, L"open", startUrl, NULL, NULL, SW_SHOWNORMAL);
    return 0;
}
