// MiniOverlay - a tiny NVIDIA-style performance overlay for Windows.
//
//  * FPS + 1% low of the foreground app   (ETW: DXGI / D3D9 Present events, needs admin)
//  * DWM desktop compositor fallback      (Win11 DirectComposition frame stats, no admin needed)
//  * CPU usage                            (GetSystemTimes)
//  * CPU temperature                      (ACPI thermal zone perf counter)
//  * GPU usage                            (PDH "GPU Engine" 3D+Compute utilisation, same as Task Manager)
//  * GPU temperature                      (D3DKMT adapter perf data, same as Task Manager)
//
// Pure C / Win32 / GDI, no runtime dependencies.
// Hotkeys: Alt+Shift+F = show/hide, Alt+Shift+M = unlock/drag move, Alt+Shift+Q = quit.
// Tray icon right-click menu adjusts position, overall opacity, and background opacity.

#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <tlhelp32.h>
#include <evntrace.h>
#include <evntcons.h>
#include <d3d9.h>
#include <dxgi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <stdio.h>

/* Some MinGW-w64 headers omit these D3D9Ex present flags from the Windows SDK. */
#ifndef D3DPRESENT_UPDATEOVERLAYONLY
#define D3DPRESENT_UPDATEOVERLAYONLY 0x00000020L
#endif
#ifndef D3DPRESENT_HIDEOVERLAY
#define D3DPRESENT_HIDEOVERLAY       0x00000040L
#endif

#define APP_NAME      L"MiniOverlay"
#define SESSION_NAME  L"MiniOverlay_PresentTrace"
#define TICK_MS       1000
#define FRAME_POLL_MS 200
#define TIMER_TICK    1
#define TIMER_FRAMES  2
#define WM_TRAY       (WM_APP + 1)
#define HK_TOGGLE     1
#define HK_QUIT       2
#define HK_MOVE       3
#define ID_TOGGLE     100
#define ID_EXIT       101
#define ID_UNLOCK     102
#define ID_POS_BASE   200           /* 200..206: TR, TL, TC, BR, BL, BC, CUSTOM */
#define ID_ALPHA_BASE 300           /* 300..305: overall opacity presets */
#define ID_BG_BASE    400           /* 400..405: background opacity presets */
#define ID_COL_BASE   500           /* 500..507: color theme presets */
#define ID_COL_LABEL  520           /* custom ChooseColor for label */
#define ID_COL_VALUE  521           /* custom ChooseColor for numbers */
#define ID_SIZE_BASE  600           /* 600..606: font size presets */
#define RING          4096          /* present timestamps kept (power of two) */

enum { POS_TR = 0, POS_TL, POS_TC, POS_BR, POS_BL, POS_BC, POS_CUSTOM };

/* ---- look & feel ---- */
#define COL_LABEL     RGB(118, 185, 0)   /* NVIDIA green */
#define COL_VALUE     RGB(255, 255, 255)
#define COL_DIM       RGB(150, 150, 150)
#define BG_R 12
#define BG_G 12
#define BG_B 12
#define BG_A 165                         /* background opacity 0..255 */
#define FONT_PX       15                 /* at 96 DPI */
#define MARGIN_PX     10

/* ======================================================================== */
/*  ETW present tracking (FPS / 1% low)                                      */
/* ======================================================================== */

static const GUID GUID_DXGI = {0xCA11C036, 0x0102, 0x4A2D, {0xA6, 0xAD, 0xF0, 0x3C, 0xFE, 0xD5, 0xD3, 0xC9}};
static const GUID GUID_D3D9 = {0x783ACA0A, 0x790E, 0x4D7F, {0x84, 0x51, 0xAA, 0x85, 0x05, 0x11, 0xC6, 0xB9}};

static SRWLOCK       g_fpsLock = SRWLOCK_INIT;
/* tracked processes: the foreground process tree with the same exe name (Chrome/Edge/Electron/
   Firefox render in a separate GPU child process, not in the process that owns the window) */
#define MAX_PIDS 256
static DWORD         g_pids[MAX_PIDS];
static unsigned      g_nPids;
static DWORD         g_fgPid;
static LONGLONG      g_targetSince;                 /* QPC of foreground change; protected by g_fpsLock */
typedef struct { LONGLONG ts; ULONGLONG sc; DWORD pid; } Present;
static Present       g_ring[RING];
static ULONGLONG     g_ringCount;
static LARGE_INTEGER g_qpf;
static TRACEHANDLE   g_session;
static TRACEHANDLE   g_consumer = (TRACEHANDLE)INVALID_HANDLE_VALUE;
static HANDLE        g_etwThread;
static volatile LONG g_etwOk;

/* per-thread in-flight Present_Start -> Present_Stop matching (ETW thread only) */
#define MAX_PEND 64
typedef struct { DWORD pid, tid; LONGLONG ts; ULONGLONG sc; USHORT kind; BOOL used; } PendingPresent;
static PendingPresent g_pend[MAX_PEND];

static void PendClear(DWORD pid, DWORD tid)
{
    for (int i = 0; i < MAX_PEND; i++)
        if (g_pend[i].used && g_pend[i].pid == pid && g_pend[i].tid == tid) { g_pend[i].used = FALSE; return; }
}

static void PendSet(DWORD pid, DWORD tid, LONGLONG ts, ULONGLONG sc, USHORT kind)
{
    int slot = -1, empty = -1;
    for (int i = 0; i < MAX_PEND; i++) {
        if (g_pend[i].used && g_pend[i].pid == pid && g_pend[i].tid == tid) { slot = i; break; }
        if (!g_pend[i].used && empty < 0) empty = i;
    }
    if (slot < 0) slot = empty >= 0 ? empty : (int)(tid & (MAX_PEND - 1));
    g_pend[slot].pid  = pid;
    g_pend[slot].tid  = tid;
    g_pend[slot].ts   = ts;
    g_pend[slot].sc   = sc;
    g_pend[slot].kind = kind;
    g_pend[slot].used = TRUE;
}

static void PushAppPresent(LONGLONG ts, ULONGLONG sc, DWORD pid);

static void PendCommit(DWORD pid, DWORD tid, USHORT expectKind, LONGLONG stopTs, UINT32 hr)
{
    for (int i = 0; i < MAX_PEND; i++) {
        if (g_pend[i].used && g_pend[i].pid == pid && g_pend[i].tid == tid) {
            if (g_pend[i].kind != expectKind || stopTs < g_pend[i].ts) return;
            LONGLONG ts = g_pend[i].ts;
            ULONGLONG sc = g_pend[i].sc;
            g_pend[i].used = FALSE;
            if (FAILED((HRESULT)hr)) return;
            if (expectKind == 1) {
                if (hr == S_PRESENT_OCCLUDED) return;
            } else if (hr == DXGI_STATUS_OCCLUDED || hr == DXGI_STATUS_NO_DESKTOP_ACCESS ||
                       hr == DXGI_STATUS_MODE_CHANGE_IN_PROGRESS) return;
            PushAppPresent(ts, sc, pid);
            return;
        }
    }
}

static BOOL IsTrackedLocked(DWORD pid)
{
    for (unsigned i = 0; i < g_nPids; i++) if (g_pids[i] == pid) return TRUE;
    return FALSE;
}

static void PushAppPresent(LONGLONG ts, ULONGLONG sc, DWORD pid)
{
    AcquireSRWLockExclusive(&g_fpsLock);
    if (ts >= g_targetSince && IsTrackedLocked(pid)) {
        Present *slot = &g_ring[g_ringCount++ & (RING - 1)];
        slot->ts = ts;
        slot->sc = sc;
        slot->pid = pid;
    }
    ReleaseSRWLockExclusive(&g_fpsLock);
}

static void WINAPI EtwCallback(PEVENT_RECORD r)
{
    DWORD pid = r->EventHeader.ProcessId;
    if (!pid) return;
    DWORD tid = r->EventHeader.ThreadId;
    USHORT id = r->EventHeader.EventDescriptor.Id;
    unsigned ps = (r->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) ? 4 : 8;

    if (!memcmp(&r->EventHeader.ProviderId, &GUID_DXGI, sizeof(GUID))) {
        if (id == 42 || id == 55) {                 /* Present_Start / PresentMPO_Start */
            if (r->UserDataLength < ps + sizeof(UINT32)) { PendClear(pid, tid); return; }
            UINT32 flags;
            memcpy(&flags, (const BYTE *)r->UserData + ps, 4);
            if (flags & DXGI_PRESENT_TEST) { PendClear(pid, tid); return; }
            AcquireSRWLockShared(&g_fpsLock);
            BOOL tracked = IsTrackedLocked(pid);
            ReleaseSRWLockShared(&g_fpsLock);
            if (!tracked) { PendClear(pid, tid); return; }
            ULONGLONG sc = 0;
            memcpy(&sc, r->UserData, ps);
            PendSet(pid, tid, r->EventHeader.TimeStamp.QuadPart, sc, id);
        } else if (id == 43 || id == 56) {          /* Present_Stop / PresentMPO_Stop */
            if (r->UserDataLength < 4) { PendClear(pid, tid); return; }
            UINT32 hr;
            memcpy(&hr, r->UserData, 4);
            PendCommit(pid, tid, id == 43 ? 42 : 55, r->EventHeader.TimeStamp.QuadPart, hr);
        }
        return;
    }
    if (!memcmp(&r->EventHeader.ProviderId, &GUID_D3D9, sizeof(GUID))) {
        if (id == 1) {                              /* Present_Start */
            if (r->UserDataLength < ps + 4) { PendClear(pid, tid); return; }
            UINT32 flags;
            memcpy(&flags, (const BYTE *)r->UserData + ps, 4);
            if (flags & (D3DPRESENT_UPDATEOVERLAYONLY | D3DPRESENT_HIDEOVERLAY)) { PendClear(pid, tid); return; }
            AcquireSRWLockShared(&g_fpsLock);
            BOOL tracked = IsTrackedLocked(pid);
            ReleaseSRWLockShared(&g_fpsLock);
            if (!tracked) { PendClear(pid, tid); return; }
            ULONGLONG sc = 0;
            memcpy(&sc, r->UserData, ps);
            PendSet(pid, tid, r->EventHeader.TimeStamp.QuadPart, sc, 1);
        } else if (id == 2) {                       /* Present_Stop */
            if (r->UserDataLength < 4) { PendClear(pid, tid); return; }
            UINT32 hr;
            memcpy(&hr, r->UserData, 4);
            PendCommit(pid, tid, 1, r->EventHeader.TimeStamp.QuadPart, hr);
        }
    }
}

static DWORD WINAPI EtwThread(LPVOID p)
{
    (void)p;
    ProcessTrace(&g_consumer, 1, NULL, NULL);
    InterlockedExchange(&g_etwOk, 0);               /* mark inactive on error or clean stop */
    return 0;
}

typedef struct { BOOLEAN FilterIn; UCHAR Reserved; USHORT Count; USHORT Events[4]; } EventIdFilter;

static BOOL EtwEnable(const GUID *g, const USHORT *ids, USHORT n)
{
    EventIdFilter f;
    memset(&f, 0, sizeof f);
    f.FilterIn = TRUE;
    f.Count = n;
    memcpy(f.Events, ids, n * sizeof(USHORT));
    EVENT_FILTER_DESCRIPTOR d;
    d.Ptr  = (ULONGLONG)(ULONG_PTR)&f;
    d.Size = (ULONG)(4 + n * sizeof(USHORT));
    d.Type = 0x80000200; /* EVENT_FILTER_TYPE_EVENT_ID */
    ENABLE_TRACE_PARAMETERS ep;
    memset(&ep, 0, sizeof ep);
    ep.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
    ep.EnableFilterDesc = &d;
    ep.FilterDescCount = 1;
    if (EnableTraceEx2(g_session, g, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_VERBOSE,
                       ~0ULL, 0, 0, &ep) == ERROR_SUCCESS)
        return TRUE;
    return EnableTraceEx2(g_session, g, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_VERBOSE,
                          ~0ULL, 0, 0, NULL) == ERROR_SUCCESS;
}

static wchar_t g_sessionName[64];

static union { EVENT_TRACE_PROPERTIES p; BYTE raw[sizeof(EVENT_TRACE_PROPERTIES) + 256]; } g_props;

static EVENT_TRACE_PROPERTIES *EtwProps(void)
{
    memset(&g_props, 0, sizeof g_props);
    EVENT_TRACE_PROPERTIES *p = &g_props.p;
    p->Wnode.BufferSize    = sizeof g_props;
    p->Wnode.Flags         = WNODE_FLAG_TRACED_GUID;
    p->Wnode.ClientContext = 1;                  /* QPC timestamps */
    p->LogFileMode         = EVENT_TRACE_REAL_TIME_MODE;
    p->BufferSize          = 16;                 /* KB */
    p->MinimumBuffers      = 4;
    p->MaximumBuffers      = 16;
    p->FlushTimer          = 1;                  /* s */
    p->LoggerNameOffset    = sizeof(EVENT_TRACE_PROPERTIES);
    return p;
}

static void EtwStop(void)
{
    if (g_session) {
        ControlTraceW(g_session, NULL, EtwProps(), EVENT_TRACE_CONTROL_STOP);
        g_session = 0;
    }
    if (g_consumer != (TRACEHANDLE)INVALID_HANDLE_VALUE) {
        CloseTrace(g_consumer);
        g_consumer = (TRACEHANDLE)INVALID_HANDLE_VALUE;
    }
    if (g_etwThread) {
        if (WaitForSingleObject(g_etwThread, 3000) == WAIT_OBJECT_0) CloseHandle(g_etwThread);
        g_etwThread = NULL;                          /* on timeout: process exit cleans up */
    }
}

static BOOL EtwStart(BOOL testMode)
{
    /* logger names are machine-wide: make it unique per Windows logon session (and PID in --test) */
    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    if (testMode)
        swprintf(g_sessionName, 64, L"%ls_%lu_%lu", SESSION_NAME, (unsigned long)sid, (unsigned long)GetCurrentProcessId());
    else
        swprintf(g_sessionName, 64, L"%ls_%lu", SESSION_NAME, (unsigned long)sid);

    ULONG st = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 2; attempt++) {
        st = StartTraceW(&g_session, g_sessionName, EtwProps());
        if (st == ERROR_ALREADY_EXISTS) {           /* stale session from a crashed run */
            ControlTraceW(0, g_sessionName, EtwProps(), EVENT_TRACE_CONTROL_STOP);
            continue;
        }
        break;
    }
    if (st != ERROR_SUCCESS) { g_session = 0; return FALSE; }

    static const USHORT dxgiIds[] = {42, 43, 55, 56};
    static const USHORT d3d9Ids[] = {1, 2};
    BOOL a = EtwEnable(&GUID_DXGI, dxgiIds, 4);
    BOOL b = EtwEnable(&GUID_D3D9, d3d9Ids, 2);
    if (!a && !b) { EtwStop(); return FALSE; }

    EVENT_TRACE_LOGFILEW lf;
    memset(&lf, 0, sizeof lf);
    lf.LoggerName = g_sessionName;
    lf.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD |
                          PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    lf.EventRecordCallback = EtwCallback;
    g_consumer = OpenTraceW(&lf);
    if (g_consumer == (TRACEHANDLE)INVALID_HANDLE_VALUE) { EtwStop(); return FALSE; }
    InterlockedExchange(&g_etwOk, 1);
    g_etwThread = CreateThread(NULL, 64 * 1024, EtwThread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!g_etwThread) { InterlockedExchange(&g_etwOk, 0); EtwStop(); return FALSE; }
    return TRUE;
}

static int CmpFloatDesc(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x < y) - (x > y);
}

static int CmpPresent(const void *a, const void *b)
{
    const Present *x = (const Present *)a, *y = (const Present *)b;
    if (x->pid != y->pid) return x->pid < y->pid ? -1 : 1;
    if (x->sc != y->sc) return x->sc < y->sc ? -1 : 1;
    return (x->ts > y->ts) - (x->ts < y->ts);
}

/* fps / low1 = -1 when foreground app is not actively presenting via DXGI/D3D9 */
static void ComputeAppFps(int *fps, int *low1)
{
    static Present all[RING];
    static float dt[RING];
    *fps = *low1 = -1;
    unsigned n = 0;
    BOOL sorted = TRUE;
    LONGLONG newest = 0;
    AcquireSRWLockShared(&g_fpsLock);
    ULONGLONG first = g_ringCount > RING ? g_ringCount - RING : 0;
    for (ULONGLONG i = first; i < g_ringCount; i++) {
        Present p = g_ring[i & (RING - 1)];
        if (p.ts < g_targetSince || !IsTrackedLocked(p.pid)) continue;
        if (n && sorted && CmpPresent(&all[n - 1], &p) > 0) sorted = FALSE;
        if (p.ts > newest) newest = p.ts;
        all[n++] = p;
    }
    ReleaseSRWLockShared(&g_fpsLock);
    if (n < 2) return;

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    LONGLONG f = g_qpf.QuadPart, maxAge = (f * 5) / 2;
    if (now.QuadPart - newest > maxAge) return;

    /* Group by PID/swap chain and sort timestamps outside the ETW callback lock.
       An ordinary single-chain stream already arrives in this order. */
    if (!sorted) qsort(all, n, sizeof *all, CmpPresent);
    unsigned unique = 1;
    for (unsigned i = 1; i < n; i++)
        if (CmpPresent(&all[unique - 1], &all[i]) != 0) all[unique++] = all[i];

    unsigned bestStart = 0, bestEnd = 0, bestCount = 0;
    LONGLONG bestLast = 0;
    for (unsigned begin = 0, end; begin < unique; begin = end) {
        unsigned segment = begin;
        for (end = begin + 1; end < unique && all[end].pid == all[begin].pid && all[end].sc == all[begin].sc; end++)
            if (all[end].ts - all[end - 1].ts > maxAge) segment = end;
        LONGLONG last = all[end - 1].ts;
        if (end - segment < 2 || now.QuadPart - last > maxAge) continue;
        unsigned recent = end;
        while (recent > segment && newest - all[recent - 1].ts <= f) recent--;
        unsigned count = end - recent;
        if (count > bestCount || (count == bestCount && last > bestLast)) {
            bestStart = segment;
            bestEnd = end;
            bestCount = count;
            bestLast = last;
        }
    }
    if (!bestEnd) return;

    /* Use the last interval even below 1 FPS, but never span a presentation pause. */
    unsigned i = bestEnd - 2;
    while (i > bestStart && bestLast - all[i - 1].ts <= f) i--;
    *fps = (int)((double)(bestEnd - 1 - i) * f / (double)(bestLast - all[i].ts) + 0.5);

    unsigned m = 0;
    for (unsigned k = bestEnd - 1; k > bestStart && bestLast - all[k - 1].ts <= 10 * f; k--)
        dt[m++] = (float)(all[k].ts - all[k - 1].ts);
    qsort(dt, m, sizeof(float), CmpFloatDesc);
    *low1 = (int)((double)f / dt[m / 100] + 0.5);     /* worst 1% boundary */
}

/* ======================================================================== */
/*  DWM desktop compositor fallback (Windows 11 Compositor Clock / dcomp)    */
/* ======================================================================== */

typedef UINT64 DCOMP_FRAME_ID;
typedef struct { UINT64 startTime, targetTime, framePeriod; } DCOMP_FRAME_STATS;
typedef struct {
    LUID displayAdapterLuid;
    LUID renderAdapterLuid;
    UINT vidPnSourceId;
    UINT vidPnTargetId;
    UINT uniqueId;
} DCOMP_TARGET_ID;
typedef struct {
    UINT   presentCount;
    UINT   refreshCount;
    UINT   virtualRefreshCount;
    UINT64 time;
} DCOMP_STATS;
typedef struct {
    UINT        outstandingPresents;
    UINT64      presentTime;
    UINT64      vblankDuration;
    DCOMP_STATS presentedStats;
    DCOMP_STATS completedStats;
} DCOMP_TARGET_STATS;

_Static_assert(sizeof(DCOMP_FRAME_STATS)  == 24, "DCOMP_FRAME_STATS size");
_Static_assert(sizeof(DCOMP_TARGET_ID)    == 28, "DCOMP_TARGET_ID size");
_Static_assert(sizeof(DCOMP_STATS)        == 24, "DCOMP_STATS size");
_Static_assert(sizeof(DCOMP_TARGET_STATS) == 72, "DCOMP_TARGET_STATS size");

typedef HRESULT (WINAPI *PFN_DcompGetFrameId)(UINT, DCOMP_FRAME_ID *);
typedef HRESULT (WINAPI *PFN_DcompGetStats)(DCOMP_FRAME_ID, DCOMP_FRAME_STATS *, UINT, DCOMP_TARGET_ID *, UINT *);
typedef HRESULT (WINAPI *PFN_DcompGetTargetStats)(DCOMP_FRAME_ID, const DCOMP_TARGET_ID *, DCOMP_TARGET_STATS *);

static HMODULE                 g_dcompDll;
static HMODULE                 g_dwmApiDll;
typedef HRESULT (WINAPI *PFN_WindowAttribute)(HWND, DWORD, PVOID, DWORD);
static PFN_WindowAttribute     pWindowAttribute;
static PFN_DcompGetFrameId     pDcompGetFrameId;
static PFN_DcompGetStats       pDcompGetStats;
static PFN_DcompGetTargetStats pDcompGetTargetStats;
static BOOL                    g_dwmOk;
static DCOMP_FRAME_ID          g_dwmLastId;
static LONGLONG                g_dwmTs[RING];
static BYTE                    g_dwmGap[RING];        /* 1 = discontinuity before this frame */
static unsigned                g_dwmCount;
static BOOL                    g_dwmNeedGap = TRUE;
static UINT                    g_dwmLastPres;
static BOOL                    g_dwmHasPres;
static LONGLONG                g_dwmIncompleteUntil;  /* suppress partial 1s FPS after overrun */

/* cached HMONITOR -> (displayAdapterLuid, vidPnTargetId) */
static HMONITOR g_dwmMon;
static LUID     g_dwmLuid;
static UINT     g_dwmTargetId;
static BOOL     g_dwmTargetValid;
static BOOL     g_monDirty = TRUE;

static void DwmResetHistory(void)
{
    g_dwmCount = 0;
    g_dwmNeedGap = TRUE;
    g_dwmHasPres = FALSE;
}

static void DwmUpdateMonitor(HMONITOR mon)
{
    if (!g_dwmOk || (!g_monDirty && mon == g_dwmMon)) return;
    g_dwmMon = mon;

    LUID newLuid = {0, 0};
    UINT newTid = 0;
    BOOL found = FALSE;

    MONITORINFOEXW mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoW(mon, (MONITORINFO *)&mi)) {
        for (int tries = 0; tries < 3; tries++) {
            UINT32 np = 0, nm = 0;
            if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS || !np || !nm) break;
            DISPLAYCONFIG_PATH_INFO *paths = (DISPLAYCONFIG_PATH_INFO *)malloc(np * sizeof *paths);
            DISPLAYCONFIG_MODE_INFO *modes = (DISPLAYCONFIG_MODE_INFO *)malloc(nm * sizeof *modes);
            LONG st = ERROR_NOT_ENOUGH_MEMORY;
            if (paths && modes)
                st = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths, &nm, modes, NULL);
            if (st == ERROR_SUCCESS) {
                for (UINT32 i = 0; i < np; i++) {
                    DISPLAYCONFIG_SOURCE_DEVICE_NAME sn;
                    memset(&sn, 0, sizeof sn);
                    sn.header.type      = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                    sn.header.size      = sizeof sn;
                    sn.header.adapterId = paths[i].sourceInfo.adapterId;
                    sn.header.id        = paths[i].sourceInfo.id;
                    if (DisplayConfigGetDeviceInfo(&sn.header) == ERROR_SUCCESS &&
                        !wcscmp(sn.viewGdiDeviceName, mi.szDevice)) {
                        newLuid = paths[i].targetInfo.adapterId;
                        newTid  = paths[i].targetInfo.id;
                        found   = TRUE;
                        break;
                    }
                }
            }
            free(paths);
            free(modes);
            if (st != ERROR_INSUFFICIENT_BUFFER) break;
        }
    }
    g_monDirty = !found;                              /* keep retrying next tick if topology changed mid-read */
    if (found != g_dwmTargetValid || newTid != g_dwmTargetId ||
        newLuid.LowPart != g_dwmLuid.LowPart || newLuid.HighPart != g_dwmLuid.HighPart) {
        g_dwmLuid = newLuid;
        g_dwmTargetId = newTid;
        g_dwmTargetValid = found;
        DwmResetHistory();
    }
}

static void DwmInit(void)
{
    g_dwmApiDll = LoadLibraryW(L"dwmapi.dll");
    if (g_dwmApiDll)
        pWindowAttribute = (PFN_WindowAttribute)(void *)GetProcAddress(g_dwmApiDll, "DwmGetWindowAttribute");
    g_dcompDll = LoadLibraryW(L"dcomp.dll");
    if (!g_dcompDll) return;
    pDcompGetFrameId     = (PFN_DcompGetFrameId)(void *)GetProcAddress(g_dcompDll, "DCompositionGetFrameId");
    pDcompGetStats       = (PFN_DcompGetStats)(void *)GetProcAddress(g_dcompDll, "DCompositionGetStatistics");
    pDcompGetTargetStats = (PFN_DcompGetTargetStats)(void *)GetProcAddress(g_dcompDll, "DCompositionGetTargetStatistics");
    if (!pDcompGetFrameId || !pDcompGetStats || !pDcompGetTargetStats) return;
    DCOMP_FRAME_ID id = 0;
    if (SUCCEEDED(pDcompGetFrameId(2 /* COMPOSITION_FRAME_ID_COMPLETED */, &id))) {
        g_dwmLastId = id;
        g_dwmOk = TRUE;
    }
}

static void DwmPoll(void)
{
    if (!g_dwmOk || !g_dwmTargetValid) return;
    DCOMP_FRAME_ID cur = 0;
    if (FAILED(pDcompGetFrameId(2 /* COMPLETED */, &cur))) return;
    if (g_dwmLastId == 0) { g_dwmLastId = cur; g_dwmNeedGap = TRUE; return; }
    if (cur <= g_dwmLastId) return;

    DCOMP_FRAME_ID start = g_dwmLastId + 1;
    if (cur - g_dwmLastId > 280) {                    /* history window (~300 frames) overrun */
        start = cur - 250;
        g_dwmNeedGap = TRUE;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        g_dwmIncompleteUntil = now.QuadPart + g_qpf.QuadPart;
    }
    for (DCOMP_FRAME_ID fid = start; fid <= cur; fid++) {
        DCOMP_FRAME_STATS fs;
        DCOMP_TARGET_ID tids[16];
        UINT nt = 0;
        if (FAILED(pDcompGetStats(fid, &fs, 16, tids, &nt)) || !nt) {
            g_dwmNeedGap = TRUE;
            continue;
        }
        if (nt > 16) nt = 16;
        int match = -1;
        for (UINT i = 0; i < nt; i++)
            if (tids[i].vidPnTargetId == g_dwmTargetId &&
                tids[i].displayAdapterLuid.LowPart == g_dwmLuid.LowPart &&
                tids[i].displayAdapterLuid.HighPart == g_dwmLuid.HighPart) {
                match = (int)i;
                break;
            }
        if (match < 0) continue;

        DCOMP_TARGET_STATS ts;
        memset(&ts, 0, sizeof ts);
        if (FAILED(pDcompGetTargetStats(fid, &tids[match], &ts))) {
            g_dwmNeedGap = TRUE;
            continue;
        }
        /* use actual scanout completion time deduplicated by completed presentCount */
        if (ts.completedStats.time && (!g_dwmHasPres || ts.completedStats.presentCount != g_dwmLastPres)) {
            g_dwmLastPres = ts.completedStats.presentCount;
            g_dwmHasPres = TRUE;
            LONGLONG t = (LONGLONG)ts.completedStats.time;
            if (!g_dwmCount || t > g_dwmTs[(g_dwmCount - 1) & (RING - 1)]) {
                g_dwmTs[g_dwmCount & (RING - 1)]  = t;
                g_dwmGap[g_dwmCount & (RING - 1)] = (BYTE)(g_dwmNeedGap ? 1 : 0);
                g_dwmCount++;
                g_dwmNeedGap = FALSE;
            }
        }
    }
    g_dwmLastId = cur;
}

static void ComputeDwmFps(int *fps, int *low1)
{
    static float dt[RING];
    *fps = *low1 = -1;
    if (!g_dwmOk || !g_dwmTargetValid) return;
    DwmPoll();

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart < g_dwmIncompleteUntil) return;  /* suppress truncated 1s count after stall */
    LONGLONG f = g_qpf.QuadPart;
    unsigned n = g_dwmCount < RING ? g_dwmCount : RING;

    /* trailing 1-second displayed frame count on this monitor */
    int c1s = 0;
    for (unsigned i = 0; i < n; i++) {
        LONGLONG t = g_dwmTs[(g_dwmCount - 1 - i) & (RING - 1)];
        if (now.QuadPart - t <= f) c1s++;
        else break;
    }
    *fps = c1s;
    if (c1s < 15 || n < 32) return;                   /* desktop idle / cursor blinks: leave 1% low as -- */

    /* 1% low across contiguous active intervals (<= 100 ms) over the last 10 s */
    unsigned m = 0;
    LONGLONG cutoff = now.QuadPart - 10 * f;
    LONGLONG maxGap = f / 10;                         /* > 100 ms = idle pause, not active stutter */
    for (unsigned i = 1; i < n; i++) {
        unsigned idx  = (g_dwmCount - n + i) & (RING - 1);
        unsigned prev = (g_dwmCount - n + i - 1) & (RING - 1);
        if (g_dwmTs[idx] < cutoff || g_dwmGap[idx]) continue;
        LONGLONG d = g_dwmTs[idx] - g_dwmTs[prev];
        if (d > 0 && d <= maxGap) dt[m++] = (float)d;
    }
    if (m < 30) return;
    qsort(dt, m, sizeof(float), CmpFloatDesc);
    *low1 = (int)((double)f / dt[m / 100] + 0.5);
}

/* ======================================================================== */
/*  CPU usage                                                                */
/* ======================================================================== */

static ULONGLONG Ft(FILETIME t) { return ((ULONGLONG)t.dwHighDateTime << 32) | t.dwLowDateTime; }

static int CpuUsage(void)
{
    static ULONGLONG pi, pk, pu;
    FILETIME i, k, u;
    if (!GetSystemTimes(&i, &k, &u)) return -1;
    ULONGLONG ci = Ft(i), ck = Ft(k), cu = Ft(u);
    ULONGLONG di = ci - pi, dt = (ck - pk) + (cu - pu);   /* kernel time includes idle */
    int first = (pk == 0);
    pi = ci; pk = ck; pu = cu;
    if (first || !dt) return -1;
    double v = 100.0 * (double)(dt - di) / (double)dt;
    return v < 0 ? 0 : (v > 100 ? 100 : (int)(v + 0.5));
}

/* ======================================================================== */
/*  GPU adapters (D3DKMT, exported by gdi32)                                 */
/* ======================================================================== */

typedef struct { UINT hAdapter; LUID AdapterLuid; ULONG NumOfSources; BOOL bPrecisePresentRegionsPreferred; } KMT_ADAPTERINFO;
typedef struct { ULONG NumAdapters; KMT_ADAPTERINFO *pAdapters; } KMT_ENUMADAPTERS2;
typedef struct { UINT hAdapter; UINT Type; void *pPrivateDriverData; UINT PrivateDriverDataSize; } KMT_QUERYADAPTERINFO;
typedef struct { UINT PhysicalAdapterIndex; UINT VendorID, DeviceID, SubVendorID, SubSystemID, RevisionID, BusType; } KMT_QUERY_DEVICE_IDS;
typedef struct {
    UINT32 PhysicalAdapterIndex;
    ULONGLONG MemoryFrequency, MaxMemoryFrequency, MaxMemoryFrequencyOC, MemoryBandwidth, PCIEBandwidth;
    ULONG FanRPM, Power, Temperature;
    UCHAR PowerStateOverride;
} KMT_ADAPTER_PERFDATA;
typedef struct { UINT hAdapter; } KMT_CLOSEADAPTER;

#define KMTQAITYPE_ADAPTERTYPE              15
#define KMTQAITYPE_PHYSICALADAPTERDEVICEIDS 31
#define KMTQAITYPE_ADAPTERPERFDATA          62

typedef LONG (APIENTRY *PFN_EnumAdapters2)(KMT_ENUMADAPTERS2 *);
typedef LONG (APIENTRY *PFN_QueryAdapterInfo)(KMT_QUERYADAPTERINFO *);
typedef LONG (APIENTRY *PFN_CloseAdapter)(KMT_CLOSEADAPTER *);
static PFN_QueryAdapterInfo pQueryAdapterInfo;
static PFN_CloseAdapter     pCloseAdapter;

#define MAX_GPU 8
#define MAX_ENG 64
typedef struct {
    LUID   luid;
    UINT   h;
    UINT   vendor;
    BOOL   hybridDiscrete;
    int    rank;             /* preference when nothing is running */
    double eng[MAX_ENG];     /* per-engine utilisation sum (this tick) */
    double fgUse;            /* usage by foreground process (this tick) */
    int    usage;
    int    lastBusyTick;
} Gpu;
static Gpu g_gpu[MAX_GPU];
static int g_nGpu, g_selGpu = -1;

static void GpuInit(void)
{
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    PFN_EnumAdapters2 pEnum = (PFN_EnumAdapters2)(void *)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
    pQueryAdapterInfo = (PFN_QueryAdapterInfo)(void *)GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
    pCloseAdapter     = (PFN_CloseAdapter)(void *)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    if (!pEnum || !pQueryAdapterInfo) return;

    KMT_ADAPTERINFO ai[16];
    KMT_ENUMADAPTERS2 ea = {16, ai};
    if (pEnum(&ea) < 0) return;
    for (ULONG i = 0; i < ea.NumAdapters; i++) {
        KMT_QUERY_DEVICE_IDS ids;
        memset(&ids, 0, sizeof ids);
        KMT_QUERYADAPTERINFO q = {ai[i].hAdapter, KMTQAITYPE_PHYSICALADAPTERDEVICEIDS, &ids, sizeof ids};
        UINT type = 0;
        pQueryAdapterInfo(&q);
        KMT_QUERYADAPTERINFO qt = {ai[i].hAdapter, KMTQAITYPE_ADAPTERTYPE, &type, sizeof type};
        pQueryAdapterInfo(&qt);
        if (g_nGpu >= MAX_GPU || ids.VendorID == 0x1414 || (type & 4) || !(type & 1)) {   /* full / Microsoft / software / no render */
            if (pCloseAdapter) { KMT_CLOSEADAPTER c = {ai[i].hAdapter}; pCloseAdapter(&c); }
            continue;
        }
        Gpu *g = &g_gpu[g_nGpu++];
        g->luid = ai[i].AdapterLuid;
        g->h = ai[i].hAdapter;
        g->vendor = ids.VendorID;
        g->hybridDiscrete = (type >> 4) & 1;
        g->rank = (ids.VendorID == 0x10DE || ids.VendorID == 0x1002) ? 3 : (ids.VendorID == 0x8086 ? 2 : 1);
        g->lastBusyTick = -1000;
    }
}

static void GpuClose(void)
{
    for (int i = 0; i < g_nGpu; i++)
        if (pCloseAdapter && g_gpu[i].h) { KMT_CLOSEADAPTER c = {g_gpu[i].h}; pCloseAdapter(&c); }
}

static int GpuTemp(Gpu *g)
{
    if (!g->h || !pQueryAdapterInfo) return -1;
    KMT_ADAPTER_PERFDATA pd;
    memset(&pd, 0, sizeof pd);
    KMT_QUERYADAPTERINFO q = {g->h, KMTQAITYPE_ADAPTERPERFDATA, &pd, sizeof pd};
    if (pQueryAdapterInfo(&q) < 0 || pd.Temperature == 0) return -1;
    return (int)((pd.Temperature + 5) / 10);          /* deci-Celsius */
}

/* ======================================================================== */
/*  PDH: GPU engine utilisation + thermal zone                               */
/* ======================================================================== */

static PDH_HQUERY   g_pdh;
static PDH_HCOUNTER g_cGpu, g_cGpuC, g_cTempHP, g_cTemp;
static PDH_FMT_COUNTERVALUE_ITEM_W *g_pdhBuf;
static DWORD g_pdhBufSize;

static void PdhInit(void)
{
    if (PdhOpenQueryW(NULL, 0, &g_pdh) != ERROR_SUCCESS) { g_pdh = NULL; return; }
    /* 3D + compute engines only: far fewer instances than "*" (copy/video/...) => less memory/CPU */
    if (PdhAddEnglishCounterW(g_pdh, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &g_cGpu) != ERROR_SUCCESS &&
        PdhAddEnglishCounterW(g_pdh, L"\\GPU Engine(*)\\Utilization Percentage", 0, &g_cGpu) != ERROR_SUCCESS)
        g_cGpu = NULL;
    if (PdhAddEnglishCounterW(g_pdh, L"\\GPU Engine(*engtype_Compute*)\\Utilization Percentage", 0, &g_cGpuC) != ERROR_SUCCESS)
        g_cGpuC = NULL;
    if (PdhAddEnglishCounterW(g_pdh, L"\\Thermal Zone Information(*)\\High Precision Temperature", 0, &g_cTempHP) != ERROR_SUCCESS)
        g_cTempHP = NULL;
    if (PdhAddEnglishCounterW(g_pdh, L"\\Thermal Zone Information(*)\\Temperature", 0, &g_cTemp) != ERROR_SUCCESS)
        g_cTemp = NULL;
    PdhCollectQueryData(g_pdh);
}

static DWORD PdhArray(PDH_HCOUNTER c, PDH_FMT_COUNTERVALUE_ITEM_W **out)
{
    if (!c) return 0;
    for (int tries = 0; tries < 3; tries++) {
        DWORD sz = g_pdhBufSize, cnt = 0;
        PDH_STATUS s = PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &sz, &cnt, g_pdhBuf);
        if (s == ERROR_SUCCESS) { *out = g_pdhBuf; return cnt; }
        if ((DWORD)s != (DWORD)PDH_MORE_DATA) return 0;
        sz = 0; cnt = 0;                               /* probe the exact size with a NULL buffer */
        s = PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &sz, &cnt, NULL);
        if ((DWORD)s != (DWORD)PDH_MORE_DATA || !sz) return 0;
        free(g_pdhBuf);
        g_pdhBufSize = sz + sz / 4 + 1024;             /* headroom for new instances */
        g_pdhBuf = (PDH_FMT_COUNTERVALUE_ITEM_W *)malloc(g_pdhBufSize);
        if (!g_pdhBuf) { g_pdhBufSize = 0; return 0; }
    }
    return 0;
}

static BOOL ValidItem(const PDH_FMT_COUNTERVALUE_ITEM_W *it)
{
    return it->FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || it->FmtValue.CStatus == PDH_CSTATUS_NEW_DATA;
}

static int CpuTemp(void)
{
    PDH_FMT_COUNTERVALUE_ITEM_W *a;
    double best = -1;
    DWORD n = PdhArray(g_cTempHP, &a);                 /* tenths of Kelvin */
    for (DWORD i = 0; i < n; i++)
        if (ValidItem(&a[i]) && a[i].FmtValue.doubleValue > 0) {
            double c = a[i].FmtValue.doubleValue / 10.0 - 273.15;
            if (c > best) best = c;
        }
    if (best < 0) {
        n = PdhArray(g_cTemp, &a);                     /* Kelvin */
        for (DWORD i = 0; i < n; i++)
            if (ValidItem(&a[i]) && a[i].FmtValue.doubleValue > 0) {
                double c = a[i].FmtValue.doubleValue - 273.15;
                if (c > best) best = c;
            }
    }
    return (best > 0 && best < 150) ? (int)(best + 0.5) : -1;
}

static BOOL IsGfx(const wchar_t *s)                /* 3D or compute engine */
{
    const wchar_t *p = wcsstr(s, L"engtype_");
    if (!p) return FALSE;
    p += 8;
    if (p[0] == L'3' && (p[1] == L'D' || p[1] == L'd') && (p[2] == 0 || p[2] == L'#')) return TRUE;
    return _wcsnicmp(p, L"compute", 7) == 0;
}

static BOOL IsTracked(DWORD pid)                    /* UI thread only (sole writer of g_pids) */
{
    for (unsigned i = 0; i < g_nPids; i++) if (g_pids[i] == pid) return TRUE;
    return FALSE;
}

static void GpuAccumulate(PDH_HCOUNTER c, DWORD fgPid, DWORD *total)
{
    (void)fgPid;
    PDH_FMT_COUNTERVALUE_ITEM_W *a;
    DWORD n = PdhArray(c, &a);
    *total += n;
    for (DWORD i = 0; i < n; i++) {
        const wchar_t *s = a[i].szName;
        if (!ValidItem(&a[i]) || !IsGfx(s)) continue;
        const wchar_t *p = wcsstr(s, L"luid_0x");
        if (!p) continue;
        wchar_t *e;
        LUID l;
        l.HighPart = (LONG)wcstoul(p + 7, &e, 16);
        if (e[0] != L'_' || e[1] != L'0' || e[2] != L'x') continue;
        l.LowPart = wcstoul(e + 3, NULL, 16);
        p = wcsstr(s, L"eng_");
        int eng = p ? _wtoi(p + 4) : 0;
        if (eng < 0 || eng >= MAX_ENG) continue;
        p = wcsstr(s, L"pid_");
        DWORD pid = p ? wcstoul(p + 4, NULL, 10) : 0;
        for (int g = 0; g < g_nGpu; g++)
            if (g_gpu[g].luid.LowPart == l.LowPart && g_gpu[g].luid.HighPart == l.HighPart) {
                double v = a[i].FmtValue.doubleValue;
                g_gpu[g].eng[eng] += v;
                if (IsTracked(pid)) g_gpu[g].fgUse += v;
                break;
            }
    }
}

static void GpuSample(int tick, DWORD fgPid)
{
    for (int i = 0; i < g_nGpu; i++) {
        memset(g_gpu[i].eng, 0, sizeof g_gpu[i].eng);
        g_gpu[i].fgUse = 0;
        g_gpu[i].usage = -1;
    }
    DWORD n = 0;
    GpuAccumulate(g_cGpu, fgPid, &n);
    GpuAccumulate(g_cGpuC, fgPid, &n);
    int fgBest = -1, rankBest = -1;
    double fgMax = 0.5;
    for (int g = 0; g < g_nGpu; g++) {
        double m = 0;
        for (int k = 0; k < MAX_ENG; k++) if (g_gpu[g].eng[k] > m) m = g_gpu[g].eng[k];
        if (n) g_gpu[g].usage = m > 100 ? 100 : (int)(m + 0.5);
        if (m >= 1.0) g_gpu[g].lastBusyTick = tick;
        if (g_gpu[g].fgUse > fgMax) { fgMax = g_gpu[g].fgUse; fgBest = g; }
        if (rankBest < 0 || g_gpu[g].rank > g_gpu[rankBest].rank) rankBest = g;
    }
    /* show the GPU the foreground app renders on; otherwise keep last / prefer discrete */
    if (fgBest >= 0) g_selGpu = fgBest;
    else if (g_selGpu < 0) g_selGpu = rankBest;
}

/* ======================================================================== */
/*  Overlay window (layered, click-through, per-pixel alpha)                 */
/* ======================================================================== */

typedef struct { wchar_t txt[16]; COLORREF col; const wchar_t *tmpl; int gap; BOOL right; } Seg;

static HWND     g_hwnd;
static HWND     g_targetWindow;
static BOOL     g_desktopTarget;
static HDC      g_mem;
static HBITMAP  g_dib, g_oldBmp;
static BYTE    *g_bits;
static int      g_dibW, g_dibH;
static HFONT    g_font, g_oldFont;
static UINT     g_dpi;
static BOOL     g_visible = TRUE;
static int      g_tick;
static COLORREF g_colOf[4096];
static NOTIFYICONDATAW g_nid;
static UINT     g_msgTaskbarCreated;
static FILE    *g_dump;
static HWINEVENTHOOK g_fgHook;

typedef HRESULT (WINAPI *PFN_GetDpiForMonitor)(HMONITOR, int, UINT *, UINT *);
static HMODULE              g_shcoreDll;
static PFN_GetDpiForMonitor pGetDpiForMonitor;

static int      g_last[6] = {-1, -1, -1, -1, -1, -1};
static BOOL     g_lastDwm;
static HMONITOR g_lastMon;
static UINT     g_lastDpi;
static RECT     g_lastArea;
static BOOL     g_forceRedraw = TRUE;

/* user-configurable position, opacity & colors (persisted to MiniOverlay.ini beside the exe) */
static int      g_pos      = POS_TR;
static int      g_customX  = 10000;         /* 0..10000 permille of available horizontal travel */
static int      g_customY  = 0;             /* 0..10000 permille of available vertical travel */
static int      g_alpha    = 255;           /* overall opacity 38..255 */
static int      g_bgAlpha  = BG_A;          /* background opacity 0..255 */
static COLORREF g_colLabel = COL_LABEL;
static COLORREF g_colValue = COL_VALUE;
static int      g_fontPx   = FONT_PX;       /* 10..32 px at 96 DPI */
static int      g_fontBuiltPx;
static BOOL     g_unlocked;
static BOOL     g_dragging;
static BOOL     g_dragMoved;
static BOOL     g_pickingColor;
static int      g_dragOffX, g_dragOffY;
static int      g_wheelAlpha, g_wheelBg, g_wheelSize;
static wchar_t  g_iniPath[MAX_PATH + 32];
static BOOL     g_testMode;
static COLORREF g_custColors[16];

static const int kAlphaVals[6] = {255, 217, 179, 140, 102, 64};
static const int kBgVals[6]    = {255, 217, 165, 115, 64, 0};
static const int kSizeVals[7]  = {12, 13, 15, 18, 21, 24, 28};

typedef struct { const wchar_t *name; COLORREF label, value; } ColorPreset;
static const ColorPreset kColorPresets[8] = {
    {L"NVIDIA 绿 + 白 (默认)",      RGB(118, 185, 0),   RGB(255, 255, 255)},
    {L"全白 (极简)",                 RGB(255, 255, 255), RGB(255, 255, 255)},
    {L"纯绿 (经典帧数绿)",           RGB(118, 185, 0),   RGB(118, 185, 0)},
    {L"ROG 红 + 白",                 RGB(255, 45, 75),   RGB(255, 255, 255)},
    {L"冰蓝 + 白",                   RGB(0, 210, 255),   RGB(255, 255, 255)},
    {L"琥珀橙 + 暖黄 (Afterburner)", RGB(255, 140, 0),   RGB(255, 220, 110)},
    {L"霓虹粉 + 白",                 RGB(255, 95, 210),  RGB(255, 255, 255)},
    {L"纯黑 (浅色桌面)",             RGB(20, 20, 20),    RGB(20, 20, 20)},
};

static COLORREF DimColor(COLORREF c)
{
    int r = GetRValue(c), g = GetGValue(c), b = GetBValue(c);
    int lum = (r * 299 + g * 587 + b * 114) / 1000;
    if (lum >= 128) return RGB(r * 65 / 100, g * 65 / 100, b * 65 / 100);
    return RGB(r + (255 - r) * 32 / 100, g + (255 - g) * 32 / 100, b + (255 - b) * 32 / 100);
}

static COLORREF ParseHexColor(const wchar_t *s, COLORREF def)
{
    if (!s || !s[0]) return def;
    if (s[0] == L'#') s++;
    wchar_t *e = NULL;
    unsigned long v = wcstoul(s, &e, 16);
    if (e != s + 6 || *e) return def;
    return RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
}

static void FormatHexColor(COLORREF c, wchar_t out[16])
{
    swprintf(out, 16, L"%02X%02X%02X", GetRValue(c), GetGValue(c), GetBValue(c));
}

static int ClampInt(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static int S(int v)  { return MulDiv(v, (int)g_dpi, 96); }
static int FS(int v) { return MulDiv(v, g_fontPx * (int)g_dpi, FONT_PX * 96); }

static void InitIniPath(void)
{
    DWORD len = GetModuleFileNameW(NULL, g_iniPath, MAX_PATH);
    /* never fall back to a bare filename: WritePrivateProfileString redirects relative paths to C:\Windows */
    if (!len || len >= MAX_PATH) { g_iniPath[0] = 0; return; }
    while (len && g_iniPath[len - 1] != L'\\') len--;
    if (!len) { g_iniPath[0] = 0; return; }
    g_iniPath[len] = 0;
    wcscat(g_iniPath, L"MiniOverlay.ini");
}

static void LoadConfig(void)
{
    if (!g_iniPath[0]) return;
    g_pos     = ClampInt((int)GetPrivateProfileIntW(L"Settings", L"Position",  POS_TR, g_iniPath), POS_TR, POS_CUSTOM);
    g_customX = ClampInt((int)GetPrivateProfileIntW(L"Settings", L"CustomX",   10000,  g_iniPath), 0, 10000);
    g_customY = ClampInt((int)GetPrivateProfileIntW(L"Settings", L"CustomY",   0,      g_iniPath), 0, 10000);
    g_alpha   = ClampInt((int)GetPrivateProfileIntW(L"Settings", L"Opacity",   255,    g_iniPath), 38, 255);
    g_bgAlpha = ClampInt((int)GetPrivateProfileIntW(L"Settings", L"BgOpacity", BG_A,   g_iniPath), 0, 255);
    g_fontPx  = ClampInt((int)GetPrivateProfileIntW(L"Settings", L"FontSize",  FONT_PX, g_iniPath), 10, 32);
    wchar_t hex[16];
    if (GetPrivateProfileStringW(L"Settings", L"LabelColor", L"", hex, 16, g_iniPath) > 0)
        g_colLabel = ParseHexColor(hex, COL_LABEL);
    if (GetPrivateProfileStringW(L"Settings", L"ValueColor", L"", hex, 16, g_iniPath) > 0)
        g_colValue = ParseHexColor(hex, COL_VALUE);
}

static void SaveConfig(void)
{
    if (g_testMode || !g_iniPath[0]) return;
    wchar_t buf[16];
    swprintf(buf, 16, L"%d", g_pos);     WritePrivateProfileStringW(L"Settings", L"Position",   buf, g_iniPath);
    swprintf(buf, 16, L"%d", g_customX); WritePrivateProfileStringW(L"Settings", L"CustomX",    buf, g_iniPath);
    swprintf(buf, 16, L"%d", g_customY); WritePrivateProfileStringW(L"Settings", L"CustomY",    buf, g_iniPath);
    swprintf(buf, 16, L"%d", g_alpha);   WritePrivateProfileStringW(L"Settings", L"Opacity",    buf, g_iniPath);
    swprintf(buf, 16, L"%d", g_bgAlpha); WritePrivateProfileStringW(L"Settings", L"BgOpacity",  buf, g_iniPath);
    swprintf(buf, 16, L"%d", g_fontPx);  WritePrivateProfileStringW(L"Settings", L"FontSize",   buf, g_iniPath);
    FormatHexColor(g_colLabel, buf);     WritePrivateProfileStringW(L"Settings", L"LabelColor", buf, g_iniPath);
    FormatHexColor(g_colValue, buf);     WritePrivateProfileStringW(L"Settings", L"ValueColor", buf, g_iniPath);
}

static BOOL IsFgFullscreen(HWND fg, const RECT *monRect)
{
    if (!fg || fg == g_hwnd || fg == GetDesktopWindow() || fg == GetShellWindow()) return FALSE;
    wchar_t cls[32];
    if (GetClassNameW(fg, cls, 32) && (!wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Progman"))) return FALSE;
    RECT fr;
    if (!GetWindowRect(fg, &fr)) return FALSE;
    return fr.left <= monRect->left && fr.top <= monRect->top &&
           fr.right >= monRect->right && fr.bottom >= monRect->bottom;
}

static POINT ComputeDst(const RECT *area, const RECT *monRect, int W, int H)
{
    int m = S(MARGIN_PX);
    POINT pt;
    switch (g_pos) {
    case POS_TL: pt.x = area->left + m;                              pt.y = area->top + m; break;
    case POS_TC: pt.x = area->left + (area->right - area->left - W) / 2; pt.y = area->top + m; break;
    case POS_BR: pt.x = area->right - W - m;                         pt.y = area->bottom - H - m; break;
    case POS_BL: pt.x = area->left + m;                              pt.y = area->bottom - H - m; break;
    case POS_BC: pt.x = area->left + (area->right - area->left - W) / 2; pt.y = area->bottom - H - m; break;
    case POS_CUSTOM: {
        int maxX = (monRect->right - monRect->left) - W;
        int maxY = (monRect->bottom - monRect->top) - H;
        if (maxX < 0) maxX = 0;
        if (maxY < 0) maxY = 0;
        pt.x = monRect->left + MulDiv(maxX, g_customX, 10000);
        pt.y = monRect->top  + MulDiv(maxY, g_customY, 10000);
        break;
    }
    default: /* POS_TR */
        pt.x = area->right - W - m; pt.y = area->top + m; break;
    }
    return pt;
}

static void EnsureFont(UINT dpi)
{
    if (g_font && dpi == g_dpi && g_fontPx == g_fontBuiltPx) return;
    g_dpi = dpi;
    g_fontBuiltPx = g_fontPx;
    HFONT f = CreateFontW(-S(g_fontPx), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                          CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    if (g_oldFont) SelectObject(g_mem, g_oldFont);
    if (g_font) DeleteObject(g_font);
    g_font = f;
    g_oldFont = (HFONT)SelectObject(g_mem, g_font);
}

static BOOL EnsureDib(int w, int h)
{
    if (g_dib && w == g_dibW && h == g_dibH) return TRUE;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void *bits;
    HBITMAP b = CreateDIBSection(g_mem, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!b) return FALSE;
    if (g_dib) { SelectObject(g_mem, g_oldBmp); DeleteObject(g_dib); }
    g_oldBmp = (HBITMAP)SelectObject(g_mem, b);
    g_dib = b; g_bits = (BYTE *)bits; g_dibW = w; g_dibH = h;
    return TRUE;
}

static void Val(Seg *s, int v, const wchar_t *fmt)
{
    if (v < 0) wcscpy(s->txt, L"--");
    else swprintf(s->txt, 16, fmt, v);
}

static UINT MonitorDpi(HMONITOR mon)
{
    UINT dx = 0, dy = 0;
    if (pGetDpiForMonitor && SUCCEEDED(pGetDpiForMonitor(mon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx)
        return dx;
    UINT d = GetDpiForWindow(g_hwnd);
    return d ? d : 96;
}

static void Render(int fps, int low1, int gpuU, int gpuT, int cpuU, int cpuT, BOOL isDwm, HMONITOR mon, HWND fg)
{
    if (!g_visible) return;
    if (g_unlocked) mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(mon, &mi);
    UINT dpi = MonitorDpi(mon);
    BOOL fgFull = IsFgFullscreen(fg, &mi.rcMonitor);
    RECT area = fgFull ? mi.rcMonitor : mi.rcWork;

    /* skip UpdateLayeredWindow when nothing changed (avoids waking DWM at 1 Hz while idle) */
    BOOL same = !g_forceRedraw && !g_dragging && mon == g_lastMon && dpi == g_lastDpi &&
                isDwm == g_lastDwm && !memcmp(&area, &g_lastArea, sizeof area) &&
                fps == g_last[0] && low1 == g_last[1] && gpuU == g_last[2] &&
                gpuT == g_last[3] && cpuU == g_last[4] && cpuT == g_last[5];
    if (same) {
        if (g_tick % 2 == 0)
            SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        return;
    }

    EnsureFont(dpi);

    const int gIn = FS(5), gGrp = FS(14);
    const COLORREF cLab = g_colLabel, cVal = g_colValue, cDim = DimColor(g_colValue);
    Seg seg[12];
    int n = 0;
#define ADD(T, C, TM, G, R) do { wcscpy(seg[n].txt, T); seg[n].col = C; seg[n].tmpl = TM; seg[n].gap = G; seg[n].right = R; n++; } while (0)
    ADD(isDwm ? L"DWM" : L"FPS", cLab, L"DWM", 0, FALSE);
    Val(&seg[n], fps, L"%d");            seg[n].col = cVal; seg[n].tmpl = L"000";      seg[n].gap = gIn;  seg[n].right = TRUE; n++;
    ADD(L"1% LOW", cDim, NULL, FS(9), FALSE);
    Val(&seg[n], low1, L"%d");           seg[n].col = cVal; seg[n].tmpl = L"000";      seg[n].gap = gIn;  seg[n].right = TRUE; n++;
    ADD(L"GPU", cLab, NULL, gGrp, FALSE);
    Val(&seg[n], gpuU, L"%d%%");         seg[n].col = cVal; seg[n].tmpl = L"100%";     seg[n].gap = gIn;  seg[n].right = TRUE; n++;
    Val(&seg[n], gpuT, L"%d\u00B0C");    seg[n].col = cVal; seg[n].tmpl = L"00\u00B0C"; seg[n].gap = gIn; seg[n].right = TRUE; n++;
    ADD(L"CPU", cLab, NULL, gGrp, FALSE);
    Val(&seg[n], cpuU, L"%d%%");         seg[n].col = cVal; seg[n].tmpl = L"100%";     seg[n].gap = gIn;  seg[n].right = TRUE; n++;
    Val(&seg[n], cpuT, L"%d\u00B0C");    seg[n].col = cVal; seg[n].tmpl = L"00\u00B0C"; seg[n].gap = gIn; seg[n].right = TRUE; n++;
#undef ADD

    TEXTMETRICW tm;
    GetTextMetricsW(g_mem, &tm);
    const int padX = FS(10), padY = FS(4);
    int x = padX, slotX[12], slotW[12], textW[12];
    for (int i = 0; i < n; i++) {
        SIZE sz;
        GetTextExtentPoint32W(g_mem, seg[i].txt, (int)wcslen(seg[i].txt), &sz);
        textW[i] = sz.cx;
        int w = sz.cx;
        if (seg[i].tmpl) {
            GetTextExtentPoint32W(g_mem, seg[i].tmpl, (int)wcslen(seg[i].tmpl), &sz);
            if (sz.cx > w) w = sz.cx;
        }
        x += seg[i].gap;
        slotX[i] = x; slotW[i] = w;
        x += w;
    }
    int W = x + padX, H = tm.tmHeight + 2 * padY;
    if (W > 4096) W = 4096;
    if (!EnsureDib(W, H)) return;

    /* pass 1: text coverage mask (white on black, grayscale AA) */
    memset(g_bits, 0, (size_t)W * H * 4);
    SetBkMode(g_mem, TRANSPARENT);
    SetTextColor(g_mem, RGB(255, 255, 255));
    for (int px = 0; px < W; px++) g_colOf[px] = cVal;
    for (int i = 0; i < n; i++) {
        int tx = seg[i].right ? slotX[i] + slotW[i] - textW[i] : slotX[i];   /* numbers right-aligned */
        TextOutW(g_mem, tx, padY, seg[i].txt, (int)wcslen(seg[i].txt));
        int a = slotX[i] - FS(2), b = slotX[i] + slotW[i] + FS(2);
        for (int px = a < 0 ? 0 : a; px < b && px < W; px++) g_colOf[px] = seg[i].col;
    }
    GdiFlush();

    /* pass 2: composite premultiplied BGRA: rounded translucent background + coloured text */
    const float r = (float)FS(5);
    /* keep a faint clickable hit surface when unlocked even if background is 0% (text-only) */
    unsigned effBgA = (unsigned)g_bgAlpha;
    if (g_unlocked && effBgA < 40) effBgA = 40;
    const unsigned bdrR = GetRValue(g_colLabel), bdrG = GetGValue(g_colLabel), bdrB = GetBValue(g_colLabel);
    for (int y = 0; y < H; y++) {
        BYTE *p = g_bits + (size_t)y * W * 4;
        float fy = y + 0.5f;
        float dy = fy < r ? r - fy : (fy > H - r ? fy - (H - r) : 0.0f);
        float ey = fy < H - fy ? fy : H - fy;
        for (int xx = 0; xx < W; xx++, p += 4) {
            unsigned c = p[1];
            float fx = xx + 0.5f;
            float dx = fx < r ? r - fx : (fx > W - r ? fx - (W - r) : 0.0f);
            float d;
            if (dx > 0.0f && dy > 0.0f) {
                d = r - sqrtf(dx * dx + dy * dy);
            } else {
                float ex = fx < W - fx ? fx : W - fx;
                d = ex < ey ? ex : ey;
            }
            float cov = d + 0.5f;
            if (cov <= 0.0f) { p[0] = p[1] = p[2] = p[3] = 0; continue; }
            if (cov > 1.0f) cov = 1.0f;

            COLORREF col = g_colOf[xx];
            unsigned ic = 255 - c;
            unsigned rP = (BG_R * effBgA / 255 * ic + GetRValue(col) * c) / 255;
            unsigned gP = (BG_G * effBgA / 255 * ic + GetGValue(col) * c) / 255;
            unsigned bP = (BG_B * effBgA / 255 * ic + GetBValue(col) * c) / 255;
            unsigned aP = effBgA + (255 - effBgA) * c / 255;

            /* 1.2 px NVIDIA-green outline while unlocked (composited inside shape before outer cov) */
            if (g_unlocked && d < 1.5f) {
                float bc = d < 0.8f ? 1.0f : (1.5f - d) / 0.7f;
                if (bc > 0.0f) {
                    unsigned ba2 = (unsigned)(220.0f * bc + 0.5f);
                    unsigned ib = 255 - ba2;
                    rP = (bdrR * ba2 + rP * ib) / 255;
                    gP = (bdrG * ba2 + gP * ib) / 255;
                    bP = (bdrB * ba2 + bP * ib) / 255;
                    aP = ba2 + (aP * ib) / 255;
                }
            }
            /* apply outer rounded-corner anti-alias coverage once */
            if (cov < 1.0f) {
                rP = (unsigned)(rP * cov + 0.5f);
                gP = (unsigned)(gP * cov + 0.5f);
                bP = (unsigned)(bP * cov + 0.5f);
                aP = (unsigned)(aP * cov + 0.5f);
            }
            p[0] = (BYTE)(bP > 255 ? 255 : bP);
            p[1] = (BYTE)(gP > 255 ? 255 : gP);
            p[2] = (BYTE)(rP > 255 ? 255 : rP);
            p[3] = (BYTE)(aP > 255 ? 255 : aP);
        }
    }

    POINT dst = ComputeDst(&area, &mi.rcMonitor, W, H);
    static BOOL dumpedBmp;
    if (g_dump && !dumpedBmp && g_tick >= 2) {      /* --dump: save the rendered bar for inspection */
        dumpedBmp = TRUE;
        BITMAPFILEHEADER fh;
        BITMAPINFOHEADER ih;
        memset(&fh, 0, sizeof fh);
        memset(&ih, 0, sizeof ih);
        ih.biSize = sizeof ih; ih.biWidth = W; ih.biHeight = -H; ih.biPlanes = 1; ih.biBitCount = 32;
        fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + W * H * 4;
        FILE *bf = _wfopen(L"overlay_dump.bmp", L"wb");
        if (bf) { fwrite(&fh, sizeof fh, 1, bf); fwrite(&ih, sizeof ih, 1, bf); fwrite(g_bits, 4, (size_t)W * H, bf); fclose(bf); }
    }
    POINT src = {0, 0};
    SIZE size = {W, H};
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, (BYTE)g_alpha, AC_SRC_ALPHA};
    if (UpdateLayeredWindow(g_hwnd, NULL, g_dragging ? NULL : &dst, &size, g_mem, &src, 0, &bf, ULW_ALPHA)) {
        g_last[0] = fps; g_last[1] = low1; g_last[2] = gpuU; g_last[3] = gpuT; g_last[4] = cpuU; g_last[5] = cpuT;
        g_lastDwm = isDwm; g_lastMon = mon; g_lastDpi = dpi; g_lastArea = area; g_forceRedraw = FALSE;
    }
    SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

static BOOL DesktopSurface(HWND window)
{
    if (!window) return FALSE;
    HWND shell = GetShellWindow();
    if (window == GetDesktopWindow() || window == shell) return TRUE;
    DWORD pid = 0, shellPid = 0;
    GetWindowThreadProcessId(window, &pid);
    GetWindowThreadProcessId(shell, &shellPid);
    wchar_t cls[32];
    if (!shellPid || pid != shellPid || !GetClassNameW(window, cls, 32)) return FALSE;
    return !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Progman") ||
           !wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Shell_SecondaryTrayWnd");
}

static HWND VisibleRoot(HWND window)
{
    HWND root = window ? GetAncestor(window, GA_ROOT) : NULL;
    if (!root || root == g_hwnd || !IsWindowVisible(root) || IsIconic(root)) return NULL;
    DWORD cloaked = 0;
    if (pWindowAttribute && SUCCEEDED(pWindowAttribute(root, 14 /* DWMWA_CLOAKED */, &cloaked, sizeof cloaked)) && cloaked)
        return NULL;
    return root;
}

static HWND PresentationWindow(HWND fg)
{
    if (!fg) return NULL;
    if (fg == g_hwnd) return VisibleRoot(g_targetWindow);
    HWND window = VisibleRoot(fg);
    if (window) return window;

    /* A hidden launcher/dialog can retain foreground ownership. Prefer windows
       tied to that input queue or owner before considering the visible monitor. */
    GUITHREADINFO gui = {0};
    gui.cbSize = sizeof gui;
    DWORD thread = GetWindowThreadProcessId(fg, NULL);
    if (thread && GetGUIThreadInfo(thread, &gui)) {
        window = VisibleRoot(gui.hwndFocus);
        if (!window) window = VisibleRoot(gui.hwndActive);
        if (window) return window;
    }
    window = VisibleRoot(GetAncestor(fg, GA_ROOTOWNER));
    if (window) return window;
    HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = {0};
    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(mon, &mi)) return NULL;
    POINT center = { (mi.rcMonitor.left + mi.rcMonitor.right) / 2,
                     (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2 };
    window = VisibleRoot(WindowFromPoint(center));
    if (!window || DesktopSurface(window) ||
        (GetWindowLongPtrW(window, GWL_EXSTYLE) & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE))) return NULL;
    if (IsFgFullscreen(window, &mi.rcMonitor)) return window;
    DWORD fgPid = 0, pid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    GetWindowThreadProcessId(window, &pid);
    HWND owner = GetAncestor(fg, GA_ROOTOWNER);
    return (pid && pid == fgPid) || (owner && owner == GetAncestor(window, GA_ROOTOWNER)) ? window : NULL;
}

/* full same-exe process tree of the foreground window (handles Chrome/Edge/Electron/Firefox
   regardless of whether a root or child owns the window, or how deep the GPU child is) */
static void UpdateTargets(DWORD pid, BOOL changed)
{
    typedef struct { DWORD pid, ppid; } ProcPair;
    static ProcPair same[1024];
    DWORD list[MAX_PIDS];
    unsigned n = 0;
    LARGE_INTEGER since = {0};
    if (changed) QueryPerformanceCounter(&since);
    if (pid) list[n++] = pid;

    HANDLE snap = pid ? CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0) : INVALID_HANDLE_VALUE;
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe;
        wchar_t name[MAX_PATH];
        name[0] = 0;
        pe.dwSize = sizeof pe;
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
            if (pe.th32ProcessID == pid) { wcscpy(name, pe.szExeFile); break; }
        if (name[0]) {
            unsigned ns = 0;
            pe.dwSize = sizeof pe;
            for (BOOL ok = Process32FirstW(snap, &pe); ok && ns < 1024; ok = Process32NextW(snap, &pe))
                if (!_wcsicmp(pe.szExeFile, name)) {
                    same[ns].pid  = pe.th32ProcessID;
                    same[ns].ppid = pe.th32ParentProcessID;
                    ns++;
                }
            /* climb to the highest ancestor sharing this exe name (cycle-safe) */
            DWORD root = pid, seen[64];
            unsigned nseen = 0;
            while (nseen < 64) {
                seen[nseen++] = root;
                DWORD up = 0;
                for (unsigned i = 0; i < ns; i++)
                    if (same[i].pid == root) { up = same[i].ppid; break; }
                if (!up) break;
                BOOL cyc = FALSE;
                for (unsigned i = 0; i < nseen; i++) if (seen[i] == up) { cyc = TRUE; break; }
                if (cyc) break;
                BOOL parentSame = FALSE;
                for (unsigned i = 0; i < ns; i++)
                    if (same[i].pid == up) { parentSame = TRUE; break; }
                if (!parentSame) break;
                root = up;
            }
            /* BFS from root to collect all same-name descendants, always keeping foreground pid */
            n = 0;
            list[n++] = root;
            for (unsigned head = 0; head < n && n < MAX_PIDS; head++) {
                DWORD cur = list[head];
                for (unsigned i = 0; i < ns && n < MAX_PIDS; i++) {
                    if (same[i].ppid != cur || same[i].pid == cur) continue;
                    BOOL dup = FALSE;
                    for (unsigned k = 0; k < n; k++) if (list[k] == same[i].pid) { dup = TRUE; break; }
                    if (!dup) list[n++] = same[i].pid;
                }
            }
            BOOL hasFg = FALSE;
            for (unsigned k = 0; k < n; k++) if (list[k] == pid) { hasFg = TRUE; break; }
            if (!hasFg) list[n < MAX_PIDS ? n++ : MAX_PIDS - 1] = pid;
        }
        CloseHandle(snap);
    }
    AcquireSRWLockExclusive(&g_fpsLock);
    memcpy(g_pids, list, n * sizeof(DWORD));
    g_nPids = n;
    g_fgPid = pid;
    if (changed) {
        g_targetSince = since.QuadPart;
        g_ringCount = 0;
    }
    ReleaseSRWLockExclusive(&g_fpsLock);
}

static void SelectFrameTarget(HWND window, BOOL refresh)
{
    BOOL desktop = DesktopSurface(window);
    DWORD pid = 0;
    if (window && !desktop) GetWindowThreadProcessId(window, &pid);
    BOOL changed = window != g_targetWindow || pid != g_fgPid || desktop != g_desktopTarget;
    if (changed || (refresh && pid)) UpdateTargets(pid, changed);
    if (desktop && !g_desktopTarget) {
        g_dwmLastId = 0;
        DwmResetHistory();
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        g_dwmIncompleteUntil = now.QuadPart + g_qpf.QuadPart;
    }
    g_targetWindow = window;
    g_desktopTarget = desktop;
}

static void CALLBACK FgHookProc(HWINEVENTHOOK h, DWORD ev, HWND hwnd, LONG obj, LONG child, DWORD tid, DWORD ms)
{
    (void)h; (void)ev; (void)obj; (void)child; (void)tid; (void)ms;
    if (!hwnd || hwnd != GetForegroundWindow()) return; /* queued notification for a previous foreground */
    hwnd = PresentationWindow(hwnd);
    SelectFrameTarget(hwnd, FALSE);
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    DwmUpdateMonitor(mon);
}

static void Tick(void)
{
    g_tick++;
    HWND rawFg = GetForegroundWindow();
    HWND fg = PresentationWindow(rawFg);
    SelectFrameTarget(fg, g_tick % 5 == 0);
    DWORD pid = g_fgPid;

    HMONITOR mon = MonitorFromWindow(fg ? fg : g_hwnd, MONITOR_DEFAULTTOPRIMARY);
    DwmUpdateMonitor(mon);

    int fps = -1, low1 = -1;
    BOOL isDwm = g_desktopTarget && g_dwmOk;
    if (isDwm) ComputeDwmFps(&fps, &low1);
    else if (pid && InterlockedCompareExchange(&g_etwOk, 0, 0)) ComputeAppFps(&fps, &low1);

    int cpuU = CpuUsage();
    if (g_pdh) PdhCollectQueryData(g_pdh);
    int cpuT = CpuTemp();
    GpuSample(g_tick, pid);
    int gpuU = -1, gpuT = -1;
    if (g_selGpu >= 0) {
        Gpu *g = &g_gpu[g_selGpu];
        gpuU = g->usage;
        /* never poke a sleeping hybrid dGPU (would keep it awake and drain the battery) */
        if (!g->hybridDiscrete || g_tick - g->lastBusyTick <= 3) gpuT = GpuTemp(g);
    }
    Render(fps, low1, gpuU, gpuT, cpuU, cpuT, isDwm, mon, fg);

    if (g_dump) {                                   /* --dump: diagnostics to MiniOverlay.log */
        DWORD rawPid = 0;
        if (rawFg) GetWindowThreadProcessId(rawFg, &rawPid);
        fprintf(g_dump, "t=%d fg=%lu pid=%lu(+%u tree) etw=%ld src=%s fps=%d low1=%d gpu[%d]=%d%% %dC cpu=%d%% %dC\n",
                g_tick, (unsigned long)rawPid, (unsigned long)pid, g_nPids ? g_nPids - 1 : 0, (long)g_etwOk,
                isDwm ? "DWM" : fps >= 0 ? "APP" : "WAIT", fps, low1, g_selGpu, gpuU, gpuT, cpuU, cpuT);
        fflush(g_dump);
    }

    if (g_tick == 3 || g_tick % 600 == 0)          /* drop start-up pages from the working set */
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

static void TrayAdd(void)
{
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

static HICON MakeIcon(void)
{
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = 16;
    bi.bmiHeader.biHeight = -16;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void *bits;
    HDC dc = GetDC(NULL);
    HBITMAP color = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, dc);
    if (!color) return LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    DWORD *px = (DWORD *)bits;
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) {
            BOOL bar = (x >= 2 && x <= 4 && y >= 9) || (x >= 6 && x <= 8 && y >= 5) || (x >= 10 && x <= 12 && y >= 2);
            px[y * 16 + x] = bar ? 0xFF76B900 : 0xC0101010;
        }
    HBITMAP mask = CreateBitmap(16, 16, 1, 1, NULL);
    ICONINFO ii = {TRUE, 0, 0, mask, color};
    HICON ic = CreateIconIndirect(&ii);
    DeleteObject(mask);
    DeleteObject(color);
    return ic;
}

static void RedrawNow(void)
{
    HWND fg = PresentationWindow(GetForegroundWindow());
    HMONITOR mon = g_unlocked ? MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST)
                              : MonitorFromWindow(fg ? fg : g_hwnd, MONITOR_DEFAULTTOPRIMARY);
    if (!g_unlocked) DwmUpdateMonitor(mon);         /* keep DWM sampling on foreground monitor during drag */
    g_forceRedraw = TRUE;
    Render(g_last[0], g_last[1], g_last[2], g_last[3], g_last[4], g_last[5], g_lastDwm, mon, fg);
}

static void FinishDrag(HWND h, BOOL releaseCap)
{
    if (!g_dragging) return;
    g_dragging = FALSE;
    BOOL moved = g_dragMoved;
    g_dragMoved = FALSE;
    if (releaseCap) ReleaseCapture();
    if (!moved) return;                             /* click/double-click without moving keeps current preset */
    RECT wr;
    GetWindowRect(h, &wr);
    HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoW(mon, &mi)) {
        int maxX = (mi.rcMonitor.right - mi.rcMonitor.left) - (wr.right - wr.left);
        int maxY = (mi.rcMonitor.bottom - mi.rcMonitor.top) - (wr.bottom - wr.top);
        g_customX = maxX > 0 ? ClampInt(MulDiv(wr.left - mi.rcMonitor.left, 10000, maxX), 0, 10000) : 0;
        g_customY = maxY > 0 ? ClampInt(MulDiv(wr.top  - mi.rcMonitor.top,  10000, maxY), 0, 10000) : 0;
        g_pos = POS_CUSTOM;
        SaveConfig();
        if (mon != g_lastMon) RedrawNow();
    }
}

static void SetUnlocked(BOOL unlock)
{
    if (g_unlocked == unlock) return;
    if (!unlock) FinishDrag(g_hwnd, TRUE);          /* commit any in-flight drag before locking */
    g_unlocked = unlock;
    g_wheelAlpha = g_wheelBg = g_wheelSize = 0;
    LONG_PTR ex = GetWindowLongPtrW(g_hwnd, GWL_EXSTYLE);
    /* clear WS_EX_NOACTIVATE while unlocked so SetCapture & WM_MOUSEWHEEL always work reliably */
    if (unlock) ex &= ~(LONG_PTR)(WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
    else        ex |=  (LONG_PTR)(WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
    SetWindowLongPtrW(g_hwnd, GWL_EXSTYLE, ex);
    SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    if (g_visible) RedrawNow();
}

/* on-demand Win32 color picker: loads comdlg32.dll only while picking, then unloads & trims */
static void PickCustomColor(COLORREF *target)
{
    if (g_pickingColor) return;
    g_pickingColor = TRUE;
    HMODULE dlg = LoadLibraryW(L"comdlg32.dll");
    if (dlg) {
        typedef BOOL (WINAPI *PFN_ChooseColorW)(LPCHOOSECOLORW);
        PFN_ChooseColorW pChoose = (PFN_ChooseColorW)(void *)GetProcAddress(dlg, "ChooseColorW");
        if (pChoose) {
            CHOOSECOLORW cc;
            memset(&cc, 0, sizeof cc);
            cc.lStructSize  = sizeof cc;
            cc.hwndOwner    = NULL;
            cc.rgbResult    = *target;
            cc.lpCustColors = g_custColors;
            cc.Flags        = CC_FULLOPEN | CC_RGBINIT;
            if (pChoose(&cc)) {
                *target = cc.rgbResult;
                SaveConfig();
                RedrawNow();
            }
        }
        FreeLibrary(dlg);
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    }
    g_pickingColor = FALSE;
}

static void ShowContextMenu(HWND h)
{
    static const wchar_t *kPosNames[6] = {
        L"右上角 (默认)", L"左上角", L"顶部居中", L"右下角", L"左下角", L"底部居中"
    };
    static const wchar_t *kAlphaNames[6] = {
        L"100% (不透明)", L"85%", L"70%", L"55%", L"40%", L"25%"
    };
    static const wchar_t *kBgNames[6] = {
        L"100% (纯黑底)", L"85%", L"65% (默认)", L"45%", L"25%", L"0% (纯文字)"
    };
    static const wchar_t *kSizeNames[7] = {
        L"12 (极小)", L"13 (小)", L"15 (默认)", L"18 (中)", L"21 (大)", L"24 (超大)", L"28 (特大)"
    };

    HMENU mn = CreatePopupMenu();
    HMENU mPos = CreatePopupMenu();
    HMENU mAlpha = CreatePopupMenu();
    HMENU mBg = CreatePopupMenu();
    HMENU mCol = CreatePopupMenu();
    HMENU mSize = CreatePopupMenu();

    for (int i = 0; i < 6; i++)
        AppendMenuW(mPos, MF_STRING | (g_pos == i ? MF_CHECKED : 0), ID_POS_BASE + i, kPosNames[i]);
    AppendMenuW(mPos, MF_SEPARATOR, 0, NULL);
    AppendMenuW(mPos, MF_STRING | (g_pos == POS_CUSTOM ? MF_CHECKED : 0), ID_UNLOCK,
                g_unlocked ? L"锁定当前位置\tAlt+Shift+M" : L"自由拖动位置...\tAlt+Shift+M");

    wchar_t curBuf[64];
    BOOL exactA = FALSE;
    for (int i = 0; i < 6; i++) {
        BOOL chk = abs(g_alpha - kAlphaVals[i]) <= 4;
        if (chk) exactA = TRUE;
        AppendMenuW(mAlpha, MF_STRING | (chk ? MF_CHECKED : 0), ID_ALPHA_BASE + i, kAlphaNames[i]);
    }
    if (!exactA) {
        swprintf(curBuf, 64, L"当前: %d%% (滚轮微调)", (g_alpha * 100 + 127) / 255);
        AppendMenuW(mAlpha, MF_SEPARATOR, 0, NULL);
        AppendMenuW(mAlpha, MF_STRING | MF_CHECKED | MF_GRAYED, 0, curBuf);
    }

    BOOL exactB = FALSE;
    for (int i = 0; i < 6; i++) {
        BOOL chk = abs(g_bgAlpha - kBgVals[i]) <= 4;
        if (chk) exactB = TRUE;
        AppendMenuW(mBg, MF_STRING | (chk ? MF_CHECKED : 0), ID_BG_BASE + i, kBgNames[i]);
    }
    if (!exactB) {
        swprintf(curBuf, 64, L"当前: %d%% (Ctrl+滚轮)", (g_bgAlpha * 100 + 127) / 255);
        AppendMenuW(mBg, MF_SEPARATOR, 0, NULL);
        AppendMenuW(mBg, MF_STRING | MF_CHECKED | MF_GRAYED, 0, curBuf);
    }

    BOOL exactC = FALSE;
    for (int i = 0; i < 8; i++) {
        BOOL chk = (g_colLabel == kColorPresets[i].label && g_colValue == kColorPresets[i].value);
        if (chk) exactC = TRUE;
        AppendMenuW(mCol, MF_STRING | (chk ? MF_CHECKED : 0), ID_COL_BASE + i, kColorPresets[i].name);
    }
    AppendMenuW(mCol, MF_SEPARATOR, 0, NULL);
    if (!exactC) {
        wchar_t hl[16], hv[16];
        FormatHexColor(g_colLabel, hl);
        FormatHexColor(g_colValue, hv);
        swprintf(curBuf, 64, L"当前自定义 (#%ls / #%ls)", hl, hv);
        AppendMenuW(mCol, MF_STRING | MF_CHECKED | MF_GRAYED, 0, curBuf);
    }
    AppendMenuW(mCol, MF_STRING, ID_COL_LABEL, L"自定义标签颜色 (FPS/GPU/CPU)...");
    AppendMenuW(mCol, MF_STRING, ID_COL_VALUE, L"自定义数值颜色...");

    BOOL exactS = FALSE;
    for (int i = 0; i < 7; i++) {
        BOOL chk = (g_fontPx == kSizeVals[i]);
        if (chk) exactS = TRUE;
        AppendMenuW(mSize, MF_STRING | (chk ? MF_CHECKED : 0), ID_SIZE_BASE + i, kSizeNames[i]);
    }
    if (!exactS) {
        swprintf(curBuf, 64, L"当前: %d px (Shift+滚轮)", g_fontPx);
        AppendMenuW(mSize, MF_SEPARATOR, 0, NULL);
        AppendMenuW(mSize, MF_STRING | MF_CHECKED | MF_GRAYED, 0, curBuf);
    }

    BOOL etw = InterlockedCompareExchange(&g_etwOk, 0, 0) != 0;
    AppendMenuW(mn, MF_STRING, ID_TOGGLE, g_visible ? L"隐藏叠加层\tAlt+Shift+F" : L"显示叠加层\tAlt+Shift+F");
    AppendMenuW(mn, MF_STRING | (g_unlocked ? MF_CHECKED : 0), ID_UNLOCK,
                g_unlocked ? L"锁定位置 (恢复鼠标穿透)\tAlt+Shift+M" : L"解锁拖动 / 滚轮调节\tAlt+Shift+M");
    AppendMenuW(mn, MF_SEPARATOR, 0, NULL);
    AppendMenuW(mn, MF_POPUP, (UINT_PTR)mPos, L"显示位置");
    AppendMenuW(mn, MF_POPUP, (UINT_PTR)mAlpha, L"整体透明度");
    AppendMenuW(mn, MF_POPUP, (UINT_PTR)mBg, L"背景透明度");
    AppendMenuW(mn, MF_POPUP, (UINT_PTR)mCol, L"字体颜色");
    AppendMenuW(mn, MF_POPUP, (UINT_PTR)mSize, L"字体大小");
    AppendMenuW(mn, MF_SEPARATOR, 0, NULL);
    AppendMenuW(mn, MF_STRING | MF_GRAYED, 0,
                etw ? (g_dwmOk ? L"帧率源: 应用 (ETW) + DWM" : L"帧率源: 应用 (ETW)")
                    : (g_dwmOk ? L"帧率源: 仅 DWM (游戏需管理员)" : L"帧率源: 需要管理员权限"));
    AppendMenuW(mn, MF_SEPARATOR, 0, NULL);
    AppendMenuW(mn, MF_STRING, ID_EXIT, L"退出\tAlt+Shift+Q");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(h);
    TrackPopupMenu(mn, TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, NULL);
    PostMessageW(h, WM_NULL, 0, 0);
    DestroyMenu(mn);
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_TIMER:
        if (w == TIMER_FRAMES) {
            static ULONGLONG lastFlush;
            if (!g_visible) return 0;
            if (g_desktopTarget) DwmPoll();
            else if (g_fgPid && g_session && InterlockedCompareExchange(&g_etwOk, 0, 0)) {
                /* Deliver partially filled ETW buffers between the one-second UI samples. */
                ULONGLONG now = GetTickCount64();
                if (now - lastFlush >= 500) {
                    lastFlush = now;
                    ControlTraceW(g_session, NULL, EtwProps(), EVENT_TRACE_CONTROL_FLUSH);
                }
            }
            return 0;
        }
        Tick();
        return 0;
    case WM_HOTKEY:
        if (w == HK_QUIT) { DestroyWindow(h); return 0; }
        if (w == HK_MOVE) goto toggle_unlock;
        /* fall through to toggle */
    toggle:
        if (g_visible && g_unlocked) SetUnlocked(FALSE);
        g_visible = !g_visible;
        ShowWindow(h, g_visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        if (g_visible) {
            g_forceRedraw = TRUE;
            g_dwmLastId = 0;
            DwmResetHistory();
            if (g_dwmOk || g_session) SetTimer(h, TIMER_FRAMES, FRAME_POLL_MS, NULL);
            Tick();
        } else {
            KillTimer(h, TIMER_FRAMES);
        }
        return 0;
    toggle_unlock:
        if (!g_visible) {
            g_visible = TRUE;
            ShowWindow(h, SW_SHOWNOACTIVATE);
            g_dwmLastId = 0;
            DwmResetHistory();
            if (g_dwmOk || g_session) SetTimer(h, TIMER_FRAMES, FRAME_POLL_MS, NULL);
            Tick();
        }
        SetUnlocked(!g_unlocked);
        return 0;
    case WM_COMMAND: {
        UINT id = LOWORD(w);
        if (id == ID_EXIT)   { DestroyWindow(h); return 0; }
        if (id == ID_TOGGLE) goto toggle;
        if (id == ID_UNLOCK) goto toggle_unlock;
        if (id >= ID_POS_BASE && id < ID_POS_BASE + 6) {
            g_pos = (int)(id - ID_POS_BASE);
            SaveConfig();
            if (g_unlocked) SetUnlocked(FALSE);
            else RedrawNow();
            return 0;
        }
        if (id >= ID_ALPHA_BASE && id < ID_ALPHA_BASE + 6) {
            g_alpha = kAlphaVals[id - ID_ALPHA_BASE];
            SaveConfig();
            RedrawNow();
            return 0;
        }
        if (id >= ID_BG_BASE && id < ID_BG_BASE + 6) {
            g_bgAlpha = kBgVals[id - ID_BG_BASE];
            SaveConfig();
            RedrawNow();
            return 0;
        }
        if (id >= ID_COL_BASE && id < ID_COL_BASE + 8) {
            g_colLabel = kColorPresets[id - ID_COL_BASE].label;
            g_colValue = kColorPresets[id - ID_COL_BASE].value;
            SaveConfig();
            RedrawNow();
            return 0;
        }
        if (id == ID_COL_LABEL) { PickCustomColor(&g_colLabel); return 0; }
        if (id == ID_COL_VALUE) { PickCustomColor(&g_colValue); return 0; }
        if (id >= ID_SIZE_BASE && id < ID_SIZE_BASE + 7) {
            g_fontPx = kSizeVals[id - ID_SIZE_BASE];
            SaveConfig();
            RedrawNow();
            return 0;
        }
        break;
    }
    case WM_SETCURSOR:
        if (g_unlocked) { SetCursor(LoadCursorW(NULL, IDC_SIZEALL)); return TRUE; }
        break;
    case WM_LBUTTONDOWN:
        if (g_unlocked) {
            RECT wr;
            POINT pt;
            GetWindowRect(h, &wr);
            GetCursorPos(&pt);
            g_dragOffX = pt.x - wr.left;
            g_dragOffY = pt.y - wr.top;
            g_dragMoved = FALSE;
            g_dragging = TRUE;
            SetForegroundWindow(h);
            SetCapture(h);
            return 0;
        }
        break;
    case WM_MOUSEMOVE:
        if (g_dragging) {
            if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) { FinishDrag(h, TRUE); return 0; }
            POINT pt;
            RECT wr;
            GetCursorPos(&pt);
            GetWindowRect(h, &wr);
            int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
            int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
            int nx = ClampInt(pt.x - g_dragOffX, vx, vx + vw - g_dibW);
            int ny = ClampInt(pt.y - g_dragOffY, vy, vy + vh - g_dibH);
            if (nx != wr.left || ny != wr.top) {
                g_dragMoved = TRUE;
                SetWindowPos(h, HWND_TOPMOST, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
            }
            return 0;
        }
        break;
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
        if (g_dragging) { FinishDrag(h, m == WM_LBUTTONUP); return 0; }
        break;
    case WM_LBUTTONDBLCLK:
        if (g_unlocked) { SetUnlocked(FALSE); return 0; }
        break;
    case WM_RBUTTONUP:
        if (g_unlocked) { ShowContextMenu(h); return 0; }
        break;
    case WM_MOUSEWHEEL:
        if (g_unlocked) {
            int delta = (short)HIWORD(w);
            if (LOWORD(w) & MK_SHIFT) {
                g_wheelSize += delta;
                int steps = g_wheelSize / WHEEL_DELTA;
                if (steps) {
                    g_wheelSize -= steps * WHEEL_DELTA;
                    g_fontPx = ClampInt(g_fontPx + steps, 10, 32);
                    SaveConfig();
                    RedrawNow();
                }
            } else if (LOWORD(w) & MK_CONTROL) {
                g_wheelBg += delta;
                int steps = g_wheelBg / WHEEL_DELTA;
                if (steps) {
                    g_wheelBg -= steps * WHEEL_DELTA;
                    g_bgAlpha = ClampInt(g_bgAlpha + steps * 25, 0, 255);
                    SaveConfig();
                    RedrawNow();
                }
            } else {
                g_wheelAlpha += delta;
                int steps = g_wheelAlpha / WHEEL_DELTA;
                if (steps) {
                    g_wheelAlpha -= steps * WHEEL_DELTA;
                    g_alpha = ClampInt(g_alpha + steps * 13, 38, 255);
                    SaveConfig();
                    RedrawNow();
                }
            }
            return 0;
        }
        break;
    case WM_TRAY:
        if (LOWORD(l) == WM_RBUTTONUP || LOWORD(l) == WM_CONTEXTMENU) ShowContextMenu(h);
        else if (LOWORD(l) == WM_LBUTTONDBLCLK) goto toggle;
        return 0;
    case WM_DPICHANGED: {
        UINT oldDpi = g_dpi ? g_dpi : 96;
        UINT newDpi = HIWORD(w) ? HIWORD(w) : oldDpi;
        if (g_dragging && newDpi != oldDpi) {
            g_dragOffX = MulDiv(g_dragOffX, (int)newDpi, (int)oldDpi);
            g_dragOffY = MulDiv(g_dragOffY, (int)newDpi, (int)oldDpi);
            RedrawNow();
            POINT pt;
            GetCursorPos(&pt);
            SetWindowPos(h, HWND_TOPMOST, pt.x - g_dragOffX, pt.y - g_dragOffY, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        } else {
            RedrawNow();
        }
        return 0;
    }
    case WM_DISPLAYCHANGE:
        g_monDirty = TRUE;
        RedrawNow();
        return 0;
    case WM_ENDSESSION:
        if (w) EtwStop();
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    default:
        if (m == g_msgTaskbarCreated && m) { TrayAdd(); return 0; }
    }
    return DefWindowProcW(h, m, w, l);
}

static BOOL IsElevated(void)
{
    HANDLE t;
    TOKEN_ELEVATION e;
    DWORD r;
    BOOL ok = FALSE;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) {
        if (GetTokenInformation(t, TokenElevation, &e, sizeof e, &r)) ok = e.TokenIsElevated != 0;
        CloseHandle(t);
    }
    return ok;
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd; (void)show;
    const wchar_t *args = GetCommandLineW();

    /* FPS capture through ETW needs admin: relaunch elevated once (user may decline) */
    if (!IsElevated() && !wcsstr(args, L"--elevated") && !wcsstr(args, L"--no-elevate")) {
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(NULL, path, MAX_PATH);
        SHELLEXECUTEINFOW sei;
        memset(&sei, 0, sizeof sei);
        sei.cbSize = sizeof sei;
        sei.lpVerb = L"runas";
        sei.lpFile = path;
        wchar_t params[64] = L"--elevated";
        if (wcsstr(args, L"--dump")) wcscat(params, L" --dump");
        if (wcsstr(args, L"--test")) wcscat(params, L" --test");
        sei.lpParameters = params;
        sei.nShow = SW_SHOWNORMAL;
        if (ShellExecuteExW(&sei)) return 0;
    }

    g_testMode = wcsstr(args, L"--test") != NULL;
    HANDLE mtx = NULL;
    if (!g_testMode) {
        mtx = CreateMutexW(NULL, TRUE, L"Local\\MiniOverlay_Singleton");
        if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    }

    InitIniPath();
    LoadConfig();

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    QueryPerformanceFrequency(&g_qpf);

    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = APP_NAME;
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                             APP_NAME, APP_NAME, WS_POPUP, 0, 0, 1, 1, NULL, NULL, inst, NULL);
    if (!g_hwnd) return 1;
    HDC sdc = GetDC(NULL);
    g_mem = CreateCompatibleDC(sdc);
    ReleaseDC(NULL, sdc);

    if (wcsstr(args, L"--dump")) {
        wchar_t lp[MAX_PATH + 32];
        DWORD len = GetModuleFileNameW(NULL, lp, MAX_PATH);
        if (len >= MAX_PATH) len = 0;                 /* truncated path: fall back to cwd */
        while (len && lp[len - 1] != L'\\') len--;
        lp[len] = 0;
        wcscat(lp, L"MiniOverlay.log");
        g_dump = _wfopen(lp, L"w");
    }

    g_shcoreDll = LoadLibraryW(L"shcore.dll");
    if (g_shcoreDll) pGetDpiForMonitor = (PFN_GetDpiForMonitor)(void *)GetProcAddress(g_shcoreDll, "GetDpiForMonitor");

    EtwStart(g_testMode);
    DwmInit();
    GpuInit();
    if (g_dump) {
        fprintf(g_dump, "etw=%ld dwm=%d\n", (long)g_etwOk, g_dwmOk);
        for (int i = 0; i < g_nGpu; i++)
            fprintf(g_dump, "gpu%d vendor=%04X luid=%08lX:%08lX hybridDiscrete=%d\n", i, g_gpu[i].vendor,
                    (unsigned long)g_gpu[i].luid.HighPart, (unsigned long)g_gpu[i].luid.LowPart, g_gpu[i].hybridDiscrete);
    }
    PdhInit();
    CpuUsage();

    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    memset(&g_nid, 0, sizeof g_nid);
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = MakeIcon();
    wcscpy(g_nid.szTip, g_etwOk ? L"MiniOverlay" : (g_dwmOk ? L"MiniOverlay (DWM FPS)" : L"MiniOverlay (FPS needs admin)"));
    TrayAdd();

    RegisterHotKey(g_hwnd, HK_TOGGLE, MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, 'F');
    RegisterHotKey(g_hwnd, HK_MOVE,   MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, 'M');
    RegisterHotKey(g_hwnd, HK_QUIT,   MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, 'Q');
    g_fgHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL,
                               FgHookProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    Tick();
    ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
    SetTimer(g_hwnd, TIMER_TICK, TICK_MS, NULL);
    if (g_dwmOk || g_session) SetTimer(g_hwnd, TIMER_FRAMES, FRAME_POLL_MS, NULL);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_fgHook) UnhookWinEvent(g_fgHook);
    EtwStop();
    GpuClose();
    if (g_pdh) PdhCloseQuery(g_pdh);
    if (g_dcompDll) FreeLibrary(g_dcompDll);
    if (g_dwmApiDll) FreeLibrary(g_dwmApiDll);
    if (g_shcoreDll) FreeLibrary(g_shcoreDll);
    if (mtx) { ReleaseMutex(mtx); CloseHandle(mtx); }
    return 0;
}
