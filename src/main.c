// Mouse Battery
// Affiche la batterie d'une Logitech G Pro X Superlight dans la zone de notification.
//
// C pur + API Win32, sans bibliotheque C (CRT) : le but est une empreinte memoire minimale.
// La souris est interrogee via HID++ 2.0 (protocole Logitech), directement sur le
// recepteur Lightspeed ou le cable USB. G HUB n'est pas necessaire.

#define WIN32_LEAN_AND_MEAN
#define UNICODE
#include <windows.h>
#include <winternl.h>   // NTSTATUS, utilise par les en-tetes HID
#include <shellapi.h>
#include <setupapi.h>
#include <hidusage.h>
#include <hidpi.h>
#include <hidsdi.h>
#include <intrin.h>

// Sans CRT, le compilateur peut quand meme generer des appels a memset/memcpy.
void *memset(void *d, int c, size_t n) { __stosb((unsigned char *)d, (unsigned char)c, n); return d; }
void *memcpy(void *d, const void *s, size_t n) { __movsb((unsigned char *)d, (const unsigned char *)s, n); return d; }

#define APP_NAME     L"MouseBattery"
#define RUN_KEY      L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define THEME_KEY    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize"

#define WM_TRAY      (WM_APP + 1)
#define ID_REFRESH   1
#define ID_AUTOSTART 2
#define ID_QUIT      3

#define POLL_OK_MS   60000   // souris trouvee : on relit toutes les 60 s
#define POLL_KO_MS   15000   // souris absente/endormie : on reessaie toutes les 15 s
#define READ_MS      600     // delai max d'une reponse HID++

#define SW_ID        0x0B    // identifiant logiciel HID++ (4 bits, non nul)
#define HIDPP_LONG   0x11    // rapport HID++ "long" (20 octets)

// Appareils reconnus : PID USB -> index HID++ (1 = via recepteur, 0xFF = cable direct).
static const struct { WORD pid; BYTE idx; } DEVICES[] = {
    { 0xC539, 0x01 },  // recepteur Lightspeed (G Pro X Superlight)
    { 0xC547, 0x01 },  // recepteur Lightspeed (autre revision)
    { 0xC54D, 0x01 },  // recepteur Lightspeed (Superlight 2)
    { 0xC094, 0xFF },  // G Pro X Superlight branchee en USB
    { 0xC09B, 0xFF },  // Superlight 2 branchee en USB
};

// Etat global (tout tient dans quelques dizaines d'octets).
static HWND            g_wnd;
static HANDLE          g_dev = INVALID_HANDLE_VALUE;
static OVERLAPPED      g_ov;
static BYTE            g_idx;        // index HID++ de la souris
static BYTE            g_feat;       // index de la fonction batterie (0 = inconnu)
static WORD            g_featId;     // 0x1004, 0x1001 ou 0x1000
static int             g_pct = -1;   // -1 = souris non detectee
static int             g_charge;     // 0 = sur batterie, 1 = en charge, 2 = chargee
static HICON           g_icon;
static UINT            g_wmTaskbar;
static NOTIFYICONDATAW g_nid;

// ---------------------------------------------------------------- HID++ ----

// Attend la fin d'une lecture/ecriture asynchrone, avec delai max.
static BOOL io_wait(BOOL started, DWORD ms) {
    DWORD n;
    if (!started && GetLastError() != ERROR_IO_PENDING) return FALSE;
    if (WaitForSingleObject(g_ov.hEvent, ms) != WAIT_OBJECT_0) {
        CancelIo(g_dev);
        GetOverlappedResult(g_dev, &g_ov, &n, TRUE);
        return FALSE;
    }
    return GetOverlappedResult(g_dev, &g_ov, &n, FALSE);
}

// Envoie une requete HID++ 2.0 et attend la reponse correspondante.
// Retour : 1 = reponse recue, 0 = erreur renvoyee par la souris, -1 = pas de reponse.
static int hidpp(BYTE feat, BYTE func, BYTE p0, BYTE p1, BYTE r[20]) {
    BYTE req[20] = { HIDPP_LONG, g_idx, feat, (BYTE)((func << 4) | SW_ID), p0, p1 };
    ULONGLONG end;

    if (!io_wait(WriteFile(g_dev, req, sizeof req, NULL, &g_ov), READ_MS)) return -1;
    end = GetTickCount64() + READ_MS;
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (now >= end) return -1;
        if (!io_wait(ReadFile(g_dev, r, 20, NULL, &g_ov), (DWORD)(end - now))) return -1;
        if (r[0] != HIDPP_LONG || r[1] != g_idx) continue;                   // autre appareil
        if (r[2] == 0xFF && r[3] == feat && r[4] == req[3]) return 0;         // erreur HID++
        if (r[2] == feat && r[3] == req[3]) return 1;                         // notre reponse
        // sinon : notification spontanee de la souris, on l'ignore
    }
}

// Cherche l'index d'une fonction HID++ (fonction racine 0x0000, getFeature).
static int find_feature(WORD id) {
    BYTE r[20];
    int e = hidpp(0x00, 0, (BYTE)(id >> 8), (BYTE)id, r);
    if (e <= 0) return e;
    if (r[4] == 0) return 0;     // fonction absente sur ce modele
    g_feat = r[4];
    g_featId = id;
    return 1;
}

// Courbe tension -> pourcentage d'une batterie Li-ion (approximation, pas de 10 %).
static int volt_to_pct(int mv) {
    static const WORD t[11] = { 3500, 3671, 3717, 3751, 3778, 3811, 3859, 3922, 3989, 4067, 4186 };
    int i;
    if (mv <= t[0]) return 0;
    if (mv >= t[10]) return 100;
    for (i = 1; mv > t[i]; i++) {}
    return (i - 1) * 10 + (mv - t[i - 1]) * 10 / (t[i] - t[i - 1]);
}

// Etat de charge commun aux fonctions 0x1000 et 0x1004.
static int charge_state(BYTE s) {
    if (s == 1 || s == 2 || s == 4) return 1;  // en charge (normale, presque pleine, lente)
    if (s == 3) return 2;                      // chargee
    return 0;
}

static BOOL read_battery(void) {
    static const WORD ids[3] = { 0x1004, 0x1001, 0x1000 };  // du plus precis au plus ancien
    BYTE r[20];
    int i, e;

    if (!g_feat) {
        for (i = 0; i < 3; i++) {
            e = find_feature(ids[i]);
            if (e < 0) return FALSE;   // souris injoignable : inutile d'essayer les autres
            if (e > 0) break;
        }
        if (i == 3) return FALSE;
    }

    switch (g_featId) {
    case 0x1004:  // Unified Battery : get_status
        if (hidpp(g_feat, 1, 0, 0, r) <= 0) return FALSE;
        g_pct = r[4];
        g_charge = charge_state(r[6]);
        break;
    case 0x1001:  // Battery Voltage : tension en mV + drapeaux
        if (hidpp(g_feat, 0, 0, 0, r) <= 0) return FALSE;
        g_pct = volt_to_pct((r[4] << 8) | r[5]);
        g_charge = (r[6] & 0x80) ? ((r[6] & 0x07) == 2 ? 2 : 1) : 0;
        break;
    default:      // Battery Status : pourcentage direct
        if (hidpp(g_feat, 0, 0, 0, r) <= 0) return FALSE;
        g_pct = r[4];
        g_charge = charge_state(r[6]);
        break;
    }
    if (g_pct > 100) g_pct = 100;
    return TRUE;
}

static void close_device(void) {
    if (g_dev != INVALID_HANDLE_VALUE) CloseHandle(g_dev);
    g_dev = INVALID_HANDLE_VALUE;
    g_feat = 0;
}

// Parcourt les peripheriques HID, garde le premier canal HID++ Logitech qui repond.
static BOOL find_device(void) {
    static union { SP_DEVICE_INTERFACE_DETAIL_DATA_W d; BYTE raw[1024]; } det;
    SP_DEVICE_INTERFACE_DATA ifd;
    HDEVINFO set;
    GUID guid;
    DWORD i;
    BOOL found = FALSE;

    HidD_GetHidGuid(&guid);
    set = SetupDiGetClassDevsW(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return FALSE;

    ifd.cbSize = sizeof ifd;
    for (i = 0; !found && SetupDiEnumDeviceInterfaces(set, NULL, &guid, i, &ifd); i++) {
        HIDD_ATTRIBUTES a;
        PHIDP_PREPARSED_DATA pp;
        HIDP_CAPS caps;
        HANDLE h;
        int k, idx = -1;

        det.d.cbSize = sizeof det.d;
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, &det.d, sizeof det, NULL, NULL)) continue;

        // Ouverture sans droits pour lire l'identite (marche meme sur les claviers/souris).
        h = CreateFileW(det.d.DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        a.Size = sizeof a;
        if (HidD_GetAttributes(h, &a) && a.VendorID == 0x046D)
            for (k = 0; k < (int)(sizeof DEVICES / sizeof DEVICES[0]); k++)
                if (a.ProductID == DEVICES[k].pid) idx = DEVICES[k].idx;
        // Le canal HID++ "long" est la collection vendeur 0xFF00, usage 0x0002.
        if (idx >= 0 && HidD_GetPreparsedData(h, &pp)) {
            if (HidP_GetCaps(pp, &caps) != HIDP_STATUS_SUCCESS || caps.UsagePage != 0xFF00 || caps.Usage != 0x0002) idx = -1;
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
        g_feat = 0;
        if (read_battery()) found = TRUE;
        else close_device();
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

// ---------------------------------------------------------------- Icone ----

static BOOL light_theme(void) {
    DWORD v = 0, sz = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, THEME_KEY, L"SystemUsesLightTheme", RRF_RT_REG_DWORD, NULL, &v, &sz);
    return v != 0;
}

// Dessine le pourcentage dans une icone (texte lisse, fond transparent).
static HICON make_icon(void) {
    static BYTE maskbits[64 * 8];          // masque vide : la transparence vient du canal alpha
    int s = GetSystemMetrics(SM_CXSMICON), em, i;
    BOOL light = light_theme();
    BITMAPINFO bi = { 0 };
    DWORD *px, rgb;
    WCHAR txt[8];
    RECT rc;
    SIZE ext;
    HDC dc;
    HBITMAP bmp, mask;
    HFONT font = NULL;
    ICONINFO ii;
    HICON icon;
    int len;

    if (s > 64) s = 64;
    if (g_pct < 0) { txt[0] = L'-'; txt[1] = L'-'; txt[2] = 0; len = 2; }
    else len = wsprintfW(txt, L"%d", g_pct);

    if (g_pct < 0)           rgb = 0x909090;                         // gris : souris absente
    else if (g_charge)       rgb = light ? 0x107C10 : 0x4CD964;      // vert : en charge
    else if (g_pct <= 20)    rgb = light ? 0xC42B1C : 0xFF5A50;      // rouge : batterie faible
    else                     rgb = light ? 0x000000 : 0xFFFFFF;      // couleur de la barre

    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = s;
    bi.bmiHeader.biHeight = -s;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    dc = CreateCompatibleDC(NULL);
    bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    SelectObject(dc, bmp);

    // Plus grande police dont le texte tient dans la largeur de l'icone.
    for (em = s + s / 4; em > 6; em--) {
        if (font) DeleteObject(font);
        font = CreateFontW(-em, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                           ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        SelectObject(dc, font);
        GetTextExtentPoint32W(dc, txt, len, &ext);
        if (ext.cx <= s + 1) break;
    }

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    rc.left = -1; rc.top = 0; rc.right = s + 1; rc.bottom = s;
    DrawTextW(dc, txt, len, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    GdiFlush();

    // Texte blanc sur noir -> la luminosite devient l'opacite, puis on applique la couleur.
    for (i = 0; i < s * s; i++) px[i] = ((px[i] & 0xFF) << 24) | rgb;

    mask = CreateBitmap(s, s, 1, 1, maskbits);
    ii.fIcon = TRUE;
    ii.xHotspot = ii.yHotspot = 0;
    ii.hbmMask = mask;
    ii.hbmColor = bmp;
    icon = CreateIconIndirect(&ii);

    DeleteDC(dc);
    DeleteObject(font);
    DeleteObject(bmp);
    DeleteObject(mask);
    return icon;
}

static void update_tray(DWORD msg) {
    HICON old = g_icon;

    g_icon = make_icon();
    g_nid.hIcon = g_icon;
    if (g_pct < 0)
        lstrcpyW(g_nid.szTip, L"Souris non détectée (éteinte ou en veille ?)");
    else
        wsprintfW(g_nid.szTip, L"G Pro X Superlight : %d %%%s", g_pct,
                  g_charge == 1 ? L" (en charge)" : g_charge == 2 ? L" (chargée)" : L"");
    if (!Shell_NotifyIconW(msg, &g_nid) && msg == NIM_MODIFY) Shell_NotifyIconW(NIM_ADD, &g_nid);
    if (old) DestroyIcon(old);
}

// ---------------------------------------------------------------- App ------

static void poll(void) {
    if (g_dev == INVALID_HANDLE_VALUE || !read_battery()) {
        close_device();
        if (!find_device()) g_pct = -1;
    }
    update_tray(NIM_MODIFY);
    SetTimer(g_wnd, 1, g_pct < 0 ? POLL_KO_MS : POLL_OK_MS, NULL);
    // Rend a Windows la memoire qui n'est plus utilisee jusqu'au prochain reveil.
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

static BOOL autostart_enabled(void) {
    return RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, APP_NAME, RRF_RT_REG_SZ, NULL, NULL, NULL) == ERROR_SUCCESS;
}

static void autostart_toggle(void) {
    WCHAR path[MAX_PATH + 3];
    DWORD n;

    if (autostart_enabled()) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, APP_NAME);
        return;
    }
    n = GetModuleFileNameW(NULL, path + 1, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    path[0] = L'"';
    path[n + 1] = L'"';
    path[n + 2] = 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, APP_NAME, REG_SZ, path, (n + 3) * sizeof(WCHAR));
}

static void show_menu(void) {
    HMENU m = CreatePopupMenu();
    POINT p;

    AppendMenuW(m, MF_STRING, ID_REFRESH, L"Actualiser");
    AppendMenuW(m, MF_STRING | (autostart_enabled() ? MF_CHECKED : 0), ID_AUTOSTART, L"Lancer au démarrage de Windows");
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
        if (LOWORD(wp) == ID_REFRESH) poll();
        else if (LOWORD(wp) == ID_AUTOSTART) autostart_toggle();
        else if (LOWORD(wp) == ID_QUIT) DestroyWindow(w);
        return 0;
    case WM_SETTINGCHANGE:  // passage theme clair <-> sombre
        if (lp && lstrcmpW((const WCHAR *)lp, L"ImmersiveColorSet") == 0) update_tray(NIM_MODIFY);
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    if (msg == g_wmTaskbar) {  // l'explorateur a redemarre : on remet l'icone
        update_tray(NIM_ADD);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

// Point d'entree (pas de CRT, donc pas de main/WinMain).
void entry(void) {
    WNDCLASSW wc = { 0 };
    MSG m;

    CreateMutexW(NULL, TRUE, L"Local\\" APP_NAME);
    if (GetLastError() == ERROR_ALREADY_EXISTS) ExitProcess(0);  // deja lance

    SetProcessDPIAware();
    g_ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);

    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = APP_NAME;
    RegisterClassW(&wc);
    g_wnd = CreateWindowExW(0, APP_NAME, APP_NAME, 0, 0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);
    g_wmTaskbar = RegisterWindowMessageW(L"TaskbarCreated");

    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_wnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    g_nid.uCallbackMessage = WM_TRAY;
    update_tray(NIM_ADD);
    poll();

    while (GetMessageW(&m, NULL, 0, 0) > 0) DispatchMessageW(&m);

    close_device();
    ExitProcess(0);
}
