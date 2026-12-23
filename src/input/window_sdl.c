/* Shared SDL window controls. The game and menu run on a guest thread;
 * window, relative mouse and cursor operations stay on the SDL thread. */
#include "window_sdl.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static SDL_Window *s_window;       /* event thread only */
static SDL_Cursor *s_cursor;
static SDL_atomic_t s_fullscreen, s_fullscreen_request = {-1};
static SDL_atomic_t s_aspect, s_fit, s_menu, s_hidden;
static int s_applied_menu;
static SDL_SpinLock s_lock;
static int s_x, s_y, s_width, s_height, s_inside;
static uint32_t *s_cursor_pixels;
static int s_cursor_width, s_cursor_height, s_hot_x, s_hot_y;

void xbox_FramebufferSetFullscreen(int on) { SDL_AtomicSet(&s_fullscreen_request, on != 0); }
int xbox_FramebufferFullscreen(void) { return SDL_AtomicGet(&s_fullscreen); }
void xbox_FramebufferSetWindowAspect(float aspect)
{
    if (!(aspect > 0 && aspect <= 16)) return;
    SDL_AtomicSet(&s_aspect, (int)(aspect * 10000 + 0.5f));
    SDL_AtomicSet(&s_fit, 1);
}
void xbox_FramebufferSetMenuPointer(int on) { SDL_AtomicSet(&s_menu, on != 0); }
int xbox_FramebufferMenuPointer(void) { return SDL_AtomicGet(&s_menu); }
void xbox_FramebufferHidePointer(void) { SDL_AtomicSet(&s_hidden, 1); }

int xbox_FramebufferPointer(int *x, int *y, int *width, int *height)
{
    int valid;
    SDL_AtomicLock(&s_lock);
    valid = s_inside && s_width > 0 && s_height > 0;
    *x = s_x; *y = s_y; *width = s_width; *height = s_height;
    SDL_AtomicUnlock(&s_lock);
    return valid && xbox_FramebufferMenuPointer();
}

void xbox_FramebufferSetCursorImage(const uint32_t *pixels, int width, int height, int hot_x, int hot_y)
{
    uint32_t *copy, *old;
    if (!pixels || width <= 0 || height <= 0 || width > 1024 || height > 1024) return;
    copy = malloc((size_t)width * height * 4);
    if (!copy) return;
    memcpy(copy, pixels, (size_t)width * height * 4);
    SDL_AtomicLock(&s_lock);
    old = s_cursor_pixels;
    s_cursor_pixels = copy;
    s_cursor_width = width; s_cursor_height = height;
    s_hot_x = hot_x; s_hot_y = hot_y;
    SDL_AtomicUnlock(&s_lock);
    free(old);
}

void xbox_InputSdlSetWindow(SDL_Window *window)
{
    s_window = window;
    SDL_AtomicSet(&s_fullscreen, window && (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
    SDL_AtomicLock(&s_lock);
    s_inside = 0;
    s_width = s_height = 0;
    SDL_AtomicUnlock(&s_lock);
    if (!window) {
        SDL_SetCursor(SDL_GetDefaultCursor());
        SDL_FreeCursor(s_cursor);
        s_cursor = NULL;
        SDL_AtomicLock(&s_lock);
        free(s_cursor_pixels);
        s_cursor_pixels = NULL;
        SDL_AtomicUnlock(&s_lock);
        SDL_AtomicSet(&s_fullscreen_request, -1);
        SDL_AtomicSet(&s_menu, 0);
        s_applied_menu = 0;
    }
}

static void fit_window(void)
{
    SDL_Rect work;
    int w, h, top = 0, left = 0, bottom = 0, right = 0;
    float aspect = SDL_AtomicGet(&s_aspect) / 10000.0f;
    if (!aspect || (SDL_GetWindowFlags(s_window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED))) return;
    SDL_GetWindowSize(s_window, &w, &h);
    w = (int)(h * aspect + 0.5f);
    if (SDL_GetDisplayUsableBounds(SDL_GetWindowDisplayIndex(s_window), &work) == 0) {
        SDL_GetWindowBordersSize(s_window, &top, &left, &bottom, &right);
        int max_w = work.w - left - right, max_h = work.h - top - bottom;
        if (max_w > 0 && max_h > 0) {
            if (w > max_w) { w = max_w; h = (int)(w / aspect + 0.5f); }
            if (h > max_h) { h = max_h; w = (int)(h * aspect + 0.5f); }
        }
    }
    if (w > 0 && h > 0) SDL_SetWindowSize(s_window, w, h);
}

void xbox_InputSdlApplyWindow(void)
{
    int request, menu, w, h;
    uint32_t *pixels;
    int width, height, hot_x, hot_y;
    if (!s_window) return;
    request = SDL_AtomicSet(&s_fullscreen_request, -1);
    if (request >= 0) {
        if (SDL_SetWindowFullscreen(s_window, request ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0) != 0)
            fprintf(stderr, "[FBWIN] fullscreen change failed: %s\n", SDL_GetError());
        SDL_AtomicSet(&s_fullscreen, (SDL_GetWindowFlags(s_window) & SDL_WINDOW_FULLSCREEN) != 0);
        if (!xbox_FramebufferFullscreen()) SDL_AtomicSet(&s_fit, 1);
    }
    if (SDL_AtomicSet(&s_fit, 0)) fit_window();
    menu = xbox_FramebufferMenuPointer();
    if (menu != s_applied_menu) {
        xbox_InputSdlMenuMode(menu);
        SDL_AtomicSet(&s_hidden, 0);
        s_applied_menu = menu;
    }
    SDL_GetWindowSize(s_window, &w, &h);
    SDL_AtomicLock(&s_lock);
    s_width = w; s_height = h;
    pixels = s_cursor_pixels; s_cursor_pixels = NULL;
    width = s_cursor_width; height = s_cursor_height;
    hot_x = s_hot_x; hot_y = s_hot_y;
    SDL_AtomicUnlock(&s_lock);
    if (pixels) {
        SDL_Surface *source = SDL_CreateRGBSurfaceWithFormatFrom(pixels, width, height, 32,
                                                               width * 4, SDL_PIXELFORMAT_ARGB8888);
        SDL_Surface *scaled = SDL_CreateRGBSurfaceWithFormat(0, 32, 32, 32, SDL_PIXELFORMAT_ARGB8888);
        SDL_Cursor *cursor = NULL;
        if (source && scaled) {
            SDL_SetSurfaceBlendMode(source, SDL_BLENDMODE_NONE);
            if (SDL_BlitScaled(source, NULL, scaled, NULL) == 0)
                cursor = SDL_CreateColorCursor(scaled, SDL_clamp(hot_x * 32 / width, 0, 31),
                                               SDL_clamp(hot_y * 32 / height, 0, 31));
        }
        SDL_FreeSurface(source); SDL_FreeSurface(scaled); free(pixels);
        if (cursor) {
            SDL_SetCursor(cursor);
            SDL_FreeCursor(s_cursor);
            s_cursor = cursor;
        }
    }
    if (!SDL_GetRelativeMouseMode()) SDL_ShowCursor(menu && SDL_AtomicGet(&s_hidden) ? SDL_DISABLE : SDL_ENABLE);
}

void xbox_InputSdlWindowEvent(const SDL_Event *event)
{
    if (event->type == SDL_KEYDOWN && !event->key.repeat &&
            event->key.keysym.sym == SDLK_RETURN && (event->key.keysym.mod & KMOD_ALT)) {
        int pending = SDL_AtomicGet(&s_fullscreen_request);
        xbox_FramebufferSetFullscreen(!(pending >= 0 ? pending : xbox_FramebufferFullscreen()));
    }
    if (event->type == SDL_MOUSEMOTION || event->type == SDL_MOUSEBUTTONDOWN) {
        SDL_AtomicLock(&s_lock);
        s_x = event->type == SDL_MOUSEMOTION ? event->motion.x : event->button.x;
        s_y = event->type == SDL_MOUSEMOTION ? event->motion.y : event->button.y;
        s_inside = 1;
        SDL_AtomicUnlock(&s_lock);
        SDL_AtomicSet(&s_hidden, 0);
    }
    if (event->type == SDL_WINDOWEVENT) {
        if (event->window.event == SDL_WINDOWEVENT_LEAVE || event->window.event == SDL_WINDOWEVENT_FOCUS_LOST ||
                event->window.event == SDL_WINDOWEVENT_HIDDEN || event->window.event == SDL_WINDOWEVENT_MINIMIZED) {
            SDL_AtomicLock(&s_lock);
            s_inside = 0;
            SDL_AtomicUnlock(&s_lock);
        }
        if (event->window.event == SDL_WINDOWEVENT_RESTORED) SDL_AtomicSet(&s_fit, 1);
    }
}
