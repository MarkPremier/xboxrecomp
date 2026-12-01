#include "input_sdl.h"
#include "window_sdl.h"
#include "xinput_xbox.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stddef.h>
#include <stdio.h>

ptrdiff_t xbox_GetMemoryOffset(void) { return 0; }
extern int xbox_FramebufferMouseClicks(int which);
extern int xbox_FramebufferMouseWheel(void);
extern int xbox_FramebufferMouseButton(int which);
extern void xbox_KbmPulse(const char *target, int ms);

static int request_from_guest(void *unused)
{
    (void)unused;
    xbox_FramebufferSetFullscreen(1);
    xbox_FramebufferSetWindowAspect(16.0f / 9);
    return 0;
}

int main(void)
{
    assert(SDL_Init(SDL_INIT_VIDEO) == 0);
    SDL_Window *win = SDL_CreateWindow("window test", 0, 0, 640, 480, SDL_WINDOW_RESIZABLE);
    assert(win);
    xbox_InputSdlSetWindow(win);
    SDL_Thread *guest = SDL_CreateThread(request_from_guest, "guest", NULL);
    assert(guest);
    SDL_WaitThread(guest, NULL);
    assert(!(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN));
    xbox_InputSdlApplyWindow();
    assert(xbox_FramebufferFullscreen() && (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN));
    SDL_Event ev = {0};
    ev.type = SDL_KEYDOWN; ev.key.keysym.sym = SDLK_RETURN; ev.key.keysym.mod = KMOD_ALT;
    xbox_InputSdlEvent(&ev);
    xbox_InputSdlApplyWindow();
    assert(!xbox_FramebufferFullscreen());
    int w, h;
    SDL_GetWindowSize(win, &w, &h);
    assert(w * 9 - h * 16 >= -9 && w * 9 - h * 16 <= 9);
    puts("PASS: guest fullscreen requests, Alt+Enter restore and deferred widescreen resize");
    xbox_FramebufferSetWindowAspect(4.0f / 3);
    xbox_InputSdlApplyWindow();
    SDL_GetWindowSize(win, &w, &h);
    assert(w * 3 - h * 4 >= -3 && w * 3 - h * 4 <= 3);

    xbox_FramebufferSetMenuPointer(1);
    xbox_InputSdlApplyWindow();
    ev = (SDL_Event){0}; ev.type = SDL_MOUSEMOTION; ev.motion.x = 123; ev.motion.y = 234;
    xbox_InputSdlEvent(&ev);
    int x, y, width, height;
    assert(xbox_FramebufferPointer(&x, &y, &width, &height));
    assert(x == 123 && y == 234 && width == w && height == h);
    ev.type = SDL_MOUSEBUTTONDOWN; ev.button.button = SDL_BUTTON_LEFT;
    ev.button.x = 123; ev.button.y = 234;
    xbox_InputSdlEvent(&ev);
    assert(xbox_FramebufferMouseButton(0) && xbox_FramebufferMouseClicks(0) == 1);
    assert(!SDL_GetRelativeMouseMode());
    ev = (SDL_Event){0}; ev.type = SDL_MOUSEWHEEL; ev.wheel.y = -2;
    xbox_InputSdlEvent(&ev);
    assert(xbox_FramebufferMouseWheel() == -2);
    puts("PASS: menu coordinates, uncaptured clicks and wheel reach the shared menu");
    xbox_InputInit(); xbox_InputSetMainPump(1);
    XBOX_INPUT_STATE state;
    xbox_KbmPulse("A", 100);
    assert(xbox_InputGetState(0, &state) == ERROR_SUCCESS);
    assert(state.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255);
    SDL_Delay(120);
    assert(xbox_InputGetState(0, &state) == ERROR_SUCCESS);
    assert(state.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 0);
    xbox_InputSetMainPump(0);
    puts("PASS: synthetic menu click holds A for its pulse, then releases on 64-bit Linux");
    xbox_FramebufferHidePointer(); xbox_InputSdlApplyWindow();
    assert(SDL_ShowCursor(SDL_QUERY) == SDL_DISABLE);
    ev = (SDL_Event){0}; ev.type = SDL_MOUSEMOTION; ev.motion.x = 124; ev.motion.y = 235;
    xbox_InputSdlEvent(&ev); xbox_InputSdlApplyWindow();
    assert(SDL_ShowCursor(SDL_QUERY) == SDL_ENABLE);
    ev = (SDL_Event){0}; ev.type = SDL_WINDOWEVENT; ev.window.event = SDL_WINDOWEVENT_FOCUS_LOST;
    xbox_InputSdlEvent(&ev);
    assert(!xbox_FramebufferPointer(&x, &y, &width, &height));
    assert(!xbox_FramebufferMouseButton(0));
    xbox_FramebufferSetMenuPointer(0); xbox_InputSdlApplyWindow();
    assert(!xbox_FramebufferMouseClicks(0) && !xbox_FramebufferMouseWheel());
    puts("PASS: keyboard hides the cursor, motion shows it, focus loss clears pointer and held clicks");
    xbox_InputSdlSetWindow(NULL);
    SDL_DestroyWindow(win); SDL_Quit();
    return 0;
}
