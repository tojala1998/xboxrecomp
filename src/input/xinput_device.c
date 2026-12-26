/**
 * Xbox Input Compatibility Layer
 *
 * Translates the Xbox controller API to a host gamepad backend.
 * Handles the structural differences between the Xbox gamepad
 * (analog buttons as bytes, separate trigger channels) and the host
 * (digital face buttons, trigger axes).
 *
 *   _WIN32 -> Windows XInput
 *   POSIX  -> SDL2 GameController
 */

#include "xinput_xbox.h"
#include "keyboard.h"
#include "mkb_input.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Merge the keyboard on top of a pad on port 0 rather than only standing in
 * for a missing one.
 *
 * The first version put the keyboard behind XInput's failure, on the
 * assumption that with nothing plugged in the call would fail. It does
 * not: under Wine XInputGetState returns ERROR_SUCCESS and a gamepad
 * with every button at rest, so the fallback was unreachable and
 * pressing a key did nothing at all.
 *
 * Merging is also the better rule. A real pad keeps working -- its
 * buttons are already in pState and the keyboard only adds to them --
 * and there is no special case left to get wrong. */
static void keyboard_merge(XBOX_INPUT_STATE *pState)
{
    XBOX_INPUT_STATE kb;
    int i;

    if (!xbox_InputKeyboardPoll(&kb))
        return;
    pState->Gamepad.wButtons |= kb.Gamepad.wButtons;
    for (i = 0; i < 8; i++)
        if (kb.Gamepad.bAnalogButtons[i] > pState->Gamepad.bAnalogButtons[i])
            pState->Gamepad.bAnalogButtons[i] = kb.Gamepad.bAnalogButtons[i];
    if (kb.Gamepad.sThumbLX) pState->Gamepad.sThumbLX = kb.Gamepad.sThumbLX;
    if (kb.Gamepad.sThumbLY) pState->Gamepad.sThumbLY = kb.Gamepad.sThumbLY;
    if (kb.Gamepad.sThumbRX) pState->Gamepad.sThumbRX = kb.Gamepad.sThumbRX;
    if (kb.Gamepad.sThumbRY) pState->Gamepad.sThumbRY = kb.Gamepad.sThumbRY;
    /* The input layer records edges, so an unchanged packet number is
     * read as the same state and the press never happens. */
    pState->dwPacketNumber = kb.dwPacketNumber;
}

/* ======================================================================== */
#if defined(_WIN32)
/* ====================  XInput backend  ================================== */
/* ======================================================================== */

#include <xinput.h>
#pragma comment(lib, "xinput.lib")
#include "hid_sony.h"

static BOOL  g_controller_connected[XBOX_MAX_CONTROLLERS] = { FALSE };
static DWORD g_last_packet[XBOX_MAX_CONTROLLERS] = { 0 };

/* The keyboard on port 0 (RECOMP_KEYBOARD=1) comes from keyboard.c, shared
 * with the SDL backend; the GDI window in fb_present.c records the keys. */

/* Hot-plug. Windows numbers controllers by the slot it gave them, which is
 * not always 0 for the only pad (a pad that was plugged in second keeps
 * slot 1 after the first is unplugged). The title's port n is the n-th
 * connected slot instead, so whichever pad is plugged in is player 1.
 *
 * Asking XInput about an empty slot is slow -- it looks for the device
 * again each time -- so an empty slot is asked twice a second, not on
 * every poll. */
static DWORD g_slot_checked[XBOX_MAX_CONTROLLERS];
static BOOL  g_slot_present[XBOX_MAX_CONTROLLERS];

static DWORD slot_state(DWORD slot, XINPUT_STATE *st)
{
    DWORD now = GetTickCount();
    if (!g_slot_present[slot] && now - g_slot_checked[slot] < 500)
        return ERROR_DEVICE_NOT_CONNECTED;
    g_slot_checked[slot] = now;
    if (XInputGetState(slot, st) != ERROR_SUCCESS) {
        g_slot_present[slot] = FALSE;
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    g_slot_present[slot] = TRUE;
    return ERROR_SUCCESS;
}

/* The Sony pad (hid_sony.c) behind each port, or -1 for an XInput one.
 * Sony pads come after the XInput pads. */
static int g_port_sony[XBOX_MAX_CONTROLLERS] = { -1, -1, -1, -1 };

/* Diagnostics: which device a port reads, each time it changes
 * (XInput slot n, Sony pad 100 + id, -1 none). */
static void port_trace(DWORD port, int src)
{
    static int last[XBOX_MAX_CONTROLLERS] = { -2, -2, -2, -2 };
    if (last[port] == src)
        return;
    last[port] = src;
    if (src < 0)
        fprintf(stderr, "  [input] port %lu: no pad", (unsigned long)port);
    else if (src >= 100)
        fprintf(stderr, "  [input] port %lu: Sony pad %d", (unsigned long)port, src - 100);
    else
        fprintf(stderr, "  [input] port %lu: XInput slot %d", (unsigned long)port, src);
    fputc(10, stderr);
}

static DWORD port_state(DWORD port, XINPUT_STATE *st)
{
    DWORD slot, n = 0;
    int id;
    for (slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++) {
        if (slot_state(slot, st) != ERROR_SUCCESS)
            continue;
        if (n++ == port) {
            g_port_sony[port] = -1;
            port_trace(port, (int)slot);
            return ERROR_SUCCESS;
        }
    }
    id = sony_get((int)(port - n), st);
    g_port_sony[port] = id;
    port_trace(port, id >= 0 ? 100 + id : -1);
    return id >= 0 ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
}

/* For rumble: the slot behind a port, or -1. */
static int port_slot(DWORD port)
{
    DWORD slot, n = 0;
    for (slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++)
        if (g_slot_present[slot] && n++ == port)
            return (int)slot;
    return -1;
}

void xbox_InputInit(void)
{
    sony_init();
    for (DWORD i = 0; i < XBOX_MAX_CONTROLLERS; i++) {
        XINPUT_STATE state;
        g_slot_checked[i] = GetTickCount() - 1000;
        g_controller_connected[i] = slot_state(i, &state) == ERROR_SUCCESS;
    }
}

/* A pad that is being used, as opposed to one lying on the desk: any
 * button, a trigger, or a stick well past its rest position. */
static int pad_in_use(const XINPUT_GAMEPAD *g)
{
    return g->wButtons || g->bLeftTrigger > 40 || g->bRightTrigger > 40
        || abs(g->sThumbLX) > 12000 || abs(g->sThumbLY) > 12000
        || abs(g->sThumbRX) > 12000 || abs(g->sThumbRY) > 12000;
}

static DWORD game_state(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    XINPUT_STATE xi_state;
    DWORD result;

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pState)
        return ERROR_DEVICE_NOT_CONNECTED;

    result = port_state(dwPort, &xi_state);
    if (result == ERROR_SUCCESS && pad_in_use(&xi_state.Gamepad))
        mkb_note_pad_activity();
    if (result != ERROR_SUCCESS) {
        g_controller_connected[dwPort] = FALSE;
        if (dwPort == 0) {
            /* Keyboard and mouse stand in for an absent pad, so the game is
             * playable with no controller plugged in. */
            int kb;
            memset(pState, 0, sizeof *pState);
            kb = xbox_InputKeyboardPoll(pState);
            if (mkb_merge(dwPort, pState))
                g_controller_connected[dwPort] = TRUE;
            if (kb || mkb_enabled())
                return ERROR_SUCCESS;
        }
        return result;
    }

    g_controller_connected[dwPort] = TRUE;
    g_last_packet[dwPort] = xi_state.dwPacketNumber;

    memset(pState, 0, sizeof(XBOX_INPUT_STATE));
    pState->dwPacketNumber = xi_state.dwPacketNumber;
    pState->Gamepad.wButtons = xi_state.Gamepad.wButtons & 0x00FF;

    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_A] =
        (xi_state.Gamepad.wButtons & XINPUT_GAMEPAD_A) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_B] =
        (xi_state.Gamepad.wButtons & XINPUT_GAMEPAD_B) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_X] =
        (xi_state.Gamepad.wButtons & XINPUT_GAMEPAD_X) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_Y] =
        (xi_state.Gamepad.wButtons & XINPUT_GAMEPAD_Y) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_BLACK] =
        (xi_state.Gamepad.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_WHITE] =
        (xi_state.Gamepad.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_LTRIGGER] = xi_state.Gamepad.bLeftTrigger;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] = xi_state.Gamepad.bRightTrigger;

    pState->Gamepad.sThumbLX = xi_state.Gamepad.sThumbLX;
    pState->Gamepad.sThumbLY = xi_state.Gamepad.sThumbLY;
    pState->Gamepad.sThumbRX = xi_state.Gamepad.sThumbRX;
    pState->Gamepad.sThumbRY = xi_state.Gamepad.sThumbRY;

    if (dwPort == 0)
        keyboard_merge(pState);

    /* Mouse+keyboard merges on top of a real pad too: the mouse owns the
     * aim stick while it is moving, WASD owns movement while held. */
    if (dwPort == 0)
        mkb_merge(dwPort, pState);

    return ERROR_SUCCESS;
}

/* 0 the title has the input, 1 the overlay has it, 2 it closed with
 * something still held. */
static volatile LONG g_overlay;

void xbox_InputOverlay(int open)
{
    if (open)
        InterlockedExchange(&g_overlay, 1);
    else
        InterlockedCompareExchange(&g_overlay, 2, 1);
}

int xbox_InputOverlayOpen(void)
{
    return g_overlay == 1;
}

/* A press of the port's own making: these buttons, until that time. */
static volatile LONG g_press, g_press_until;

void xbox_InputPress(WORD buttons, DWORD ms)
{
    g_press_until = (LONG)(GetTickCount() + ms);
    InterlockedExchange(&g_press, buttons);
}

static int g_pad_in_use;

int xbox_InputPadInUse(void)
{
    return g_pad_in_use;
}

int xbox_InputPadSony(void)
{
    return g_port_sony[0] >= 0;
}

static int pushed(SHORT v)
{
    return v > 10000 || v < -10000;     /* well past a worn stick's drift */
}

int xbox_InputOverlayPad(WORD *buttons, SHORT *lx, SHORT *ly, DWORD *sony)
{
    XINPUT_STATE st;
    int id;

    *buttons = 0;
    *lx = *ly = 0;
    *sony = 0;
    g_pad_in_use = 0;
    if (port_state(0, &st) != ERROR_SUCCESS)
        return 0;
    id = g_port_sony[0];
    *buttons = st.Gamepad.wButtons;
    if (id >= 0) {
        *sony = sony_held(id);
        *buttons = sony_plain_buttons(*sony);
    }
    *lx = st.Gamepad.sThumbLX;
    *ly = st.Gamepad.sThumbLY;
    g_pad_in_use = *buttons || *sony || st.Gamepad.bLeftTrigger > 40 || st.Gamepad.bRightTrigger > 40
                || pushed(*lx) || pushed(*ly) || pushed(st.Gamepad.sThumbRX) || pushed(st.Gamepad.sThumbRY);
    return id >= 0 ? 2 : 1;
}

static int at_rest(const XBOX_INPUT_STATE *s)
{
    int i;
    for (i = 0; i < 8; i++)
        if (s->Gamepad.bAnalogButtons[i] > 40)
            return 0;
    return !s->Gamepad.wButtons;
}

DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    static DWORD bump;
    const WORD chord = XBOX_GAMEPAD_LEFT_THUMB | XBOX_GAMEPAD_RIGHT_THUMB;
    DWORD result = game_state(dwPort, pState);

    if (result != ERROR_SUCCESS || dwPort != 0)
        return result;
    if (g_overlay == 2 && at_rest(pState))
        InterlockedCompareExchange(&g_overlay, 0, 2);
    if (g_overlay) {
        memset(&pState->Gamepad, 0, sizeof pState->Gamepad);
        pState->dwPacketNumber += ++bump;       /* a change, so it is read */
    } else if ((pState->Gamepad.wButtons & chord) == chord)
        pState->Gamepad.wButtons &= (WORD)~chord;
    if (g_press) {
        if ((LONG)(GetTickCount() - (DWORD)g_press_until) < 0)
            pState->Gamepad.wButtons |= (WORD)g_press;
        else
            InterlockedExchange(&g_press, 0);
        pState->dwPacketNumber += ++bump;
    }
    return result;
}

DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration)
{
    XINPUT_VIBRATION xi_vib;
    int slot;

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pVibration)
        return ERROR_DEVICE_NOT_CONNECTED;
    if (g_port_sony[dwPort] >= 0) {
        sony_rumble(g_port_sony[dwPort], pVibration->wLeftMotorSpeed, pVibration->wRightMotorSpeed);
        return ERROR_SUCCESS;
    }
    slot = port_slot(dwPort);
    if (slot < 0)
        return ERROR_DEVICE_NOT_CONNECTED;

    xi_vib.wLeftMotorSpeed = pVibration->wLeftMotorSpeed;
    xi_vib.wRightMotorSpeed = pVibration->wRightMotorSpeed;
    return XInputSetState((DWORD)slot, &xi_vib);
}

BOOL xbox_InputIsConnected(DWORD dwPort)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS) return FALSE;
    return g_controller_connected[dwPort];
}

BOOL xbox_InputPadPresent(DWORD dwPort)
{
    XINPUT_STATE st;
    return dwPort < XBOX_MAX_CONTROLLERS && port_state(dwPort, &st) == ERROR_SUCCESS;
}

DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps)
{
    XINPUT_CAPABILITIES xi_caps;
    DWORD result;

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pCaps)
        return ERROR_DEVICE_NOT_CONNECTED;

    if (port_slot(dwPort) < 0) {
        if (g_port_sony[dwPort] < 0)
            return ERROR_DEVICE_NOT_CONNECTED;
        memset(pCaps, 0, sizeof(XBOX_INPUT_CAPABILITIES));
        pCaps->Type = XINPUT_DEVTYPE_GAMEPAD;
        pCaps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
        return ERROR_SUCCESS;
    }
    result = XInputGetCapabilities((DWORD)port_slot(dwPort), dwFlags, &xi_caps);
    if (result != ERROR_SUCCESS) return result;

    memset(pCaps, 0, sizeof(XBOX_INPUT_CAPABILITIES));
    pCaps->Type = xi_caps.Type;
    pCaps->SubType = xi_caps.SubType;
    pCaps->Flags = xi_caps.Flags;
    return ERROR_SUCCESS;
}

/* ======================================================================== */
#else /* !_WIN32 */
/* ====================  SDL2 GameController backend  ===================== */
/* ======================================================================== */

#include <SDL.h>

static SDL_GameController *g_pads[XBOX_MAX_CONTROLLERS];
static BOOL  g_controller_connected[XBOX_MAX_CONTROLLERS];
static DWORD g_packet[XBOX_MAX_CONTROLLERS];

/* Set while the framebuffer window's main thread pumps SDL events
 * (src/video/fb_present_sdl.c). The pump already updates the controllers,
 * and SDL_GameControllerUpdate pumps events itself, which on macOS must only
 * happen on the main thread; so then this side only reads them. */
static volatile int g_main_pump;

void xbox_InputSetMainPump(int on)
{
    g_main_pump = on;
}

/* Whether any controller is open: SDL must stay up for it at shutdown. */
int xbox_InputAnyOpen(void)
{
    for (int i = 0; i < XBOX_MAX_CONTROLLERS; i++)
        if (g_pads[i])
            return 1;
    return 0;
}

/* Open up to XBOX_MAX_CONTROLLERS attached game controllers. */
static void open_controllers(void)
{
    int slot = 0;
    for (int i = 0; i < SDL_NumJoysticks() && slot < XBOX_MAX_CONTROLLERS; i++) {
        if (!SDL_IsGameController(i))
            continue;
        if (!g_pads[slot]) {
            g_pads[slot] = SDL_GameControllerOpen(i);
            g_controller_connected[slot] = (g_pads[slot] != NULL);
        }
        slot++;
    }
}

void xbox_InputInit(void)
{
    /* Keep the default SIGINT/SIGTERM: SDL would turn them into an SDL_QUIT
     * that nothing reads without a window, and Ctrl-C would stop working. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER))
        SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
    open_controllers();
}

DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pState)
        return ERROR_DEVICE_NOT_CONNECTED;

    SDL_GameController *c = g_pads[dwPort];
    if (!c || !SDL_GameControllerGetAttached(c)) {
        g_controller_connected[dwPort] = FALSE;
        if (dwPort == 0 && xbox_InputKeyboardPoll(pState))
            return ERROR_SUCCESS;
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    if (!g_main_pump)
        SDL_GameControllerUpdate();
    g_controller_connected[dwPort] = TRUE;

    memset(pState, 0, sizeof(XBOX_INPUT_STATE));
    pState->dwPacketNumber = ++g_packet[dwPort];

    WORD btn = 0;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_UP))    btn |= XBOX_GAMEPAD_DPAD_UP;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_DOWN))  btn |= XBOX_GAMEPAD_DPAD_DOWN;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_LEFT))  btn |= XBOX_GAMEPAD_DPAD_LEFT;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) btn |= XBOX_GAMEPAD_DPAD_RIGHT;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_START))      btn |= XBOX_GAMEPAD_START;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_BACK))       btn |= XBOX_GAMEPAD_BACK;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSTICK))  btn |= XBOX_GAMEPAD_LEFT_THUMB;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSTICK)) btn |= XBOX_GAMEPAD_RIGHT_THUMB;
    pState->Gamepad.wButtons = btn;

    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_A] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_A) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_B] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_B) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_X] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_X) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_Y] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_Y) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_BLACK] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSHOULDER) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_WHITE] =
        SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) ? 255 : 0;

    /* SDL trigger axes are 0..32767 -> Xbox analog button 0..255 */
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_LTRIGGER] =
        (BYTE)(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT) >> 7);
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] =
        (BYTE)(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) >> 7);

    /* SDL Y axis points down; the Xbox Y axis points up -- invert.
     * Use (-1 - v) so v = -32768 does not overflow SHORT. */
    pState->Gamepad.sThumbLX = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX);
    pState->Gamepad.sThumbLY =
        (SHORT)(-1 - SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY));
    pState->Gamepad.sThumbRX = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX);
    pState->Gamepad.sThumbRY =
        (SHORT)(-1 - SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY));

    if (dwPort == 0)
        keyboard_merge(pState);
    return ERROR_SUCCESS;
}

DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pVibration)
        return ERROR_DEVICE_NOT_CONNECTED;

    SDL_GameController *c = g_pads[dwPort];
    if (!c) return ERROR_DEVICE_NOT_CONNECTED;

    /* SDL rumble needs a duration; refresh for ~1s on each call (the game
     * polls vibration continuously). */
    SDL_GameControllerRumble(c, pVibration->wLeftMotorSpeed,
                             pVibration->wRightMotorSpeed, 1000);
    return ERROR_SUCCESS;
}

BOOL xbox_InputIsConnected(DWORD dwPort)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS) return FALSE;
    return g_controller_connected[dwPort];
}

BOOL xbox_InputPadPresent(DWORD dwPort)
{
    return dwPort < XBOX_MAX_CONTROLLERS && g_pads[dwPort] && SDL_GameControllerGetAttached(g_pads[dwPort]);
}

DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps)
{
    (void)dwFlags;
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pCaps)
        return ERROR_DEVICE_NOT_CONNECTED;
    if (!g_pads[dwPort])
        return ERROR_DEVICE_NOT_CONNECTED;

    memset(pCaps, 0, sizeof(XBOX_INPUT_CAPABILITIES));
    pCaps->Type    = 1;   /* XINPUT_DEVTYPE_GAMEPAD */
    pCaps->SubType = 1;   /* XINPUT_DEVSUBTYPE_GAMEPAD */
    pCaps->Flags   = 0;
    return ERROR_SUCCESS;
}

int xbox_InputPadSony(void)
{
    return 0;
}

#endif /* _WIN32 */
