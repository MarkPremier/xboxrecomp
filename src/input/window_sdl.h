#ifndef XBOX_WINDOW_SDL_H
#define XBOX_WINDOW_SDL_H
#include <SDL.h>
#include <stdint.h>

/* SDL window/cursor calls belong to the host event thread. Guest threads
 * publish requests and read snapshots through the framebuffer interface. */
void xbox_InputSdlSetWindow(SDL_Window *window);
void xbox_InputSdlApplyWindow(void);
void xbox_InputSdlWindowEvent(const SDL_Event *event);
void xbox_InputSdlMenuMode(int on);
void xbox_FramebufferSetFullscreen(int on);
int xbox_FramebufferFullscreen(void);
void xbox_FramebufferSetWindowAspect(float aspect);
void xbox_FramebufferSetMenuPointer(int on);
int xbox_FramebufferMenuPointer(void);
void xbox_FramebufferHidePointer(void);
int xbox_FramebufferPointer(int *x, int *y, int *width, int *height);
void xbox_FramebufferSetCursorImage(const uint32_t *bgra, int width, int height, int hot_x, int hot_y);
#endif
