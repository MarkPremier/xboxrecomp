#include "xinput_xbox.h"
#include "input_sdl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>

/* The game provides these; the keyboard-and-mouse scheme only reads them. */
int xbox_FramebufferMenuPointer(void) { return 0; }
ptrdiff_t xbox_GetMemoryOffset(void) { return 0; }

static int failures;
static void check(int ok, const char *name)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
    failures += !ok;
}
static void key(SDL_Keycode code, int down)
{
    SDL_Event ev = {0};
    ev.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    ev.key.keysym.sym = code;
    xbox_InputSdlEvent(&ev);
}

/* A virtual controller with a given USB id, holding B down. */
static SDL_Joystick *attach_pad(Uint16 vendor, Uint16 product, const char *name)
{
    SDL_VirtualJoystickDesc desc;
    SDL_memset(&desc, 0, sizeof(desc));
    desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    desc.naxes = SDL_CONTROLLER_AXIS_MAX;
    desc.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
    desc.vendor_id = vendor;
    desc.product_id = product;
    desc.name = name;
    int index = SDL_JoystickAttachVirtualEx(&desc);
    SDL_Joystick *joystick = index >= 0 ? SDL_JoystickOpen(index) : NULL;
    if (joystick) {
        SDL_JoystickSetVirtualButton(joystick, SDL_CONTROLLER_BUTTON_B, 1);
        SDL_JoystickUpdate();
    }
    return joystick;
}

/* Steam's virtual pad (Valve 28de:11ff) and real controllers share the
 * ports: real ones first, and outside Steam the virtual pad only when it is
 * alone. (SDL's own dropping of that pad happens in its Linux device scan,
 * which these SDL virtual joysticks do not go through.) */
static int steam_pads(int launched_by_steam)
{
    XBOX_INPUT_STATE state;
    setenv("RECOMP_KEYBOARD", "0", 1);
    if (launched_by_steam)
        setenv("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "1", 1);
    else
        unsetenv("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER)) {
        fprintf(stderr, "SDL init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Joystick *steam = attach_pad(0x28DE, 0x11FF, "Steam Virtual Gamepad");
    check(steam != NULL, "Steam virtual pad attached");
    xbox_InputInit();
    xbox_InputSetMainPump(1);
    check(xbox_InputGetState(0, &state) == ERROR_SUCCESS &&
          state.Gamepad.bAnalogButtons[XBOX_BUTTON_B] == 255,
          "Steam's virtual pad is player one when it is the only controller");
    SDL_Joystick *real = attach_pad(0x045E, 0x028E, "Xbox 360 Controller");
    check(real != NULL, "real controller attached");
    check(xbox_InputGetState(1, &state) == ERROR_SUCCESS,
          "a real controller plugged in later is player two");
    xbox_InputSetMainPump(0);
    SDL_Quit();

    /* Both present from the start: outside Steam the real one plays alone. */
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER))
        return 1;
    real = attach_pad(0x045E, 0x028E, "Xbox 360 Controller");
    steam = attach_pad(0x28DE, 0x11FF, "Steam Virtual Gamepad");
    xbox_InputInit();
    xbox_InputSetMainPump(1);
    check(xbox_InputGetState(0, &state) == ERROR_SUCCESS &&
          state.Gamepad.bAnalogButtons[XBOX_BUTTON_B] == 255,
          "the real controller is player one");
    if (launched_by_steam)
        check(xbox_InputGetState(1, &state) == ERROR_SUCCESS,
              "started by Steam, its virtual pad is used too (Steam hides real pads itself)");
    else
        check(xbox_InputGetState(1, &state) == ERROR_DEVICE_NOT_CONNECTED,
              "outside Steam, its virtual pad does not double a real controller");
    xbox_InputSetMainPump(0);
    SDL_Quit();
    (void)steam;
    return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--steam-pad"))
        return steam_pads(0);
    if (argc > 1 && !strcmp(argv[1], "--steam-launched"))
        return steam_pads(1);
    int keyboard = !(argc > 1 && !strcmp(argv[1], "--no-keyboard"));
    if (argc > 1 && !strcmp(argv[1], "--kbm")) {
        /* The game's playing scheme: WASD moves, Space jumps. Direct camera
         * look writes guest memory, which this test has none of. */
        XBOX_INPUT_STATE state;
        setenv("RECOMP_KBM", "1", 1);
        setenv("RECOMP_KBM_LOOK_DIRECT", "0", 1);
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER)) {
            fprintf(stderr, "SDL init: %s\n", SDL_GetError());
            return 1;
        }
        xbox_InputInit();
        xbox_InputSetMainPump(1);
        key(SDLK_w, 1); key(SDLK_d, 1); key(SDLK_SPACE, 1); key(SDLK_s, 1);
        check(xbox_InputGetState(0, &state) == ERROR_SUCCESS &&
              state.Gamepad.sThumbLX == 32767 && state.Gamepad.sThumbLY == 0 &&
              state.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255 &&
              state.Gamepad.bAnalogButtons[XBOX_BUTTON_Y] == 0,
              "WASD drives the left stick (W+S cancel), Space is A, S is not Y");
        key(SDLK_s, 0);
        xbox_InputGetState(0, &state);
        check(state.Gamepad.sThumbLY == 32767, "W alone pushes the stick forward");
        xbox_InputSetMainPump(0);
        SDL_Quit();
        return failures ? 1 : 0;
    }
    setenv("RECOMP_KEYBOARD", keyboard ? "1" : "0", 1);
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER)) {
        fprintf(stderr, "SDL init: %s\n", SDL_GetError());
        return 1;
    }
    xbox_InputInit();
    xbox_InputSetMainPump(1);
    XBOX_INPUT_STATE state;
    XBOX_INPUT_CAPABILITIES caps;
    check(xbox_InputGetState(4, &state) == ERROR_DEVICE_NOT_CONNECTED,
          "invalid port is rejected");
    check(xbox_InputGetState(0, NULL) == ERROR_DEVICE_NOT_CONNECTED,
          "null state is rejected");
    key(SDLK_RETURN, 1); key(SDLK_z, 1); key(SDLK_KP_8, 1);
    DWORD result = xbox_InputGetState(0, &state);
    if (keyboard) {
        check(result == ERROR_SUCCESS && (state.Gamepad.wButtons & XBOX_GAMEPAD_START) &&
              state.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255 && state.Gamepad.sThumbLY == 32767,
              "SDL key events reach the Xbox pad, with analog pressure and axes");
        DWORD packet = state.dwPacketNumber;
        key(SDLK_z, 0);
        xbox_InputGetState(0, &state);
        check(state.dwPacketNumber != packet && state.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 0,
              "key release advances the packet and releases the button");
        key(SDLK_LSHIFT, 1); key(SDLK_RSHIFT, 1); key(SDLK_LSHIFT, 0);
        xbox_InputGetState(0, &state);
        check(state.Gamepad.wButtons & XBOX_GAMEPAD_LEFT_THUMB,
              "releasing one modifier keeps its other side held");
        SDL_Event ev = {0}; ev.type = SDL_WINDOWEVENT; ev.window.event = SDL_WINDOWEVENT_FOCUS_LOST;
        xbox_InputSdlEvent(&ev);
        xbox_InputGetState(0, &state);
        check(state.Gamepad.wButtons == 0 && state.Gamepad.sThumbLY == 0,
              "losing window focus releases held controls");
        check(xbox_InputIsConnected(0) && xbox_InputGetCapabilities(0, 0, &caps) == ERROR_SUCCESS,
              "keyboard advertises a controller consistently");
        /* PC Controls reads host key state when capturing a new binding. */
        extern int xbox_FramebufferKeyDown(int vk);
        key(SDLK_F12, 1); key(SDLK_KP_0, 1); key(SDLK_SEMICOLON, 1);
        key(SDLK_DELETE, 1);
        check(xbox_FramebufferKeyDown(VK_F12) && xbox_FramebufferKeyDown(VK_NUMPAD0) &&
              xbox_FramebufferKeyDown(VK_OEM_1) && xbox_FramebufferKeyDown(VK_DELETE),
              "function, numpad, punctuation and navigation keys can be rebound");
        key(SDLK_F12, 0); key(SDLK_KP_0, 0); key(SDLK_SEMICOLON, 0);
        key(SDLK_DELETE, 0);
        check(!xbox_FramebufferKeyDown(VK_F12) && !xbox_FramebufferKeyDown(VK_NUMPAD0) &&
              !xbox_FramebufferKeyDown(VK_OEM_1) && !xbox_FramebufferKeyDown(VK_DELETE),
              "rebindable keys release their host state");
    } else {
        check(result == ERROR_DEVICE_NOT_CONNECTED && !xbox_InputIsConnected(0),
              "disabled keyboard does not create a controller");
    }
    check(xbox_InputGetState(1, &state) == ERROR_DEVICE_NOT_CONNECTED,
          "keyboard only supplies player one");

    int device = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER,
        SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0);
    check(device >= 0, "virtual host controller attached after input initialization");
    if (device >= 0) {
        SDL_Joystick *joystick = SDL_JoystickOpen(device);
        check(joystick != NULL, "virtual host controller opened");
        if (joystick) {
            SDL_JoystickSetVirtualButton(joystick, SDL_CONTROLLER_BUTTON_B, 1);
            SDL_JoystickUpdate();
            key(SDLK_z, 1);
            result = xbox_InputGetState(0, &state);
            check(result == ERROR_SUCCESS && state.Gamepad.bAnalogButtons[XBOX_BUTTON_B] == 255 &&
                  state.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == (keyboard ? 255 : 0),
                  "hotplugged controller works and merges the enabled keyboard");
            check(xbox_InputGetState(1, &state) == ERROR_DEVICE_NOT_CONNECTED,
                  "repeated discovery does not duplicate a host controller");
            SDL_JoystickDetachVirtual(device);
            SDL_JoystickUpdate();
            result = xbox_InputGetState(0, &state);
            check(keyboard ? result == ERROR_SUCCESS && state.Gamepad.bAnalogButtons[XBOX_BUTTON_B] == 0
                           : result == ERROR_DEVICE_NOT_CONNECTED,
                  "unplug removes stale host button state");
            SDL_JoystickClose(joystick);
        }
    }
    xbox_InputSetMainPump(0);
    check(!xbox_InputAnyOpen(), "detached controller is closed");
    SDL_Quit();
    return failures ? 1 : 0;
}
