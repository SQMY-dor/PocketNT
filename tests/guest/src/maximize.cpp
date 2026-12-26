// SC_MAXIMIZE sent to a hidden window: it is shown, unless it has the style already, as Chrome's has before it is ready.
#include <windows.h>

#include <cstdio>

static const char* yes(bool b) { return b ? "yes" : "no"; }

static void maximize(DWORD style) {
    HWND w = CreateWindowExW(0, L"static", L"maximize", WS_OVERLAPPEDWINDOW | style, 50, 50, 300, 200, nullptr, nullptr, nullptr, nullptr);
    SendMessageW(w, WM_SYSCOMMAND, SC_MAXIMIZE, 0);
    printf("hidden%s, SC_MAXIMIZE: visible %s, maximized %s\n", style ? " and maximized" : "", yes(IsWindowVisible(w)), yes(IsZoomed(w)));
    DestroyWindow(w);
}

int main() {
    maximize(0);
    maximize(WS_MAXIMIZE);
}
