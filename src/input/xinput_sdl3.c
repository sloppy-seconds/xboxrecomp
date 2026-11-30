/*
 * SDL3 GameController backend for the Xbox input surface (POSIX hosts).
 *
 * Same public contract as the SDL2 backend in xinput_device.c, which is
 * compiled instead of this file when the build still wants SDL2. Why a second
 * file rather than #ifdefs inside it: SDL3 renamed the whole gamepad surface
 * (SDL_GameController -> SDL_Gamepad, SDL_CONTROLLER_BUTTON_* ->
 * SDL_GAMEPAD_BUTTON_*, SDL_GameControllerGetButton -> SDL_GetGamepadButton,
 * SDL_GameControllerRumble -> SDL_RumbleGamepad) and, more than a rename,
 * changed how devices are enumerated. SDL2 indexed devices 0..N and asked for
 * an instance id; SDL3 hands back the instance ids directly from
 * SDL_GetJoysticks and there is no index to iterate. That is a different loop,
 * not a different spelling, so it is a different file.
 *
 * Why this exists at all: SDL2 and SDL3 export the same symbol names with
 * different contracts, so a binary that links both binds every caller to
 * whichever the linker sees first, and the loser fails without a message.
 * Half a runtime on SDL3 and half on SDL2 is not a supported state; it is a
 * coin toss. Leaving SDL2 out entirely is the only configuration with a
 * defined answer.
 *
 * SDL_JoystickID is unsigned in SDL3 and 0 is not a valid id, which is what the
 * "is this already open" check keys off now; SDL2 used a negative return.
 */

#include "xinput_xbox.h"
#include "keyboard.h"

#if !defined(_WIN32)

#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>

static SDL_Gamepad  *g_pads[XBOX_MAX_CONTROLLERS];
static SDL_JoystickID g_pad_id[XBOX_MAX_CONTROLLERS];
static BOOL  g_controller_connected[XBOX_MAX_CONTROLLERS];
static DWORD g_packet[XBOX_MAX_CONTROLLERS];

/* Set while a host window thread is pumping SDL events. The pump already
 * updates the gamepads, and SDL_UpdateGamepads pumps events itself, which on
 * macOS must only happen on the main thread; so then this side only reads. */
static SDL_AtomicInt g_main_pump;

void xbox_InputSetMainPump(int on)
{
    SDL_SetAtomicInt(&g_main_pump, on);
}

static void update_controllers(void)
{
    if (!SDL_GetAtomicInt(&g_main_pump))
        SDL_UpdateGamepads();
}

static int controller_is_open_locked(SDL_JoystickID id)
{
    for (int slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++)
        if (g_pad_id[slot] == id && g_pads[slot])
            return 1;
    return 0;
}

static void close_slot_locked(int slot)
{
    if (g_pads[slot])
        SDL_CloseGamepad(g_pads[slot]);
    g_pads[slot] = NULL;
    g_pad_id[slot] = 0;
    g_controller_connected[slot] = FALSE;
}

static void refresh_controllers_locked(void)
{
    for (int slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++)
        if (g_pads[slot] && !SDL_GamepadConnected(g_pads[slot]))
            close_slot_locked(slot);

    int count = 0;
    SDL_JoystickID *ids = SDL_GetJoysticks(&count);
    if (!ids)
        return;
    for (int i = 0; i < count; i++) {
        SDL_JoystickID id = ids[i];
        int slot;

        if (!id || !SDL_IsGamepad(id))
            continue;
        if (controller_is_open_locked(id))
            continue;
        for (slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++)
            if (!g_pads[slot])
                break;
        if (slot == XBOX_MAX_CONTROLLERS)
            break;
        SDL_Gamepad *pad = SDL_OpenGamepad(id);
        if (pad) {
            g_pads[slot] = pad;
            g_pad_id[slot] = id;
            g_controller_connected[slot] = TRUE;
        }
    }
    SDL_free(ids);
}

static SDL_Gamepad *controller_for_port_locked(DWORD port)
{
    SDL_Gamepad *pad = g_pads[port];

    if (!pad || !SDL_GamepadConnected(pad)) {
        refresh_controllers_locked();
        pad = g_pads[port];
    }
    g_controller_connected[port] = pad && SDL_GamepadConnected(pad);
    return g_controller_connected[port] ? pad : NULL;
}

/* Whether any controller is open: SDL must stay up for it at shutdown. */
int xbox_InputAnyOpen(void)
{
    int any = 0;

    update_controllers();
    SDL_LockJoysticks();
    for (int i = 0; i < XBOX_MAX_CONTROLLERS; i++) {
        if (g_pads[i] && !SDL_GamepadConnected(g_pads[i]))
            close_slot_locked(i);
        any |= g_pads[i] != NULL;
    }
    SDL_UnlockJoysticks();
    return any;
}

void xbox_InputInit(void)
{
    /* Keep the default SIGINT/SIGTERM: SDL would turn them into an SDL_QUIT
     * that nothing reads without a window, and Ctrl-C would stop working. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_WasInit(SDL_INIT_GAMEPAD))
        SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    SDL_LockJoysticks();
    refresh_controllers_locked();
    SDL_UnlockJoysticks();
}

DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pState)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    SDL_Gamepad *c = controller_for_port_locked(dwPort);
    if (!c) {
        SDL_UnlockJoysticks();
        if (dwPort == 0 && xbox_InputKeyboardPoll(pState))
            return ERROR_SUCCESS;
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    memset(pState, 0, sizeof(XBOX_INPUT_STATE));
    pState->dwPacketNumber = ++g_packet[dwPort];

    WORD btn = 0;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_UP))    btn |= XBOX_GAMEPAD_DPAD_UP;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_DOWN))  btn |= XBOX_GAMEPAD_DPAD_DOWN;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_LEFT))  btn |= XBOX_GAMEPAD_DPAD_LEFT;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) btn |= XBOX_GAMEPAD_DPAD_RIGHT;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_START))      btn |= XBOX_GAMEPAD_START;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_BACK))       btn |= XBOX_GAMEPAD_BACK;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_LEFT_STICK))  btn |= XBOX_GAMEPAD_LEFT_THUMB;
    if (SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_RIGHT_STICK)) btn |= XBOX_GAMEPAD_RIGHT_THUMB;
    pState->Gamepad.wButtons = btn;

    /* SDL3 names the face buttons by position (SOUTH/EAST/WEST/NORTH) rather
     * than by the Xbox letters. SOUTH is the bottom button, which is A on an
     * Xbox-layout pad -- the layout the guest expects -- so the mapping is
     * direct, but it is a mapping and not a rename. */
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_A] =
        SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_SOUTH) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_B] =
        SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_EAST) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_X] =
        SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_WEST) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_Y] =
        SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_NORTH) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_BLACK] =
        SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_WHITE] =
        SDL_GetGamepadButton(c, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) ? 255 : 0;

    /* SDL trigger axes are 0..32767 -> Xbox analog button 0..255 */
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_LTRIGGER] =
        (BYTE)(SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >> 7);
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] =
        (BYTE)(SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >> 7);

    /* SDL Y axis points down; the Xbox Y axis points up -- invert.
     * Use (-1 - v) so v = -32768 does not overflow SHORT. */
    pState->Gamepad.sThumbLX = SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_LEFTX);
    pState->Gamepad.sThumbLY =
        (SHORT)(-1 - SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_LEFTY));
    pState->Gamepad.sThumbRX = SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_RIGHTX);
    pState->Gamepad.sThumbRY =
        (SHORT)(-1 - SDL_GetGamepadAxis(c, SDL_GAMEPAD_AXIS_RIGHTY));
    SDL_UnlockJoysticks();

    if (dwPort == 0)
        keyboard_merge(pState);
    return ERROR_SUCCESS;
}

DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pVibration)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    SDL_Gamepad *c = controller_for_port_locked(dwPort);
    if (!c) {
        SDL_UnlockJoysticks();
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    /* Rumble needs a duration; refresh for ~1s on each call (the game polls
     * vibration continuously). */
    SDL_RumbleGamepad(c, pVibration->wLeftMotorSpeed,
                      pVibration->wRightMotorSpeed, 1000);
    SDL_UnlockJoysticks();
    return ERROR_SUCCESS;
}

BOOL xbox_InputIsConnected(DWORD dwPort)
{
    BOOL connected;

    if (dwPort >= XBOX_MAX_CONTROLLERS)
        return FALSE;
    update_controllers();
    SDL_LockJoysticks();
    connected = controller_for_port_locked(dwPort) != NULL;
    SDL_UnlockJoysticks();
    return connected;
}

DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps)
{
    (void)dwFlags;
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pCaps)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    if (!controller_for_port_locked(dwPort)) {
        SDL_UnlockJoysticks();
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    memset(pCaps, 0, sizeof(XBOX_INPUT_CAPABILITIES));
    pCaps->Type    = 1;   /* XINPUT_DEVTYPE_GAMEPAD */
    pCaps->SubType = 1;   /* XINPUT_DEVSUBTYPE_GAMEPAD */
    pCaps->Flags   = 0;
    SDL_UnlockJoysticks();
    return ERROR_SUCCESS;
}

#endif /* !_WIN32 */
