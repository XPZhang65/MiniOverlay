/* Exercise foreground routing and frame history with a deterministic clock. */
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <tlhelp32.h>

#define APP_A   ((HWND)(UINT_PTR)101)
#define APP_B   ((HWND)(UINT_PTR)102)
#define DESKTOP ((HWND)(UINT_PTR)103)
#define MONITOR ((HMONITOR)(UINT_PTR)201)

static HWND foreground = APP_A;
static LONGLONG clockTicks = 10000000;

static BOOL TestClock(LARGE_INTEGER *value)
{
    value->QuadPart = clockTicks;
    return TRUE;
}

static DWORD TestWindowThread(HWND window, DWORD *pid)
{
    if (pid) *pid = (DWORD)(UINT_PTR)window;
    return (DWORD)(UINT_PTR)window;
}

/* Model two visible apps and the desktop. The foreground PID is sufficient
   when a process snapshot is unavailable. No window or trace session is opened. */
#define QueryPerformanceCounter TestClock
#define GetWindowThreadProcessId TestWindowThread
#define GetForegroundWindow() foreground
#define GetDesktopWindow() DESKTOP
#define GetShellWindow() DESKTOP
#define GetAncestor(window, flags) ((void)(flags), (window))
#define IsWindowVisible(window) ((window) != NULL)
#define IsIconic(window) ((void)(window), FALSE)
#define MonitorFromWindow(window, flags) ((void)(window), (void)(flags), MONITOR)
#define CreateToolhelp32Snapshot(flags, pid) ((void)(flags), (void)(pid), INVALID_HANDLE_VALUE)
#include "../overlay.c"

static int failures;

static void ExpectTick(const char *scenario, const char *expected)
{
    char line[256];
    long position = ftell(g_dump);
    Tick();
    if (position < 0 || fseek(g_dump, position, SEEK_SET) ||
        !fgets(line, sizeof line, g_dump) || fseek(g_dump, 0, SEEK_END)) {
        perror("reading sample");
        exit(2);
    }
    if (!strstr(line, expected)) {
        fprintf(stderr, "%s: expected %s, got %s", scenario, expected, line);
        failures++;
    }
}

static void FramesEndingAt(LONGLONG last, unsigned fps, ULONGLONG chain)
{
    for (unsigned i = 0; i <= fps; i++) {
        LONGLONG ts = last - (fps - i) * g_qpf.QuadPart / fps;
        PushAppPresent(ts, chain, (DWORD)(UINT_PTR)APP_A);
    }
}

int main(void)
{
    const LONGLONG second = 1000000;
    g_qpf.QuadPart = second;
    g_visible = FALSE;
    g_dwmOk = TRUE;
    g_dwmMon = MONITOR;
    g_monDirty = FALSE;
    g_etwOk = 1;
    g_dump = tmpfile();
    if (!g_dump) { perror("tmpfile"); return 2; }

    ExpectTick("ordinary app without frames", "src=WAIT fps=-1 low1=-1");
    clockTicks += 4 * second;
    LONGLONG last = clockTicks - 22 * second / 10;
    FramesEndingAt(last, 50, 1);
    FramesEndingAt(last, 10, 2);
    ExpectTick("2.2s delivery delay and two swap chains", "src=APP fps=50 low1=50");

    clockTicks += 5 * second;
    ExpectTick("paused", "src=WAIT fps=-1 low1=-1");
    PushAppPresent(clockTicks, 1, (DWORD)(UINT_PTR)APP_A);
    ExpectTick("first frame after a pause has no interval", "src=WAIT fps=-1 low1=-1");
    clockTicks += second;
    FramesEndingAt(clockTicks, 40, 1);
    ExpectTick("resumed at new cadence", "src=APP fps=40 low1=40");

    foreground = APP_B;
    ExpectTick("switch to another app", "src=WAIT fps=-1");
    clockTicks += second;
    foreground = APP_A;
    ExpectTick("return to first app", "src=WAIT fps=-1");
    FramesEndingAt(clockTicks - 1, 120, 1);
    ExpectTick("late batch from before refocus", "src=WAIT fps=-1");
    foreground = DESKTOP;
    ExpectTick("desktop compositor source", "src=DWM ");

    fclose(g_dump);
    if (!failures) puts("Frame source regression tests passed.");
    return failures ? 1 : 0;
}
