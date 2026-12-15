// Dessin du texte de l'icone, partage par l'app et l'outil d'apercu des polices.
#pragma once
#include <windows.h>

#define DRAW_MAX 64   // taille d'icone maximale geree

typedef struct {
    const WCHAR *face;   // police
    int weight;          // graisse (FW_LIGHT, FW_NORMAL, FW_SEMIBOLD...)
    int pct_size;        // taille du "%" en % de celle du chiffre (0 = pas de "%")
    int min_width;       // affinage horizontal max autorise, en % de la largeur normale (100 = aucun)
} DrawStyle;

// Rend le texte a la taille em, largeur de glyphe cw (0 = normale), dans buf (ww x wh),
// puis renvoie la boite englobante des pixels nettement allumes.
static BOOL draw_try(HDC dc, DWORD *buf, int ww, int wh, const WCHAR *txt, int len, const DrawStyle *st,
                     int em, int cw, RECT *box) {
    enum { THRESHOLD = 48 };   // pixels plus pales : simple lissage, ils peuvent deborder
    HFONT big = CreateFontW(-em, cw, 0, 0, st->weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                            CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, st->face);
    HGDIOBJ old;
    SIZE ext;
    int i, x, y;

    for (i = 0; i < ww * wh; i++) buf[i] = 0;
    old = SelectObject(dc, big);
    GetTextExtentPoint32W(dc, txt, len, &ext);
    TextOutW(dc, 1, wh - 2, txt, len);                    // les chiffres n'ont pas de jambage
    if (st->pct_size) {
        HFONT small = CreateFontW(-(em * st->pct_size / 100), cw * st->pct_size / 100, 0, 0, st->weight,
                                  0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  ANTIALIASED_QUALITY, DEFAULT_PITCH, st->face);
        SelectObject(dc, small);
        TextOutW(dc, 1 + ext.cx, wh - 2, L"%", 1);
        SelectObject(dc, big);
        DeleteObject(small);
    }
    SelectObject(dc, old);
    DeleteObject(big);
    GdiFlush();

    box->left = ww; box->top = wh; box->right = -1; box->bottom = -1;
    for (y = 0; y < wh; y++)
        for (x = 0; x < ww; x++)
            if ((buf[y * ww + x] & 0xFF) >= THRESHOLD) {
                if (x < box->left) box->left = x;
                if (x > box->right) box->right = x;
                if (y < box->top) box->top = y;
                if (y > box->bottom) box->bottom = y;
            }
    return box->right >= 0;
}

// Ecrit `txt` (suivi d'un petit "%" si demande) en blanc dans px (s x s pixels), aussi grand
// que possible : on cherche la plus grande taille qui tient, en affinant les chiffres si besoin.
// En sortie, l'octet de poids faible de chaque pixel vaut l'opacite (0..255).
static void draw_fit(DWORD *px, int s, const WCHAR *txt, int len, BOOL pct, const DrawStyle *style) {
    int ww = s * 4, wh = s * 2;       // zone de travail, assez grande pour ne rien couper
    DrawStyle st = *style;
    BITMAPINFO bi = { 0 };
    DWORD *buf;
    HDC dc = CreateCompatibleDC(NULL);
    HBITMAP bmp;
    RECT b = { 0, 0, -1, -1 };
    int em, wf, i, x, y, ox, oy;
    BOOL fit = FALSE;

    if (!pct) st.pct_size = 0;
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = ww;
    bi.bmiHeader.biHeight = -wh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&buf, NULL, 0);
    SelectObject(dc, bmp);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    SetTextAlign(dc, TA_LEFT | TA_BASELINE);

    for (em = wh; em > 5 && !fit; em--) {
        TEXTMETRICW tm;
        HFONT f = CreateFontW(-em, 0, 0, 0, st.weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                              CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, st.face);
        HGDIOBJ o = SelectObject(dc, f);
        GetTextMetricsW(dc, &tm);
        SelectObject(dc, o);
        DeleteObject(f);

        // Largeur normale d'abord, puis de plus en plus etroite.
        for (wf = 100; wf >= st.min_width; wf -= 5) {
            int cw = wf == 100 ? 0 : tm.tmAveCharWidth * wf / 100;
            if (!draw_try(dc, buf, ww, wh, txt, len, &st, em, cw, &b)) break;
            if (b.bottom - b.top + 1 > s) break;            // trop haut : affiner ne servira a rien
            if (b.right - b.left + 1 <= s) { fit = TRUE; break; }
        }
    }

    for (i = 0; i < s * s; i++) px[i] = 0;
    if (b.right >= 0) {
        ox = (s - (b.right - b.left + 1)) / 2 - b.left;
        oy = (s - (b.bottom - b.top + 1) + 1) / 2 - b.top;
        for (y = 0; y < wh; y++)
            for (x = 0; x < ww; x++) {
                int tx = x + ox, ty = y + oy;
                if (tx >= 0 && tx < s && ty >= 0 && ty < s) px[ty * s + tx] = buf[y * ww + x] & 0xFF;
            }
    }
    DeleteDC(dc);
    DeleteObject(bmp);
}
