// Mouse Battery : batterie d'une Logitech G Pro X Superlight dans la zone de notification.
// Win32 sans CRT, lecture HID++ 2.0 via le recepteur Lightspeed ou le cable USB.

#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#include <windows.h>
#include <winternl.h>
#include <shellapi.h>
#include <setupapi.h>
#include <hidusage.h>
#include <hidpi.h>
#include <hidsdi.h>
#include <intrin.h>

void *memset(void *d, int c, size_t n) { __stosb(d, (BYTE)c, n); return d; }
void *memcpy(void *d, const void *s, size_t n) { __movsb(d, s, n); return d; }

#define APP         L"MouseBattery"
#define RUN_KEY     L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define THEME_KEY   L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize"
#define FONT        L"Segoe UI"
#define FONT_WEIGHT 350
#define WM_TRAY     (WM_APP + 1)
#define POLL_OK     60000
#define POLL_KO     15000
#define TIMEOUT     600
#define SW_ID       0x0B
#define ICON_MAX    64

enum { ID_REFRESH = 1, ID_AUTOSTART, ID_QUIT };

// PID -> index HID++ (1 : via recepteur, 0xFF : cable)
static const struct { WORD pid; BYTE idx; } DEVICES[] = {
    { 0xC539, 0x01 }, { 0xC547, 0x01 }, { 0xC54D, 0x01 },
    { 0xC094, 0xFF }, { 0xC09B, 0xFF },
};

static HWND g_wnd;
static HANDLE g_dev = INVALID_HANDLE_VALUE;
static OVERLAPPED g_ov;
static BYTE g_idx, g_feat;
static WORD g_featId;
static int g_pct = -1, g_charge;   // g_charge : 0 batterie, 1 en charge, 2 chargee
static HICON g_icon;
static UINT g_wmTaskbar;
static NOTIFYICONDATAW g_nid;

static BOOL io_wait(BOOL started, DWORD ms) {
    DWORD n;
    if (!started && GetLastError() != ERROR_IO_PENDING) return FALSE;
    if (WaitForSingleObject(g_ov.hEvent, ms)) {
        CancelIo(g_dev);
        GetOverlappedResult(g_dev, &g_ov, &n, TRUE);
        return FALSE;
    }
    return GetOverlappedResult(g_dev, &g_ov, &n, FALSE);
}

// 1 : reponse, 0 : erreur HID++, -1 : pas de reponse
static int hidpp(BYTE feat, BYTE func, BYTE p0, BYTE p1, BYTE r[20]) {
    BYTE req[20] = { 0x11, g_idx, feat, (BYTE)(func << 4 | SW_ID), p0, p1 };
    ULONGLONG end, now;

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

// Superlight 1 : la souris donne une tension, convertie avec une courbe Li-ion par paliers de 10 %
static int volt_to_pct(int mv) {
    static const WORD t[11] = { 3500, 3671, 3717, 3751, 3778, 3811, 3859, 3922, 3989, 4067, 4186 };
    int i = 1;
    if (mv <= t[0]) return 0;
    if (mv >= t[10]) return 100;
    while (mv > t[i]) i++;
    return (i - 1) * 10 + (mv - t[i - 1]) * 10 / (t[i] - t[i - 1]);
}

// Fonctions batterie HID++ : 0x1004 (unified), 0x1001 (tension), 0x1000 (status)
static BOOL read_battery(void) {
    static const WORD ids[3] = { 0x1004, 0x1001, 0x1000 };
    BYTE r[20];
    int i, e;

    for (i = 0; !g_feat && i < 3; i++) {
        if ((e = hidpp(0, 0, ids[i] >> 8, (BYTE)ids[i], r)) < 0) return FALSE;
        if (e && r[4]) g_feat = r[4], g_featId = ids[i];
    }
    if (!g_feat || hidpp(g_feat, g_featId == 0x1004, 0, 0, r) <= 0) return FALSE;

    if (g_featId == 0x1001) {
        g_pct = volt_to_pct(r[4] << 8 | r[5]);
        g_charge = r[6] & 0x80 ? ((r[6] & 7) == 2 ? 2 : 1) : 0;
    } else {
        g_pct = r[4] > 100 ? 100 : r[4];
        g_charge = r[6] == 3 ? 2 : (r[6] == 1 || r[6] == 2 || r[6] == 4);
    }
    return TRUE;
}

static void close_device(void) {
    if (g_dev != INVALID_HANDLE_VALUE) CloseHandle(g_dev);
    g_dev = INVALID_HANDLE_VALUE;
    g_feat = 0;
}

// Cherche la collection HID++ longue (page 0xFF00, usage 2) d'un appareil connu qui repond
static BOOL find_device(void) {
    static union { SP_DEVICE_INTERFACE_DETAIL_DATA_W d; BYTE raw[1024]; } det;
    SP_DEVICE_INTERFACE_DATA ifd = { sizeof ifd };
    HDEVINFO set;
    GUID guid;
    DWORD i;

    HidD_GetHidGuid(&guid);
    set = SetupDiGetClassDevsW(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return FALSE;

    for (i = 0; g_dev == INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(set, NULL, &guid, i, &ifd); i++) {
        HIDD_ATTRIBUTES a = { sizeof a };
        PHIDP_PREPARSED_DATA pp;
        HIDP_CAPS caps;
        HANDLE h;
        int k, idx = -1;

        det.d.cbSize = sizeof det.d;
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, &det.d, sizeof det, NULL, NULL)) continue;
        h = CreateFileW(det.d.DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        if (HidD_GetAttributes(h, &a) && a.VendorID == 0x046D)
            for (k = 0; k < (int)ARRAYSIZE(DEVICES); k++)
                if (a.ProductID == DEVICES[k].pid) idx = DEVICES[k].idx;
        if (idx >= 0 && HidD_GetPreparsedData(h, &pp)) {
            if (HidP_GetCaps(pp, &caps) != HIDP_STATUS_SUCCESS || caps.UsagePage != 0xFF00 || caps.Usage != 2) idx = -1;
            HidD_FreePreparsedData(pp);
        } else {
            idx = -1;
        }
        CloseHandle(h);
        if (idx < 0) continue;

        g_dev = CreateFileW(det.d.DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (g_dev == INVALID_HANDLE_VALUE) continue;
        g_idx = (BYTE)idx;
        if (!read_battery()) close_device();
    }
    SetupDiDestroyDeviceInfoList(set);
    return g_dev != INVALID_HANDLE_VALUE;
}

// Ecrit dans px (s x s) l'opacite 0..255 du texte, le plus grand possible et centre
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

    // Estimation a partir de la largeur a em = s, puis on descend jusqu'a ce que l'encre tienne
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

// Ne redessine que si le chiffre, la charge, le theme ou la taille ont change
static void update_tray(BOOL add) {
    static int last_pct = -2, last_charge, last_s;
    static DWORD last_rgb;
    DWORD light = 0, sz = sizeof light, rgb;
    int s = GetSystemMetrics(SM_CXSMICON);

    RegGetValueW(HKEY_CURRENT_USER, THEME_KEY, L"SystemUsesLightTheme", RRF_RT_REG_DWORD, NULL, &light, &sz);
    rgb = g_pct < 0     ? 0x909090
        : g_charge      ? (light ? 0x107C10 : 0x4CD964)
        : g_pct <= 20   ? (light ? 0xC42B1C : 0xFF5A50)
        : light         ? 0x000000 : 0xFFFFFF;
    if (s > ICON_MAX) s = ICON_MAX;

    if (g_pct != last_pct || g_charge != last_charge || rgb != last_rgb || s != last_s) {
        HICON old = g_icon;
        last_pct = g_pct; last_charge = g_charge; last_rgb = rgb; last_s = s;
        g_nid.hIcon = g_icon = make_icon(s, rgb);
        if (g_pct < 0)
            lstrcpyW(g_nid.szTip, L"Souris non détectée");
        else
            wsprintfW(g_nid.szTip, L"G Pro X Superlight : %d %%%s", g_pct,
                      g_charge == 1 ? L" (en charge)" : g_charge == 2 ? L" (chargée)" : L"");
        if (!add && !Shell_NotifyIconW(NIM_MODIFY, &g_nid)) add = TRUE;
        if (old) DestroyIcon(old);
    }
    if (add) Shell_NotifyIconW(NIM_ADD, &g_nid);
}

static void poll(void) {
    if (g_dev == INVALID_HANDLE_VALUE || !read_battery()) {
        close_device();
        if (!find_device()) g_pct = -1;
    }
    update_tray(FALSE);
    SetCoalescableTimer(g_wnd, 1, g_pct < 0 ? POLL_KO : POLL_OK, NULL, 5000);
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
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

    AppendMenuW(m, MF_STRING, ID_REFRESH, L"Actualiser");
    AppendMenuW(m, autostart_enabled() ? MF_CHECKED : MF_STRING, ID_AUTOSTART, L"Lancer au démarrage de Windows");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, ID_QUIT, L"Quitter");
    GetCursorPos(&p);
    SetForegroundWindow(g_wnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, p.x, p.y, 0, g_wnd, NULL);
    PostMessageW(g_wnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static LRESULT CALLBACK wnd_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER:
        poll();
        return 0;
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
    WNDCLASSW wc = { 0 };
    MSG m;

    CreateMutexW(NULL, TRUE, L"Local\\" APP);
    if (GetLastError() == ERROR_ALREADY_EXISTS) ExitProcess(0);

    // Mode efficacite : coeurs economes, priorite et memoire basses
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &eco, sizeof eco);
    SetProcessInformation(GetCurrentProcess(), ProcessMemoryPriority, &mem, sizeof mem);
    SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
    SetProcessDPIAware();

    g_ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = APP;
    RegisterClassW(&wc);
    g_wnd = CreateWindowExW(0, APP, APP, 0, 0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);
    g_wmTaskbar = RegisterWindowMessageW(L"TaskbarCreated");

    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_wnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    g_nid.uCallbackMessage = WM_TRAY;
    update_tray(TRUE);
    poll();

    while (GetMessageW(&m, NULL, 0, 0) > 0) DispatchMessageW(&m);
    ExitProcess(0);
}
