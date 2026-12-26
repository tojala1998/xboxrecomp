/**
 * Sony controllers read straight from HID (Windows).
 *
 * XInput only sees Xbox-protocol pads, so a DualSense or DualShock 4 is
 * invisible to a game started outside Steam. This reads their HID reports
 * directly -- USB and Bluetooth, sticks, buttons, analog triggers -- and
 * drives their rumble motors, with nothing to install. xinput_device.c puts
 * them after the XInput pads.
 *
 * Report layouts (as in SDL's hidapi drivers and Linux hid-playstation):
 *
 *   DualShock 4  USB 0x01, BT 0x01 (basic) / 0x11 (full, data at +3)
 *     LX LY RX RY  hat|face  L1 R1 L2 R2 Share Options L3 R3  PS|pad  L2 R2
 *   DualSense    USB 0x01, BT 0x31 (full, data at +2)
 *     LX LY RX RY  L2 R2  counter  hat|face  buttons  PS|pad|mute
 *     Over Bluetooth it starts in the basic 0x01 report, laid out like the
 *     DualShock 4's.
 *
 * A Bluetooth pad switches to the full report when its calibration feature
 * report is read (0x05 DualSense, 0x02 DualShock 4); both kinds are handled.
 *
 * RECOMP_SONY_HID=0 turns this off (a remapper such as DS4Windows already
 * presents the pad as an Xbox one).
 *
 * Every button can be remapped in controller.ini beside the .exe (or
 * RECOMP_PAD_INI), the DualSense Edge's back and Fn buttons included. The
 * file is read again when it changes, so a layout can be tried while playing.
 * Without it the pad works as an Xbox one and the extra buttons do nothing.
 */
#ifdef _WIN32

#include "hid_sony.h"
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")

#define SONY_VID 0x054C

enum { KIND_DS4, KIND_DS };

typedef struct {
    volatile LONG  active;      /* reader thread running */
    int            kind, bt, edge;
    HANDLE         h;
    wchar_t        path[512];
    USHORT         in_len, out_len, feat_len;
    SRWLOCK        lock;
    XINPUT_GAMEPAD pad;
    DWORD          held;        /* the pad's own buttons, before the map */
    DWORD          packet;
    int            have;        /* a report has arrived */
    LONG           plain;       /* s_plain as the last report was read */
    DWORD          stale;       /* held since before it changed, and does something else now */
    volatile LONG  rumble;      /* strong << 8 | weak, wanted */
    LONG           rumble_sent;
    volatile LONG  light;       /* 0xRRGGBB wanted, or -1 to leave the light bar alone */
    LONG           light_sent;
    BYTE           seq;
} SonyPad;

static SonyPad s_pads[SONY_MAX_PADS];
static volatile LONG s_light = -1;      /* for pads yet to be connected, too */
static volatile LONG s_closing;
#define OWN_LIGHT 0x000040              /* the blue a pad has by itself */

/* The pad's own buttons. Those up to P_R3 are also what a button can be
 * mapped to, in the same order. */
enum {
    P_UP, P_RIGHT, P_DOWN, P_LEFT, P_SQUARE, P_CROSS, P_CIRCLE, P_TRIANGLE,
    P_L1, P_R1, P_L2, P_R2, P_CREATE, P_OPTIONS, P_L3, P_R3,
    P_TARGETS,
    P_TOUCHPAD = P_TARGETS, P_PS, P_MUTE, P_FN_LEFT, P_FN_RIGHT, P_BACK_LEFT, P_BACK_RIGHT,
    P_COUNT
};
#define BIT(n) (1u << (n))
#define TRIGGER_ON 64            /* how far L2/R2 travel to press a button */

static const char *const P_NAMES[P_COUNT] = {
    "Up", "Right", "Down", "Left", "Square", "Cross", "Circle", "Triangle",
    "L1", "R1", "L2", "R2", "Create", "Options", "L3", "R3",
    "Touchpad", "PS", "Mute", "FnLeft", "FnRight", "BackLeft", "BackRight"
};
static const WORD P_XINPUT[P_TARGETS] = {
    XINPUT_GAMEPAD_DPAD_UP, XINPUT_GAMEPAD_DPAD_RIGHT, XINPUT_GAMEPAD_DPAD_DOWN, XINPUT_GAMEPAD_DPAD_LEFT,
    XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_Y,
    XINPUT_GAMEPAD_LEFT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER, 0, 0,     /* L2, R2: triggers */
    XINPUT_GAMEPAD_BACK, XINPUT_GAMEPAD_START, XINPUT_GAMEPAD_LEFT_THUMB, XINPUT_GAMEPAD_RIGHT_THUMB
};

static SRWLOCK  s_map_lock = SRWLOCK_INIT;
static DWORD    s_map[P_COUNT];  /* targets each button presses */
static FILETIME s_map_time;
static int      s_map_file;      /* the map came from controller.ini */
static volatile LONG s_map_version;
static volatile LONG s_plain;    /* the pad's main buttons are themselves for now */

/* What a button presses, in play or in a menu. The ones an Xbox pad doesn't have
 * keep what the map gives them. */
static DWORD map_target(int button, LONG plain)
{
    return plain && button < P_TARGETS ? BIT(button) : s_map[button];
}

static void map_defaults(DWORD *map)
{
    int i;
    memset(map, 0, P_COUNT * sizeof *map);
    for (i = 0; i < P_TARGETS; i++)
        map[i] = BIT(i);
    map[P_TOUCHPAD] = BIT(P_CREATE);
}

static int button_id(const char *name, int count)
{
    int i;
    for (i = 0; i < count; i++)
        if (!_stricmp(name, P_NAMES[i]))
            return i;
    return -1;
}

/* One line, "Button = Target, Target". Nothing after the = turns it off. */
static void map_line(DWORD *map, char *line)
{
    char *eq, *key, *tok, *ctx = NULL;
    DWORD want = 0;
    int b;

    line[strcspn(line, ";\r\n")] = 0;
    eq = strchr(line, '=');
    if (!eq)
        return;                                     /* blank, comment, [section] */
    *eq = 0;
    key = strtok_s(line, " \t", &ctx);
    if (!key)
        return;
    b = button_id(key, P_COUNT);
    if (b < 0) {
        fprintf(stderr, "  [sony] controller.ini: unknown button \"%s\"\n", key);
        return;
    }
    ctx = NULL;
    for (tok = strtok_s(eq + 1, ", \t", &ctx); tok; tok = strtok_s(NULL, ", \t", &ctx)) {
        int t = button_id(tok, P_TARGETS);
        if (t >= 0)
            want |= BIT(t);
        else if (_stricmp(tok, "None"))
            fprintf(stderr, "  [sony] controller.ini: %s can't be mapped to \"%s\"\n", key, tok);
    }
    map[b] = want;
}

/* Reads controller.ini if it is new or has changed. */
static void map_load(void)
{
    static char path[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA info;
    DWORD map[P_COUNT];
    char line[512];
    FILE *f;

    if (!path[0]) {
        const char *e = getenv("RECOMP_PAD_INI");
        char *slash;
        if (e && *e)
            lstrcpynA(path, e, sizeof path);
        else {
            DWORD n = GetModuleFileNameA(NULL, path, sizeof path);
            slash = n && n < sizeof path ? strrchr(path, '\\') : NULL;
            if (!slash || (size_t)(slash + 1 - path) + sizeof "controller.ini" > sizeof path) {
                path[0] = 0;
                return;
            }
            strcpy(slash + 1, "controller.ini");
        }
    }
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &info)) {
        if (!s_map_file)
            return;
        map_defaults(map);                          /* deleted: back to normal */
        s_map_file = 0;
    } else {
        if (s_map_file && !CompareFileTime(&info.ftLastWriteTime, &s_map_time))
            return;
        f = fopen(path, "r");
        if (!f)
            return;                                 /* being saved: next time */
        map_defaults(map);
        while (fgets(line, sizeof line, f))
            map_line(map, line);
        fclose(f);
        s_map_time = info.ftLastWriteTime;
        s_map_file = 1;
    }
    AcquireSRWLockExclusive(&s_map_lock);
    memcpy(s_map, map, sizeof s_map);
    ReleaseSRWLockExclusive(&s_map_lock);
    InterlockedIncrement(&s_map_version);
    fprintf(stderr, "  [sony] controller layout loaded\n");
}

/* What the held buttons press. L2 and R2 stay analog on a trigger. A button that
 * does something else now that a menu has opened or closed has to be let go first:
 * the press that closed the menu is not one for the game. */
static void map_apply(SonyPad *s, XINPUT_GAMEPAD *g, DWORD held, BYTE l2, BYTE r2)
{
    const LONG plain = s_plain;
    int i, t;

    held |= (l2 >= TRIGGER_ON ? BIT(P_L2) : 0) | (r2 >= TRIGGER_ON ? BIT(P_R2) : 0);
    g->wButtons = 0;
    g->bLeftTrigger = g->bRightTrigger = 0;
    AcquireSRWLockShared(&s_map_lock);
    for (i = 0; plain != s->plain && i < P_COUNT; i++)
        if (map_target(i, 0) != map_target(i, 1))
            s->stale |= BIT(i);
    s->plain = plain;
    s->stale &= held;
    for (i = 0; i < P_COUNT; i++) {
        const DWORD to = map_target(i, plain);
        BYTE v = (s->stale & BIT(i)) ? 0 : i == P_L2 ? l2 : i == P_R2 ? r2 : (held & BIT(i)) ? 255 : 0;
        if (!v)
            continue;
        if ((to & BIT(P_L2)) && v > g->bLeftTrigger)
            g->bLeftTrigger = v;
        if ((to & BIT(P_R2)) && v > g->bRightTrigger)
            g->bRightTrigger = v;
        if (v < TRIGGER_ON)
            continue;
        for (t = 0; t < P_TARGETS; t++)
            if (to & BIT(t))
                g->wButtons |= P_XINPUT[t];
    }
    ReleaseSRWLockShared(&s_map_lock);
}
static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
static int s_off;

static int pad_kind(USHORT pid)
{
    switch (pid) {
    case 0x05C4: case 0x09CC: case 0x0BA0:   /* DualShock 4 v1, v2, USB dongle */
        return KIND_DS4;
    case 0x0CE6: case 0x0DF2:                /* DualSense, DualSense Edge */
        return KIND_DS;
    }
    return -1;
}

static DWORD crc32_bt(const BYTE *p, size_t n)
{
    DWORD c = 0xFFFFFFFFu;
    BYTE hdr = 0xA2;               /* Bluetooth HID output header */
    size_t i;
    int k;
    for (i = 0; i <= n; i++) {
        c ^= i == 0 ? hdr : p[i - 1];
        for (k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

static SHORT axis(BYTE v, int flip)
{
    int x = (int)v * 257 - 32768;          /* 0..255 -> -32768..32767 */
    return (SHORT)(flip ? -1 - x : x);     /* Sony Y grows downward */
}

/* Hat, face buttons and the rest, common to both pads. */
static DWORD buttons(BYTE hatface, BYTE b, BYTE ps)
{
    static const DWORD hat[8] = {
        BIT(P_UP), BIT(P_UP) | BIT(P_RIGHT), BIT(P_RIGHT), BIT(P_DOWN) | BIT(P_RIGHT),
        BIT(P_DOWN), BIT(P_DOWN) | BIT(P_LEFT), BIT(P_LEFT), BIT(P_UP) | BIT(P_LEFT)
    };
    DWORD w = (hatface & 0x0F) < 8 ? hat[hatface & 0x0F] : 0;
    if (hatface & 0x10) w |= BIT(P_SQUARE);
    if (hatface & 0x20) w |= BIT(P_CROSS);
    if (hatface & 0x40) w |= BIT(P_CIRCLE);
    if (hatface & 0x80) w |= BIT(P_TRIANGLE);
    if (b & 0x01) w |= BIT(P_L1);
    if (b & 0x02) w |= BIT(P_R1);
    if (b & 0x10) w |= BIT(P_CREATE);                       /* Share on a DualShock 4 */
    if (b & 0x20) w |= BIT(P_OPTIONS);
    if (b & 0x40) w |= BIT(P_L3);
    if (b & 0x80) w |= BIT(P_R3);
    if (ps & 0x01) w |= BIT(P_PS);
    if (ps & 0x02) w |= BIT(P_TOUCHPAD);
    return w;
}

/* p at LX: LX LY RX RY hat|face buttons PS L2 R2 */
static DWORD parse_ds4_layout(SonyPad *s, XINPUT_GAMEPAD *g, const BYTE *p)
{
    DWORD held = buttons(p[4], p[5], p[6]);     /* p[6] above the low two bits is a counter */
    g->sThumbLX = axis(p[0], 0); g->sThumbLY = axis(p[1], 1);
    g->sThumbRX = axis(p[2], 0); g->sThumbRY = axis(p[3], 1);
    map_apply(s, g, held, p[7], p[8]);
    return held;
}

/* p at LX: LX LY RX RY L2 R2 counter hat|face buttons PS. The Edge's extra
 * buttons are the top four bits of the last one. */
static DWORD parse_ds_layout(SonyPad *s, XINPUT_GAMEPAD *g, const BYTE *p, int edge)
{
    DWORD held = buttons(p[7], p[8], p[9]);
    if (p[9] & 0x04) held |= BIT(P_MUTE);
    if (edge) {
        if (p[9] & 0x10) held |= BIT(P_FN_LEFT);
        if (p[9] & 0x20) held |= BIT(P_FN_RIGHT);
        if (p[9] & 0x40) held |= BIT(P_BACK_LEFT);
        if (p[9] & 0x80) held |= BIT(P_BACK_RIGHT);
    }
    g->sThumbLX = axis(p[0], 0); g->sThumbLY = axis(p[1], 1);
    g->sThumbRX = axis(p[2], 0); g->sThumbRY = axis(p[3], 1);
    map_apply(s, g, held, p[4], p[5]);
    return held;
}

/* *held: the pad's own buttons, before the map. */
static int parse(SonyPad *s, const BYTE *r, DWORD n, XINPUT_GAMEPAD *g, DWORD *held)
{
    memset(g, 0, sizeof *g);
    if (s->kind == KIND_DS4) {
        if (r[0] == 0x01 && n >= 10) { *held = parse_ds4_layout(s, g, r + 1); return 1; }
        if (r[0] == 0x11 && n >= 12) { *held = parse_ds4_layout(s, g, r + 3); return 1; }
    } else {
        if (r[0] == 0x01 && !s->bt && n >= 11) { *held = parse_ds_layout(s, g, r + 1, s->edge); return 1; }
        if (r[0] == 0x01 && s->bt && n >= 10)  { *held = parse_ds4_layout(s, g, r + 1); return 1; }
        if (r[0] == 0x31 && n >= 12)           { *held = parse_ds_layout(s, g, r + 2, s->edge); return 1; }
    }
    return 0;
}

/* One output report: the motors, and the light bar once a colour was asked for. */
static void send_output(SonyPad *s, LONG want, LONG light)
{
    const BYTE strong = (BYTE)(want >> 8), weak = (BYTE)want;
    const BYTE red = (BYTE)(light >> 16), green = (BYTE)(light >> 8), blue = (BYTE)light;
    const int lit = light >= 0;
    BYTE *b;
    DWORD len = s->out_len, done;
    OVERLAPPED ov;

    if (len < 78 && s->bt)
        return;
    if (len < 32)
        return;
    b = (BYTE *)calloc(1, len);
    if (!b)
        return;
    if (s->kind == KIND_DS4 && !s->bt) {
        b[0] = 0x05; b[1] = lit ? 0x03 : 0x01; b[4] = weak; b[5] = strong;
        if (lit) { b[6] = red; b[7] = green; b[8] = blue; }
    } else if (s->kind == KIND_DS4) {
        DWORD c;
        b[0] = 0x11; b[1] = 0xC0; b[2] = 0x20; b[3] = lit ? 0x03 : 0x01; b[6] = weak; b[7] = strong;
        if (lit) { b[8] = red; b[9] = green; b[10] = blue; }
        c = crc32_bt(b, 74);
        memcpy(b + 74, &c, 4);
    } else {
        /* DualSense common block: flags (compatible vibration, haptics
         * select), flags (the light bar's colour), right (weak) motor, left
         * (strong) motor. Further on, before the first colour, the light bar's
         * own start-up animation is told to let go; then the colour. */
        BYTE *e;
        if (s->bt) {
            b[0] = 0x31;
            b[1] = (BYTE)(s->seq++ << 4);
            b[2] = 0x10;
            e = b + 3;
        } else {
            b[0] = 0x02;
            e = b + 1;
        }
        e[0] = 0x03; e[2] = weak; e[3] = strong;
        if (lit && e + 47 <= b + len) {
            e[1] = 0x04;
            if (s->light_sent == -1) { e[1] = 0; e[38] = 0x02; e[41] = 0x02; }
            else { e[44] = red; e[45] = green; e[46] = blue; }
        }
        if (s->bt) {
            DWORD c = crc32_bt(b, 74);
            memcpy(b + 74, &c, 4);
        }
    }
    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (ov.hEvent) {
        if (WriteFile(s->h, b, len, &done, &ov) || GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ov.hEvent, 200) != WAIT_OBJECT_0) {
                CancelIoEx(s->h, &ov);
                fprintf(stderr, "  [sony] rumble write timed out");
                fputc(10, stderr);
            }
            GetOverlappedResult(s->h, &ov, &done, TRUE);
        } else {
            fprintf(stderr, "  [sony] rumble write failed, error %lu", GetLastError());
            fputc(10, stderr);
        }
        CloseHandle(ov.hEvent);
    }
    free(b);
    s->rumble_sent = want;
    s->light_sent = lit && s->light_sent == -1 ? -2 : light;    /* the colour goes out next time */
}

static DWORD WINAPI reader(LPVOID arg)
{
    SonyPad *s = (SonyPad *)arg;
    BYTE *buf = (BYTE *)calloc(1, s->in_len ? s->in_len : 64);
    OVERLAPPED ov;
    DWORD n;
    int pending = 0;
    DWORD reports = 0, beat = GetTickCount(), why = 0;
    DWORD last_held = ~0u;
    BYTE last_lt = 0, last_rt = 0;

    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!buf || !ov.hEvent)
        goto out;

    /* Bluetooth: ask for the full report. */
    if (s->bt && s->feat_len) {
        BYTE *f = (BYTE *)calloc(1, s->feat_len);
        if (f) {
            f[0] = s->kind == KIND_DS ? 0x05 : 0x02;
            HidD_GetFeature(s->h, f, s->feat_len);
            free(f);
        }
    }

    for (;;) {
        DWORD w;
        LONG want, light;
        if (!pending) {
            ResetEvent(ov.hEvent);
            if (!ReadFile(s->h, buf, s->in_len, NULL, &ov) && GetLastError() != ERROR_IO_PENDING) {
                why = GetLastError();
                break;
            }
            pending = 1;
        }
        w = WaitForSingleObject(ov.hEvent, 50);
        if (w == WAIT_OBJECT_0) {
            XINPUT_GAMEPAD g;
            DWORD held = 0;
            pending = 0;
            if (!GetOverlappedResult(s->h, &ov, &n, FALSE)) {
                why = GetLastError();
                break;
            }
            reports++;
            if (n && parse(s, buf, n, &g, &held)) {
                /* Diagnostics (spyro.log with Log = 1): each change of the
                 * buttons, or a trigger crossing half way. */
                if (held != last_held || (g.bLeftTrigger > 127) != (last_lt > 127)
                        || (g.bRightTrigger > 127) != (last_rt > 127)) {
                    fprintf(stderr, "  [sony] id %d report %02X len %lu: held %06lX buttons %04X LT %u RT %u",
                            (int)(s - s_pads), buf[0], n, (unsigned long)held, g.wButtons, g.bLeftTrigger, g.bRightTrigger);
                    fputc(10, stderr);
                    last_held = held;
                    last_lt = g.bLeftTrigger;
                    last_rt = g.bRightTrigger;
                }
                AcquireSRWLockExclusive(&s->lock);
                if (!s->have || memcmp(&g, &s->pad, sizeof g))
                    s->packet++;
                s->pad = g;
                s->held = held;
                s->have = 1;
                ReleaseSRWLockExclusive(&s->lock);
            }
        } else if (w != WAIT_TIMEOUT) {
            why = GetLastError();
            break;
        }
        if (GetTickCount() - beat >= 5000) {
            fprintf(stderr, "  [sony] id %d: %lu reports in 5 s, rumble %04lX",
                    (int)(s - s_pads), reports, (unsigned long)s->rumble_sent);
            fputc(10, stderr);
            reports = 0;
            beat = GetTickCount();
        }
        want = s->rumble;
        light = s->light;
        if (want != s->rumble_sent || light != s->light_sent)
            send_output(s, want, light);
    }
    if (pending) {
        CancelIoEx(s->h, &ov);
        GetOverlappedResult(s->h, &ov, &n, TRUE);
    }
out:
    fprintf(stderr, "  [sony] id %d: reader stopped, error %lu", (int)(s - s_pads), why);
    fputc(10, stderr);
    if (ov.hEvent)
        CloseHandle(ov.hEvent);
    free(buf);
    AcquireSRWLockExclusive(&s->lock);
    s->have = 0;
    ReleaseSRWLockExclusive(&s->lock);
    CloseHandle(s->h);
    s->h = NULL;
    s->path[0] = 0;
    InterlockedExchange(&s->active, 0);
    return 0;
}

static int already_open(const wchar_t *path)
{
    int i;
    for (i = 0; i < SONY_MAX_PADS; i++)
        if (s_pads[i].active && !_wcsicmp(s_pads[i].path, path))
            return 1;
    return 0;
}

static void try_open(const wchar_t *path)
{
    HIDD_ATTRIBUTES a;
    PHIDP_PREPARSED_DATA pp;
    HIDP_CAPS caps;
    HANDLE h;
    int kind, i, edge;
    SonyPad *s = NULL;

    if (already_open(path))
        return;
    /* No access rights: enough to read the ids of any HID device, even the
     * keyboard and mouse that Windows keeps to itself. */
    h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;
    a.Size = sizeof a;
    kind = HidD_GetAttributes(h, &a) && a.VendorID == SONY_VID ? pad_kind(a.ProductID) : -1;
    edge = kind == KIND_DS && a.ProductID == 0x0DF2;
    CloseHandle(h);
    if (kind < 0)
        return;

    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;
    memset(&caps, 0, sizeof caps);
    if (!HidD_GetPreparsedData(h, &pp)) {
        CloseHandle(h);
        return;
    }
    HidP_GetCaps(pp, &caps);
    HidD_FreePreparsedData(pp);
    if (caps.UsagePage != 0x01 || (caps.Usage != 0x05 && caps.Usage != 0x04) || !caps.InputReportByteLength) {
        CloseHandle(h);
        return;
    }
    for (i = 0; i < SONY_MAX_PADS; i++)
        if (!s_pads[i].active) {
            s = &s_pads[i];
            break;
        }
    if (!s) {
        CloseHandle(h);
        return;
    }
    s->kind = kind;
    s->edge = edge;
    s->bt = wcsstr(path, L"00001124-0000-1000-8000-00805f9b34fb") != NULL
         || wcsstr(path, L"00001124-0000-1000-8000-00805F9B34FB") != NULL;
    s->h = h;
    lstrcpynW(s->path, path, 512);
    s->in_len = caps.InputReportByteLength;
    s->out_len = caps.OutputReportByteLength;
    s->feat_len = caps.FeatureReportByteLength;
    s->have = 0;
    s->rumble = 0;
    s->rumble_sent = 0;
    s->light = s_light;
    s->light_sent = -1;
    InterlockedExchange(&s->active, 1);
    {
        HANDLE t = CreateThread(NULL, 0, reader, s, 0, NULL);
        if (!t) {
            InterlockedExchange(&s->active, 0);
            CloseHandle(h);
            s->h = NULL;
            return;
        }
        CloseHandle(t);
    }
    fprintf(stderr, "  [input] %s over %s\n", edge ? "DualSense Edge" : kind == KIND_DS ? "DualSense" : "DualShock 4",
            s->bt ? "Bluetooth" : "USB");
    fflush(stderr);
}

static void scan(void)
{
    GUID guid;
    HDEVINFO set;
    SP_DEVICE_INTERFACE_DATA ifd;
    DWORD i;

    HidD_GetHidGuid(&guid);
    set = SetupDiGetClassDevsW(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE)
        return;
    ifd.cbSize = sizeof ifd;
    for (i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &guid, i, &ifd); i++) {
        BYTE raw[sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) + 512 * sizeof(wchar_t)];
        SP_DEVICE_INTERFACE_DETAIL_DATA_W *d = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)raw;
        d->cbSize = sizeof *d;
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, d, sizeof raw, NULL, NULL))
            continue;
        /* Cheap filter before opening anything: the path names the ids. */
        if (!wcsstr(d->DevicePath, L"054c") && !wcsstr(d->DevicePath, L"054C"))
            continue;
        try_open(d->DevicePath);
    }
    SetupDiDestroyDeviceInfoList(set);
}

/* Looks for pads now and every two seconds, so one plugged in or paired
 * while the game runs is picked up. */
static DWORD WINAPI scanner(LPVOID arg)
{
    (void)arg;
    for (;;) {
        map_load();
        scan();
        Sleep(2000);
    }
}

static BOOL CALLBACK start(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    const char *e = getenv("RECOMP_SONY_HID");
    HANDLE t;
    int i;
    (void)once; (void)param; (void)ctx;
    s_off = e && *e == '0';
    map_defaults(s_map);
    map_load();                 /* it can be asked for without a pad */
    for (i = 0; i < SONY_MAX_PADS; i++)
        InitializeSRWLock(&s_pads[i].lock);
    if (s_off)
        return TRUE;
    scan();
    t = CreateThread(NULL, 0, scanner, NULL, 0, NULL);
    if (t)
        CloseHandle(t);
    return TRUE;
}

void sony_init(void)
{
    InitOnceExecuteOnce(&s_once, start, NULL, NULL);
}

int sony_get(int n, XINPUT_STATE *st)
{
    int i;
    sony_init();
    for (i = 0; i < SONY_MAX_PADS; i++) {
        SonyPad *s = &s_pads[i];
        int ok = 0;
        if (!s->active)
            continue;
        AcquireSRWLockShared(&s->lock);
        if (s->have && n-- == 0) {
            st->dwPacketNumber = s->packet;
            st->Gamepad = s->pad;
            ok = 1;
        }
        ReleaseSRWLockShared(&s->lock);
        if (ok)
            return i;
    }
    return -1;
}

DWORD sony_held(int id)
{
    DWORD held = 0;
    if (id >= 0 && id < SONY_MAX_PADS && s_pads[id].active) {
        AcquireSRWLockShared(&s_pads[id].lock);
        if (s_pads[id].have)
            held = s_pads[id].held;
        ReleaseSRWLockShared(&s_pads[id].lock);
    }
    return held;
}

WORD sony_plain_buttons(DWORD held)
{
    WORD w = 0;
    int i;
    for (i = 0; i < P_TARGETS; i++)
        if (held & BIT(i))
            w |= P_XINPUT[i];
    return w;
}

const char *sony_button_name(int button)
{
    return button >= 0 && button < P_COUNT ? P_NAMES[button] : NULL;
}

int sony_target_count(void)
{
    return P_TARGETS;
}

DWORD sony_map_get(int button)
{
    DWORD m = 0;
    sony_init();
    if (button >= 0 && button < P_COUNT) {
        AcquireSRWLockShared(&s_map_lock);
        m = s_map[button];
        ReleaseSRWLockShared(&s_map_lock);
    }
    return m;
}

void sony_map_set(int button, DWORD targets)
{
    if (button < 0 || button >= P_COUNT)
        return;
    AcquireSRWLockExclusive(&s_map_lock);
    s_map[button] = targets & (BIT(P_TARGETS) - 1);
    ReleaseSRWLockExclusive(&s_map_lock);
    InterlockedIncrement(&s_map_version);
}

void sony_map_plain(int on)
{
    InterlockedExchange(&s_plain, on != 0);
}

int sony_map_is_plain(void)
{
    return s_plain != 0;
}

LONG sony_map_version(void)
{
    return s_map_version;
}

void sony_rumble(int id, WORD strong, WORD weak)
{
    if (s_closing || id < 0 || id >= SONY_MAX_PADS || !s_pads[id].active)
        return;
    InterlockedExchange(&s_pads[id].rumble, (LONG)((strong >> 8) << 8 | (weak >> 8)));
}

void sony_light(LONG rgb)
{
    int i;
    if (s_closing || rgb < 0 || InterlockedExchange(&s_light, rgb) == rgb)
        return;
    for (i = 0; i < SONY_MAX_PADS; i++)
        InterlockedExchange(&s_pads[i].light, rgb);
}

void sony_close(void)
{
    const LONG light = s_light < 0 ? -1 : OWN_LIGHT;
    const DWORD began = GetTickCount();
    int i, waiting = 1;

    InterlockedExchange(&s_closing, 1);
    for (i = 0; i < SONY_MAX_PADS; i++) {
        InterlockedExchange(&s_pads[i].rumble, 0);
        if (light >= 0)
            InterlockedExchange(&s_pads[i].light, light);
    }
    while (waiting && GetTickCount() - began < 500) {
        for (i = waiting = 0; i < SONY_MAX_PADS; i++)
            if (s_pads[i].active && s_pads[i].have
                && (s_pads[i].rumble_sent || (light >= 0 && s_pads[i].light_sent != light)))
                waiting = 1;
        if (waiting)
            Sleep(5);
    }
    if (light >= 0)
        fprintf(stderr, "  [sony] light bar given back%s\n", waiting ? ": no answer" : "");
    fflush(stderr);
}

#endif /* _WIN32 */
