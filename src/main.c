// Mouse Battery: Logitech G Pro X Superlight battery level in the Windows notification area.
// Win32 without CRT, reads HID++ 2.0 through the Lightspeed receiver or the USB cable.

#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#include <windows.h>
#include <winternl.h>
#include <shellapi.h>
#include <setupapi.h>
#include <dbt.h>
#include <imm.h>
#include <hidusage.h>
#include <hidpi.h>
#include <hidsdi.h>
#include <intrin.h>

void *memset(void *d, int c, size_t n) { __stosb(d, (BYTE)c, n); return d; }
void *memcpy(void *d, const void *s, size_t n) { __movsb(d, s, n); return d; }

#define APP         L"MouseBattery"
#define MODEL       L"G Pro X Superlight"
#define RUN_KEY     L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define THEME_KEY   L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize"
#define FONT        L"Segoe UI Variable Text"   // shortcut: Windows 11 UI font; Windows 10 substitutes another sans-serif
#define FONT_WEIGHT FW_NORMAL
#define WM_TRAY     (WM_APP + 1)
#define POLL_SLOW   300000   // safety net: changes normally arrive as events
#define POLL_RETRY  15000    // mouse silent and no link notifications to wait for
#define TIMEOUT     600
#define SW_ID       0x0B
#define ICON_MAX    64
#define PATH_MAX_W  512

enum { ID_REFRESH = 1, ID_AUTOSTART, ID_QUIT };
enum { T_POLL = 1, T_SOON, T_TRIM };
enum { ST_OK, ST_ASLEEP, ST_GONE };

// PID -> HID++ device index (1: through receiver, 0xFF: wired)
static const struct { WORD pid; BYTE idx; } DEVICES[] = {
    { 0xC539, 0x01 }, { 0xC547, 0x01 }, { 0xC54D, 0x01 },
    { 0xC094, 0xFF }, { 0xC09B, 0xFF },
};

// Pending reads that wait for reports the mouse sends on its own:
// [0] long collection (battery events), [1] short collection (receiver link events)
typedef struct { HANDLE h; OVERLAPPED ov; BYTE buf[20]; BOOL busy; } Listener;
static Listener g_lsn[2] = { { INVALID_HANDLE_VALUE }, { INVALID_HANDLE_VALUE } };
#define g_dev g_lsn[0].h

static HWND g_wnd;
static OVERLAPPED g_ov;
static BYTE g_idx, g_feat;
static WORD g_featId;
static int g_pct = -1, g_charge, g_state = ST_GONE;   // g_charge: 0 discharging, 1 charging, 2 full
static int g_alerted = 100;
static BOOL g_arrived;   // a HID device came: the mouse may have moved to its cable
static HICON g_icon;
static UINT g_wmTaskbar;
static NOTIFYICONDATAW g_nid;

static void listen_start(Listener *l) {
    if (l->h == INVALID_HANDLE_VALUE || l->busy) return;
    if (ReadFile(l->h, l->buf, 20, NULL, &l->ov) || GetLastError() == ERROR_IO_PENDING) l->busy = TRUE;
}

static void listen_stop(Listener *l) {
    DWORD n;
    if (!l->busy) return;
    CancelIoEx(l->h, &l->ov);
    GetOverlappedResult(l->h, &l->ov, &n, TRUE);
    l->busy = FALSE;
}

static BOOL io_wait(BOOL started, DWORD ms) {
    DWORD n;
    if (!started && GetLastError() != ERROR_IO_PENDING) return FALSE;
    if (WaitForSingleObject(g_ov.hEvent, ms)) {
        CancelIoEx(g_dev, &g_ov);
        GetOverlappedResult(g_dev, &g_ov, &n, TRUE);
        return FALSE;
    }
    return GetOverlappedResult(g_dev, &g_ov, &n, FALSE);
}

// 1: response, 0: HID++ error, -1: no response
static int hidpp(BYTE feat, BYTE func, BYTE p0, BYTE p1, BYTE r[20]) {
    BYTE req[20] = { 0x11, g_idx, feat, (BYTE)(func << 4 | SW_ID), p0, p1 };
    ULONGLONG end, now;

    listen_stop(&g_lsn[0]);   // otherwise the listener could swallow the response
    if (!io_wait(WriteFile(g_dev, req, 20, NULL, &g_ov), TIMEOUT)) return -1;
    end = GetTickCount64() + TIMEOUT;
    while ((now = GetTickCount64()) < end) {
        if (!io_wait(ReadFile(g_dev, r, 20, NULL, &g_ov), (DWORD)(end - now))) break;
        if (r[0] != 0x11 || r[1] != g_idx) continue;
        if (r[2] == 0xFF && r[3] == feat && r[4] == req[3]) return 0;
        if (r[2] == feat && r[3] == req[3]) return 1;
    }
    return -1;
}

// Some Superlights only report a voltage; map it with a Li-ion discharge curve
static int volt_to_pct(int mv) {
    static const WORD t[13] = { 3500, 3579, 3646, 3671, 3717, 3751, 3778, 3811, 3859, 3922, 3989, 4067, 4186 };
    static const BYTE p[13] = { 0, 2, 5, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100 };
    int i = 1;
    if (mv <= t[0]) return 0;
    if (mv >= t[12]) return 100;
    while (mv > t[i]) i++;
    return p[i - 1] + (mv - t[i - 1]) * (p[i] - p[i - 1]) / (t[i] - t[i - 1]);
}

// Battery events carry the same payload as the matching getter
static void parse_battery(const BYTE *r) {
    if (g_featId == 0x1001) {
        g_pct = volt_to_pct(r[4] << 8 | r[5]);
        // Bit 7: on external power, then 0: charging, 1: full, 2: not charging
        g_charge = !(r[6] & 0x80) ? 0 : (r[6] & 7) == 1 ? 2 : (r[6] & 7) == 0;
    } else {
        g_pct = r[4] > 100 ? 100 : r[4];
        g_charge = r[6] == 3 ? 2 : (r[6] == 1 || r[6] == 2 || r[6] == 4);
    }
}

// HID++ battery features: 0x1004 (unified), 0x1001 (voltage), 0x1000 (status)
static BOOL read_battery(void) {
    static const WORD ids[3] = { 0x1004, 0x1001, 0x1000 };
    BYTE r[20];
    int i, e;

    for (i = 0; !g_feat && i < 3; i++) {
        if ((e = hidpp(0, 0, ids[i] >> 8, (BYTE)ids[i], r)) < 0) return FALSE;
        if (e && r[4]) g_feat = r[4], g_featId = ids[i];
    }
    if (!g_feat || hidpp(g_feat, g_featId == 0x1004, 0, 0, r) <= 0) return FALSE;
    parse_battery(r);
    return TRUE;
}

static void close_device(void) {
    int i;
    for (i = 0; i < 2; i++) {
        listen_stop(&g_lsn[i]);
        if (g_lsn[i].h != INVALID_HANDLE_VALUE) CloseHandle(g_lsn[i].h);
        g_lsn[i].h = INVALID_HANDLE_VALUE;
    }
    g_feat = 0;
}

static HANDLE open_hid(const WCHAR *path, DWORD access, DWORD flags) {
    return CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, flags, NULL);
}

static BOOL has_usage(HANDLE h, USHORT usage) {
    PHIDP_PREPARSED_DATA pp;
    HIDP_CAPS caps;
    BOOL ok;
    if (!HidD_GetPreparsedData(h, &pp)) return FALSE;
    ok = HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS && caps.UsagePage == 0xFF00 && caps.Usage == usage;
    HidD_FreePreparsedData(pp);
    return ok;
}

// Iterates over present HID interfaces; returns each device path in turn, NULL at the end
static const WCHAR *next_hid(HDEVINFO set, GUID *guid, DWORD i) {
    static union { SP_DEVICE_INTERFACE_DETAIL_DATA_W d; BYTE raw[PATH_MAX_W * 2 + 8]; } det;
    SP_DEVICE_INTERFACE_DATA ifd = { sizeof ifd };

    while (SetupDiEnumDeviceInterfaces(set, NULL, guid, i++, &ifd)) {
        det.d.cbSize = sizeof det.d;
        if (SetupDiGetDeviceInterfaceDetailW(set, &ifd, &det.d, sizeof det, NULL, NULL)) return det.d.DevicePath;
    }
    return NULL;
}

// Length of the path up to its "&colNN" part (the interface it belongs to), 0 if none
static int col_prefix(const WCHAR *p) {
    int n;
    for (n = 0; p[n]; n++)
        if (p[n] == '&' && (p[n + 1] | 32) == 'c' && (p[n + 2] | 32) == 'o' && (p[n + 3] | 32) == 'l') return n;
    return 0;
}

// Opens the receiver's short HID++ collection: same interface as the long one, COL01, usage 1
static void open_short(const WCHAR *long_path) {
    static WCHAR base[PATH_MAX_W];
    const WCHAR *p;
    HDEVINFO set;
    GUID guid;
    DWORD i;
    int n = col_prefix(long_path), k;

    if (!n) return;
    lstrcpynW(base, long_path, n + 1);
    HidD_GetHidGuid(&guid);
    set = SetupDiGetClassDevsW(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return;
    for (i = 0; g_lsn[1].h == INVALID_HANDLE_VALUE && (p = next_hid(set, &guid, i)); i++) {
        if (col_prefix(p) != n || p[n + 4] != '0' || p[n + 5] != '1') continue;
        for (k = 0; k < n && (p[k] | 32) == (base[k] | 32); k++) {}
        if (k < n) continue;
        g_lsn[1].h = open_hid(p, GENERIC_READ, FILE_FLAG_OVERLAPPED);
        if (g_lsn[1].h != INVALID_HANDLE_VALUE && !has_usage(g_lsn[1].h, 1)) {
            CloseHandle(g_lsn[1].h);
            g_lsn[1].h = INVALID_HANDLE_VALUE;
        }
    }
    SetupDiDestroyDeviceInfoList(set);
}

// Finds a known device whose long HID++ collection (page 0xFF00, usage 2) answers.
// If only a receiver is present and the mouse is silent, keeps the receiver: the mouse is asleep.
static void find_device(void) {
    static WCHAR asleep[PATH_MAX_W];
    const WCHAR *p;
    HDEVINFO set;
    GUID guid;
    DWORD i;

    g_state = ST_GONE;
    asleep[0] = 0;
    HidD_GetHidGuid(&guid);
    set = SetupDiGetClassDevsW(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return;

    for (i = 0; g_state != ST_OK && (p = next_hid(set, &guid, i)); i++) {
        HIDD_ATTRIBUTES a = { sizeof a };
        HANDLE h;
        int k, idx = -1;

        if ((h = open_hid(p, 0, 0)) == INVALID_HANDLE_VALUE) continue;
        if (HidD_GetAttributes(h, &a) && a.VendorID == 0x046D)
            for (k = 0; k < (int)ARRAYSIZE(DEVICES); k++)
                if (a.ProductID == DEVICES[k].pid) idx = DEVICES[k].idx;
        if (idx >= 0 && !has_usage(h, 2)) idx = -1;
        CloseHandle(h);
        if (idx < 0) continue;

        g_dev = open_hid(p, GENERIC_READ | GENERIC_WRITE, FILE_FLAG_OVERLAPPED);
        if (g_dev == INVALID_HANDLE_VALUE) continue;
        g_idx = (BYTE)idx;
        g_feat = 0;
        if (read_battery()) {
            g_state = ST_OK;
            if (idx == 1) open_short(p);
        } else {
            if (idx == 1 && !asleep[0]) lstrcpynW(asleep, p, PATH_MAX_W);
            close_device();
        }
    }
    SetupDiDestroyDeviceInfoList(set);

    if (g_state != ST_OK && asleep[0]) {
        g_dev = open_hid(asleep, GENERIC_READ | GENERIC_WRITE, FILE_FLAG_OVERLAPPED);
        if (g_dev != INVALID_HANDLE_VALUE) {
            g_idx = 1;
            g_state = ST_ASLEEP;
            open_short(asleep);
        }
    }
}

// Writes the text coverage (0..255) into px (s x s), as large as it fits, centered
static void draw_text(DWORD *px, int s, const WCHAR *t, int n) {
    int w = s * 3, h = s * 2, em, x, y, i;
    BITMAPINFO bi = { { sizeof bi.bmiHeader, w, -h, 1, 32 } };
    HDC dc = CreateCompatibleDC(NULL);
    DWORD *buf;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&buf, NULL, 0);
    RECT b = { 0, 0, -1, -1 };
    SIZE ext;
    HFONT f;

    SelectObject(dc, bmp);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, 0xFFFFFF);
    SetTextAlign(dc, TA_BASELINE);

    // Estimate from the width at em = s, then shrink until the ink fits
    f = CreateFontW(-s, 0, 0, 0, FONT_WEIGHT, 0, 0, 0, 0, 0, 0, ANTIALIASED_QUALITY, 0, FONT);
    DeleteObject(SelectObject(dc, f));
    GetTextExtentPoint32W(dc, t, n, &ext);
    em = ext.cx ? s * s / ext.cx + 2 : s;
    if (em > s * 3 / 2) em = s * 3 / 2;

    for (; em > 4; em--) {
        f = CreateFontW(-em, 0, 0, 0, FONT_WEIGHT, 0, 0, 0, 0, 0, 0, ANTIALIASED_QUALITY, 0, FONT);
        DeleteObject(SelectObject(dc, f));
        memset(buf, 0, (size_t)w * h * 4);
        TextOutW(dc, 1, h - 2, t, n);
        GdiFlush();
        b.left = w; b.top = h; b.right = b.bottom = -1;
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++)
                if ((buf[y * w + x] & 0xFF) >= 48) {
                    if (x < b.left) b.left = x;
                    if (x > b.right) b.right = x;
                    if (y < b.top) b.top = y;
                    b.bottom = y;
                }
        if (b.right < 0 || (b.right - b.left < s && b.bottom - b.top < s)) break;
    }

    for (i = 0; i < s * s; i++) px[i] = 0;
    if (b.right >= 0) {
        int ox = (s - (b.right - b.left + 1)) / 2 - b.left;
        int oy = (s - (b.bottom - b.top)) / 2 - b.top;
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                int tx = x + ox, ty = y + oy;
                if ((unsigned)tx < (unsigned)s && (unsigned)ty < (unsigned)s) px[ty * s + tx] = buf[y * w + x] & 0xFF;
            }
    }
    DeleteObject(SelectObject(dc, GetStockObject(SYSTEM_FONT)));
    DeleteDC(dc);
    DeleteObject(bmp);
}

static HICON make_icon(int s, DWORD rgb) {
    static BYTE mask[ICON_MAX * ICON_MAX / 8];
    BITMAPINFO bi = { { sizeof bi.bmiHeader, s, -s, 1, 32 } };
    ICONINFO ii = { TRUE };
    DWORD *px;
    WCHAR t[4];
    HICON icon;
    int i, n = g_pct < 0 ? (lstrcpyW(t, L"--"), 2) : wsprintfW(t, L"%d", g_pct);

    ii.hbmColor = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    ii.hbmMask = CreateBitmap(s, s, 1, 1, mask);
    draw_text(px, s, t, n);
    for (i = 0; i < s * s; i++) px[i] = px[i] << 24 | rgb;
    icon = CreateIconIndirect(&ii);
    DeleteObject(ii.hbmColor);
    DeleteObject(ii.hbmMask);
    return icon;
}

// Redraws only when something visible changed
static void update_tray(BOOL add) {
    static int last_pct = -2, last_charge, last_state, last_s;
    static DWORD last_rgb;
    static BOOL shown;
    DWORD light = 0, sz = sizeof light, rgb;
    int s = GetSystemMetrics(SM_CXSMICON);

    RegGetValueW(HKEY_CURRENT_USER, THEME_KEY, L"SystemUsesLightTheme", RRF_RT_REG_DWORD, NULL, &light, &sz);
    rgb = g_pct < 0 || g_state != ST_OK ? (light ? 0x707070 : 0x909090)
        : g_charge    ? (light ? 0x107C10 : 0x4CD964)
        : g_pct <= 20 ? (light ? 0xC42B1C : 0xFF5A50)
        : light       ? 0x000000 : 0xFFFFFF;
    if (s > ICON_MAX) s = ICON_MAX;

    if (g_pct != last_pct || g_charge != last_charge || g_state != last_state || rgb != last_rgb || s != last_s) {
        HICON old = g_icon;
        last_pct = g_pct; last_charge = g_charge; last_state = g_state; last_rgb = rgb; last_s = s;
        g_nid.hIcon = g_icon = make_icon(s, rgb);
        if (g_pct < 0)
            lstrcpyW(g_nid.szTip, g_state == ST_ASLEEP ? L"Mouse asleep" : L"Mouse not detected");
        else
            wsprintfW(g_nid.szTip, MODEL L": %d%%%s", g_pct,
                      g_state == ST_ASLEEP ? L" (asleep)" : g_state == ST_GONE ? L" (not connected)"
                      : g_charge == 1 ? L" (charging)" : g_charge == 2 ? L" (charged)" : L"");
        shown = shown && Shell_NotifyIconW(NIM_MODIFY, &g_nid);
        if (old) DestroyIcon(old);
    }
    // A busy taskbar can refuse the icon, typically while Windows starts: try again until it is there
    if (add || !shown) shown = Shell_NotifyIconW(NIM_ADD, &g_nid) || Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    if (!shown) SetTimer(g_wnd, T_SOON, 5000, NULL);
}

// One notification per threshold while discharging; re-armed by charging or going above 20 %
static void check_low_battery(void) {
    int level = g_pct <= 5 ? 5 : g_pct <= 15 ? 15 : 100;

    if (g_charge || g_pct > 20) {
        g_alerted = 100;
    } else if (g_state == ST_OK && level < g_alerted) {
        g_alerted = level;
        g_nid.uFlags |= NIF_INFO;
        g_nid.dwInfoFlags = NIIF_WARNING;
        lstrcpyW(g_nid.szInfoTitle, L"Mouse battery low");
        wsprintfW(g_nid.szInfo, L"%d%% left on your " MODEL L".", g_pct);
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
        g_nid.uFlags &= ~NIF_INFO;
    }
}

static void refresh(void) {
    update_tray(FALSE);
    check_low_battery();
}

static void poll(void) {
    HIDD_ATTRIBUTES a = { sizeof a };

    if (g_dev != INVALID_HANDLE_VALUE && read_battery()) {
        g_state = ST_OK;
    } else if (!g_arrived && g_dev != INVALID_HANDLE_VALUE && g_idx == 1 && HidD_GetAttributes(g_dev, &a)) {
        g_state = ST_ASLEEP;   // receiver still there, mouse silent
    } else {
        g_arrived = FALSE;
        close_device();
        find_device();
    }
    refresh();
    listen_start(&g_lsn[0]);
    listen_start(&g_lsn[1]);
    SetCoalescableTimer(g_wnd, T_POLL,
                        g_state == ST_ASLEEP && g_lsn[1].h == INVALID_HANDLE_VALUE ? POLL_RETRY : POLL_SLOW, NULL, 10000);
}

static void on_report(Listener *l) {
    const BYTE *r = l->buf;
    DWORD n;

    l->busy = FALSE;
    if (!GetOverlappedResult(l->h, &l->ov, &n, FALSE)) {   // device unplugged or reset
        SetTimer(g_wnd, T_SOON, 500, NULL);
        return;
    }
    if (l == &g_lsn[0]) {
        if (r[0] == 0x11 && r[1] == g_idx && g_feat && r[2] == g_feat && r[3] == 0) {
            parse_battery(r);
            g_state = ST_OK;
            refresh();
        }
    } else if (r[0] == 0x10 && r[1] == g_idx && r[2] == 0x41) {   // receiver: device link changed
        if ((r[4] & 0x40) && g_state == ST_OK) g_state = ST_ASLEEP, refresh();
        SetTimer(g_wnd, T_SOON, 1000, NULL);   // give the mouse a moment to wake up, or to switch to its cable
    }
    listen_start(l);
}

static BOOL autostart_enabled(void) {
    return !RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, APP, RRF_RT_REG_SZ, NULL, NULL, NULL);
}

static void autostart_toggle(void) {
    WCHAR path[MAX_PATH + 3] = L"\"";
    DWORD n;

    if (autostart_enabled()) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, APP);
        return;
    }
    n = GetModuleFileNameW(NULL, path + 1, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    path[n + 1] = L'"';
    path[n + 2] = 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, APP, REG_SZ, path, (n + 3) * sizeof(WCHAR));
}

static void show_menu(void) {
    HMENU m = CreatePopupMenu();
    POINT p;

    AppendMenuW(m, MF_STRING, ID_REFRESH, L"Refresh");
    AppendMenuW(m, autostart_enabled() ? MF_CHECKED : MF_STRING, ID_AUTOSTART, L"Start with Windows");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, ID_QUIT, L"Quit");
    GetCursorPos(&p);
    SetForegroundWindow(g_wnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, p.x, p.y, 0, g_wnd, NULL);
    PostMessageW(g_wnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static LRESULT CALLBACK wnd_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    // Any activity (posted or sent message) touches pages: hand them back once things are quiet
    if (msg != WM_TIMER || wp != T_TRIM) SetTimer(w, T_TRIM, 3000, NULL);
    switch (msg) {
    case WM_TIMER:
        if (wp == T_TRIM) {
            KillTimer(w, T_TRIM);
            SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
            return 0;
        }
        if (wp == T_SOON) KillTimer(w, T_SOON);
        poll();
        return 0;
    case WM_DEVICECHANGE:   // a HID device came or went: debounce, then look again
        if (wp == DBT_DEVICEARRIVAL) g_arrived = TRUE;
        if (wp == DBT_DEVICEARRIVAL || wp == DBT_DEVICEREMOVECOMPLETE) SetTimer(w, T_SOON, 1000, NULL);
        return TRUE;
    case WM_TRAY:
        if (lp == WM_RBUTTONUP) show_menu();
        else if (lp == WM_LBUTTONUP) poll();
        return 0;
    case WM_COMMAND:
        if (wp == ID_REFRESH) poll();
        else if (wp == ID_AUTOSTART) autostart_toggle();
        else if (wp == ID_QUIT) DestroyWindow(w);
        return 0;
    case WM_SETTINGCHANGE:
    case WM_DISPLAYCHANGE:
        update_tray(FALSE);
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    if (msg == g_wmTaskbar) {
        update_tray(TRUE);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

void entry(void) {
    PROCESS_POWER_THROTTLING_STATE eco = { PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                           PROCESS_POWER_THROTTLING_EXECUTION_SPEED,
                                           PROCESS_POWER_THROTTLING_EXECUTION_SPEED };
    MEMORY_PRIORITY_INFORMATION mem = { MEMORY_PRIORITY_VERY_LOW };
    DEV_BROADCAST_DEVICEINTERFACE_W filter = { sizeof filter, DBT_DEVTYP_DEVICEINTERFACE };
    WNDCLASSW wc = { 0 };
    MSG m;

    CreateMutexW(NULL, TRUE, L"Local\\" APP);
    if (GetLastError() == ERROR_ALREADY_EXISTS) ExitProcess(0);

    // Efficiency mode: EcoQoS, low CPU and memory priority
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &eco, sizeof eco);
    SetProcessInformation(GetCurrentProcess(), ProcessMemoryPriority, &mem, sizeof mem);
    SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
    SetProcessDPIAware();
    ImmDisableIME((DWORD)-1);   // no text input here: keeps the text services framework out

    g_ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_lsn[0].ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_lsn[1].ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);

    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = APP;
    RegisterClassW(&wc);
    g_wnd = CreateWindowExW(0, APP, APP, 0, 0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);
    g_wmTaskbar = RegisterWindowMessageW(L"TaskbarCreated");
    HidD_GetHidGuid(&filter.dbcc_classguid);
    RegisterDeviceNotificationW(g_wnd, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);

    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_wnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    g_nid.uCallbackMessage = WM_TRAY;
    update_tray(TRUE);
    poll();

    // Wait for window messages and for reports from the mouse at the same time
    for (;;) {
        HANDLE ev[2];
        Listener *src[2];
        DWORD n = 0, r;
        int i;

        for (i = 0; i < 2; i++)
            if (g_lsn[i].busy) ev[n] = g_lsn[i].ov.hEvent, src[n++] = &g_lsn[i];
        r = MsgWaitForMultipleObjectsEx(n, ev, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (r < WAIT_OBJECT_0 + n) {
            on_report(src[r - WAIT_OBJECT_0]);
            SetTimer(g_wnd, T_TRIM, 3000, NULL);
            continue;
        }
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) ExitProcess(0);
            DispatchMessageW(&m);
        }
    }
}
