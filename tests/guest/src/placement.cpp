// The place of a window as GetWindowPlacement and GetWindowRect tell it, also while it is told of its new size: programs
// that find them different (VLC) take the window for one snapped to an edge and leave its size alone.
#include <windows.h>
#include <stdio.h>
#pragma comment(lib, "user32")

static int g_same, g_other, g_sizes;
static bool g_tell;

static void look(HWND w, bool print) {
    WINDOWPLACEMENT p = {sizeof p};
    RECT r;
    MONITORINFO m = {sizeof m};
    GetWindowPlacement(w, &p);
    GetWindowRect(w, &r);
    GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &m);
    OffsetRect(&r, m.rcMonitor.left - m.rcWork.left, m.rcMonitor.top - m.rcWork.top);
    bool same = EqualRect(&p.rcNormalPosition, &r);
    ++(same ? g_same : g_other);
    RECT& n = p.rcNormalPosition;
    if (print || !same) printf("  show %u, normal %ld,%ld %ldx%ld, now %ld,%ld %ldx%ld\n", p.showCmd, n.left, n.top, n.right - n.left, n.bottom - n.top, r.left, r.top, r.right - r.left, r.bottom - r.top);
}

static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b) {
    if (g_tell && m == WM_SIZE && a == SIZE_RESTORED) ++g_sizes, look(w, false);
    return DefWindowProcW(w, m, a, b);
}

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    RECT before, work;  // as with a taskbar on the left and one on top
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &before, 0);
    work = {before.left + 40, before.top + 30, before.right, before.bottom};
    SystemParametersInfoW(SPI_SETWORKAREA, 0, &work, 0);
    WNDCLASSW c = {0, proc, 0, 0, GetModuleHandleW(0), 0, 0, 0, 0, L"placement"};
    RegisterClassW(&c);
    HWND w = CreateWindowExW(0, L"placement", L"placement", WS_OVERLAPPEDWINDOW, 100, 50, 400, 300, 0, 0, c.hInstance, 0);
    printf("made\n");
    look(w, true);
    g_tell = true;
    ShowWindow(w, SW_SHOWNORMAL);
    printf("shown\n");
    look(w, true);
    MoveWindow(w, 120, 60, 300, 200, TRUE);
    printf("moved\n");
    look(w, true);
    SetWindowPos(w, 0, 0, 0, 500, 260, SWP_NOMOVE | SWP_NOZORDER);
    printf("sized\n");
    look(w, true);
    ShowWindow(w, SW_MAXIMIZE);
    ShowWindow(w, SW_RESTORE);
    printf("maximized and back\n");
    look(w, true);
    WINDOWPLACEMENT p = {sizeof p};
    RECT was, is;
    GetWindowRect(w, &was);
    GetWindowPlacement(w, &p);
    SetWindowPlacement(w, &p);
    GetWindowRect(w, &is);
    printf("put back where it was: %s\n", EqualRect(&was, &is) ? "yes" : "no");
    SystemParametersInfoW(SPI_SETWORKAREA, 0, &before, 0);
    printf("the same %d times, different %d times, sizes heard: %s\n", g_same, g_other, g_sizes >= 3 ? "yes" : "no");
    return g_other;
}
