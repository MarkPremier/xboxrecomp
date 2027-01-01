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
#include <stdlib.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <stddef.h>

#include "keyboard_pad.h"

/* ======================================================================== */
#if defined(_WIN32)
/* ====================  XInput backend  ================================== */
/* ======================================================================== */

#include <xinput.h>
#pragma comment(lib, "xinput.lib")
#include "hid_pads.h"

/* The host slots HID pads (hid_pads.c) stand in, beside XInput's 0-3: this
 * plus the pad's place (0-3). */
#define HIDPAD_SLOT 0x100u

static LONG g_reported_slot[XBOX_MAX_CONTROLLERS] = { -1, -1, -1, -1 };
static int g_host_slot = -1;
static unsigned g_button_map[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
static unsigned g_button_threshold = 30, g_deadzone[2], g_axis_flags;
static const char *const g_button_names[16] = {
    "UP","DOWN","LEFT","RIGHT","START","BACK","LCLICK","RCLICK",
    "A","B","X","Y","BLACK","WHITE","LT","RT"
};
static const char *const g_source_names[17] = {
    "UP","DOWN","LEFT","RIGHT","START","BACK","LCLICK","RCLICK",
    "A","B","X","Y","LB","RB","LT","RT","NONE"
};

static void input_config_error(const char *name, const char *value)
{
    fprintf(stderr, "[XINPUT] invalid %s: '%s'; input configuration rejected\n", name, value);
    exit(EXIT_FAILURE);
}

static unsigned input_number(const char *name, unsigned maximum, unsigned fallback)
{
    const char *value = getenv(name);
    if (!value) return fallback;
    char *end;
    unsigned long number = strtoul(value, &end, 10);
    if (*value < '0' || *value > '9' || *end || number > maximum)
        input_config_error(name, value);
    return (unsigned)number;
}

static void input_configure(void)
{
    const char *slot = getenv("RECOMP_XINPUT_SLOT");
    g_host_slot = -1;
    if (slot && _stricmp(slot, "auto"))
        g_host_slot = (int)input_number("RECOMP_XINPUT_SLOT", 3, 0);
    g_button_threshold = input_number("RECOMP_INPUT_THRESHOLD", 254, 30);
    g_deadzone[0] = input_number("RECOMP_INPUT_DEADZONE_LEFT", 32767, 0);
    g_deadzone[1] = input_number("RECOMP_INPUT_DEADZONE_RIGHT", 32767, 0);
    g_axis_flags = input_number("RECOMP_INPUT_AXES", 31, 0);
    for (unsigned i = 0; i < 16; i++) g_button_map[i] = i;
    const char *mapping = getenv("RECOMP_INPUT_MAP");
    if (mapping) {
        char buffer[1024], *context;
        unsigned seen = 0;
        size_t length = strlen(mapping);
        if (!length || length >= sizeof(buffer) || mapping[0] == ',' ||
            mapping[length - 1] == ',' || strstr(mapping, ",,"))
            input_config_error("RECOMP_INPUT_MAP", mapping);
        memcpy(buffer, mapping, length + 1);
        char *entry = strtok_s(buffer, ",", &context);
        while (entry) {
            char *source = strchr(entry, '=');
            if (!source) input_config_error("RECOMP_INPUT_MAP", mapping);
            *source++ = '\0';
            unsigned target = 0, host = 0;
            while (target < 16 && _stricmp(entry, g_button_names[target])) target++;
            while (host < 17 && _stricmp(source, g_source_names[host])) host++;
            if (target == 16 || host == 17 || (seen & (1u << target)))
                input_config_error("RECOMP_INPUT_MAP", mapping);
            seen |= 1u << target;
            g_button_map[target] = host;
            entry = strtok_s(NULL, ",", &context);
        }
    }
    fprintf(stderr, "[XINPUT] profile: slot=%d (-1=auto) threshold=%u deadzones=%u/%u axes=%u\n",
            g_host_slot, g_button_threshold, g_deadzone[0], g_deadzone[1], g_axis_flags);
}

static BYTE source_pressure(const XINPUT_GAMEPAD *pad, unsigned source)
{
    static const WORD masks[14] = {
        XINPUT_GAMEPAD_DPAD_UP, XINPUT_GAMEPAD_DPAD_DOWN,
        XINPUT_GAMEPAD_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_RIGHT,
        XINPUT_GAMEPAD_START, XINPUT_GAMEPAD_BACK,
        XINPUT_GAMEPAD_LEFT_THUMB, XINPUT_GAMEPAD_RIGHT_THUMB,
        XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y,
        XINPUT_GAMEPAD_LEFT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER
    };
    if (source < 14) return (pad->wButtons & masks[source]) ? 255 : 0;
    if (source == 14) return pad->bLeftTrigger;
    if (source == 15) return pad->bRightTrigger;
    return 0;
}

static SHORT mapped_axis(SHORT value, unsigned flag)
{
    int axis = (g_axis_flags & flag) ? -(int)value : (int)value;
    return (SHORT)(axis > 32767 ? 32767 : axis);
}

static void map_stick(SHORT x, SHORT y, unsigned stick, SHORT *out_x, SHORT *out_y)
{
    int64_t radius = (int64_t)x * x + (int64_t)y * y;
    if (radius <= (int64_t)g_deadzone[stick] * g_deadzone[stick])
        x = y = 0;
    *out_x = mapped_axis(x, 2u << (stick * 2));
    *out_y = mapped_axis(y, 4u << (stick * 2));
}

#endif /* _WIN32 */

/* The keyboard-and-mouse scheme below is shared by both backends: the
 * XInput one and the SDL2 one merge it onto port 0 the same way. */

/* ---- keyboard + mouse (RECOMP_KBM) ---------------------------------------
 *
 * A playing control scheme rather than the RECOMP_KEYBOARD bring-up probe:
 * WASD moves, the mouse aims, and the triggers land on the mouse buttons.
 * Enabled by RECOMP_KBM (set by the game's --kbm flag), port 0 only, and
 * merged on top of a pad like the probe so a controller keeps working.
 *
 * Mouse movement is read as a per-frame velocity: the right stick deflects in
 * proportion to how far the mouse moved since the last poll and centres the
 * moment it stops, which is how a stick-driven camera expects to be steered.
 * The window clips and recentres the cursor while this is on (see
 * xbox_FramebufferMouseCapture), so motion never runs into a screen edge.
 */
extern int xbox_FramebufferMouseDelta(int *dx, int *dy);
extern int xbox_FramebufferMouseButton(int which);
extern int xbox_FramebufferMouseWheel(void);
extern int xbox_FramebufferMenuPointer(void);

static BOOL kbm_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_KBM");
        on = (v && *v && *v != '0') ? 1 : 0;
    }
    return on ? TRUE : FALSE;
}

static BOOL overlay_enabled(void)
{
    return kbm_enabled() || keyboard_enabled();
}

static unsigned kbm_number(const char *name, unsigned maximum, unsigned fallback)
{
    const char *value = getenv(name);
    char *end;
    unsigned long number;
    if (!value || !*value) return fallback;
    number = strtoul(value, &end, 10);
    if (*end || number > maximum) return fallback;
    return (unsigned)number;
}

static SHORT kbm_clamp(long v)
{
    if (v > 32767) return 32767;
    if (v < -32767) return -32767;
    return (SHORT)v;
}

/* Expand a right-stick deflection through the guest's own deadzone.
 *
 * XReadGamepad (0x001B99C0) does, per axis: n = (|axis| - D) * S, and zero
 * when (|axis| - D) <= 0, with D a float at 0x3A947C (7696.0 here) and
 * S = 1/(32767 - D). So any axis below D is silently swallowed -- which is
 * what made precise aiming impossible: a slow move produced a stick value
 * under 7696 and the guest saw nothing.
 *
 * Emitting D + (|v|/32767)*(32767-D) cancels to an effective deflection of
 * exactly |v|/32767 after the guest's subtraction: linear, with no floor
 * step. v == 0 must stay 0, or the decaying tail would hold the axis just
 * above D and the camera would never stop. */
static SHORT kbm_deadzone_expand(float v, unsigned deadzone)
{
    float span = 32767.0f - (float)deadzone;
    float mag, out;
    if (v == 0.0f || span <= 0.0f) return kbm_clamp((long)v);
    mag = v < 0.0f ? -v : v;
    if (mag > 32767.0f) mag = 32767.0f;
    out = (float)deadzone + mag * (span / 32767.0f);
    return kbm_clamp((long)(v < 0.0f ? -out : out));
}

/* ---- direct camera look (RECOMP_KBM_LOOK_DIRECT) -------------------------
 *
 * The right stick's turn rate is capped by the game, so once the ball pins at
 * full deflection the camera stops speeding up however fast the mouse moves.
 * This bypasses the stick for look: each poll it adds the mouse delta straight
 * to the local camera's yaw/pitch fields.
 *
 * The camera is gameMultiplayer_GetFirstLocalCamera (0x00130C90):
 *   holder = *0x439DE8; camera = *(holder + 4)        (0 if no local player)
 * The live angles are tSimCamera yaw at +0x11C and pitch at +0x114, both in
 * degrees (tSimCamera::UpdateYaw 0x00057560 / UpdatePitch 0x00055450 drive
 * them; traced 0..360 and about -27..-4). tSimCamera::SetYaw/SetPitch
 * (0x000715E0/0x000715C0) instead write the desired aim at +0x20C/+0x204, and
 * the walk/aim path lerps the live angles toward a look target reached through
 * *(camera+0x188)+0x14/+0x10 -- so that target is turned too, or the lerp
 * pulls the camera straight back.
 *
 * Guest memory is a host mapping at va + xbox_GetMemoryOffset(); this runs on
 * the guest thread inside XInputGetState, the same thread the generated code
 * uses, so a plain volatile access matches it. */
extern ptrdiff_t xbox_GetMemoryOffset(void);

/* A plausible guest VA: below the device aperture and above the null page.
 * Camera-relative pointers (camera+0x188) are uninitialised (0xCCCCCCCC) while
 * the camera is being built on a load screen, so every deref is guarded. */
static int kbm_valid(uint32_t va)
{
    return va >= 0x00010000u && va < 0x80000000u;
}

static uint32_t kbm_u32(uint32_t va)
{
    return *(volatile uint32_t *)((uintptr_t)va + (uintptr_t)xbox_GetMemoryOffset());
}

static uint32_t kbm_camera(void)
{
    uint32_t holder = kbm_u32(0x439DE8u);
    uint32_t camera;
    if (!kbm_valid(holder)) return 0;
    camera = kbm_u32(holder + 4u);
    return kbm_valid(camera) ? camera : 0;
}

static float kbm_camf(uint32_t camera, uint32_t offset)
{
    return *(volatile float *)((uintptr_t)(camera + offset)
                               + (uintptr_t)xbox_GetMemoryOffset());
}

static void kbm_cam_setf(uint32_t camera, uint32_t offset, float v)
{
    *(volatile float *)((uintptr_t)(camera + offset)
                        + (uintptr_t)xbox_GetMemoryOffset()) = v;
}

/* Face/triggers, matching what the build actually does (not what the docs
 * guess): A is jump, B is use, X is melee, LT is crouch. So jump is on Space,
 * melee on F, crouch on Control. A pad is expected to be the primary device,
 * so this is the "there is no pad" scheme. Y is the right mouse button; left
 * stick click is R; right stick click is the middle mouse button; the wheel
 * steps the d-pad.
 *
 * Every pad input takes up to three keys or mouse inputs. Override any of
 * them with
 *   RECOMP_KBM_MAP="A=Space|Return,RT=MouseL,Y=WheelUp|Q,BACK=None"
 * Key names: a letter or digit, Space Return Tab Escape Back Shift Control
 * Alt Up Down Left Right, MouseL MouseR MouseM Mouse4 Mouse5 WheelUp
 * WheelDown, or None. A listed target loses its default keys. MOVE_UP,
 * MOVE_DOWN, MOVE_LEFT and MOVE_RIGHT push the left stick all the way; a
 * title can rebind any target while it runs (xbox_KbmSetBinding). */
#define KBM_MOUSE_L    0x101
#define KBM_MOUSE_R    0x102
#define KBM_MOUSE_M    0x103
#define KBM_WHEEL_UP   0x104
#define KBM_WHEEL_DOWN 0x105
#define KBM_MOUSE_4    0x106
#define KBM_MOUSE_5    0x107

enum { KB_A, KB_B, KB_X, KB_Y, KB_BLACK, KB_WHITE, KB_LT, KB_RT, KB_START, KB_BACK,
       KB_LTHUMB, KB_RTHUMB, KB_UP, KB_DOWN, KB_LEFT, KB_RIGHT,
       KB_MOVE_UP, KB_MOVE_DOWN, KB_MOVE_LEFT, KB_MOVE_RIGHT, KB_COUNT };

struct kbm_bind { const char *name; int vk[3]; };
static struct kbm_bind kbm_binds[KB_COUNT] = {
    { "A", { VK_SPACE } }, { "B", { 'E' } }, { "X", { 'F' } }, { "Y", { KBM_MOUSE_R } },
    { "BLACK", { VK_SHIFT } }, { "WHITE", { 'G' } }, { "LT", { VK_CONTROL } },
    { "RT", { KBM_MOUSE_L } }, { "START", { VK_TAB } }, { "BACK", { VK_ESCAPE, VK_BACK } },
    { "LTHUMB", { 'R' } }, { "RTHUMB", { KBM_MOUSE_M } },
    { "UP", { VK_UP, '1', KBM_WHEEL_UP } }, { "DOWN", { VK_DOWN, '2', KBM_WHEEL_DOWN } },
    { "LEFT", { VK_LEFT, '3' } }, { "RIGHT", { VK_RIGHT, '4' } },
    { "MOVE_UP", { 'W' } }, { "MOVE_DOWN", { 'S' } }, { "MOVE_LEFT", { 'A' } }, { "MOVE_RIGHT", { 'D' } },
};

static int kbm_vk_name(const char *name)
{
    static const struct { const char *name; int vk; } names[] = {
        { "Return", VK_RETURN }, { "Enter", VK_RETURN }, { "Space", VK_SPACE },
        { "Tab", VK_TAB }, { "Escape", VK_ESCAPE }, { "Back", VK_BACK },
        { "Shift", VK_SHIFT }, { "Control", VK_CONTROL }, { "Alt", VK_MENU },
        { "Up", VK_UP }, { "Down", VK_DOWN }, { "Left", VK_LEFT }, { "Right", VK_RIGHT },
        { "MouseL", KBM_MOUSE_L }, { "MouseR", KBM_MOUSE_R }, { "MouseM", KBM_MOUSE_M },
        { "Mouse4", KBM_MOUSE_4 }, { "Mouse5", KBM_MOUSE_5 },
        { "WheelUp", KBM_WHEEL_UP }, { "WheelDown", KBM_WHEEL_DOWN },
    };
    unsigned i;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strcmp(name, names[i].name)) return names[i].vk;
    if (name[0] && !name[1])
        return (unsigned char)toupper((unsigned char)name[0]);
    return 0;
}

/* Menu bindings: RECOMP_KBM_MENU_MAP, in RECOMP_KBM_MAP's form, gives the
 * targets it lists other keys while the title says it is in a menu
 * (xbox_KbmSetMenuMode) -- Escape as Back there and as Start in play, say. A
 * change waits until every key either set names for those targets is up, so
 * the Escape that opened a menu is not also its Back. Mode 2 is a menu that
 * START closes and B does nothing in (a pause menu's first page): the keys for
 * B press START there, as do START's own from either set. */
static struct kbm_bind kbm_menu_binds[KB_COUNT];
static int kbm_menu_listed[KB_COUNT];
static volatile LONG kbm_menu_requested;
static int kbm_menu_active;

void xbox_KbmSetMenuMode(int mode)
{
    InterlockedExchange(&kbm_menu_requested, mode == 2 ? 2 : mode != 0);
}

/* Raw mouse look: the title reads xbox_FramebufferMouseDelta itself (turning
 * the camera by the counts, not at a stick's rate), so the mouse no longer
 * moves the right stick. */
static volatile LONG kbm_raw_mouse;

void xbox_KbmSetRawMouse(int on)
{
    InterlockedExchange(&kbm_raw_mouse, on != 0);
}

/* The mouse as a stick moves it by the counts since the last poll, so its
 * speed is the polls': one that polls more often than its settings were made
 * for says over how many polls to gather counts. */
static volatile LONG kbm_mouse_polls = 1;

void xbox_KbmSetMousePolls(int polls)
{
    InterlockedExchange(&kbm_mouse_polls, polls < 1 ? 1 : polls);
}

/* A title's own presses (a menu pointer's click, say): `target` (a
 * RECOMP_KBM_MAP name) reads as held for `ms` from now. Any thread. */
static volatile LONG kbm_pulse_until[KB_COUNT];

void xbox_KbmPulse(const char *target, int ms)
{
    unsigned i;
    for (i = 0; i < KB_COUNT; i++)
        if (!strcmp(kbm_binds[i].name, target))
            InterlockedExchange(&kbm_pulse_until[i], (LONG)(GetTickCount() + (DWORD)ms));
}

/* A title's own rebinding (a controls page): `target`'s keys are now these
 * (virtual-key codes, or the mouse codes 0x101 left, 0x102 right, 0x103
 * middle, 0x104 wheel up, 0x105 wheel down, 0x106 and 0x107 the side
 * buttons), up to three; none unbinds it. Any thread. */
static void kbm_load_map(void);

void xbox_KbmSetBinding(const char *target, const int *keys, int count)
{
    unsigned i;
    int k;
    /* Load environment defaults before a title applies saved bindings. The
     * first input poll must not overwrite them later. INIT_ONCE also covers
     * a settings thread racing that first poll. */
    kbm_load_map();
    for (i = 0; i < KB_COUNT; i++)
        if (!strcmp(kbm_binds[i].name, target))
            for (k = 0; k < 3; k++)
                InterlockedExchange((volatile LONG *)&kbm_binds[i].vk[k], k < count ? keys[k] : 0);
}

/* While a title waits for a key to bind, nothing the keyboard or mouse does
 * reaches it as a pad (a real pad still does). */
static volatile LONG kbm_capture;

void xbox_KbmSetCapture(int on)
{
    InterlockedExchange(&kbm_capture, on != 0);
}

/* While a menu has the pointer (xbox_FramebufferSetMenuPointer) the mouse is
 * the title's: its buttons press no target -- nor do they after, until let go,
 * so the click that leaves a menu does not fire -- and the wheel neither walks
 * the left stick nor latches WheelUp/WheelDown but is read by
 * xbox_KbmMenuWheel: notches since the last call, up positive. */
static volatile LONG kbm_menu_wheel;

int xbox_KbmMenuWheel(void)
{
    return (int)InterlockedExchange(&kbm_menu_wheel, 0);
}

static void kbm_parse_map(const char *variable, struct kbm_bind *binds, int *listed)
{
    char *spec = getenv(variable);
    char *tok, *save = NULL;
    if (!spec || !*spec) return;
    spec = strdup(spec);
    for (tok = strtok_s(spec, ",", &save); tok; tok = strtok_s(NULL, ",", &save)) {
        char *eq = strchr(tok, '='), *key, *save_key = NULL;
        unsigned i, n = 0;
        int vk[3] = { 0, 0, 0 };
        if (!eq) continue;
        *eq = '\0';
        for (key = strtok_s(eq + 1, "|", &save_key); key && n < 3;
             key = strtok_s(NULL, "|", &save_key)) {
            if (!strcmp(key, "None")) continue;
            if ((vk[n] = kbm_vk_name(key)) != 0) n++;
            else fprintf(stderr, "[KBM] unknown key \"%s\" for %s\n", key, tok);
        }
        for (i = 0; i < KB_COUNT; i++)
            if (!strcmp(kbm_binds[i].name, tok)) {
                memcpy(binds[i].vk, vk, sizeof vk);
                if (listed) listed[i] = 1;
            }
    }
    free(spec);
}

static BOOL CALLBACK kbm_load_map_once(PINIT_ONCE once, PVOID parameter, PVOID *context)
{
    (void)once; (void)parameter; (void)context;
    kbm_parse_map("RECOMP_KBM_MAP", kbm_binds, NULL);
    kbm_parse_map("RECOMP_KBM_MENU_MAP", kbm_menu_binds, kbm_menu_listed);
    return TRUE;
}

static void kbm_load_map(void)
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, kbm_load_map_once, NULL, NULL);
}

/* A wheel notch is one poll, which the title's per-frame input barely sees,
 * so each direction reads as held for a beat after it. */
static DWORD kbm_wheel_up_until, kbm_wheel_down_until;

static BOOL kbm_mouse_button(int which)
{
    static int held_over[5];
    int down = xbox_FramebufferMouseButton(which);
    if (xbox_FramebufferMenuPointer()) held_over[which] = 1;
    else if (!down) held_over[which] = 0;
    return down && !held_over[which];
}

static BOOL kbm_input_down(int vk)
{
    switch (vk) {
    case 0:              return FALSE;
    case KBM_MOUSE_L:    return kbm_mouse_button(0);
    case KBM_MOUSE_R:    return kbm_mouse_button(1);
    case KBM_MOUSE_M:    return kbm_mouse_button(2);
    case KBM_MOUSE_4:    return kbm_mouse_button(3);
    case KBM_MOUSE_5:    return kbm_mouse_button(4);
    case KBM_WHEEL_UP:   return (int32_t)(GetTickCount() - kbm_wheel_up_until) < 0;
    case KBM_WHEEL_DOWN: return (int32_t)(GetTickCount() - kbm_wheel_down_until) < 0;
    default:             return key_down(vk);
    }
}

int xbox_KbmInputDown(int code)
{
    return !kbm_capture && !kbm_menu_requested && !kbm_menu_active && kbm_input_down(code);
}

/* The same in a menu too, but not while a key is being chosen. */
int xbox_KbmKeyDown(int code)
{
    return !kbm_capture && kbm_input_down(code);
}

static BOOL kbm_any_down(const int *vk)
{
    return kbm_input_down(vk[0]) || kbm_input_down(vk[1]) || kbm_input_down(vk[2]);
}

static BOOL kbm_down(int target)
{
    const int *vk = kbm_menu_active && kbm_menu_listed[target] ? kbm_menu_binds[target].vk : kbm_binds[target].vk;
    /* GetTickCount wraps at 32 bits; Linux's long is 64 bits. */
    if ((int32_t)(GetTickCount() - (DWORD)kbm_pulse_until[target]) < 0) return TRUE;
    if (kbm_menu_active == 2 && kbm_menu_listed[KB_B]) {
        if (target == KB_B) return FALSE;
        if (target == KB_START && (kbm_any_down(kbm_menu_binds[KB_B].vk) || kbm_any_down(kbm_binds[KB_START].vk))) return TRUE;
    }
    return kbm_any_down(vk);
}

/* Into or out of the menu bindings, once their keys are all up. */
static void kbm_follow_menu_mode(void)
{
    int target, k;
    if (kbm_menu_requested == kbm_menu_active) return;
    for (target = 0; target < KB_COUNT; target++)
        for (k = 0; kbm_menu_listed[target] && k < 3; k++)
            if (kbm_input_down(kbm_binds[target].vk[k]) || kbm_input_down(kbm_menu_binds[target].vk[k])) return;
    kbm_menu_active = kbm_menu_requested;
}

static void kbm_state(XBOX_INPUT_STATE *pState)
{
    static DWORD packet;
    static int configured;
    static unsigned deadzone, invert_y, maxdelta, stick_deadzone, sens, ratio;
    static unsigned look_direct, look_trace, wheel_move;
    static float look_gain, look_gain_y;
    static float dbg_last_pitch, dbg_last_yaw;
    static int dbg_have;
    /* Scroll -> left-stick alias (RECOMP_KBM_WHEEL_MOVE, default on). */
    static int wheel_dir;
    WORD b = 0;
    int dx, dy, wheel;

    if (!configured) {
        /* The right stick is just the mouse delta scaled straight through:
         * moving the mouse N counts deflects the stick by N/sens of full.
         * No ball, no spring, no friction, no acceleration -- the game already
         * turns the camera from the stick, so anything between the mouse and
         * the stick only adds lag. sens is the mouse counts for full
         * deflection (lower = faster); deadzone drops sub-count sensor noise.
         * stick_deadzone is the guest's own per-axis stick deadzone
         * (XReadGamepad subtracts it before scaling); output is expanded
         * through it so slow aim stays linear. */
        deadzone  = kbm_number("RECOMP_KBM_DEADZONE", 64, 1);
        stick_deadzone = kbm_number("RECOMP_KBM_STICK_DEADZONE", 32767, 7696);
        invert_y  = kbm_number("RECOMP_KBM_INVERT_Y", 1, 0);
        maxdelta  = kbm_number("RECOMP_KBM_MAXDELTA", 8192, 512);
        sens      = kbm_number("RECOMP_KBM_SENS", 32767, 300);
        /* per-axis output ratio (Y as a percent of X) */
        ratio     = kbm_number("RECOMP_KBM_RATIO", 1000, 100);
        /* Direct camera look: add the mouse delta straight to the camera's
         * yaw/pitch, bypassing the stick's turn-rate cap. GAIN is degrees per
         * mouse count (x1000); _Y is the pitch axis. TRACE logs the camera
         * each 200 ms and changes nothing. */
        look_direct = kbm_number("RECOMP_KBM_LOOK_DIRECT", 1, 1);
        look_trace  = kbm_number("RECOMP_KBM_LOOK_TRACE", 1, 0);
        look_gain   = (float)kbm_number("RECOMP_KBM_LOOK_GAIN",   1000000, 100) / 1000.0f;
        look_gain_y = (float)kbm_number("RECOMP_KBM_LOOK_GAIN_Y", 1000000, 100) / 1000.0f;
        wheel_move  = kbm_number("RECOMP_KBM_WHEEL_MOVE", 1, 1);
        kbm_load_map();
        configured = 1;
        fprintf(stderr, "[KBM] profile: deadzone=%u stick_deadzone=%u invert_y=%u maxdelta=%u "
                "sens=%u ratio=%u look_direct=%u look_gain=%.4f look_gain_y=%.4f wheel_move=%u\n",
                deadzone, stick_deadzone, invert_y, maxdelta, sens, ratio,
                look_direct, look_gain, look_gain_y, wheel_move);
        {
            unsigned i;
            fprintf(stderr, "[KBM] keys:");
            for (i = 0; i < KB_COUNT; i++)
                fprintf(stderr, " %s=%X/%X/%X", kbm_binds[i].name, kbm_binds[i].vk[0],
                        kbm_binds[i].vk[1], kbm_binds[i].vk[2]);
            fprintf(stderr, "\n");
        }
    }

    memset(pState, 0, sizeof(*pState));
    kbm_follow_menu_mode();

    /* Left stick: the movement keys (WASD), full deflection. */
    pState->Gamepad.sThumbLX = (SHORT)((kbm_down(KB_MOVE_RIGHT) ? 32767 : 0) - (kbm_down(KB_MOVE_LEFT) ? 32767 : 0));
    pState->Gamepad.sThumbLY = (SHORT)((kbm_down(KB_MOVE_UP) ? 32767 : 0) - (kbm_down(KB_MOVE_DOWN) ? 32767 : 0));

    /* Right stick: the mouse delta scaled straight to the stick. Clamp each
     * poll's delta so a focus change or a stuck cursor cannot slam it to full,
     * while real flicks still scale; the inlet deadzone drops sub-count noise.
     * With raw mouse look (xbox_KbmSetRawMouse) the title takes the deltas
     * itself and the stick is left to the keys. */
    dx = dy = 0;
    if (!kbm_raw_mouse) {
        static int gathered_x, gathered_y;
        static LONG polls;
        if (++polls >= kbm_mouse_polls) {
            polls = 0;
            gathered_x = gathered_y = 0;
            xbox_FramebufferMouseDelta(&gathered_x, &gathered_y);
        }
        dx = gathered_x;
        dy = gathered_y;
    }
    if (dx >  (int)maxdelta) dx =  (int)maxdelta;
    if (dx < -(int)maxdelta) dx = -(int)maxdelta;
    if (dy >  (int)maxdelta) dy =  (int)maxdelta;
    if (dy < -(int)maxdelta) dy = -(int)maxdelta;
    if (dx > -(int)deadzone && dx < (int)deadzone) dx = 0;
    if (dy > -(int)deadzone && dy < (int)deadzone) dy = 0;

    {
        float scale = 32767.0f / (float)sens;
        float sy = (float)dy * scale * (float)ratio / 100.0f;
        if (!invert_y) sy = -sy;
        pState->Gamepad.sThumbRX = kbm_deadzone_expand((float)dx * scale, stick_deadzone);
        pState->Gamepad.sThumbRY = kbm_deadzone_expand(sy, stick_deadzone);
    }

    /* Direct camera look: the mouse delta IS the look input, added straight
     * to the local camera's yaw/pitch. No stick, no ball. The right stick is
     * zeroed so the game does not also turn. In the free-look branch the game
     * reads +0x11C/+0x114 directly, so writing them is enough; in the walk/aim
     * branch (UpdateYaw/UpdatePitch) it instead lerps them toward a look
     * target at *(camera+0x188)+0x14/+0x10, so that target is turned by the
     * same delta too and the camera ends the frame where the mouse put it. */
    if (look_direct) {
        uint32_t camera;
        pState->Gamepad.sThumbRX = 0;
        pState->Gamepad.sThumbRY = 0;
        camera = kbm_camera();
        if (camera) {
            float startP = kbm_camf(camera, 0x114u);
            float startY = kbm_camf(camera, 0x11Cu);
            float dY = -(float)dx * look_gain;
            float dP = (invert_y ? (float)dy : -(float)dy) * look_gain_y;
            float yaw = startY + dY;
            float pitch = startP + dP;
            uint32_t look = kbm_u32(camera + 0x188u);
            while (yaw >= 360.0f) yaw -= 360.0f;
            while (yaw <    0.0f) yaw += 360.0f;
            if (pitch >  89.0f) pitch =  89.0f;
            if (pitch < -89.0f) pitch = -89.0f;
            kbm_cam_setf(camera, 0x11Cu, yaw);
            kbm_cam_setf(camera, 0x114u, pitch);
            /* While moving, tSimCamera::UpdatePitch recenters +0x114 toward
             * (+0x124 + +0x104) = (0 + rest). Writing our pitch into the rest
             * field makes that recenter target *our* pitch, so vertical look
             * survives movement instead of snapping back to -10. */
            kbm_cam_setf(camera, 0x104u, pitch);
            /* the aim/desired fields the weapon path reads (SetYaw/SetPitch) */
            kbm_cam_setf(camera, 0x20Cu, yaw);
            kbm_cam_setf(camera, 0x204u, pitch);
            if (kbm_valid(look)) {
                float tY = kbm_camf(look, 0x14u) + dY;
                float tP = kbm_camf(look, 0x10u) + dP;
                while (tY >= 360.0f) tY -= 360.0f;
                while (tY <    0.0f) tY += 360.0f;
                if (tP >  89.0f) tP =  89.0f;
                if (tP < -89.0f) tP = -89.0f;
                kbm_cam_setf(look, 0x14u, tY);
                kbm_cam_setf(look, 0x10u, tP);
            }
            if (look_trace && dbg_have && (dx || dy))
                fprintf(stderr, "[PROBE] dy=%d startP=%+.3f prevSetP=%+.3f startY=%+.3f prevSetY=%+.3f\n",
                        dy, (double)startP, (double)dbg_last_pitch,
                        (double)startY, (double)dbg_last_yaw);
            dbg_last_pitch = pitch;
            dbg_last_yaw = yaw;
            dbg_have = 1;
        }
    }

    /* Diagnostic: hold a signed +-45 value in a configurable camera field,
     * alternating every 2 s, to identify which field actually drives the
     * rendered pitch. RECOMP_KBM_SWEEP=1 enables, RECOMP_KBM_SWEEP_OFF=<hex>
     * picks the offset (default 0x114). Logs nothing on its own. */
    {
        static int sweep = -1;
        static unsigned sweep_off;
        if (sweep < 0) {
            const char *v = getenv("RECOMP_KBM_SWEEP");
            const char *o = getenv("RECOMP_KBM_SWEEP_OFF");
            sweep = (v && *v && *v != '0') ? 1 : 0;
            sweep_off = o ? (unsigned)strtoul(o, NULL, 0) : 0x114u;
        }
        if (sweep) {
            uint32_t cam = kbm_camera();
            if (cam) {
                unsigned long t = (unsigned long)GetTickCount();
                float v = ((t / 2000u) & 1u) ? 45.0f : -45.0f;
                kbm_cam_setf(cam, sweep_off, v);
            }
        }
    }

    /* Trace the camera angles so the yaw/pitch offsets and signs can be
     * confirmed; logs nothing and changes nothing on its own. */
    if (look_trace) {
        static unsigned long next_look;
        unsigned long t = (unsigned long)GetTickCount();
        if ((int32_t)(t - next_look) >= 0) {
            uint32_t camera = kbm_camera();
            fprintf(stderr, "[LOOK] cam=%08x dx=%d dy=%d\n", camera, dx, dy);
            if (camera) {
                unsigned o;
                uint32_t look = kbm_u32(camera + 0x188u);
                uint32_t thing = kbm_u32(camera + 0x168u);
                if (!kbm_valid(look)) look = 0;
                if (!kbm_valid(thing)) thing = 0;
                for (o = 0x100u; o <= 0x140u; o += 4u)
                    fprintf(stderr, "  +%03x %+12.5f\n", o,
                            (double)kbm_camf(camera, o));
                fprintf(stderr, "  look=%08x rateP=%+.4f rateY=%+.4f tgtP=%+.4f tgtY=%+.4f\n",
                        look,
                        (double)kbm_camf(camera, 0x58u),
                        (double)kbm_camf(camera, 0x60u),
                        look ? (double)kbm_camf(look, 0x10u) : 0.0,
                        look ? (double)kbm_camf(look, 0x14u) : 0.0);
                fprintf(stderr, "  aimP=%+.4f aimY=%+.4f thing=%08x lx=%+.4f ly=%+.4f lz=%+.4f\n",
                        (double)kbm_camf(camera, 0x204u),
                        (double)kbm_camf(camera, 0x20Cu),
                        thing,
                        thing ? (double)kbm_camf(thing, 0x90u) : 0.0,
                        thing ? (double)kbm_camf(thing, 0x94u) : 0.0,
                        thing ? (double)kbm_camf(thing, 0x98u) : 0.0);
                {
                    uint32_t holder = kbm_u32(0x439DE8u);
                    uint32_t player = (kbm_valid(holder)) ? kbm_u32(holder) : 0;
                    uint32_t wa = 0, wb = 0, walkCam = 0;
                    if (kbm_valid(player)) {
                        wa = kbm_u32(player + 0x180u);
                        if (kbm_valid(wa)) {
                            wb = kbm_u32(wa + 0x520u);
                            if (kbm_valid(wb)) walkCam = kbm_u32(wb + 4u);
                        }
                    }
                    fprintf(stderr, "  walk: holder=%08x player=%08x wa=%08x wb=%08x walkCam=%08x same=%d\n",
                            holder, player, wa, wb, walkCam,
                            walkCam && walkCam == camera);
                }
                for (o = 0x00u; o <= 0x40u; o += 4u)
                    fprintf(stderr, "  m%02x %+12.5f\n", o,
                            (double)kbm_camf(camera, o));
                for (o = 0x1A0u; o <= 0x210u; o += 4u)
                    fprintf(stderr, "  p%03x %+12.5f\n", o,
                            (double)kbm_camf(camera, o));
                fprintf(stderr, "  lookPos=%+.4f %+.4f %+.4f eye=%+.4f %+.4f %+.4f dist=%+.4f pitchoff=%+.4f\n",
                        (double)kbm_camf(camera, 0x74u),
                        (double)kbm_camf(camera, 0x78u),
                        (double)kbm_camf(camera, 0x7Cu),
                        (double)kbm_camf(camera, 0x210u),
                        (double)kbm_camf(camera, 0x214u),
                        (double)kbm_camf(camera, 0x218u),
                        (double)kbm_camf(camera, 0xF8u),
                        (double)kbm_camf(camera, 0xF4u));
                fprintf(stderr, "  tgt170=%+.4f %+.4f %+.4f c118=%+.4f c120=%+.4f c158=%+.4f c1A4=%+.4f c1A8=%+.4f\n",
                        (double)kbm_camf(camera, 0x170u),
                        (double)kbm_camf(camera, 0x174u),
                        (double)kbm_camf(camera, 0x178u),
                        (double)kbm_camf(camera, 0x118u),
                        (double)kbm_camf(camera, 0x120u),
                        (double)kbm_camf(camera, 0x158u),
                        (double)kbm_camf(camera, 0x1A4u),
                        (double)kbm_camf(camera, 0x1A8u));
                for (o = 0x240u; o <= 0x27Cu; o += 4u)
                    fprintf(stderr, "  M%03x %+12.5f\n", o,
                            (double)kbm_camf(camera, o));
            }
            next_look = t + 200;
        }
    }
    {
        static int trace = -1;
        static unsigned long next_log;
        unsigned long t = (unsigned long)GetTickCount();
        if (trace < 0) {
            const char *v = getenv("RECOMP_KBM_TRACE");
            trace = (v && *v && *v != '0') ? 1 : 0;
        }
        if (trace && (int32_t)(t - next_log) >= 0) {
            fprintf(stderr, "[KBM] dx=%d dy=%d out=(%d,%d)\n",
                    dx, dy,
                    pState->Gamepad.sThumbRX, pState->Gamepad.sThumbRY);
            next_log = t + 200;
        }
    }

    /* Wheel notches latch WheelUp/WheelDown; with WHEEL_MOVE they also push
     * the left stick forward/back for the same beat. */
    wheel = xbox_FramebufferMouseWheel();
    if (xbox_FramebufferMenuPointer()) {
        InterlockedExchangeAdd(&kbm_menu_wheel, wheel);
        wheel_dir = 0;
    }
    else if (wheel > 0) { wheel_dir =  1; kbm_wheel_up_until = GetTickCount() + 150; }
    else if (wheel < 0) { wheel_dir = -1; kbm_wheel_down_until = GetTickCount() + 150; }
    if (wheel_move && wheel_dir &&
            (int32_t)(GetTickCount() - (wheel_dir > 0 ? kbm_wheel_up_until : kbm_wheel_down_until)) < 0)
        pState->Gamepad.sThumbLY = wheel_dir > 0 ? 32767 : -32767;

    if (kbm_down(KB_UP))     b |= XBOX_GAMEPAD_DPAD_UP;
    if (kbm_down(KB_DOWN))   b |= XBOX_GAMEPAD_DPAD_DOWN;
    if (kbm_down(KB_LEFT))   b |= XBOX_GAMEPAD_DPAD_LEFT;
    if (kbm_down(KB_RIGHT))  b |= XBOX_GAMEPAD_DPAD_RIGHT;
    if (kbm_down(KB_START))  b |= XBOX_GAMEPAD_START;
    if (kbm_down(KB_BACK))   b |= XBOX_GAMEPAD_BACK;
    if (kbm_down(KB_LTHUMB)) b |= XBOX_GAMEPAD_LEFT_THUMB;
    if (kbm_down(KB_RTHUMB)) b |= XBOX_GAMEPAD_RIGHT_THUMB;
    pState->Gamepad.wButtons = b;

    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_A]        = kbm_down(KB_A) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_B]        = kbm_down(KB_B) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_X]        = kbm_down(KB_X) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_Y]        = kbm_down(KB_Y) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_BLACK]    = kbm_down(KB_BLACK) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_WHITE]    = kbm_down(KB_WHITE) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_LTRIGGER] = kbm_down(KB_LT) ? 255 : 0;
    pState->Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] = kbm_down(KB_RT) ? 255 : 0;
    if (kbm_capture) memset(&pState->Gamepad, 0, sizeof pState->Gamepad);

    pState->dwPacketNumber = ++packet;
}

/* What the player uses, for a title that shows its buttons: the pad on port 0
 * and whether the keyboard or mouse was used after it. */
static volatile LONG g_pad_kind, g_keyboard_used;

int xbox_InputPadKind(void)
{
    return (int)g_pad_kind;
}

int xbox_InputKeyboardInUse(void)
{
    return g_pad_kind == XBOX_PAD_NONE || g_keyboard_used;
}

static void note_use(const XBOX_GAMEPAD *used, int keyboard)
{
    int i, in_use = used->wButtons != 0 || abs(used->sThumbLX) > 12000 || abs(used->sThumbLY) > 12000 ||
                    abs(used->sThumbRX) > 12000 || abs(used->sThumbRY) > 12000;
    for (i = 0; i < 8; i++) in_use |= used->bAnalogButtons[i] > 60;
    if (in_use) g_keyboard_used = keyboard;
}

/* The `nth` HID pad as Xbox port `port`, if there is one. */
#if defined(_WIN32)
static int hid_pad_port(DWORD port, int nth, XINPUT_STATE *state, DWORD *host_slot)
{
    int place = xbox_HidPadState(nth, state);
    LONG slot;
    if (place < 0) return 0;
    slot = (LONG)(HIDPAD_SLOT + (DWORD)place);
    if (InterlockedExchange(&g_reported_slot[port], slot) != slot)
        fprintf(stderr, "[XINPUT] HID pad %d -> Xbox port %lu\n", place + 1, port);
    xbox_HidPadSetPlayer(place, (int)port);
    *host_slot = (DWORD)slot;
    return 1;
}

static DWORD poll_host(DWORD port, XINPUT_STATE *state, DWORD *host_slot)
{
    DWORD connected = 0;
    int hid_offset = 0;
    if (g_host_slot >= 0 && port == 0) {
        DWORD result = XInputGetState((DWORD)g_host_slot, state);
        LONG selected = result == ERROR_SUCCESS ? g_host_slot : -1;
        if (result == ERROR_DEVICE_NOT_CONNECTED && hid_pad_port(port, 0, state, host_slot))
            return ERROR_SUCCESS;
        LONG previous = InterlockedExchange(&g_reported_slot[port], selected);
        if (selected >= 0 && previous != selected)
            fprintf(stderr, "[XINPUT] selected host slot %d -> Xbox port 0\n", g_host_slot);
        if (result != ERROR_SUCCESS && result != ERROR_DEVICE_NOT_CONNECTED)
            fprintf(stderr, "[XINPUT] selected slot query failed: %lu\n", result);
        *host_slot = (DWORD)g_host_slot;
        return result;
    }
    DWORD wanted = g_host_slot >= 0 ? port - 1 : port;
    if (g_host_slot >= 0) {     /* port 0 took the first HID pad if its slot is empty */
        XINPUT_STATE probe;
        hid_offset = XInputGetState((DWORD)g_host_slot, &probe) != ERROR_SUCCESS;
    }
    for (DWORD slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++) {
        if ((int)slot == g_host_slot) continue;
        DWORD result = XInputGetState(slot, state);
        if (result != ERROR_SUCCESS) {
            if (result != ERROR_DEVICE_NOT_CONNECTED) {
                fprintf(stderr, "[XINPUT] slot %lu query failed: %lu\n", slot, result);
                return result;
            }
            continue;
        }
        if (connected++ == wanted) {
            LONG previous = InterlockedExchange(&g_reported_slot[port], (LONG)slot);
            if (previous != (LONG)slot)
                fprintf(stderr, "[XINPUT] host slot %lu -> Xbox port %lu\n", slot, port);
            *host_slot = slot;
            return ERROR_SUCCESS;
        }
    }
    /* HID pads take the ports after the XInput pads', in their order. */
    if (wanted >= connected && hid_pad_port(port, (int)(wanted - connected) + hid_offset, state, host_slot))
        return ERROR_SUCCESS;
    if (InterlockedExchange(&g_reported_slot[port], -1) != -1)
        fprintf(stderr, "[XINPUT] Xbox port %lu disconnected\n", port);
    return ERROR_DEVICE_NOT_CONNECTED;
}

void xbox_InputInit(void)
{
    input_configure();
    XINPUT_STATE state;
    DWORD slot;
    for (DWORD port = 0; port < XBOX_MAX_CONTROLLERS; port++)
        poll_host(port, &state, &slot);
    fprintf(stderr, "[XINPUT] live controller discovery enabled\n");
}

DWORD xbox_InputGetState(DWORD dwPort, XBOX_INPUT_STATE *pState)
{
    XINPUT_STATE xi_state;
    DWORD result, host_slot;

    /* RECOMP_POLL_TRACE: how often the title actually asks for input. A menu
     * that renders at 30 FPS but polls the pad at 1 Hz is the difference
     * between "laggy" and "broken", and nothing else in the chain shows it. */
    {
        static int trace = -1;
        static unsigned long last;
        static unsigned calls;
        if (trace < 0)
            trace = getenv("RECOMP_POLL_TRACE") != NULL;
        if (trace) {
            unsigned long now = GetTickCount();
            calls++;
            if (now - last >= 1000) {
                fprintf(stderr, "  [POLL] xbox_InputGetState %u/s\n", calls);
                fflush(stderr);
                last = now;
                calls = 0;
            }
        }
    }

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pState)
        return ERROR_DEVICE_NOT_CONNECTED;

    result = poll_host(dwPort, &xi_state, &host_slot);
    if (dwPort == 0)
        g_pad_kind = result != ERROR_SUCCESS ? XBOX_PAD_NONE
                   : host_slot >= HIDPAD_SLOT ? xbox_HidPadKind((int)(host_slot - HIDPAD_SLOT)) : XBOX_PAD_XBOX;
    if (result != ERROR_SUCCESS) {
        if (dwPort == 0 && overlay_enabled()) {
            if (kbm_enabled()) kbm_state(pState);
            else               keyboard_state(pState);
            return ERROR_SUCCESS;
        }
        return result;
    }

    memset(pState, 0, sizeof(XBOX_INPUT_STATE));
    pState->dwPacketNumber = xi_state.dwPacketNumber;
    for (unsigned target = 0; target < 16; target++) {
        BYTE pressure = source_pressure(&xi_state.Gamepad, g_button_map[target]);
        if (target < 8) {
            if (pressure > g_button_threshold)
                pState->Gamepad.wButtons |= (WORD)(1u << target);
        } else pState->Gamepad.bAnalogButtons[target - 8] = pressure;
    }
    const XINPUT_GAMEPAD *pad = &xi_state.Gamepad;
    map_stick(g_axis_flags & 1 ? pad->sThumbRX : pad->sThumbLX,
              g_axis_flags & 1 ? pad->sThumbRY : pad->sThumbLY, 0,
              &pState->Gamepad.sThumbLX, &pState->Gamepad.sThumbLY);
    map_stick(g_axis_flags & 1 ? pad->sThumbLX : pad->sThumbRX,
              g_axis_flags & 1 ? pad->sThumbLY : pad->sThumbRY, 1,
              &pState->Gamepad.sThumbRX, &pState->Gamepad.sThumbRY);

    /* Merge the keyboard on top rather than only standing in for a missing
     * pad.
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
    if (dwPort == 0 && overlay_enabled()) {
        XBOX_INPUT_STATE kb;
        int i;
        if (kbm_enabled()) kbm_state(&kb);
        else               keyboard_state(&kb);
        note_use(&pState->Gamepad, 0);
        note_use(&kb.Gamepad, 1);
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

    return ERROR_SUCCESS;
}

DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration)
{
    XINPUT_VIBRATION xi_vib;
    XINPUT_STATE state;
    DWORD slot, result;

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pVibration)
        return ERROR_DEVICE_NOT_CONNECTED;

    result = poll_host(dwPort, &state, &slot);
    if (result != ERROR_SUCCESS) return result;
    if (slot >= HIDPAD_SLOT) {
        xbox_HidPadRumble((int)(slot - HIDPAD_SLOT), pVibration->wLeftMotorSpeed, pVibration->wRightMotorSpeed);
        return ERROR_SUCCESS;
    }
    xi_vib.wLeftMotorSpeed = pVibration->wLeftMotorSpeed;
    xi_vib.wRightMotorSpeed = pVibration->wRightMotorSpeed;
    return XInputSetState(slot, &xi_vib);
}

BOOL xbox_InputIsConnected(DWORD dwPort)
{
    XINPUT_STATE state;
    DWORD slot;
    if (dwPort >= XBOX_MAX_CONTROLLERS) return FALSE;
    return poll_host(dwPort, &state, &slot) == ERROR_SUCCESS ||
        (dwPort == 0 && overlay_enabled());
}

DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps)
{
    XINPUT_CAPABILITIES xi_caps;
    XINPUT_STATE state;
    DWORD result, slot;

    if (dwPort >= XBOX_MAX_CONTROLLERS || !pCaps)
        return ERROR_DEVICE_NOT_CONNECTED;

    result = poll_host(dwPort, &state, &slot);
    if (result != ERROR_SUCCESS) return result;
    if (slot == HIDPAD_SLOT) {
        memset(pCaps, 0, sizeof(XBOX_INPUT_CAPABILITIES));
        pCaps->Type = XINPUT_DEVTYPE_GAMEPAD;
        pCaps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
        return ERROR_SUCCESS;
    }
    result = XInputGetCapabilities(slot, dwFlags, &xi_caps);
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
static BOOL  g_first_input[XBOX_MAX_CONTROLLERS];     /* logged its first input */

/* Steam passes a controller it handles (the Steam Deck's own, or any with
 * Steam Input on) to games as a virtual Xbox 360 pad, Valve 28de:11ff on
 * Linux. SDL 2.30.6 and later drop that pad when they find the device unless
 * the SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD hint is set (so it must
 * be set before the controller subsystem starts), which Steam
 * does only for what it starts, together with SDL_GAMECONTROLLER_IGNORE_DEVICES
 * naming the real controllers behind it. Started any other way (play.sh from
 * a file manager, say) the virtual pad is used only when no real controller
 * is there, so one controller never turns into two players. */
static BOOL g_steam_filters;
/* Joysticks already reported to the log, by SDL instance id. */
static SDL_JoystickID g_logged_ids[32];
static int g_logged_count;

static BOOL steam_virtual_device(int index)
{
#if defined(__linux__)
    return SDL_JoystickGetDeviceVendor(index) == 0x28DE &&
           SDL_JoystickGetDeviceProduct(index) == 0x11FF;
#else
    (void)index;
    return FALSE;
#endif
}

static void log_device_once(int index, SDL_JoystickID id, const char *what)
{
    const char *name = SDL_JoystickNameForIndex(index);
    for (int i = 0; i < g_logged_count; i++)
        if (g_logged_ids[i] == id)
            return;
    if (g_logged_count < (int)(sizeof(g_logged_ids) / sizeof(g_logged_ids[0])))
        g_logged_ids[g_logged_count++] = id;
    fprintf(stderr, "  [PAD] found \"%s\" %04x:%04x: %s\n", name ? name : "?",
            SDL_JoystickGetDeviceVendor(index), SDL_JoystickGetDeviceProduct(index), what);
}

/* Set while the framebuffer window's main thread pumps SDL events
 * (src/video/fb_present_sdl.c). The pump already updates the controllers,
 * and SDL_GameControllerUpdate pumps events itself, which on macOS must only
 * happen on the main thread; so then this side only reads them. */
static SDL_atomic_t g_main_pump;

void xbox_InputSetMainPump(int on)
{
    SDL_AtomicSet(&g_main_pump, on);
}

static void update_controllers(void)
{
    if (!SDL_AtomicGet(&g_main_pump))
        SDL_GameControllerUpdate();
}

static int controller_is_open_locked(SDL_JoystickID instance_id)
{
    for (int slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++) {
        if (g_pads[slot]) {
            SDL_Joystick *joystick = SDL_GameControllerGetJoystick(g_pads[slot]);
            if (joystick && SDL_JoystickInstanceID(joystick) == instance_id)
                return 1;
        }
    }
    return 0;
}

static void refresh_controllers_locked(void)
{
    int count;
    BOOL real = FALSE;

    for (int slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++) {
        if (g_pads[slot] && !SDL_GameControllerGetAttached(g_pads[slot])) {
            fprintf(stderr, "  [PAD] player %d controller disconnected\n", slot + 1);
            SDL_GameControllerClose(g_pads[slot]);
            g_pads[slot] = NULL;
            g_controller_connected[slot] = FALSE;
        }
    }

    count = SDL_NumJoysticks();
    for (int i = 0; i < count; i++)
        if (SDL_IsGameController(i) && !steam_virtual_device(i))
            real = TRUE;
    /* Real controllers take the lower ports, then Steam's virtual pads. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < count; i++) {
            SDL_GameController *controller;
            SDL_JoystickID instance_id = SDL_JoystickGetDeviceInstanceID(i);
            BOOL virtual_pad = steam_virtual_device(i);
            int slot;

            if (instance_id < 0 || virtual_pad != (pass == 1))
                continue;
            if (!SDL_IsGameController(i)) {
                log_device_once(i, instance_id, "not a known game controller, not used");
                continue;
            }
            if (controller_is_open_locked(instance_id))
                continue;
            if (virtual_pad && real && !g_steam_filters) {
                log_device_once(i, instance_id,
                    "Steam's virtual pad, not used beside a real controller");
                continue;
            }
            for (slot = 0; slot < XBOX_MAX_CONTROLLERS; slot++)
                if (!g_pads[slot])
                    break;
            if (slot == XBOX_MAX_CONTROLLERS) {
                log_device_once(i, instance_id, "not used, all four players taken");
                continue;
            }
            controller = SDL_GameControllerOpen(i);
            if (controller) {
                g_pads[slot] = controller;
                g_controller_connected[slot] = TRUE;
                g_first_input[slot] = FALSE;
                fprintf(stderr, "  [PAD] player %d: \"%s\" %04x:%04x%s\n", slot + 1,
                        SDL_GameControllerName(controller) ? SDL_GameControllerName(controller) : "?",
                        SDL_JoystickGetDeviceVendor(i), SDL_JoystickGetDeviceProduct(i),
                        virtual_pad ? " (Steam Input)" : "");
            } else {
                log_device_once(i, instance_id, SDL_GetError());
            }
        }
    }
}

static SDL_GameController *controller_for_port_locked(DWORD port)
{
    SDL_GameController *controller = g_pads[port];

    if (!controller || !SDL_GameControllerGetAttached(controller)) {
        refresh_controllers_locked();
        controller = g_pads[port];
    }
    g_controller_connected[port] =
        controller && SDL_GameControllerGetAttached(controller);
    return g_controller_connected[port] ? controller : NULL;
}

static int sdl_pad_kind(SDL_GameController *controller)
{
    if (!controller) return XBOX_PAD_NONE;
    switch (SDL_GameControllerGetType(controller)) {
    case SDL_CONTROLLER_TYPE_PS3:
    case SDL_CONTROLLER_TYPE_PS4:
    case SDL_CONTROLLER_TYPE_PS5: return XBOX_PAD_PLAYSTATION;
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO:
        return SDL_GetHintBoolean(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, SDL_TRUE) ? XBOX_PAD_NINTENDO_LABELS
                                                                                       : XBOX_PAD_NINTENDO;
    default: return XBOX_PAD_XBOX;
    }
}

/* Whether any controller is open: SDL must stay up for it at shutdown. */
int xbox_InputAnyOpen(void)
{
    int any = 0;

    update_controllers();
    SDL_LockJoysticks();
    for (int i = 0; i < XBOX_MAX_CONTROLLERS; i++) {
        if (g_pads[i] && !SDL_GameControllerGetAttached(g_pads[i])) {
            SDL_GameControllerClose(g_pads[i]);
            g_pads[i] = NULL;
            g_controller_connected[i] = FALSE;
        }
        any |= g_pads[i] != NULL;
    }
    SDL_UnlockJoysticks();
    return any;
}

void xbox_InputInit(void)
{
    static const char allow_steam[] = "SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD";
    const char *steam_game = getenv("SteamGameId");
    const char *ignored = getenv("SDL_GAMECONTROLLER_IGNORE_DEVICES");
    SDL_version linked;

    /* Keep the default SIGINT/SIGTERM: SDL would turn them into an SDL_QUIT
     * that nothing reads without a window, and Ctrl-C would stop working. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    /* Read controllers whether or not the window has the keyboard focus, as
     * XInput does on Windows (a compositor such as gamescope may not give an
     * X11 window the focus SDL looks for). The environment still wins. */
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
#if defined(__linux__)
    g_steam_filters = getenv(allow_steam) && SDL_GetHintBoolean(allow_steam, SDL_FALSE);
    if (!getenv(allow_steam))
        SDL_SetHint(allow_steam, "1");
#endif
    SDL_GetVersion(&linked);
    fprintf(stderr, "  [PAD] SDL %d.%d.%d; started by Steam: %s%s; Steam Input filtering: %s;"
            " gamescope: %s; Steam Deck: %s\n",
            linked.major, linked.minor, linked.patch,
            steam_game ? "yes, game " : "no", steam_game ? steam_game : "",
            g_steam_filters ? "yes" : "no",
            getenv("GAMESCOPE_WAYLAND_DISPLAY") ? "yes" : "no",
            getenv("SteamDeck") && !strcmp(getenv("SteamDeck"), "1") ? "yes" : "no");
    if (ignored && *ignored)
        fprintf(stderr, "  [PAD] Steam hides real controllers %s\n", ignored);
    if (!SDL_WasInit(SDL_INIT_GAMECONTROLLER) &&
            SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
        fprintf(stderr, "  [PAD] no game controllers: %s\n", SDL_GetError());
        return;
    }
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
    SDL_GameController *c = controller_for_port_locked(dwPort);
    if (dwPort == 0) g_pad_kind = sdl_pad_kind(c);
    if (!c) {
        SDL_UnlockJoysticks();
        if (dwPort == 0 && overlay_enabled()) {
            if (kbm_enabled()) kbm_state(pState);
            else               keyboard_state(pState);
            return ERROR_SUCCESS;
        }
        return ERROR_DEVICE_NOT_CONNECTED;
    }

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
    if (!g_first_input[dwPort]) {
        const XBOX_GAMEPAD *g = &pState->Gamepad;
        int pressed = g->wButtons != 0;
        for (int i = 0; i < 8; i++)
            pressed |= g->bAnalogButtons[i] > 30;
        pressed |= abs(g->sThumbLX) > 16000 || abs(g->sThumbLY) > 16000 ||
                   abs(g->sThumbRX) > 16000 || abs(g->sThumbRY) > 16000;
        if (pressed) {
            g_first_input[dwPort] = TRUE;
            fprintf(stderr, "  [PAD] player %d: first input received\n", (int)dwPort + 1);
        }
    }
    SDL_UnlockJoysticks();

    if (dwPort == 0 && overlay_enabled()) {
        XBOX_INPUT_STATE kb;
        if (kbm_enabled()) kbm_state(&kb);
        else               keyboard_state(&kb);
        note_use(&pState->Gamepad, 0);
        note_use(&kb.Gamepad, 1);
        pState->Gamepad.wButtons |= kb.Gamepad.wButtons;
        for (int i = 0; i < 8; i++)
            if (kb.Gamepad.bAnalogButtons[i] > pState->Gamepad.bAnalogButtons[i])
                pState->Gamepad.bAnalogButtons[i] = kb.Gamepad.bAnalogButtons[i];
        if (kb.Gamepad.sThumbLX) pState->Gamepad.sThumbLX = kb.Gamepad.sThumbLX;
        if (kb.Gamepad.sThumbLY) pState->Gamepad.sThumbLY = kb.Gamepad.sThumbLY;
        if (kb.Gamepad.sThumbRX) pState->Gamepad.sThumbRX = kb.Gamepad.sThumbRX;
        if (kb.Gamepad.sThumbRY) pState->Gamepad.sThumbRY = kb.Gamepad.sThumbRY;
        pState->dwPacketNumber = kb.dwPacketNumber;
    }
    return ERROR_SUCCESS;
}

DWORD xbox_InputSetState(DWORD dwPort, const XBOX_VIBRATION *pVibration)
{
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pVibration)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    SDL_GameController *c = controller_for_port_locked(dwPort);
    if (!c) {
        SDL_UnlockJoysticks();
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    /* SDL rumble needs a duration; refresh for ~1s on each call (the game
     * polls vibration continuously). */
    SDL_GameControllerRumble(c, pVibration->wLeftMotorSpeed,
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
    return connected || (dwPort == 0 && overlay_enabled());
}

DWORD xbox_InputGetCapabilities(DWORD dwPort, DWORD dwFlags, XBOX_INPUT_CAPABILITIES *pCaps)
{
    (void)dwFlags;
    if (dwPort >= XBOX_MAX_CONTROLLERS || !pCaps)
        return ERROR_DEVICE_NOT_CONNECTED;

    update_controllers();
    SDL_LockJoysticks();
    if (!controller_for_port_locked(dwPort) && !(dwPort == 0 && overlay_enabled())) {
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

#endif /* _WIN32 */
