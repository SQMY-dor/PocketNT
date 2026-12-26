// Text under a world transform that enlarges: Qt draws and measures all its letters that way on a screen with a high DPI.
#include <windows.h>
#include <stdio.h>
#pragma comment(lib, "user32")
#pragma comment(lib, "gdi32")

static const int W = 800, H = 200;
static unsigned* g_bits;

static RECT ink(HDC dc) {  // where the last text is
    GdiFlush();
    RECT r = {W, H, 0, 0};
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            if ((g_bits[y * W + x] & 0xFF) < 128) {
                if (x < r.left) r.left = x;
                if (x >= r.right) r.right = x + 1;
                if (y < r.top) r.top = y;
                if (y >= r.bottom) r.bottom = y + 1;
            }
    RECT all = {0, 0, W, H};
    FillRect(dc, &all, (HBRUSH)GetStockObject(WHITE_BRUSH));
    return r;
}

static bool twice(int a, int b, int by) { return b >= 2 * a - by && b <= 2 * a + by; }
static const char* yes(bool b) { return b ? "yes" : "no"; }

int main() {
    BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), W, -H, 1, 32}};
    HDC dc = CreateCompatibleDC(0);
    SelectObject(dc, CreateDIBSection(dc, &bi, 0, (void**)&g_bits, 0, 0));
    SelectObject(dc, CreateFontW(-40, 0, 0, 0, 400, 0, 0, 0, 0, 0, 0, 0, 0, L"Arial"));
    SetTextAlign(dc, TA_BASELINE);
    RECT all = {0, 0, W, H};
    FillRect(dc, &all, (HBRUSH)GetStockObject(WHITE_BRUSH));
    SetBkMode(dc, TRANSPARENT);
    const int dx[4] = {40, 40, 40, 40};
    MAT2 same = {{0, 1}, {0, 0}, {0, 0}, {0, 1}};

    TextOutW(dc, 10, 60, L"HHHH", 4);
    RECT a = ink(dc);
    ExtTextOutW(dc, 10, 60, 0, 0, L"HHHH", 4, dx);
    RECT s = ink(dc);
    GLYPHMETRICS g, g2;
    GetGlyphOutlineW(dc, 'H', GGO_METRICS, &g, 0, 0, &same);
    SIZE e, e2;
    GetTextExtentPoint32W(dc, L"HHHH", 4, &e);

    SetGraphicsMode(dc, GM_ADVANCED);
    XFORM x = {2, 0, 0, 2, 0, 0};
    SetWorldTransform(dc, &x);
    GetGlyphOutlineW(dc, 'H', GGO_METRICS, &g2, 0, 0, &same);
    GetTextExtentPoint32W(dc, L"HHHH", 4, &e2);
    TextOutW(dc, 10, 60, L"HHHH", 4);
    ModifyWorldTransform(dc, 0, MWT_IDENTITY);
    RECT b = ink(dc);
    SetWorldTransform(dc, &x);
    ExtTextOutW(dc, 10, 60, 0, 0, L"HHHH", 4, dx);
    ModifyWorldTransform(dc, 0, MWT_IDENTITY);
    RECT t = ink(dc);

    printf("the letters are twice as high: %s, as wide: %s\n", yes(twice(a.bottom - a.top, b.bottom - b.top, 2)), yes(twice(a.right - a.left, b.right - b.left, 6)));
    printf("they stand twice as far in: %s, on a line twice as far down: %s\n", yes(twice(a.left, b.left, 3)), yes(twice(a.bottom, b.bottom, 2)));
    printf("with given steps, twice as wide: %s\n", yes(twice(s.right - s.left, t.right - t.left, 3)));
    printf("a glyph's box is twice as big: %s\n", yes(twice(g.gmBlackBoxX, g2.gmBlackBoxX, 3) && twice(g.gmBlackBoxY, g2.gmBlackBoxY, 3)));
    printf("the text's size, in the program's units, stays: %s\n", yes(e.cx == e2.cx && e.cy == e2.cy));
    return 0;
}
