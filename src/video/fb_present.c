/**
 * Show the guest framebuffer in a window.
 *
 * The title renders into its own framebuffer in guest RAM and tells the kernel
 * where it is through AvSetDisplayMode; on hardware the CRTC scans that memory
 * out. Nothing here scans anything out, so however much of the GPU is
 * implemented, none of it is observable. This is the other half: a window that
 * reads that memory and puts it on screen.
 *
 * Deliberately plain GDI rather than the D3D8 layer. The point is to display
 * whatever the guest actually wrote, so the fewer stages between guest memory
 * and the screen the better -- and it must keep working while the D3D8 layer
 * is busy with something else, such as the FMV player's own window.
 * RECOMP_D3D_PRESENT=1 shows the same frames through a D3D11 swap chain of
 * the window's own instead (gpu_present.c): scaled on the GPU, vsync-paced.
 *
 * The window opens at RECOMP_DISPLAY_RESOLUTION, or RECOMP_WINDOW_SCALE
 * times the frame (default 2), made smaller until it fits the desktop, and
 * can be resized; the frame is letterboxed to its shape.
 * RECOMP_DISPLAY_MODE picks windowed, borderless or exclusive fullscreen
 * (see "Display mode" below); F11 or Alt+Enter toggles. Closing the window
 * ends the process, as the SDL window does.
 *
 * Off unless RECOMP_FB_WINDOW is set.
 */
#include <stdint.h>

#if defined(_WIN32)
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Which keys are down, for the pad stand-in in src/input: this window
 * records them in the shared key table (src/input/keyboard.c).
 *
 * GetAsyncKeyState looked like the cheaper way to ask and does not work
 * here: it reads a state Wine keeps for the X server, and a guest process
 * drawing through GDI never sees it change. The window that has the focus
 * is the thing that receives the keys, so that is what has to remember
 * them. */
#include "keyboard.h"   /* src/input */
#include "gpu_present.h"
#include "recomp_exit_hook.h"   /* src/platform */
#include <stdbool.h>
#include "pvideo_scanout.h"
#include "../nv2a/nv2a_mmio_hook.h"

extern ptrdiff_t xbox_GetMemoryOffset(void);

static volatile LONG s_fb_running;
/* A GPU render back end (nv2a_d3d11.c) presents into this window itself:
 * the window then only pumps messages (keys, F11) and keeps its title. */
static volatile LONG s_fb_external;
static HWND volatile s_fb_hwnd;
static uint32_t      s_fb_va, s_fb_pitch, s_fb_width = 640, s_fb_height = 480;
static uint32_t     *s_rgb;           /* converted 32-bit copy for GDI */

/* A finished frame, taken at the flip and shown until the next one.
 *
 * The window used to convert straight out of guest memory every 16 ms. Even
 * pointed at the buffer the title had just finished, that races the executor
 * drawing the next frame into the other one and, whenever the two swap, puts
 * a half-drawn image on the screen -- which is the flicker. Copying the
 * finished frame once per flip means the window never reads memory the
 * rasteriser is writing, so what it shows cannot be half of anything.
 *
 * The lock also protects the window's copy: two flips can otherwise reuse
 * the buffer the window is still reading. */
static uint32_t     *s_present[2];
static LONG          s_present_idx = -1;   /* -1 until the first flip */
static SRWLOCK       s_present_lock = SRWLOCK_INIT;

/* The last PVIDEO frame shown. A frame stays on screen until the next one or
 * STOP, but once its bank is consumed the title may reuse the memory, so the
 * pixels are kept here rather than read again. */
static uint8_t      *s_pvideo_source;
static size_t        s_pvideo_bytes;
static unsigned      s_pvideo_bank;
static uint32_t      s_pvideo_regs[0x1000 / 4];

/* Draw the video overlay over s_rgb: a newly submitted bank if there is one
 * (copied, drawn, then handed back to the title), else the last frame. */
static void fb_overlay(void)
{
    uint32_t regs[0x1000 / 4];
    unsigned bank;
    bool presented = false;

    if (!s_rgb || !nv2a_hook_pvideo_snapshot(regs)) return;
    if ((regs[NV_PVIDEO_STOP / 4] & 1u) ||
        (s_pvideo_source &&
         regs[(NV_PVIDEO_SIZE_IN + s_pvideo_bank * 4) / 4] == UINT32_MAX)) {
        free(s_pvideo_source);
        s_pvideo_source = NULL;
        if (regs[NV_PVIDEO_STOP / 4] & 1u) return;
    }
    for (bank = 0; bank < 2; ++bank) {
        uint64_t physical = (uint64_t)regs[(NV_PVIDEO_BASE + bank * 4) / 4] +
                            regs[(NV_PVIDEO_OFFSET + bank * 4) / 4];
        unsigned pitch = regs[(NV_PVIDEO_FORMAT + bank * 4) / 4] & NV_PVIDEO_FORMAT_PITCH;
        unsigned height = (regs[(NV_PVIDEO_SIZE_IN + bank * 4) / 4] >> 16) & 0x7ff;
        uint64_t bytes = (uint64_t)pitch * height;
        uintptr_t va;
        MEMORY_BASIC_INFORMATION mapping;
        uint8_t *snapshot;

        if (!(regs[NV_PVIDEO_BUFFER / 4] & (1u << (bank * 4u)))) continue;
        if (!bytes || physical + bytes > 0x04000000u) continue;
        va = (uintptr_t)(0x80000000u + (uint32_t)physical) +
             (uintptr_t)xbox_GetMemoryOffset();
        if (!VirtualQuery((const void *)va, &mapping, sizeof(mapping)) ||
            mapping.State != MEM_COMMIT ||
            (mapping.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
            bytes > mapping.RegionSize - (size_t)(va - (uintptr_t)mapping.BaseAddress))
            continue;
        snapshot = (uint8_t *)malloc((size_t)bytes);
        if (!snapshot) continue;
        memcpy(snapshot, (const void *)va, (size_t)bytes);
        if (!pvideo_scanout(regs, snapshot, (size_t)bytes, s_rgb,
                            s_fb_width, s_fb_height, bank)) {
            free(snapshot);
            continue;
        }
        free(s_pvideo_source);
        s_pvideo_source = snapshot;
        s_pvideo_bytes = (size_t)bytes;
        s_pvideo_bank = bank;
        memcpy(s_pvideo_regs, regs, sizeof(s_pvideo_regs));
        presented = true;
        nv2a_hook_pvideo_consume(bank);
    }
    if (!presented && s_pvideo_source)
        pvideo_scanout(s_pvideo_regs, s_pvideo_source, s_pvideo_bytes, s_rgb,
                       s_fb_width, s_fb_height, s_pvideo_bank);
}

void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch)
{
    /* RECOMP_FB_VA pins the window to one guest address instead of following
     * whichever surface is being drawn into. A black window cannot distinguish
     * "the read path is broken" from "the title rendered black", and pointing
     * it at memory known to have content settles that. */
    const char *pin = getenv("RECOMP_FB_VA");

    s_fb_va = pin ? (uint32_t)strtoul(pin, NULL, 0) : fb_va;
    if (pitch)
        s_fb_pitch = pitch;
}

/* Vertical anti-aliasing factor of the surface being shown: 2 for 2x2, where
 * the surface has twice the rows as well as twice the columns, and 1 for
 * everything else (2x1 included). Only the pushbuffer executor knows it. */
static uint32_t s_fb_aa_sy = 1;

void xbox_FramebufferWindowSetAA(uint32_t sy)
{
    s_fb_aa_sy = sy ? sy : 1;
}

/* For a back end that presents into the window itself. Call before the
 * window opens (it then skips its own D3D11 presenter, RECOMP_D3D_PRESENT). */
void xbox_FramebufferWindowSetExternalPresent(int on)
{
    InterlockedExchange(&s_fb_external, on ? 1 : 0);
}

/* The window, once its thread has created it; NULL before then and when
 * RECOMP_FB_WINDOW is off. */
void *xbox_FramebufferWindowHandle(void)
{
    return s_fb_running ? (void *)s_fb_hwnd : NULL;
}

/* Called by the pushbuffer executor when the title flips. */
void xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch)
{
    const uint8_t *src;
    LONG next;
    uint32_t bpp, x, y;

    if (!s_fb_running || !fb_va || !pitch || s_fb_external)
        return;
    if (getenv("RECOMP_FB_VA"))
        return;                       /* pinned: leave the old path alone */
    AcquireSRWLockExclusive(&s_present_lock);
    next = (s_present_idx == 0) ? 1 : 0;
    if (!s_present[next]) {
        s_present[next] = (uint32_t *)calloc((size_t)s_fb_width * s_fb_height,
                                             4);
        if (!s_present[next]) {
            ReleaseSRWLockExclusive(&s_present_lock);
            fprintf(stderr, "  [FBWIN] cannot allocate a presentation frame\n");
            return;
        }
    }
    bpp = pitch / s_fb_width;
    src = (const uint8_t *)((uintptr_t)fb_va + xbox_GetMemoryOffset());
    for (y = 0; y < s_fb_height; y++) {
        const uint8_t *row = src + (size_t)y * pitch * (bpp == 8 ? s_fb_aa_sy : 1);
        uint32_t *dst = s_present[next] + (size_t)y * s_fb_width;

        if (bpp == 4) {
            memcpy(dst, row, (size_t)s_fb_width * 4);
        } else if (bpp == 8) {
            /* 2x-wide anti-aliased 32-bit surface: every other pixel, as in
             * fb_convert. */
            const uint32_t *p = (const uint32_t *)row;
            for (x = 0; x < s_fb_width; x++)
                dst[x] = p[x * 2];
        } else if (bpp == 2) {
            const uint16_t *p = (const uint16_t *)row;
            for (x = 0; x < s_fb_width; x++) {
                uint16_t v = p[x];
                uint32_t r = (uint32_t)((v >> 11) & 0x1F) * 255u / 31u;
                uint32_t g = (uint32_t)((v >>  5) & 0x3F) * 255u / 63u;
                uint32_t b = (uint32_t)( v        & 0x1F) * 255u / 31u;
                dst[x] = (r << 16) | (g << 8) | b;
            }
        } else {
            memset(dst, 0, (size_t)s_fb_width * 4);
        }
    }
    s_present_idx = next;
    ReleaseSRWLockExclusive(&s_present_lock);
}

static int fb_copy_presented_frame(uint32_t *dst)
{
    int copied = 0;

    AcquireSRWLockShared(&s_present_lock);
    if (s_present_idx >= 0) {
        memcpy(dst, s_present[s_present_idx],
               (size_t)s_fb_width * s_fb_height * 4);
        copied = 1;
    }
    ReleaseSRWLockShared(&s_present_lock);
    return copied;
}

/* Title bar, the way ps3recomp's window shows it. Written by the flip,
 * read once a second by the window thread; a torn read shows one stale
 * number for a second, which nobody can tell apart from a real one. */
static wchar_t       s_title[48] = L"Xbox Recomp";
static volatile LONG s_flips;
static volatile LONG s_frame_draws;

void xbox_FramebufferWindowSetTitle(const uint16_t *name, int max_chars)
{
    int i;
    for (i = 0; i < max_chars && i < 47 && name[i]; i++)
        s_title[i] = (wchar_t)name[i];
    if (i)
        s_title[i] = 0;
}

void xbox_FramebufferWindowFrameStats(uint32_t draws)
{
    InterlockedIncrement(&s_flips);
    InterlockedExchange(&s_frame_draws, (LONG)draws);
}

/* ── Display mode ──────────────────────────────────────────────────────────
 *
 * RECOMP_DISPLAY_MODE (jsrf.ini [display] mode):
 *   windowed    a window, sized by RECOMP_DISPLAY_RESOLUTION (its client
 *               area, WxH) or else RECOMP_WINDOW_SCALE times the frame;
 *   borderless  a borderless window covering the monitor, at the desktop's
 *               resolution (RECOMP_FULLSCREEN=1 means this too);
 *   exclusive   fullscreen at its own display mode: the monitor switches to
 *               RECOMP_DISPLAY_RESOLUTION (default: the desktop's) at
 *               RECOMP_DISPLAY_REFRESH Hz (default: the desktop's) while the
 *               window is in front, and back when it is not.
 *
 * Exclusive is a mode change (ChangeDisplaySettingsEx, CDS_FULLSCREEN: not
 * saved, undone when the process ends) under a borderless window, not DXGI's
 * SetFullscreenState. A flip-model swap chain covering the screen is given
 * the display directly (independent flip), which is what exclusive mode
 * was for; and DXGI's own switch, tried first, landed on the wrong mode
 * (1680x1050 for any non-native mode asked for, on an RTX 2070 Max-Q laptop
 * where ChangeDisplaySettingsEx sets the same modes correctly). This way it
 * also works with every presenter and keeps the swap chain's tearing flag.
 * RECOMP_DISPLAY_MONITOR=N opens on the N-th display Windows lists (1 = the
 * first); 0 or unset is the primary. F11 or Alt+Enter switches between the
 * mode's fullscreen and a window (windowed: between a window and
 * borderless). Every presenter letterboxes the frame to whatever size the
 * window is. */
enum { FB_MODE_WINDOWED, FB_MODE_BORDERLESS, FB_MODE_EXCLUSIVE };

static int fb_mode_setting(void)
{
    const char *m = getenv("RECOMP_DISPLAY_MODE"), *fs;
    if (m && *m) {
        if (!_stricmp(m, "exclusive"))
            return FB_MODE_EXCLUSIVE;
        if (!_stricmp(m, "borderless") || !_stricmp(m, "fullscreen"))
            return FB_MODE_BORDERLESS;
        return FB_MODE_WINDOWED;
    }
    fs = getenv("RECOMP_FULLSCREEN");
    return fs && *fs && *fs != '0' ? FB_MODE_BORDERLESS : FB_MODE_WINDOWED;
}

/* "1920x1080" (also 'X' or '*'); 0 for anything else, "desktop" included. */
static int fb_parse_size(const char *s, LONG *w, LONG *h)
{
    char *end;
    long a, b;
    if (!s || !*s)
        return 0;
    a = strtol(s, &end, 10);
    if (end == s || (*end != 'x' && *end != 'X' && *end != '*'))
        return 0;
    b = strtol(end + 1, &end, 10);
    if (*end || a < 320 || b < 240 || a > 16384 || b > 16384)
        return 0;
    *w = a;
    *h = b;
    return 1;
}

struct fb_mon_find { const char *name; HMONITOR found; };

static BOOL CALLBACK fb_mon_enum(HMONITOR m, HDC dc, LPRECT r, LPARAM p)
{
    struct fb_mon_find *f = (struct fb_mon_find *)p;
    MONITORINFOEXA mi;
    (void)dc; (void)r;
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoA(m, (MONITORINFO *)&mi) && !_stricmp(mi.szDevice, f->name)) {
        f->found = m;
        return FALSE;
    }
    return TRUE;
}

/* The monitor RECOMP_DISPLAY_MONITOR names: the N-th display attached to
 * the desktop, in the order Windows enumerates them; else the primary. */
static HMONITOR fb_monitor(void)
{
    const POINT origin = {0, 0};
    const char *e = getenv("RECOMP_DISPLAY_MONITOR");
    int want = e ? atoi(e) : 0, n = 0;
    DWORD i;
    DISPLAY_DEVICEA dd;

    for (i = 0; want > 0; i++) {
        dd.cb = sizeof dd;
        if (!EnumDisplayDevicesA(NULL, i, &dd, 0))
            break;
        if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) || ++n != want)
            continue;
        {
            struct fb_mon_find f;
            f.name = dd.DeviceName;
            f.found = NULL;
            EnumDisplayMonitors(NULL, NULL, fb_mon_enum, (LPARAM)&f);
            if (f.found)
                return f.found;
        }
        break;
    }
    if (want > 0)
        fprintf(stderr, "  [FBWIN] no display %d; using the primary\n", want);
    return MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
}

/* The windowed client area: RECOMP_DISPLAY_RESOLUTION, else the frame times
 * RECOMP_WINDOW_SCALE (16:9 wide when anamorphic), made smaller until the
 * window fits the work area. *outer gets the window rectangle, centred. */
static void fb_window_rect(HMONITOR mon, LONG *cw, LONG *ch, RECT *outer)
{
    const char *e = getenv("RECOMP_WINDOW_SCALE");
    const char *ws = getenv("RECOMP_VIDEO_WIDESCREEN");
    int scale = e ? atoi(e) : 2, wide = ws && strcmp(ws, "1") == 0;
    LONG w, h, rw, rh;
    MONITORINFO mi;
    RECT work, r;

    mi.cbSize = sizeof mi;
    if (GetMonitorInfoA(mon, &mi)) {
        work = mi.rcWork;
    } else {
        work.left = work.top = 0; work.right = 1920; work.bottom = 1080;
    }
    if (!fb_parse_size(getenv("RECOMP_DISPLAY_RESOLUTION"), &rw, &rh)) {
        if (scale < 1 || scale > 8)
            scale = 2;
        rh = (LONG)s_fb_height * scale;
        rw = wide ? (LONG)((s_fb_height * scale * 16 + 8) / 9) : (LONG)s_fb_width * scale;
    }
    /* Shrink, keeping the shape, until the framed window fits. */
    for (w = rw, h = rh;; ) {
        r.left = 0; r.top = 0; r.right = w; r.bottom = h;
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        if ((r.right - r.left <= work.right - work.left
             && r.bottom - r.top <= work.bottom - work.top) || h <= 240)
            break;
        h -= h / 16 > 1 ? h / 16 : 1;
        w = (LONG)((long long)rw * h / rh);
    }
    if (w != rw)
        fprintf(stderr, "  [FBWIN] a %ldx%ld window does not fit the desktop: %ldx%ld\n",
                (long)rw, (long)rh, (long)w, (long)h);
    *cw = w;
    *ch = h;
    outer->left = work.left + ((work.right - work.left) - (r.right - r.left)) / 2;
    outer->top = work.top + ((work.bottom - work.top) - (r.bottom - r.top)) / 2;
    outer->right = outer->left + (r.right - r.left);
    outer->bottom = outer->top + (r.bottom - r.top);
}

/* The size the picture will be shown at, before any window exists: for
 * RECOMP_GPU_SCALE=auto, which renders at least this many lines. */
void xbox_DisplayOutputSize(uint32_t *w, uint32_t *h)
{
    HMONITOR mon = fb_monitor();
    MONITORINFO mi;
    LONG cw, ch;
    RECT outer;
    int mode = fb_mode_setting();

    mi.cbSize = sizeof mi;
    if (mode == FB_MODE_EXCLUSIVE
        && fb_parse_size(getenv("RECOMP_DISPLAY_RESOLUTION"), &cw, &ch)) {
        /* the mode it will switch to */
    } else if (mode != FB_MODE_WINDOWED && GetMonitorInfoA(mon, &mi)) {
        cw = mi.rcMonitor.right - mi.rcMonitor.left;
        ch = mi.rcMonitor.bottom - mi.rcMonitor.top;
    } else {
        fb_window_rect(mon, &cw, &ch, &outer);
    }
    *w = (uint32_t)cw;
    *h = (uint32_t)ch;
}

static int  s_full;                     /* borderless now */
static int  s_exclusive;                /* fullscreen in exclusive mode */
static int  s_mode_set;                 /* the display mode is changed */
static char s_mode_dev[32];             /* on this monitor */

/* Switches the window's monitor to RECOMP_DISPLAY_RESOLUTION at
 * RECOMP_DISPLAY_REFRESH Hz; the desktop's size or rate for either that is
 * not given. CDS_FULLSCREEN: temporary, never written to the registry, and
 * undone by Windows if the process ends without fb_mode_restore. */
static int fb_mode_apply(HWND h)
{
    MONITORINFOEXA mi;
    DEVMODEA desk, cur, dm;
    const char *e = getenv("RECOMP_DISPLAY_REFRESH");
    LONG w, hh, r;
    DWORD hz;

    mi.cbSize = sizeof mi;
    if (s_mode_set
        || !GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), (MONITORINFO *)&mi))
        return s_mode_set;
    memset(&desk, 0, sizeof desk);
    desk.dmSize = sizeof desk;
    memset(&cur, 0, sizeof cur);
    cur.dmSize = sizeof cur;
    if (!EnumDisplaySettingsA(mi.szDevice, ENUM_REGISTRY_SETTINGS, &desk)
        || !EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &cur))
        return 0;
    if (!fb_parse_size(getenv("RECOMP_DISPLAY_RESOLUTION"), &w, &hh)) {
        w = (LONG)desk.dmPelsWidth;
        hh = (LONG)desk.dmPelsHeight;
    }
    hz = e && atoi(e) > 0 ? (DWORD)atoi(e) : desk.dmDisplayFrequency;
    if (cur.dmPelsWidth == (DWORD)w && cur.dmPelsHeight == (DWORD)hh
        && (hz <= 1 || cur.dmDisplayFrequency == hz))
        return 1;                       /* already there: no flicker */
    memset(&dm, 0, sizeof dm);
    dm.dmSize = sizeof dm;
    dm.dmPelsWidth = (DWORD)w;
    dm.dmPelsHeight = (DWORD)hh;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    if (hz > 1) {
        dm.dmDisplayFrequency = hz;
        dm.dmFields |= DM_DISPLAYFREQUENCY;
    }
    r = ChangeDisplaySettingsExA(mi.szDevice, &dm, NULL, CDS_FULLSCREEN, NULL);
    if (r != DISP_CHANGE_SUCCESSFUL && (dm.dmFields & DM_DISPLAYFREQUENCY)) {
        /* That size exists, but not at that rate: the driver's choice. */
        fprintf(stderr, "  [FBWIN] %ldx%ld has no %lu Hz mode\n", (long)w, (long)hh,
                (unsigned long)hz);
        dm.dmFields &= ~(DWORD)DM_DISPLAYFREQUENCY;
        r = ChangeDisplaySettingsExA(mi.szDevice, &dm, NULL, CDS_FULLSCREEN, NULL);
    }
    if (r != DISP_CHANGE_SUCCESSFUL) {
        fprintf(stderr, "  [FBWIN] display mode %ldx%ld not available (%ld); staying at "
                "the desktop's\n", (long)w, (long)hh, (long)r);
        return 0;
    }
    snprintf(s_mode_dev, sizeof s_mode_dev, "%s", mi.szDevice);
    s_mode_set = 1;
    if (EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &cur))
        fprintf(stderr, "  [FBWIN] display mode %lux%lu @ %lu Hz on %s\n",
                (unsigned long)cur.dmPelsWidth, (unsigned long)cur.dmPelsHeight,
                (unsigned long)cur.dmDisplayFrequency, mi.szDevice);
    return 1;
}

/* Back to the desktop's own mode. */
static void fb_mode_restore(void)
{
    if (!s_mode_set)
        return;
    ChangeDisplaySettingsExA(s_mode_dev, NULL, NULL, 0, NULL);
    s_mode_set = 0;
    fprintf(stderr, "  [FBWIN] display mode restored on %s\n", s_mode_dev);
}

/* A borderless window over its monitor as it is now (after a mode change
 * the monitor's rectangle is the new mode's). */
static void fb_cover_monitor(HWND h)
{
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi))
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_SHOWWINDOW);
}

/* The window as a borderless popup covering its monitor (on), or framed
 * where it was before (off). */
static void fb_set_borderless(HWND h, int on)
{
    static RECT saved;
    static LONG_PTR saved_style;
    if (on == s_full)
        return;
    if (on) {
        MONITORINFO mi;
        mi.cbSize = sizeof mi;
        if (!GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi))
            return;
        GetWindowRect(h, &saved);
        saved_style = GetWindowLongPtrA(h, GWL_STYLE);
        SetWindowLongPtrA(h, GWL_STYLE, (saved_style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLongPtrA(h, GWL_STYLE, saved_style);
        SetWindowPos(h, NULL, saved.left, saved.top, saved.right - saved.left,
                     saved.bottom - saved.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_SHOWWINDOW);
    }
    s_full = on;
}

/* Alt+Enter / F11, and the start-up mode. (DXGI's own Alt+Enter is off --
 * nv2a_d3d11.c, gpu_present.c -- it would switch to the frame's 640x480.)
 * The window's rectangle is saved before the mode changes and put back
 * after the desktop's mode is, so both are in desktop coordinates. */
static void fb_set_fullscreen(HWND h, int on)
{
    if (on) {
        fb_set_borderless(h, 1);
        if (fb_mode_setting() == FB_MODE_EXCLUSIVE) {
            s_exclusive = 1;
            if (fb_mode_apply(h))
                fb_cover_monitor(h);
        }
    } else {
        s_exclusive = 0;
        fb_mode_restore();
        fb_set_borderless(h, 0);
    }
}

/* F9: asks the D3D11 back end to save its replay frames (RECOMP_GPU_REPLAY). */
static volatile LONG s_replay_request;

int xbox_FramebufferWindowTakeReplayRequest(void)
{
    return InterlockedExchange(&s_replay_request, 0) != 0;
}

/* F12: a mark in the log, and a screenshot with RECOMP_SCREENSHOT_DIR
 * (nv2a_d3d11.c gpu_shot) -- "something happened here" while playing. */
static volatile LONG s_mark_request;

int xbox_FramebufferWindowTakeMarkRequest(void)
{
    return InterlockedExchange(&s_mark_request, 0) != 0;
}

static void fb_toggle_fullscreen(HWND h)
{
    fb_set_fullscreen(h, !s_full);
}

extern void xbox_InputPromptBegin(void);
extern void xbox_InputPromptEnd(void);
extern int  xbox_InputPromptPoll(void);

static UINT_PTR s_quit_timer;

/* Answers the "Quit the game?" box from the pad: A presses Yes, B No. */
static VOID CALLBACK quit_pad_timer(HWND unused, UINT msg, UINT_PTR id, DWORD now)
{
    HWND box = FindWindowA("#32770", "Quit");
    int a = xbox_InputPromptPoll();
    (void)unused; (void)msg; (void)id; (void)now;
    if (box && a)
        PostMessageA(box, WM_COMMAND, a > 0 ? IDYES : IDNO, 0);
}

static LRESULT CALLBACK fb_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    /* First press only (bit 30: the key was already down), and with Alt held
     * (bit 29) for Enter; neither reaches the key table. */
    if ((m == WM_SYSKEYDOWN && w == VK_RETURN && (l & (1 << 29)) && !(l & (1 << 30)))
        || (m == WM_KEYDOWN && w == VK_F11 && !(l & (1 << 30)))) {
        fb_toggle_fullscreen(h);
        return 0;
    }
    if (m == WM_SYSKEYDOWN && w == VK_RETURN)
        return 0;                       /* auto-repeat of Alt+Enter */
    if (m == WM_KEYDOWN && w == VK_F9 && !(l & (1 << 30)))
        InterlockedExchange(&s_replay_request, 1);
    if (m == WM_KEYDOWN && w == VK_F12 && !(l & (1 << 30)))
        InterlockedExchange(&s_mark_request, 1);
    /* With the keyboard as a pad, Alt is a game key (a binding can name
     * it), and Windows' keyboard menu must not take it: a bare Alt (or F10)
     * puts the window in menu mode, where the keys that follow go to a menu
     * this window does not have, and Alt held with another key looks for a
     * mnemonic, beeping, or opens the system menu on Space. Alt+F4 is
     * SC_CLOSE, not this, and still closes. */
    if (m == WM_SYSCOMMAND && (w & 0xFFF0) == SC_KEYMENU) {
        const char *kb = getenv("RECOMP_KEYBOARD");
        if (kb && *kb && *kb != '0')
            return 0;
    }
    switch (m) {
    case WM_ACTIVATEAPP:
        /* Exclusive: the desktop gets its own mode back while another
         * program is in front (Alt+Tab), and this one gets its mode again
         * when it returns. */
        if (s_exclusive && s_full) {
            if (!w) {
                fb_mode_restore();
                ShowWindow(h, SW_MINIMIZE);
            } else if (!s_mode_set && fb_mode_apply(h)) {
                fb_cover_monitor(h);
            }
        }
        break;

    case WM_CLOSE:
        /* RECOMP_CLOSE_CONFIRM=1: ask first. The guest has no quit of its
         * own, so a slip of Alt+F4 or the close box would lose play since
         * the last save. Keyboard-answerable (Y/N, Enter/Esc), so it works
         * with the cursor captured. Exclusive mode hands the desktop its
         * mode back while the box is up. */
        if (getenv("RECOMP_CLOSE_CONFIRM") && *getenv("RECOMP_CLOSE_CONFIRM") != '0') {
            int ans;
            int was_set = s_exclusive && s_full && s_mode_set;
            if (was_set)
                fb_mode_restore();
            ClipCursor(NULL);
            while (ShowCursor(TRUE) < 0) {}
            /* The pad answers too: A yes, B no (the guest sees an idle pad
             * meanwhile). The timer runs inside the box's modal loop. */
            xbox_InputPromptBegin();
            s_quit_timer = SetTimer(NULL, 0, 30, quit_pad_timer);
            ans = MessageBoxA(h, "Quit the game?\n\nAnything since your last save will be lost.\n\n"
                              "Controller: A = quit, B = stay.",
                              "Quit", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_TOPMOST);
            if (s_quit_timer)
                KillTimer(NULL, s_quit_timer);
            s_quit_timer = 0;
            xbox_InputPromptEnd();
            if (ans != IDYES) {
                if (was_set && fb_mode_apply(h))
                    fb_cover_monitor(h);
                SetForegroundWindow(h);
                return 0;
            }
        }
        /* fall through */
    case WM_DESTROY:
        /* Closing the window ends the run. Only stopping this thread left
         * every other one running -- audio played on, and the process had
         * to be ended from Task Manager. The guest has no exit path of its
         * own to ask. TerminateProcess rather than ExitProcess: the guest
         * threads are still running, and ExitProcess's cleanup can wait on
         * a lock one of them held. The exit hook does the reporting that
         * would otherwise be skipped. RECOMP_CLOSE_KEEPS_RUNNING=1 only
         * closes the window, as before. */
        InterlockedExchange(&s_fb_running, 0);
        fb_mode_restore();
        if (!getenv("RECOMP_CLOSE_KEEPS_RUNNING")) {
            fprintf(stderr, "  [FBWIN] window closed: exiting\n");
            recomp_exit_hook_run("window");
            fflush(stdout);
            fflush(stderr);
            TerminateProcess(GetCurrentProcess(), 0);
        }
        return 0;

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        /* With RECOMP_CLOSE_CONFIRM, holding Esc for a second asks to
         * quit: a tap stays the game's key (JSRF: Start). Timed off the
         * first press; autorepeat keeps WM_KEYDOWN coming while held. */
        if (w == VK_ESCAPE && getenv("RECOMP_CLOSE_CONFIRM")
            && *getenv("RECOMP_CLOSE_CONFIRM") != '0') {
            static DWORD esc_t0;
            static int   esc_fired;
            if (!(l & (1 << 30))) {
                esc_t0 = GetTickCount();
                esc_fired = 0;
            } else if (!esc_fired && GetTickCount() - esc_t0 >= 1000) {
                esc_fired = 1;
                xbox_InputKeySet(VK_ESCAPE, 0);
                PostMessageA(h, WM_CLOSE, 0, 0);
                return 0;
            }
        }
        xbox_InputKeySet((int)w, 1);
        /* A Shift, Ctrl or Alt is also its side's key, for bindings to
         * "lshift" and the like; wParam stays the either-side one. */
        {
            int side = xbox_InputWin32SideVk((int)w, (uint32_t)l);
            if (side)
                xbox_InputKeySet(side, 1);
        }
        /* RECOMP_KEY_TRACE: each key as it arrives, edge-triggered.
         *
         * The obvious diagnostic -- sampling which keys are held, once a
         * second, from the input path -- cannot tell a key that was never
         * pressed from one that was tapped: a 100 ms press is caught about
         * one time in ten. That ambiguity is expensive when the only way
         * to test is to ask someone to press a key and describe what
         * happened. This answers "did it arrive" on its own. */
        if (getenv("RECOMP_KEY_TRACE")) {
            static unsigned n;
            if (n++ < 40) {
                fprintf(stderr, "  [KEY] down vk=0x%02X\n", (unsigned)w);
                fflush(stderr);
            }
        }
        /* System keys still go to Windows, or Alt+F4 stops closing us. */
        return m == WM_SYSKEYDOWN ? DefWindowProcA(h, m, w, l) : 0;

    case WM_KEYUP:
    case WM_SYSKEYUP:
        xbox_InputKeySet((int)w, 0);
        {
            int side = xbox_InputWin32SideVk((int)w, (uint32_t)l);
            if (side)
                xbox_InputKeySet(side, 0);
            /* With both Shifts down Windows sends one key-up, for the
             * last released, so the other side would stay held. Autorepeat
             * sets a Shift still down again. */
            if (w == VK_SHIFT) {
                xbox_InputKeySet(VK_LSHIFT, 0);
                xbox_InputKeySet(VK_RSHIFT, 0);
            }
        }
        return m == WM_SYSKEYUP ? DefWindowProcA(h, m, w, l) : 0;

    /* Mouse buttons go in the same table, for bindings that name them.
     * Capturing the mouse while one is down delivers its release even
     * outside the window. */
    case WM_LBUTTONDOWN: case WM_LBUTTONUP:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP:
        {
            int down = 0;
            int vk = xbox_InputWin32MouseVk(m, (uint32_t)w, &down);
            if (vk)
                xbox_InputKeySet(vk, down);
            if (down)
                SetCapture(h);
            else if (!(w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2)))
                ReleaseCapture();
        }
        return m == WM_XBUTTONDOWN || m == WM_XBUTTONUP ? TRUE : 0;

    /* Alt-tabbing away with a key held would leave it held for ever. */
    case WM_KILLFOCUS:
        xbox_InputKeysClear();
        return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

/* The display formats an Xbox front buffer is actually set to. The pitch says
 * how wide a row is in bytes, so pitch/width gives the pixel size; the exact
 * component layout only matters for 16-bit, where 5:6:5 and 1:5:5:5 differ. */
static void fb_convert(const uint8_t *src, uint32_t bpp)
{
    uint32_t x, y;

    for (y = 0; y < s_fb_height; y++) {
        const uint8_t *row = src + (size_t)y * s_fb_pitch
                           * (bpp == 8 ? s_fb_aa_sy : 1);
        uint32_t *dst = s_rgb + (size_t)y * s_fb_width;

        if (bpp == 4) {
            memcpy(dst, row, (size_t)s_fb_width * 4);
        } else if (bpp == 8) {
            /* A 2x-wide anti-aliased 32-bit surface (pitch = 2 * width * 4):
             * take every other pixel. X-Men Legends renders its 640-wide
             * frame into a 1280-wide surface, which read as "8 bytes per
             * pixel" and showed black. */
            const uint32_t *p = (const uint32_t *)row;
            for (x = 0; x < s_fb_width; x++)
                dst[x] = p[x * 2];
        } else if (bpp == 2) {
            const uint16_t *p = (const uint16_t *)row;
            for (x = 0; x < s_fb_width; x++) {
                uint16_t v = p[x];
                uint32_t r = (uint32_t)((v >> 11) & 0x1F) * 255u / 31u;
                uint32_t g = (uint32_t)((v >>  5) & 0x3F) * 255u / 63u;
                uint32_t b = (uint32_t)( v        & 0x1F) * 255u / 31u;
                dst[x] = (r << 16) | (g << 8) | b;
            }
        } else {
            memset(dst, 0, (size_t)s_fb_width * 4);
        }
    }
}

/* Write what the window is currently showing to a 24-bit BMP.
 *
 * A black window is ambiguous: it means either that the read path is wrong or
 * that the title really did render black. Dumping the same converted pixels
 * the window draws settles which, and does it without a screenshot. */
int xbox_FramebufferDumpBmp(const char *path)
{
    FILE *f;
    uint32_t row = ((s_fb_width * 3u) + 3u) & ~3u;
    uint32_t img = row * s_fb_height, total = 54u + img, y, x;
    uint8_t hdr[54], *line;

    if (!s_rgb || !s_fb_va)
        return -1;
    f = fopen(path, "wb");
    if (!f)
        return -1;
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &total, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &s_fb_width, 4);
    memcpy(hdr + 22, &s_fb_height, 4);
    hdr[26] = 1; hdr[28] = 24;
    memcpy(hdr + 34, &img, 4);
    fwrite(hdr, 1, sizeof(hdr), f);

    line = (uint8_t *)calloc(1, row);
    for (y = 0; y < s_fb_height; y++) {
        const uint32_t *src = s_rgb + (size_t)(s_fb_height - 1 - y) * s_fb_width;
        for (x = 0; x < s_fb_width; x++) {
            line[x * 3 + 0] = (uint8_t)(src[x] & 0xFF);
            line[x * 3 + 1] = (uint8_t)((src[x] >> 8) & 0xFF);
            line[x * 3 + 2] = (uint8_t)((src[x] >> 16) & 0xFF);
        }
        fwrite(line, 1, row, f);
    }
    free(line);
    fclose(f);
    fprintf(stderr, "  [FBWIN] wrote %s (%ux%u from 0x%08X)\n",
            path, s_fb_width, s_fb_height, s_fb_va);
    return 0;
}

/* GDI: the frame letterboxed into the client area, like the D3D11
 * presenter; the borders are cleared when the size changes. */
static void gdi_blit(HWND hwnd, HDC hdc, const BITMAPINFO *bi)
{
    static LONG lw, lh;
    RECT c;
    LONG cw, ch, w, h;
    GetClientRect(hwnd, &c);
    cw = c.right - c.left; ch = c.bottom - c.top;
    if (cw <= 0 || ch <= 0)
        return;
    if (cw != lw || ch != lh) {
        FillRect(hdc, &c, (HBRUSH)GetStockObject(BLACK_BRUSH));
        lw = cw; lh = ch;
    }
    if ((long long)cw * s_fb_height <= (long long)ch * s_fb_width) {
        w = cw; h = (LONG)((long long)cw * s_fb_height / s_fb_width);
    } else {
        h = ch; w = (LONG)((long long)ch * s_fb_width / s_fb_height);
    }
    SetStretchBltMode(hdc, HALFTONE);
    SetBrushOrgEx(hdc, 0, 0, NULL);     /* HALFTONE wants it after the mode */
    StretchDIBits(hdc, (cw - w) / 2, (ch - h) / 2, w, h,
                  0, 0, (int)s_fb_width, (int)s_fb_height,
                  s_rgb, bi, DIB_RGB_COLORS, SRCCOPY);
}

/* The converted frame in s_rgb, on screen: D3D11 when it is up (which waits
 * for vsync, so returns 1 when the loop is already paced), else GDI. */
static int fb_show(HWND hwnd, HDC hdc, const BITMAPINFO *bi)
{
    if (gpu_present_active())
        return gpu_present_frame(s_rgb);
    gdi_blit(hwnd, hdc, bi);
    return 0;
}

static DWORD WINAPI fb_thread(LPVOID unused)
{
    HWND hwnd;
    HDC hdc;
    BITMAPINFO bi;
    RECT r;
    int fb_pinned;

    (void)unused;

    {
        WNDCLASSA wc;
        memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc   = fb_wndproc;
        wc.hInstance     = GetModuleHandleA(NULL);
        wc.hCursor       = LoadCursorA(NULL, IDC_ARROW);
        wc.lpszClassName = "XboxRecompFramebuffer";
        RegisterClassA(&wc);
    }
    {
        /* The window's own size (windowed, or what F11 returns to), centred
         * on the work area of the monitor RECOMP_DISPLAY_MONITOR picks. */
        LONG cw, ch;
        fb_window_rect(fb_monitor(), &cw, &ch, &r);
        hwnd = CreateWindowExA(0, "XboxRecompFramebuffer", "Xbox Recomp - Framebuffer",
                               WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                               r.left, r.top, r.right - r.left, r.bottom - r.top,
                               NULL, NULL, GetModuleHandleA(NULL), NULL);
        if (hwnd)
            fprintf(stderr, "  [FBWIN] %s, window %ldx%ld\n",
                    fb_mode_setting() == FB_MODE_EXCLUSIVE ? "exclusive fullscreen"
                    : fb_mode_setting() == FB_MODE_BORDERLESS ? "borderless fullscreen"
                    : "windowed", (long)cw, (long)ch);
    }
    if (!hwnd) {
        InterlockedExchange(&s_fb_running, 0);
        return 0;
    }
    hdc = GetDC(hwnd);
    if (fb_mode_setting() != FB_MODE_WINDOWED)
        fb_set_fullscreen(hwnd, 1);

    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize        = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth       = (LONG)s_fb_width;
    bi.bmiHeader.biHeight      = -(LONG)s_fb_height;   /* top-down */
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    s_rgb = (uint32_t *)calloc((size_t)s_fb_width * s_fb_height, 4);
    /* A window pinned to one address shows that memory and nothing else. */
    fb_pinned = getenv("RECOMP_FB_VA") != NULL;

    fprintf(stderr, "  [FBWIN] framebuffer window open (%ux%u)\n",
            s_fb_width, s_fb_height);
    if (gpu_present_enabled() && !s_fb_external)
        gpu_present_init(hwnd, s_fb_width, s_fb_height);
    s_fb_hwnd = hwnd;

    while (InterlockedCompareExchange(&s_fb_running, 1, 1)) {
        MSG msg;
        int paced = 0;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (s_fb_external) {
            /* The back end draws this window; nothing to show here. */
        } else if (s_rgb && fb_copy_presented_frame(s_rgb)) {
            /* A finished frame, published by the flip. Copied into s_rgb so
             * the dump path and GDI see one consistent image even if the
             * next flip lands mid-blit. */
            if (!fb_pinned)
                fb_overlay();
            paced = fb_show(hwnd, hdc, &bi);
        } else if (s_fb_va && s_fb_pitch && s_rgb) {
            /* No flip yet, or pinned with RECOMP_FB_VA: read guest memory as
             * before, which is also what a title that never flips needs. */
            const uint8_t *src =
                (const uint8_t *)((uintptr_t)s_fb_va + xbox_GetMemoryOffset());
            fb_convert(src, s_fb_pitch / s_fb_width);
            if (!fb_pinned)
                fb_overlay();
            paced = fb_show(hwnd, hdc, &bi);
        }
        {
            /* One dump a few seconds in, so the title has had time to render
             * something rather than catching the first blank frame.
             *
             * RECOMP_FB_WINDOW_DUMP_EVERY=<frames> dumps repeatedly instead.
             * This window follows the address AvSetDisplayMode gave, which is
             * what the CRTC scans and therefore what a person sees; the
             * pushbuffer executor's own dump follows its draw surface. With
             * double buffering those are different buffers, and measuring
             * progress from the executor's dump reports a blank screen while
             * the window is showing the title's logo. Ask the window. */
            const char *dump = getenv("RECOMP_FB_DUMP");
            const char *every = getenv("RECOMP_FB_WINDOW_DUMP_EVERY");
            static int frames;
            int period = every ? atoi(every) : 0;
            frames++;
            if (dump && period > 0) {
                if (frames % period == 0)
                    xbox_FramebufferDumpBmp(dump);
            } else if (dump && frames == 600) {
                xbox_FramebufferDumpBmp(dump);
            }
        }
        {
            static DWORD t0;
            static LONG f0;
            DWORD now = GetTickCount();
            if (now - t0 >= 1000) {
                LONG f = s_flips;
                wchar_t tb[128];
                _snwprintf(tb, 127, L"%ls | FPS: %.1f | draws: %ld", s_title,
                           t0 ? (f - f0) * 1000.0 / (now - t0) : 0.0,
                           (long)s_frame_draws);
                tb[127] = 0;
                SetWindowTextW(hwnd, tb);
                t0 = now; f0 = f;
            }
        }
        if (!paced)
            Sleep(16);                  /* D3D11's Present waited for vsync */
    }

    gpu_present_shutdown();
    s_fb_hwnd = NULL;
    ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);
    free(s_rgb);
    s_rgb = NULL;
    free(s_pvideo_source);
    s_pvideo_source = NULL;
    return 0;
}

void xbox_FramebufferWindowStart(void)
{
    HANDLE th;

    if (!getenv("RECOMP_FB_WINDOW"))
        return;
    if (InterlockedCompareExchange(&s_fb_running, 1, 0) != 0)
        return;
    th = CreateThread(NULL, 0, fb_thread, NULL, 0, NULL);
    if (th)
        CloseHandle(th);
    else
        InterlockedExchange(&s_fb_running, 0);
}

#endif /* _WIN32: POSIX hosts get the SDL2 window in fb_present_sdl.c */
