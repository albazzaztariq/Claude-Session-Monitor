/*
 * Claude Session Monitor — AppBar overlay for Windows taskbar
 * Monitors Claude Code sessions via JSONL files, shows status overlay on taskbar.
 * Registers as a Windows AppBar so it sits properly with the taskbar.
 *
 * Build: gcc -O2 -mwindows -municode -o claude_monitor.exe claude_monitor.c -lshell32 -luser32 -lgdi32
 */

#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>

#define MAX_SESSIONS 8
#define POLL_TIMER_ID 1
#define POLL_INTERVAL 2000
#define IDLE_THRESHOLD 15000
#define WM_APPBAR_CALLBACK (WM_USER + 1)
#define LINE_HEIGHT 16
#define OVERLAY_WIDTH 180
#define OVERLAY_MARGIN 4

#define IDM_SETTINGS 1001
#define IDM_REPORT   1002
#define IDM_GITHUB   1003
#define IDM_EXIT     1004

/* --- Custom context menu (topmost popup, owned by overlay) --- */
#define MENU_ITEM_HEIGHT 24
#define MENU_PADDING 4
#define MENU_HPAD 12
#define MENU_WIDTH 185

static HWND g_hMenuWnd = NULL;
static void DismissMenu(void);

typedef struct { UINT id; WCHAR text[64]; int separator; } CustomMenuItem;
static CustomMenuItem g_menuItems[] = {
    { IDM_SETTINGS, L"Settings",          0 },
    { IDM_REPORT,   L"Report an Issue",   0 },
    { IDM_GITHUB,   L"App/Author GitHub", 0 },
    { 0,            L"",                  1 },
    { IDM_EXIT,     L"Exit",              0 },
};
#define MENU_ITEM_COUNT (sizeof(g_menuItems)/sizeof(g_menuItems[0]))
static int g_menuHover = -1;

/* --- Config persistence --- */
static wchar_t g_configPath[MAX_PATH] = {0};

static void config_init_path(void) {
    /* Config file lives next to the exe */
    GetModuleFileNameW(NULL, g_configPath, MAX_PATH);
    wchar_t* lastSlash = wcsrchr(g_configPath, L'\\');
    if (lastSlash) *(lastSlash + 1) = 0;
    wcscat(g_configPath, L"claude_monitor.cfg");
}

static void config_save(int x, int y, int w, int h) {
    FILE* f = _wfopen(g_configPath, L"w");
    if (!f) return;
    fprintf(f, "x=%d\ny=%d\nw=%d\nh=%d\n", x, y, w, h);
    fclose(f);
}

static int config_load(int* x, int* y, int* w, int* h) {
    FILE* f = _wfopen(g_configPath, L"r");
    if (!f) return 0;
    int got = 0;
    got += fscanf(f, "x=%d\n", x);
    got += fscanf(f, "y=%d\n", y);
    got += fscanf(f, "w=%d\n", w);
    got += fscanf(f, "h=%d\n", h);
    fclose(f);
    return got == 4;
}

typedef struct {
    HWND hwnd;
    wchar_t alias[32];
    wchar_t status[16];
    wchar_t jsonlPath[MAX_PATH];
    LARGE_INTEGER lastSize;
    DWORD lastActivity;
    int wasIdle;
    int active;
} Session;

static Session g_sessions[MAX_SESSIONS];
static int g_sessionCount = 0;
static HWND g_hwnd = NULL;
static HFONT g_font = NULL;
static APPBARDATA g_abd = {0};
static int g_registered = 0;

static const wchar_t* classify_tool(const char* tool) {
    if (!tool || !*tool) return L"Working";
    if (strcmp(tool, "Bash") == 0) return L"Bash";
    if (strcmp(tool, "Read") == 0) return L"Reading";
    if (strcmp(tool, "Write") == 0) return L"Writing";
    if (strcmp(tool, "Edit") == 0) return L"Coding";
    if (strcmp(tool, "Grep") == 0 || strcmp(tool, "Glob") == 0) return L"Searching";
    if (strcmp(tool, "WebFetch") == 0 || strcmp(tool, "WebSearch") == 0) return L"Browsing";
    if (strcmp(tool, "Agent") == 0) return L"Delegating";
    if (strcmp(tool, "TaskCreate") == 0 || strcmp(tool, "TaskUpdate") == 0) return L"Planning";
    return L"Working";
}

static const wchar_t* get_last_tool(const wchar_t* path) {
    static char toolBuf[64];
    HANDLE hFile = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, 0, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return L"";

    LARGE_INTEGER size;
    GetFileSizeEx(hFile, &size);
    LONGLONG seekTo = size.QuadPart > 4096 ? size.QuadPart - 4096 : 0;
    LARGE_INTEGER seekPos;
    seekPos.QuadPart = seekTo;
    SetFilePointerEx(hFile, seekPos, NULL, FILE_BEGIN);

    char buf[4097];
    DWORD bytesRead = 0;
    ReadFile(hFile, buf, 4096, &bytesRead, NULL);
    CloseHandle(hFile);
    buf[bytesRead] = 0;

    char* last = NULL;
    char* p = buf;
    while ((p = strstr(p, "\"name\":\"")) != NULL) {
        last = p + 8;
        p = last;
    }
    if (!last) return L"";

    char* end = strchr(last, '"');
    if (!end || end - last >= 63) return L"";
    int len = (int)(end - last);
    memcpy(toolBuf, last, len);
    toolBuf[len] = 0;

    return classify_tool(toolBuf);
}

static void flash_window(HWND hwnd) {
    FLASHWINFO fi = {0};
    fi.cbSize = sizeof(fi);
    fi.hwnd = hwnd;
    fi.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
    FlashWindowEx(&fi);
}

static void stop_flash(HWND hwnd) {
    FLASHWINFO fi = {0};
    fi.cbSize = sizeof(fi);
    fi.hwnd = hwnd;
    fi.dwFlags = FLASHW_STOP;
    FlashWindowEx(&fi);
}

/* Extract session name from terminal title.
   Terminal titles from /rename look like: "sessionname — Claude Code"
   or after alias: "alias - Claude Code" or just the alias itself.
   We want to extract the meaningful name, not "Claude Code". */
static void extract_session_name(const wchar_t* title, wchar_t* out, int outLen) {
    /* Look for " — " (em dash, used by Claude Code /rename) */
    const wchar_t* emDash = wcsstr(title, L" \x2014 ");
    if (emDash) {
        int len = (int)(emDash - title);
        if (len >= outLen) len = outLen - 1;
        wcsncpy(out, title, len);
        out[len] = 0;
        return;
    }

    /* Look for " - " (regular dash) */
    const wchar_t* dash = wcsstr(title, L" - ");
    if (dash) {
        int len = (int)(dash - title);
        if (len >= outLen) len = outLen - 1;
        wcsncpy(out, title, len);
        out[len] = 0;
        return;
    }

    /* Just use the title as-is */
    wcsncpy(out, title, outLen - 1);
    out[outLen - 1] = 0;
}

static BOOL CALLBACK enum_windows_cb(HWND hwnd, LPARAM lParam) {
    (void)lParam;
    if (!IsWindowVisible(hwnd)) return TRUE;

    wchar_t title[256] = {0};
    GetWindowTextW(hwnd, title, 255);
    if (!title[0]) return TRUE;

    /* Filter: must be a WindowsTerminal window with title starting with ? emoji */
    /* The ? is U+1F535 encoded as a surrogate pair: 0xD83D 0xDD35 */
    /* But Claude Code uses various emoji — just check for WindowsTerminal + common emoji prefixes */
    /* Simpler: check if the process is WindowsTerminal and title starts with a non-ASCII char */
    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, wpid);
    if (!hProc) return TRUE;
    wchar_t procPath[MAX_PATH] = {0};
    DWORD pathLen = MAX_PATH;
    QueryFullProcessImageNameW(hProc, 0, procPath, &pathLen);
    CloseHandle(hProc);

    _wcslwr(procPath);
    if (!wcsstr(procPath, L"windowsterminal"))
        return TRUE;

    /* Claude Code sessions have emoji prefixes that may render as surrogate pairs
       or as '?' depending on the API. Also match "claude" in title as fallback. */
    int isClaudeSession = 0;

    /* Check 1: starts with high Unicode (real emoji via wide API) */
    if (title[0] >= 0x2000 || (title[0] >= 0xD800 && title[0] <= 0xDBFF))
        isClaudeSession = 1;

    /* Check 2: starts with '?' followed by space (emoji rendered as ? in ANSI fallback) */
    if (!isClaudeSession && title[0] == L'?' && title[1] == L' ')
        isClaudeSession = 1;

    /* Check 3: contains "claude" (fallback) */
    if (!isClaudeSession) {
        wchar_t lower[256];
        wcscpy(lower, title);
        _wcslwr(lower);
        if (wcsstr(lower, L"claude"))
            isClaudeSession = 1;
    }

    if (!isClaudeSession) return TRUE;
    if (g_sessionCount >= MAX_SESSIONS) return FALSE;

    Session* s = &g_sessions[g_sessionCount];
    s->hwnd = hwnd;
    s->active = 1;

    /* Skip emoji/? prefix to get the session name */
    const wchar_t* nameStart = title;
    /* Skip surrogate pairs */
    while (*nameStart && ((*nameStart >= 0xD800 && *nameStart <= 0xDFFF) || *nameStart >= 0x2000)) nameStart++;
    /* Skip '?' that replaced emoji */
    if (nameStart == title && *nameStart == L'?') nameStart++;
    /* Skip spaces */
    while (*nameStart == L' ') nameStart++;

    extract_session_name(nameStart, s->alias, 31);

    g_sessionCount++;
    return TRUE;
}

/* Rename-to-UUID map entry */
typedef struct { char name[64]; char uuid[48]; } RenameEntry;
static RenameEntry g_renames[128];
static int g_renameCount = 0;

/* Build rename map from history.jsonl — last /rename per sessionId wins */
static void load_rename_map(const char* histPath) {
    g_renameCount = 0;
    FILE* f = fopen(histPath, "r");
    if (!f) return;

    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        /* Look for "/rename " in "display" field */
        char* disp = strstr(line, "\"display\":\"/rename ");
        if (!disp) continue;
        disp += 19; /* skip past "display":"/rename  */
        char* dispEnd = strchr(disp, '"');
        if (!dispEnd || dispEnd - disp >= 63) continue;

        char name[64];
        int nameLen = (int)(dispEnd - disp);
        memcpy(name, disp, nameLen);
        name[nameLen] = 0;

        /* Extract sessionId */
        char* sid = strstr(line, "\"sessionId\":\"");
        if (!sid) continue;
        sid += 13;
        char* sidEnd = strchr(sid, '"');
        if (!sidEnd || sidEnd - sid >= 47) continue;

        char uuid[48];
        int uuidLen = (int)(sidEnd - sid);
        memcpy(uuid, sid, uuidLen);
        uuid[uuidLen] = 0;

        /* Update or add — last rename for this UUID wins */
        int updated = 0;
        for (int i = 0; i < g_renameCount; i++) {
            if (strcmp(g_renames[i].uuid, uuid) == 0) {
                strcpy(g_renames[i].name, name);
                updated = 1;
                break;
            }
        }
        if (!updated && g_renameCount < 128) {
            strcpy(g_renames[g_renameCount].name, name);
            strcpy(g_renames[g_renameCount].uuid, uuid);
            g_renameCount++;
        }
    }
    fclose(f);

    /* Also load aliases file as fallback */
    char aliasPath[MAX_PATH];
    char userProfile[MAX_PATH];
    GetEnvironmentVariableA("USERPROFILE", userProfile, MAX_PATH);
    snprintf(aliasPath, MAX_PATH, "%s\\.claude-aliases.json", userProfile);

    FILE* af = fopen(aliasPath, "r");
    if (!af) return;
    char abuf[4096] = {0};
    fread(abuf, 1, sizeof(abuf)-1, af);
    fclose(af);

    /* Parse alias entries — only add if UUID not already in rename map */
    char* p = abuf;
    while ((p = strchr(p, '"')) != NULL) {
        p++;
        char* keyEnd = strchr(p, '"');
        if (!keyEnd) break;
        int kl = (int)(keyEnd - p);
        if (kl >= 63) { p = keyEnd + 1; continue; }
        char key[64];
        memcpy(key, p, kl);
        key[kl] = 0;
        p = keyEnd + 1;

        /* Find value */
        char* colon = strchr(p, ':');
        if (!colon) break;
        p = colon + 1;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '"') continue;
        p++;
        char* valEnd = strchr(p, '"');
        if (!valEnd) break;
        int vl = (int)(valEnd - p);
        if (vl >= 47) { p = valEnd + 1; continue; }
        char val[48];
        memcpy(val, p, vl);
        val[vl] = 0;
        p = valEnd + 1;

        /* Only add if not already in rename map */
        int exists = 0;
        for (int i = 0; i < g_renameCount; i++) {
            if (strcmp(g_renames[i].uuid, val) == 0) { exists = 1; break; }
        }
        if (!exists && g_renameCount < 128) {
            strcpy(g_renames[g_renameCount].name, key);
            strcpy(g_renames[g_renameCount].uuid, val);
            g_renameCount++;
        }
    }
}

static void find_jsonl_files(void) {
    char userProfileA[MAX_PATH];
    GetEnvironmentVariableA("USERPROFILE", userProfileA, MAX_PATH);

    /* Reload rename map */
    char histPath[MAX_PATH];
    snprintf(histPath, MAX_PATH, "%s\\.claude\\history.jsonl", userProfileA);
    load_rename_map(histPath);

    wchar_t userProfile[MAX_PATH];
    GetEnvironmentVariableW(L"USERPROFILE", userProfile, MAX_PATH);
    wchar_t basePath[MAX_PATH];
    swprintf(basePath, MAX_PATH, L"%s\\.claude\\projects", userProfile);

    for (int i = 0; i < g_sessionCount; i++) {
        if (g_sessions[i].jsonlPath[0]) continue;

        /* Convert window alias to narrow for matching */
        char narrowAlias[64] = {0};
        WideCharToMultiByte(CP_UTF8, 0, g_sessions[i].alias, -1, narrowAlias, 63, NULL, NULL);

        /* Find UUID by matching name — exact first, then prefix */
        char uuid[48] = {0};
        for (int j = 0; j < g_renameCount; j++) {
            if (_stricmp(g_renames[j].name, narrowAlias) == 0) {
                strcpy(uuid, g_renames[j].uuid);
                break;
            }
        }
        if (!uuid[0]) {
            int aliasLen = (int)strlen(narrowAlias);
            for (int j = 0; j < g_renameCount; j++) {
                if (_strnicmp(g_renames[j].name, narrowAlias, aliasLen) == 0) {
                    strcpy(uuid, g_renames[j].uuid);
                    break;
                }
            }
        }

        if (uuid[0]) {
            wchar_t wUuid[128];
            MultiByteToWideChar(CP_UTF8, 0, uuid, -1, wUuid, 128);

            /* Search for UUID.jsonl in project subdirs */
            wchar_t searchPat[MAX_PATH];
            swprintf(searchPat, MAX_PATH, L"%s\\*", basePath);
            WIN32_FIND_DATAW fd;
            HANDLE hFind = FindFirstFileW(searchPat, &fd);
            if (hFind != INVALID_HANDLE_VALUE) {
                do {
                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                    if (fd.cFileName[0] == L'.') continue;
                    wchar_t jsonlFile[MAX_PATH];
                    swprintf(jsonlFile, MAX_PATH, L"%s\\%s\\%s.jsonl", basePath, fd.cFileName, wUuid);
                    if (GetFileAttributesW(jsonlFile) != INVALID_FILE_ATTRIBUTES) {
                        wcscpy(g_sessions[i].jsonlPath, jsonlFile);
                        break;
                    }
                } while (FindNextFileW(hFind, &fd));
                FindClose(hFind);
            }
        }

        /* No name match — try to assign by elimination.
           Find active JSONLs (modified < 60s ago) not yet assigned to any session. */
        if (!g_sessions[i].jsonlPath[0]) {
            wchar_t searchPat2[MAX_PATH];
            swprintf(searchPat2, MAX_PATH, L"%s\\*", basePath);
            WIN32_FIND_DATAW fd5;
            HANDLE hFind5 = FindFirstFileW(searchPat2, &fd5);
            if (hFind5 != INVALID_HANDLE_VALUE) {
                FILETIME bestTime = {0};
                wchar_t bestPath[MAX_PATH] = {0};
                FILETIME now;
                GetSystemTimeAsFileTime(&now);
                ULARGE_INTEGER nowU;
                nowU.LowPart = now.dwLowDateTime;
                nowU.HighPart = now.dwHighDateTime;

                do {
                    if (!(fd5.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                    if (fd5.cFileName[0] == L'.') continue;
                    wchar_t subPat2[MAX_PATH];
                    swprintf(subPat2, MAX_PATH, L"%s\\%s\\*.jsonl", basePath, fd5.cFileName);
                    WIN32_FIND_DATAW fd6;
                    HANDLE hFind6 = FindFirstFileW(subPat2, &fd6);
                    if (hFind6 != INVALID_HANDLE_VALUE) {
                        do {
                            /* Only consider files modified in last 60 seconds */
                            ULARGE_INTEGER ftU;
                            ftU.LowPart = fd6.ftLastWriteTime.dwLowDateTime;
                            ftU.HighPart = fd6.ftLastWriteTime.dwHighDateTime;
                            if (nowU.QuadPart - ftU.QuadPart > 6000000000ULL) continue; /* > 10min */

                            wchar_t fullPath[MAX_PATH];
                            swprintf(fullPath, MAX_PATH, L"%s\\%s\\%s", basePath, fd5.cFileName, fd6.cFileName);
                            int taken = 0;
                            for (int j = 0; j < g_sessionCount; j++) {
                                if (j != i && wcscmp(g_sessions[j].jsonlPath, fullPath) == 0) { taken = 1; break; }
                            }
                            if (!taken && CompareFileTime(&fd6.ftLastWriteTime, &bestTime) > 0) {
                                bestTime = fd6.ftLastWriteTime;
                                wcscpy(bestPath, fullPath);
                            }
                        } while (FindNextFileW(hFind6, &fd6));
                        FindClose(hFind6);
                    }
                } while (FindNextFileW(hFind5, &fd5));
                FindClose(hFind5);

                if (bestPath[0])
                    wcscpy(g_sessions[i].jsonlPath, bestPath);
            }
        }

        if (!g_sessions[i].jsonlPath[0]) {
            wcscpy(g_sessions[i].status, L"?");
        }
    }
}

static void update_sessions(void) {
    DWORD now = GetTickCount();
    for (int i = 0; i < g_sessionCount; i++) {
        Session* s = &g_sessions[i];
        if (!s->jsonlPath[0]) continue;

        HANDLE hFile = CreateFileW(s->jsonlPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   NULL, OPEN_EXISTING, 0, NULL);
        if (hFile == INVALID_HANDLE_VALUE) continue;

        LARGE_INTEGER curSize;
        GetFileSizeEx(hFile, &curSize);
        CloseHandle(hFile);

        if (curSize.QuadPart != s->lastSize.QuadPart) {
            s->lastSize = curSize;
            s->lastActivity = now;
            const wchar_t* tool = get_last_tool(s->jsonlPath);
            if (tool[0])
                wcscpy(s->status, tool);
            else
                wcscpy(s->status, L"Working");

            if (s->wasIdle) {
                s->wasIdle = 0;
                stop_flash(s->hwnd);
            }
        }

        DWORD elapsed = now - s->lastActivity;
        if (elapsed > IDLE_THRESHOLD && wcscmp(s->status, L"Idle") != 0) {
            wcscpy(s->status, L"Idle");
            if (!s->wasIdle) {
                s->wasIdle = 1;
                flash_window(s->hwnd);
            }
        }
    }

    HWND fg = GetForegroundWindow();
    for (int i = 0; i < g_sessionCount; i++) {
        if (g_sessions[i].hwnd == fg && g_sessions[i].wasIdle) {
            g_sessions[i].wasIdle = 0;
            stop_flash(g_sessions[i].hwnd);
        }
    }
}

static void register_appbar(HWND hwnd) {
    g_abd.cbSize = sizeof(APPBARDATA);
    g_abd.hWnd = hwnd;
    g_abd.uCallbackMessage = WM_APPBAR_CALLBACK;
    if (SHAppBarMessage(ABM_NEW, &g_abd)) {
        g_registered = 1;
    }
}

static void unregister_appbar(void) {
    if (g_registered) {
        SHAppBarMessage(ABM_REMOVE, &g_abd);
        g_registered = 0;
    }
}

/* Position overlay ON the taskbar, sized to session count */
static int g_userDragged = 0;
static int g_userResized = 0;
static int g_isDragging = 0;
static int g_menuOpen = 0;
static int g_dragX = -1, g_dragY = -1;
static int g_userW = 0, g_userH = 0;
#define RESIZE_BORDER 5

/* --- Custom menu helpers --- */

static int menu_calc_height(void) {
    int h = MENU_PADDING * 2;
    for (int i = 0; i < (int)MENU_ITEM_COUNT; i++)
        h += g_menuItems[i].separator ? 9 : MENU_ITEM_HEIGHT;
    return h;
}

static int menu_hit_test(int mouseY) {
    int y = MENU_PADDING;
    for (int i = 0; i < (int)MENU_ITEM_COUNT; i++) {
        if (g_menuItems[i].separator) { y += 9; continue; }
        if (mouseY >= y && mouseY < y + MENU_ITEM_HEIGHT) return i;
        y += MENU_ITEM_HEIGHT;
    }
    return -1;
}

static LRESULT CALLBACK MenuWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);

        HBRUSH bgBrush = CreateSolidBrush(RGB(30, 30, 40));
        FillRect(hdc, &rc, bgBrush);
        DeleteObject(bgBrush);

        HPEN pen = CreatePen(PS_SOLID, 1, RGB(70, 70, 90));
        HPEN oldPen = (HPEN)SelectObject(hdc, pen);
        HBRUSH oldBr = (HBRUSH)SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Rectangle(hdc, 0, 0, rc.right, rc.bottom);
        SelectObject(hdc, oldPen);
        SelectObject(hdc, oldBr);
        DeleteObject(pen);

        SetBkMode(hdc, TRANSPARENT);
        HFONT hFont = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HFONT hOldFont = (HFONT)SelectObject(hdc, hFont);

        int y = MENU_PADDING;
        for (int i = 0; i < (int)MENU_ITEM_COUNT; i++) {
            if (g_menuItems[i].separator) {
                RECT sep = { 6, y + 4, rc.right - 6, y + 5 };
                HBRUSH sepBr = CreateSolidBrush(RGB(60, 60, 80));
                FillRect(hdc, &sep, sepBr);
                DeleteObject(sepBr);
                y += 9;
            } else {
                RECT itemRc = { 1, y, rc.right - 1, y + MENU_ITEM_HEIGHT };
                if (i == g_menuHover) {
                    HBRUSH hlBr = CreateSolidBrush(RGB(55, 55, 75));
                    FillRect(hdc, &itemRc, hlBr);
                    DeleteObject(hlBr);
                    SetTextColor(hdc, RGB(255, 255, 255));
                } else {
                    SetTextColor(hdc, RGB(210, 210, 220));
                }
                itemRc.left += MENU_HPAD;
                DrawTextW(hdc, g_menuItems[i].text, -1, &itemRc,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                y += MENU_ITEM_HEIGHT;
            }
        }
        SelectObject(hdc, hOldFont);
        DeleteObject(hFont);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_MOUSEMOVE: {
        int newHover = menu_hit_test(GET_Y_LPARAM(lp));
        if (newHover != g_menuHover) {
            g_menuHover = newHover;
            InvalidateRect(hwnd, NULL, FALSE);
        }
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }

    case WM_MOUSELEAVE:
        g_menuHover = -1;
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        /* Click inside the menu — check if it's on an item */
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (!PtInRect(&rc, pt)) {
            /* Click was outside (captured) — dismiss */
            ShowWindow(hwnd, SW_HIDE);
            g_menuOpen = 0;
            g_menuHover = -1;
            ReleaseCapture();
        }
        return 0;
    }

    case WM_LBUTTONUP:
    case WM_RBUTTONUP: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (!PtInRect(&rc, pt)) {
            /* Release outside — dismiss without action */
            ShowWindow(hwnd, SW_HIDE);
            g_menuOpen = 0;
            g_menuHover = -1;
            ReleaseCapture();
            return 0;
        }
        int idx = menu_hit_test(pt.y);
        if (idx >= 0 && !g_menuItems[idx].separator) {
            UINT id = g_menuItems[idx].id;
            ShowWindow(hwnd, SW_HIDE);
            g_menuOpen = 0;
            g_menuHover = -1;
            ReleaseCapture();
            PostMessageW(g_hwnd, WM_COMMAND, id, 0);
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        if ((HWND)lp != hwnd && g_menuOpen) {
            ShowWindow(hwnd, SW_HIDE);
            g_menuOpen = 0;
            g_menuHover = -1;
        }
        return 0;

    case WM_TIMER:
        if (wp == 99 && g_menuOpen) {
            /* Poll: if left or right mouse button is pressed outside menu, dismiss */
            if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) || (GetAsyncKeyState(VK_RBUTTON) & 0x8000)) {
                POINT cpt;
                GetCursorPos(&cpt);
                RECT mr;
                GetWindowRect(hwnd, &mr);
                if (!PtInRect(&mr, cpt)) {
                    DismissMenu();
                    KillTimer(hwnd, 99);
                }
            }
        }
        return 0;

    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) {
            ShowWindow(hwnd, SW_HIDE);
            g_menuOpen = 0;
            g_menuHover = -1;
            ReleaseCapture();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void DismissMenu(void) {
    if (g_menuOpen) {
        KillTimer(g_hMenuWnd, 99);
        ShowWindow(g_hMenuWnd, SW_HIDE);
        g_menuOpen = 0;
        g_menuHover = -1;
        ReleaseCapture();
    }
}

static void ShowCustomMenu(int screenX, int screenY) {
    int menuH = menu_calc_height();
    int x = screenX;
    int y = screenY - menuH;
    int scrW = GetSystemMetrics(SM_CXSCREEN);
    if (x + MENU_WIDTH > scrW) x = scrW - MENU_WIDTH;
    if (x < 0) x = 0;
    if (y < 0) y = screenY;

    g_menuOpen = 1;
    g_menuHover = -1;

    /* Position menu above overlay in z-order: place overlay just below menu */
    SetWindowPos(g_hMenuWnd, HWND_TOPMOST,
        x, y, MENU_WIDTH, menuH,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetWindowPos(g_hwnd, g_hMenuWnd,
        0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    InvalidateRect(g_hMenuWnd, NULL, TRUE);
    SetCapture(g_hMenuWnd);
    SetTimer(g_hMenuWnd, 99, 50, NULL);
}

static void position_appbar(void) {
    if (!g_hwnd) return;  /* called from WM_CREATE before g_hwnd is assigned */

    /* If user has dragged/resized, respect custom position and width.
       Height always auto-fits session count — never clip sessions. */
    if (g_userDragged || g_userResized) {
        int count = g_sessionCount > 0 ? g_sessionCount : 1;
        int w = g_userResized ? g_userW : OVERLAY_WIDTH;
        int h = count * LINE_HEIGHT + OVERLAY_MARGIN * 2;
        int x = g_userDragged ? g_dragX : (GetSystemMetrics(SM_CXSCREEN) - w - 10);
        int y = g_userDragged ? g_dragY : 0;
        SetWindowPos(g_hwnd, HWND_TOPMOST, x, y, w, h,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        return;
    }

    RECT taskbarRect;
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", NULL);
    if (!taskbar) return;
    GetWindowRect(taskbar, &taskbarRect);

    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int count = g_sessionCount > 0 ? g_sessionCount : 1;
    int height = count * LINE_HEIGHT + OVERLAY_MARGIN * 2;
    int taskbarH = taskbarRect.bottom - taskbarRect.top;

    /* Align to top of taskbar, clamped so it never goes off-screen */
    int x = screenW - OVERLAY_WIDTH - 10;
    int y = taskbarRect.top + 2;
    if (y + height > taskbarRect.bottom)
        y = taskbarRect.bottom - height;

    SetWindowPos(g_hwnd, HWND_TOPMOST, x, y, OVERLAY_WIDTH, height,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static void paint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);

    RECT rc;
    GetClientRect(hwnd, &rc);

    HBRUSH bgBrush = CreateSolidBrush(RGB(13, 17, 23));
    FillRect(hdc, &rc, bgBrush);
    DeleteObject(bgBrush);

    /* Border */
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(48, 54, 61));
    HPEN oldPen = (HPEN)SelectObject(hdc, pen);
    HBRUSH oldBrush = (HBRUSH)SelectObject(hdc, GetStockObject(NULL_BRUSH));
    Rectangle(hdc, 0, 0, rc.right, rc.bottom);
    SelectObject(hdc, oldPen);
    SelectObject(hdc, oldBrush);
    DeleteObject(pen);

    SetBkMode(hdc, TRANSPARENT);
    HFONT oldFont = (HFONT)SelectObject(hdc, g_font);

    for (int i = 0; i < g_sessionCount; i++) {
        int yTop = OVERLAY_MARGIN + i * LINE_HEIGHT;
        int yBot = OVERLAY_MARGIN + (i + 1) * LINE_HEIGHT;
        COLORREF statusColor;
        if (wcscmp(g_sessions[i].status, L"Idle") == 0)
            statusColor = RGB(255, 55, 55);
        else if (wcscmp(g_sessions[i].status, L"?") == 0)
            statusColor = RGB(130, 130, 130);
        else
            statusColor = RGB(100, 220, 100);

        /* Measure status text width */
        wchar_t statusText[24];
        swprintf(statusText, 24, L": %s", g_sessions[i].status);
        SIZE statusSize;
        GetTextExtentPoint32W(hdc, statusText, (int)wcslen(statusText), &statusSize);

        /* Draw status right-aligned */
        int statusX = rc.right - OVERLAY_MARGIN - statusSize.cx;
        SetTextColor(hdc, statusColor);
        RECT statusRect = {statusX, yTop, rc.right - OVERLAY_MARGIN, yBot};
        DrawTextW(hdc, statusText, -1, &statusRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

        /* Draw name in remaining space, truncated */
        SetTextColor(hdc, statusColor);
        RECT nameRect = {OVERLAY_MARGIN + 1, yTop, statusX, yBot};
        DrawTextW(hdc, g_sessions[i].alias, -1, &nameRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    }

    if (g_sessionCount == 0) {
        SetTextColor(hdc, RGB(100, 100, 100));
        RECT lineRect = {OVERLAY_MARGIN + 1, OVERLAY_MARGIN, rc.right - OVERLAY_MARGIN, rc.bottom - OVERLAY_MARGIN};
        DrawTextW(hdc, L"No sessions", -1, &lineRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
    }

    SelectObject(hdc, oldFont);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        g_font = CreateFontW(-11, 0, 0, 0, FW_NORMAL, 0, 0, 0,
                             DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
        register_appbar(hwnd);
        SetTimer(hwnd, POLL_TIMER_ID, POLL_INTERVAL, NULL);
        position_appbar();
        return 0;

    case WM_TIMER:
        if (wParam == POLL_TIMER_ID) {
            Session old[MAX_SESSIONS];
            int oldCount = g_sessionCount;
            memcpy(old, g_sessions, sizeof(g_sessions));

            g_sessionCount = 0;
            memset(g_sessions, 0, sizeof(g_sessions));
            EnumWindows(enum_windows_cb, 0);

            if (g_sessionCount > 0)
                find_jsonl_files();

            /* Restore persistent state */
            for (int i = 0; i < g_sessionCount; i++) {
                for (int j = 0; j < oldCount; j++) {
                    if (g_sessions[i].hwnd == old[j].hwnd) {
                        g_sessions[i].lastSize = old[j].lastSize;
                        g_sessions[i].lastActivity = old[j].lastActivity;
                        g_sessions[i].wasIdle = old[j].wasIdle;
                        if (old[j].status[0])
                            wcscpy(g_sessions[i].status, old[j].status);
                        if (old[j].jsonlPath[0])
                            wcscpy(g_sessions[i].jsonlPath, old[j].jsonlPath);
                        break;
                    }
                }
                if (!g_sessions[i].status[0])
                    wcscpy(g_sessions[i].status, L"Idle");
            }

            update_sessions();
            position_appbar();
            InvalidateRect(hwnd, NULL, TRUE);
        }
        return 0;

    case WM_PAINT:
        paint(hwnd);
        return 0;

    case WM_APPBAR_CALLBACK:
        if (wParam == ABN_POSCHANGED)
            position_appbar();
        return 0;

    case WM_NCHITTEST: {
        /* Provide resize zones on edges and corner */
        POINT pt = {LOWORD(lParam), HIWORD(lParam)};
        RECT wr;
        GetWindowRect(hwnd, &wr);
        int atRight = (pt.x >= wr.right - RESIZE_BORDER);
        int atBottom = (pt.y >= wr.bottom - RESIZE_BORDER);
        int atLeft = (pt.x <= wr.left + RESIZE_BORDER);
        int atTop = (pt.y <= wr.top + RESIZE_BORDER);

        if (atBottom && atRight) return HTBOTTOMRIGHT;
        if (atBottom && atLeft) return HTBOTTOMLEFT;
        if (atTop && atRight) return HTTOPRIGHT;
        if (atTop && atLeft) return HTTOPLEFT;
        if (atBottom) return HTBOTTOM;
        if (atRight) return HTRIGHT;
        if (atLeft) return HTLEFT;
        if (atTop) return HTTOP;
        return HTCAPTION; /* anywhere else = drag to move */
    }

    case WM_EXITSIZEMOVE: {
        /* Save position and size after drag or resize */
        RECT wr;
        GetWindowRect(hwnd, &wr);
        g_dragX = wr.left;
        g_dragY = wr.top;
        g_userDragged = 1;
        g_userW = wr.right - wr.left;
        g_userH = wr.bottom - wr.top;
        g_userResized = 1;
        config_save(g_dragX, g_dragY, g_userW, g_userH);
        return 0;
    }

    case WM_NCRBUTTONUP:
    case WM_RBUTTONUP: {
        POINT pt;
        GetCursorPos(&pt);
        ShowCustomMenu(pt.x, pt.y);
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDM_SETTINGS:
            g_menuOpen = 1;
            SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            MessageBoxW(hwnd, L"Settings coming soon.", L"Claude Monitor", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
            g_menuOpen = 0;
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            break;
        case IDM_REPORT:
            ShellExecuteW(NULL, L"open", L"https://github.com/albazzaztariq/Claude-Session-Monitor/issues/new", NULL, NULL, SW_SHOWNORMAL);
            break;
        case IDM_GITHUB:
            ShellExecuteW(NULL, L"open", L"https://github.com/albazzaztariq/Claude-Session-Monitor", NULL, NULL, SW_SHOWNORMAL);
            break;
        case IDM_EXIT:
            PostQuitMessage(0);
            break;
        }
        return 0;

    case WM_WINDOWPOSCHANGING: {
        WINDOWPOS* wp = (WINDOWPOS*)lParam;
        if (!(wp->flags & SWP_NOZORDER)) {
            if (g_menuOpen && g_hMenuWnd && IsWindowVisible(g_hMenuWnd)) {
                /* Menu is open: stay topmost but directly below the menu window.
                 * This keeps us above everything else while the menu stays above us. */
                wp->hwndInsertAfter = g_hMenuWnd;
            } else {
                wp->hwndInsertAfter = HWND_TOPMOST;
            }
        }
        break;
    }

    case WM_DESTROY: {
        KillTimer(hwnd, POLL_TIMER_ID);
        unregister_appbar();
        /* Save final position/size */
        RECT wr;
        GetWindowRect(hwnd, &wr);
        config_save(wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top);
        if (g_font) DeleteObject(g_font);
        PostQuitMessage(0);
        return 0;
    }

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    return 0;  /* for cases that break out of switch (e.g. WM_WINDOWPOSCHANGING) */
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR cmdLine, int cmdShow) {
    (void)hPrev; (void)cmdLine; (void)cmdShow;

    /* Register overlay window class */
    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(13, 17, 23));
    wc.lpszClassName = L"ClaudeMonitorOverlay";
    RegisterClassExW(&wc);

    /* Register custom menu window class */
    WNDCLASSEXW mcls = {0};
    mcls.cbSize = sizeof(mcls);
    mcls.lpfnWndProc = MenuWndProc;
    mcls.hInstance = hInst;
    mcls.hCursor = LoadCursorW(NULL, IDC_ARROW);
    mcls.lpszClassName = L"ClaudeMonitorMenu";
    RegisterClassExW(&mcls);

    /* Load saved position/size */
    config_init_path();
    int cfgX, cfgY, cfgW, cfgH;
    if (config_load(&cfgX, &cfgY, &cfgW, &cfgH)) {
        g_dragX = cfgX;
        g_dragY = cfgY;
        g_userW = cfgW;
        g_userH = cfgH;
        g_userDragged = 1;
        g_userResized = 1;
    }

    int initW = g_userResized ? g_userW : OVERLAY_WIDTH;
    int initH = g_userResized ? g_userH : (LINE_HEIGHT + OVERLAY_MARGIN * 2);

    g_hwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        L"ClaudeMonitorOverlay", L"Claude Monitor",
        WS_POPUP,
        g_userDragged ? g_dragX : 0, g_userDragged ? g_dragY : 0,
        initW, initH,
        NULL, NULL, hInst, NULL);

    /* IMPORTANT: Set layered attributes BEFORE creating the owned menu window.
     * Creating an owned window triggers WM_WINDOWPOSCHANGING on the owner,
     * which repositions the layered window. If alpha isn't set yet, the
     * window gets into an invisible state that ShowWindow can't recover from. */
    SetLayeredWindowAttributes(g_hwnd, 0, 230, LWA_ALPHA);

    /* Create custom context menu — owned by overlay (hWndParent = g_hwnd).
     * Ownership means Windows keeps this above the overlay in z-order by default.
     * Also topmost so it stays in the topmost group with the overlay. */
    g_hMenuWnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"ClaudeMonitorMenu", NULL,
        WS_POPUP,
        0, 0, MENU_WIDTH, 10,
        g_hwnd,   /* owner = overlay */
        NULL, hInst, NULL);

    ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(g_hwnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    return (int)msg.wParam;
}
