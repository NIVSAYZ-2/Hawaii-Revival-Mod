/* HR Camera Toolkit - camera control module (P1).
 *
 * Injects a free camera by feeding a pose through the game's own camera
 * pipeline instead of overwriting the view matrix afterwards.
 *
 * Chain (NFS13 1.5.0.0, ImageBase 0x400000, no ASLR):
 *   game+0x1A6DF0  Game::Camera wrapper (vtable 0xF99820)
 *   game+0x1A6E00  CgsGraphics::Camera (render camera, view at +0x00,
 *                  proj +0x40, viewProj +0x80, transform +0x100)
 *   game+0x1A7490  camera module (vtable 0xF99D14); camera state at +0x10
 *                  (+0x000 current 4x4 transform, +0x040 previous transform,
 *                   +0x080 FOV in degrees, +0x084 aspect, +0x088 near,
 *                   +0x08C far)
 *
 * Every frame Game::Camera::Prepare (0x5C3F90) is called from the game update
 * (0x4766A0 -> 0x5CE510) with (wrapper, state).  Prepare converts the state
 * transform through CgsGraphics::Camera::SetTransform (0x4205A0), which writes
 * both the view matrix (camera+0x00) and the camera transform (camera+0x100).
 * Overriding only the view left camera+0x100 stale, which is what made shadow
 * projection slide with the free camera.
 *
 * Our hook sits on SetTransform and, while active, hands the game a transform
 * matrix built from our pose, so view, camera+0x100, projection and the camera
 * state all describe the same camera.
 *
 * The hook site is byte-checked before any code is written, and the module is
 * only started for the supported executable (the caller already verified the
 * process image).
 */
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "imgui.h"
#include "hr_camera.h"

/* ---- NFS13 1.5.0.0 addresses (ImageBase 0x400000, no ASLR) ---------- */
static const uintptr_t GAME_PTR_VA           = 0x10EC5F0; /* game main object */
static const uintptr_t CAM_WRAPPER_OFF       = 0x1A6DF0; /* Game::Camera wrapper */
static const uintptr_t CAM_OFF               = 0x10;     /* CgsGraphics::Camera inside it */
static const uintptr_t CAM_MODULE_OFF        = 0x1A7490; /* camera module object */
static const uintptr_t CAM_STATE_OFF         = 0x10;     /* 256-byte camera state in module */
static const uint32_t  CAM_MODULE_VTABLE     = 0x00F99D14u;
static const uintptr_t SET_TRANSFORM_VA      = 0x4205A0; /* CgsGraphics::Camera::SetTransform */
static const uintptr_t UPDATE_PROJECTION_VA  = 0xA63910; /* projection + view-projection update */

/* Global HUD render switch (retail 1.5.0.0).  Runtime chain confirmed with
 * Cheat Engine (2026-12-03):
 *   HUD object = *(void**)0x10F5F48          (BSS global, created at init)
 *   HUD flag   = *(uint8_t*)(object + 0x52227)
 * 1 = draw the HUD, 0 = skip all HUD rendering.  It is a static developer
 * switch: a six-second write watchpoint saw no writer, so the game only sets
 * it during initialisation; the owning object may still be rebuilt between
 * scenes, so it is re-resolved every frame.  Reader: `movzx edx, byte ptr
 * [ebx+9837h]` (ebx = object + 0x489F0) inside sub_8C9E40. */
static const uintptr_t HUD_OBJECT_GLOBAL     = 0x10F5F48;
static const uint32_t  HUD_OBJECT_VTABLE     = 0x00F99F98u;
static const int       HUD_RENDER_FLAG_OFF   = 0x52227;

/* Player / vehicle lookup, used only for diagnostics at the moment.  Mirrors
 * the game's own local-player index (sub_6A10D0) and vehicle array
 * (sub_5734A0, stride 0x1C40, first entry at +0x3050). */
static const uintptr_t PLAYER_MGR_GLOBAL     = 0x10EDAE4;
static const uintptr_t GAME_MODE_GLOBAL      = 0x10EDAD0;
static const int       PLAYER_BASE_OFF       = 0x3050;
static const int       PLAYER_STRIDE         = 0x1C40;
static const int       ENTITY_TRANSFORM_OFF  = 0xE0;  /* car world transform (4x4) */

/* Camera field offsets (CgsGraphics::Camera) */
static const int CAM_TRANSFORM   = 0x100; /* 4x4 transform stored by SetTransform */
static const int CAM_FOV_H       = 0x140; /* horizontal FOV in radians */
static const int CAM_ONE_TAN_H   = 0x144;
static const int CAM_TAN_H       = 0x148;
static const int CAM_FOV_V       = 0x14C;
static const int CAM_ONE_TAN_V   = 0x150;
static const int CAM_TAN_V       = 0x154;
static const int CAM_ASPECT      = 0x158;

/* Camera state offsets (module+0x10) */
static const int STATE_TRANSFORM = 0x00;
static const int STATE_PREV_TRANSFORM = 0x40;
static const int STATE_FOV_DEG   = 0x80;

typedef void (__thiscall *SetTransformFn)(void *camera, const void *transform);
typedef void (__thiscall *UpdateProjectionFn)(void *camera);

static void *g_trampoline = nullptr;
static bool g_hook_ok = false;
static bool g_active = false;
static bool g_pending_enable = false;
static bool g_log_feed = false;

static float g_pos[3] = { 0.0f, 0.0f, 0.0f };
static float g_right[3] = { 1.0f, 0.0f, 0.0f };
static float g_up[3] = { 0.0f, 1.0f, 0.0f };
static float g_fwd[3] = { 0.0f, 0.0f, 1.0f };
static float g_fov = 65.0f;
static float g_move_speed = 15.0f;
static float g_rot_speed = 1.6f;
static float g_dt = 0.016f;

/* HUD render switch: one byte in the HUD object, forced to 0 while enabled. */
static bool          g_hud_hide = false;
static bool          g_hud_applied = false;
static uint32_t      g_hud_base = 0;
static unsigned char g_hud_saved = 1;

/* Car follow / look-at.  The game keeps computing its chase-camera pose every
 * frame and hands it to SetTransform even while we override the camera, and
 * that pose is rigidly attached to the player car.  We keep a copy and use it
 * as a car-relative anchor, so no vehicle pointer is needed. */
static bool  g_follow = false;
static bool  g_follow_sync = false;   /* re-seed the offset from the current pose */
static bool  g_look_at = false;
static float g_off[3] = { 0.0f, 0.0f, 0.0f }; /* right, up, forward (game cam space) */
static float g_look_dist = 6.0f;
static float g_game_pos[3] = { 0.0f, 0.0f, 0.0f };
static float g_game_right[3] = { 1.0f, 0.0f, 0.0f };
static float g_game_up[3] = { 0.0f, 1.0f, 0.0f };
static float g_game_fwd[3] = { 0.0f, 0.0f, 1.0f };
static bool  g_game_pose_ok = false;

/* Player car transform (body frame), resolved every frame from the game's own
 * local-player index and entity array.  The 4x4 at entity+0xE0 uses the same
 * row layout as the camera transform: row0 = -right, row1 = up, row2 =
 * forward, row3 = position. */
static bool  g_car_ok = false;
static float g_car_pos[3] = { 0.0f, 0.0f, 0.0f };
static float g_car_right[3] = { 1.0f, 0.0f, 0.0f };
static float g_car_up[3] = { 0.0f, 1.0f, 0.0f };
static float g_car_fwd[3] = { 0.0f, 0.0f, 1.0f };

/* Orbit around the car body. */
static bool  g_orbit = false;
static float g_orbit_yaw = 0.0f;      /* 0 = behind the car */
static float g_orbit_pitch = 0.25f;   /* radians, positive = above the car */
static float g_orbit_dist = 8.0f;
static float g_orbit_height = 1.0f;   /* aim point above the car origin */
static float g_target_height = 0.8f;  /* look-at point above the car origin */

/* Camera path: captured keyframes, spline playback, saved next to the DLL. */
#define CAM_PATH_MAX_KEYS 64
typedef struct {
    float pos[3];
    float right[3];
    float up[3];
    float fwd[3];
    float fov;
} cam_path_key;

static cam_path_key g_path_keys[CAM_PATH_MAX_KEYS];
static int   g_path_count = 0;
static bool  g_path_playing = false;
static bool  g_path_loop = true;
static float g_path_seg = 2.0f;  /* seconds per segment */
static float g_path_time = 0.0f; /* seconds into the path */
static int   g_key_add = 'K';
static int   g_key_play = 'P';

static LARGE_INTEGER g_freq;
static LARGE_INTEGER g_last;
static bool g_timer_ok = false;

#ifdef HR_CAMERA_DEBUG
static void cam_log(const char *fmt, ...)
{
    char path[MAX_PATH];
    DWORD n = GetTempPathA(MAX_PATH, path);
    if (n == 0 || n + 16 >= MAX_PATH)
        return;
    lstrcatA(path, "hr_camera.log");
    FILE *f = fopen(path, "a");
    if (!f)
        return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}
#else
static void cam_log(const char *, ...) {}
#endif

/* ---- configuration (hr_camera.ini next to dinput8.dll) -------------- */

static int g_key_ui = VK_F1;
static int g_key_camera = VK_F2;
static int g_key_reload = VK_F3;
static int g_key_forward = 'W';
static int g_key_back = 'S';
static int g_key_left = 'A';
static int g_key_right = 'D';
static int g_key_up = 'E';
static int g_key_down = 'Q';
static int g_key_look_up = VK_UP;
static int g_key_look_down = VK_DOWN;
static int g_key_look_left = VK_LEFT;
static int g_key_look_right = VK_RIGHT;
static int g_key_roll_left = 'Z';
static int g_key_roll_right = 'C';
static int g_key_fov_in = VK_OEM_PLUS;
static int g_key_fov_out = VK_OEM_MINUS;
static int g_key_boost = VK_SHIFT;
static char g_config_path[MAX_PATH];

static const char DEFAULT_CONFIG[] =
    "; HR Camera Toolkit - key bindings and defaults.\r\n"
    "; Press the reload key (default F3) after editing; a missing file is\r\n"
    "; recreated with these defaults on the next start.\r\n"
    ";\r\n"
    "; Key names: A-Z, 0-9, F1-F24, UP, DOWN, LEFT, RIGHT, SPACE, ENTER, TAB,\r\n"
    "; ESC, INSERT, DELETE, HOME, END, PAGEUP, PAGEDOWN, SHIFT, CTRL, ALT,\r\n"
    "; PLUS, MINUS, ADD, SUBTRACT, MULTIPLY, DIVIDE, COMMA, PERIOD,\r\n"
    "; NUMPAD0-NUMPAD9, MOUSE1-MOUSE5, or NONE to disable.\r\n"
    "\r\n"
    "[keys]\r\n"
    "toggle_ui = F1\r\n"
    "toggle_camera = F2\r\n"
    "reload_config = F3\r\n"
    "move_forward = W\r\n"
    "move_back = S\r\n"
    "move_left = A\r\n"
    "move_right = D\r\n"
    "move_up = E\r\n"
    "move_down = Q\r\n"
    "look_up = UP\r\n"
    "look_down = DOWN\r\n"
    "look_left = LEFT\r\n"
    "look_right = RIGHT\r\n"
    "roll_left = Z\r\n"
    "roll_right = C\r\n"
    "fov_increase = PLUS\r\n"
    "fov_decrease = MINUS\r\n"
    "boost = SHIFT\r\n"
    "add_keyframe = K\r\n"
    "play_path = P\r\n"
    "\r\n"
    "[settings]\r\n"
    "move_speed = 15\r\n"
    "rotate_speed = 1.6\r\n"
    "fov = 65\r\n";

static char *cfg_trim(char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = 0;
    return s;
}

static bool dll_dir(char *out, size_t outsz)
{
    HMODULE mod = NULL;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(uintptr_t)&dll_dir, &mod) || !mod)
        return false;
    DWORD n = GetModuleFileNameA(mod, out, (DWORD)outsz);
    if (n == 0 || n >= (DWORD)outsz)
        return false;
    char *slash = strrchr(out, '\\');
    if (!slash)
        return false;
    slash[1] = 0;
    return true;
}

static bool data_path(const char *name, char *out, size_t outsz)
{
    if (!dll_dir(out, outsz))
        return false;
    size_t used = strlen(out);
    if (used + strlen(name) + 1 > outsz)
        return false;
    strcpy(out + used, name);
    return true;
}

static bool config_path(char *out, size_t outsz)
{
    return data_path("hr_camera.ini", out, outsz);
}

/* 0 = disabled (NONE), > 0 = VK code, -1 = unknown name. */
static int key_from_name(const char *name)
{
    char buf[32];
    size_t i = 0;
    for (; name[i] && i < sizeof(buf) - 1; i++) {
        char c = name[i];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        buf[i] = c;
    }
    buf[i] = 0;
    if (!buf[0])
        return -1;
    if (!strcmp(buf, "NONE") || !strcmp(buf, "OFF"))
        return 0;
    if (buf[1] == 0 && buf[0] >= 'A' && buf[0] <= 'Z')
        return buf[0];
    if (buf[1] == 0 && buf[0] >= '0' && buf[0] <= '9')
        return buf[0];
    if (buf[0] == 'F' && buf[1] >= '0' && buf[1] <= '9') {
        int n = atoi(buf + 1);
        return (n >= 1 && n <= 24) ? VK_F1 + n - 1 : -1;
    }
    if (!strcmp(buf, "UP")) return VK_UP;
    if (!strcmp(buf, "DOWN")) return VK_DOWN;
    if (!strcmp(buf, "LEFT")) return VK_LEFT;
    if (!strcmp(buf, "RIGHT")) return VK_RIGHT;
    if (!strcmp(buf, "SPACE")) return VK_SPACE;
    if (!strcmp(buf, "ENTER") || !strcmp(buf, "RETURN")) return VK_RETURN;
    if (!strcmp(buf, "TAB")) return VK_TAB;
    if (!strcmp(buf, "ESC") || !strcmp(buf, "ESCAPE")) return VK_ESCAPE;
    if (!strcmp(buf, "BACKSPACE")) return VK_BACK;
    if (!strcmp(buf, "INSERT")) return VK_INSERT;
    if (!strcmp(buf, "DELETE") || !strcmp(buf, "DEL")) return VK_DELETE;
    if (!strcmp(buf, "HOME")) return VK_HOME;
    if (!strcmp(buf, "END")) return VK_END;
    if (!strcmp(buf, "PAGEUP") || !strcmp(buf, "PGUP")) return VK_PRIOR;
    if (!strcmp(buf, "PAGEDOWN") || !strcmp(buf, "PGDN")) return VK_NEXT;
    if (!strcmp(buf, "SHIFT")) return VK_SHIFT;
    if (!strcmp(buf, "CTRL") || !strcmp(buf, "CONTROL")) return VK_CONTROL;
    if (!strcmp(buf, "ALT")) return VK_MENU;
    if (!strcmp(buf, "CAPS") || !strcmp(buf, "CAPSLOCK")) return VK_CAPITAL;
    if (!strcmp(buf, "PLUS") || !strcmp(buf, "EQUALS")) return VK_OEM_PLUS;
    if (!strcmp(buf, "MINUS")) return VK_OEM_MINUS;
    if (!strcmp(buf, "ADD")) return VK_ADD;
    if (!strcmp(buf, "SUBTRACT")) return VK_SUBTRACT;
    if (!strcmp(buf, "MULTIPLY")) return VK_MULTIPLY;
    if (!strcmp(buf, "DIVIDE")) return VK_DIVIDE;
    if (!strcmp(buf, "COMMA")) return VK_OEM_COMMA;
    if (!strcmp(buf, "PERIOD")) return VK_OEM_PERIOD;
    if (!strncmp(buf, "NUMPAD", 6)) {
        int n = atoi(buf + 6);
        return (n >= 0 && n <= 9) ? VK_NUMPAD0 + n : -1;
    }
    if (!strncmp(buf, "MOUSE", 5)) {
        int n = atoi(buf + 5);
        if (n == 1) return VK_LBUTTON;
        if (n == 2) return VK_RBUTTON;
        if (n == 3) return VK_MBUTTON;
        if (n == 4) return VK_XBUTTON1;
        if (n == 5) return VK_XBUTTON2;
        return -1;
    }
    return -1;
}

static void cfg_apply(const char *section, const char *key, const char *value)
{
    if (!_stricmp(section, "keys")) {
        static const struct { const char *name; int *slot; } table[] = {
            { "toggle_ui", &g_key_ui },
            { "toggle_camera", &g_key_camera },
            { "reload_config", &g_key_reload },
            { "move_forward", &g_key_forward },
            { "move_back", &g_key_back },
            { "move_left", &g_key_left },
            { "move_right", &g_key_right },
            { "move_up", &g_key_up },
            { "move_down", &g_key_down },
            { "look_up", &g_key_look_up },
            { "look_down", &g_key_look_down },
            { "look_left", &g_key_look_left },
            { "look_right", &g_key_look_right },
            { "roll_left", &g_key_roll_left },
            { "roll_right", &g_key_roll_right },
            { "fov_increase", &g_key_fov_in },
            { "fov_decrease", &g_key_fov_out },
            { "boost", &g_key_boost },
            { "add_keyframe", &g_key_add },
            { "play_path", &g_key_play },
        };
        for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
            if (_stricmp(key, table[i].name))
                continue;
            int vk = key_from_name(value);
            if (vk >= 0) {
                *table[i].slot = vk;
            } else {
                cam_log("config: unknown key '%s' for '%s'", value, key);
            }
            return;
        }
        return;
    }
    if (!_stricmp(section, "settings")) {
        if (!_stricmp(key, "move_speed")) {
            float v = (float)atof(value);
            if (v >= 1.0f && v <= 120.0f) g_move_speed = v;
        } else if (!_stricmp(key, "rotate_speed")) {
            float v = (float)atof(value);
            if (v >= 0.1f && v <= 6.0f) g_rot_speed = v;
        } else if (!_stricmp(key, "fov")) {
            float v = (float)atof(value);
            if (v >= 20.0f && v <= 120.0f) g_fov = v;
        }
    }
}

static void load_config(void)
{
    if (!g_config_path[0] && !config_path(g_config_path, sizeof(g_config_path)))
        return;

    FILE *f = fopen(g_config_path, "rb");
    if (!f) {
        f = fopen(g_config_path, "wb");
        if (f) {
            fputs(DEFAULT_CONFIG, f);
            fclose(f);
            cam_log("config: wrote defaults to %s", g_config_path);
        } else {
            cam_log("config: cannot create %s", g_config_path);
        }
        f = fopen(g_config_path, "rb");
        if (!f)
            return;
    }

    char line[512];
    char section[32] = "";
    while (fgets(line, sizeof(line), f)) {
        char *p = cfg_trim(line);
        if (!*p || *p == ';' || *p == '#')
            continue;
        if (*p == '[') {
            char *end = strchr(p, ']');
            if (!end)
                continue;
            *end = 0;
            strncpy(section, cfg_trim(p + 1), sizeof(section) - 1);
            section[sizeof(section) - 1] = 0;
            continue;
        }
        char *eq = strchr(p, '=');
        if (!eq)
            continue;
        *eq = 0;
        cfg_apply(section, cfg_trim(p), cfg_trim(eq + 1));
    }
    fclose(f);
    cam_log("config: loaded %s (ui=%d cam=%d reload=%d)", g_config_path,
            g_key_ui, g_key_camera, g_key_reload);
}

static void *main_camera(void)
{
    uint32_t game = *(volatile uint32_t *)GAME_PTR_VA;
    if (!game)
        return nullptr;
    return (void *)(uintptr_t)(game + CAM_WRAPPER_OFF + CAM_OFF);
}

/* Per-frame camera state that Prepare feeds into the render camera. */
static void *camera_state(void)
{
    uint32_t game = *(volatile uint32_t *)GAME_PTR_VA;
    if (!game)
        return nullptr;
    uintptr_t module = (uintptr_t)game + CAM_MODULE_OFF;
    if (*(volatile uint32_t *)module != CAM_MODULE_VTABLE)
        return nullptr;
    return (void *)(module + CAM_STATE_OFF);
}

/* Guarded reads: the HUD chain dereferences game objects that may not exist
 * yet (main menu, loading) or may be recycled between scenes, so check the
 * page before every step instead of trusting the pointers. */
static bool mem_readable(uintptr_t addr, size_t size)
{
    if (!addr)
        return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)) != sizeof(mbi))
        return false;
    if (mbi.State != MEM_COMMIT)
        return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
        return false;
    uintptr_t region_end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    return region_end > addr && addr + size <= region_end;
}

static bool read_u32(uintptr_t addr, uint32_t *out)
{
    if (!mem_readable(addr, sizeof(uint32_t)))
        return false;
    *out = *(volatile uint32_t *)addr;
    return true;
}

/* Resolve the live HUD object, or 0 when it has not been created yet or has
 * been replaced by something else. */
static uint32_t hud_object(void)
{
    uint32_t base = 0, vtable = 0;
    if (!read_u32(HUD_OBJECT_GLOBAL, &base) || !base)
        return 0;
    if (!read_u32(base, &vtable) || vtable != HUD_OBJECT_VTABLE)
        return 0;
    if (!mem_readable((uintptr_t)base + HUD_RENDER_FLAG_OFF, 1))
        return 0;
    return base;
}

/* Toggle the game's own "render HUD" switch.  The byte is a static flag, but
 * the owning object can be rebuilt when scenes change, so re-check it every
 * frame and re-apply (and remember the original value for toggle-off). */
static void hud_hide_tick(void)
{
    if (g_hud_hide) {
        uint32_t base = hud_object();
        if (!base)
            return;
        unsigned char *flag =
            (unsigned char *)((uintptr_t)base + HUD_RENDER_FLAG_OFF);
        if (!g_hud_applied) {
            g_hud_saved = *flag;
            g_hud_base = base;
            *flag = 0;
            g_hud_applied = true;
            cam_log("hud render off: object 0x%08X was %u", base,
                    (unsigned)g_hud_saved);
        } else if (base != g_hud_base) {
            g_hud_base = base;
            *flag = 0;
            cam_log("hud render off: object moved to 0x%08X", base);
        } else if (*flag != 0) {
            *flag = 0;
            cam_log("hud render off: flag re-forced");
        }
        return;
    }

    if (!g_hud_applied)
        return;
    if (g_hud_base) {
        uint32_t base = hud_object();
        if (base && base == g_hud_base) {
            *(unsigned char *)((uintptr_t)base + HUD_RENDER_FLAG_OFF) = g_hud_saved;
            cam_log("hud render restored to %u", (unsigned)g_hud_saved);
        }
    }
    g_hud_applied = false;
    g_hud_base = 0;
}

/* Diagnostics for the player / vehicle chain (debug log only).  The values
 * let the vehicle transform layout be confirmed against a live game without
 * writing to it. */
static void log_player_chain(void)
{
    uint32_t gm = 0, game = 0, v1 = 0, pm = 0, base = 0;
    uint32_t slot = 0xFFFFFFFFu, idx = 0xFFFFFFFFu;

    if (!read_u32(GAME_MODE_GLOBAL, &gm) || !gm) {
        cam_log("player chain: game mode global empty");
        return;
    }
    if (!read_u32((uintptr_t)gm + 8, &game) || !game) {
        cam_log("player chain: gm 0x%08X has no game pointer", gm);
        return;
    }
    cam_log("player chain: gm 0x%08X game 0x%08X", gm, game);
    if (!read_u32((uintptr_t)game + 0x2F3DC, &v1) || !v1) {
        cam_log("player chain: game 0x%08X has no +2F3DC", game);
        return;
    }
    read_u32((uintptr_t)v1 + 0xA6B4, &slot);
    if (slot != 0xFFFFFFFFu && slot < 32) {
        uint32_t valid = 0;
        read_u32((uintptr_t)v1 + 0xA5D0 + slot * 4, &valid);
        uintptr_t p = (uintptr_t)v1 + 0x10 + (uintptr_t)slot * 0x7F0;
        read_u32(p + 0xA0, &idx);
        cam_log("player chain: v1 0x%08X slot %u valid %u idx %d",
                v1, slot, valid, (int)idx);
    } else {
        cam_log("player chain: v1 0x%08X slot invalid (%d)", v1, (int)slot);
    }

    if (!read_u32(PLAYER_MGR_GLOBAL, &pm) || !pm) {
        cam_log("player chain: player manager global empty");
        return;
    }
    if (!read_u32((uintptr_t)pm + 4, &base) || !base) {
        cam_log("player chain: manager 0x%08X has no base", pm);
        return;
    }
    cam_log("player chain: manager 0x%08X base 0x%08X", pm, base);
    if (idx != 0xFFFFFFFFu && idx < 32) {
        uintptr_t ent = (uintptr_t)base + PLAYER_BASE_OFF + (uintptr_t)idx * PLAYER_STRIDE;
        uint32_t vt = 0, fn = 0;
        cam_log("player chain: entity[%u] 0x%08X", idx, (uint32_t)ent);
        if (read_u32(ent, &vt) && vt) {
            cam_log("player chain: entity vtable 0x%08X", vt);
            if (read_u32((uintptr_t)vt, &fn))
                cam_log("player chain: vtable[0] 0x%08X", fn);
        }
    }
}

static float dot3(const float *a, const float *b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void cross3(const float *a, const float *b, float *out)
{
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

static void normalize3(float *v)
{
    float len = sqrtf(dot3(v, v));
    if (len < 1e-6f) {
        v[0] = 1.0f; v[1] = 0.0f; v[2] = 0.0f;
        return;
    }
    v[0] /= len; v[1] /= len; v[2] /= len;
}

/* Resolve the local player's car transform.  Every step is guarded: the game
 * may be in a menu or rebuilding the player array, in which case this returns
 * false and the caller keeps using the chase-camera anchor.  The entity's
 * vtable[0] (sub_41E220) returns entity + 0xE0, which is this matrix. */
static bool car_pose(void)
{
    uint32_t gm = 0, game = 0, v1 = 0, slot = 0, valid = 0, idx = 0, pm = 0, base = 0;
    g_car_ok = false;

    if (!read_u32(GAME_MODE_GLOBAL, &gm) || !gm)
        return false;
    if (!read_u32((uintptr_t)gm + 8, &game) || !game)
        return false;
    if (!read_u32((uintptr_t)game + 0x2F3DC, &v1) || !v1)
        return false;
    if (!read_u32((uintptr_t)v1 + 0xA6B4, &slot) || slot >= 32)
        return false;
    if (!read_u32((uintptr_t)v1 + 0xA5D0 + (uintptr_t)slot * 4, &valid) || !valid)
        return false;
    if (!read_u32((uintptr_t)v1 + 0x10 + (uintptr_t)slot * 0x7F0 + 0xA0, &idx) || idx >= 32)
        return false;
    if (!read_u32(PLAYER_MGR_GLOBAL, &pm) || !pm)
        return false;
    if (!read_u32((uintptr_t)pm + 4, &base) || !base)
        return false;

    uintptr_t maddr = (uintptr_t)base + PLAYER_BASE_OFF +
                      (uintptr_t)idx * PLAYER_STRIDE + ENTITY_TRANSFORM_OFF;
    if (!mem_readable(maddr, 16 * sizeof(float)))
        return false;
    const volatile float *m = (const volatile float *)maddr;

    float r[3] = { -m[0], -m[1], -m[2] };
    float u[3] = {  m[4],  m[5],  m[6] };
    float f[3] = {  m[8],  m[9],  m[10] };
    float p[3] = {  m[12], m[13], m[14] };

    float lr = dot3(r, r), lu = dot3(u, u), lf = dot3(f, f);
    if (!(lr >= 0.9f && lr <= 1.1f) ||
        !(lu >= 0.9f && lu <= 1.1f) ||
        !(lf >= 0.9f && lf <= 1.1f))
        return false;
    if (fabsf(dot3(r, u)) > 0.1f || fabsf(dot3(r, f)) > 0.1f ||
        fabsf(dot3(u, f)) > 0.1f)
        return false;
    for (int i = 0; i < 3; i++) {
        if (!(p[i] == p[i]) || p[i] > 1.0e6f || p[i] < -1.0e6f)
            return false;
    }
    if (p[0] * p[0] + p[1] * p[1] + p[2] * p[2] < 1.0f)
        return false; /* not in a world yet */

    normalize3(r);
    normalize3(u);
    normalize3(f);
    for (int i = 0; i < 3; i++) {
        g_car_pos[i] = p[i];
        g_car_right[i] = r[i];
        g_car_up[i] = u[i];
        g_car_fwd[i] = f[i];
    }
    g_car_ok = true;
    return true;
}

/* Rotate v around unit axis k by angle a (Rodrigues). */
static void rotate_axis(float *v, const float *k, float a)
{
    float c = cosf(a), s = sinf(a);
    float cr[3];
    float kv = dot3(k, v);
    cross3(k, v, cr);
    for (int i = 0; i < 3; i++)
        v[i] = v[i] * c + cr[i] * s + k[i] * kv * (1.0f - c);
}

/* The game's view basis satisfies  r = f x u  and  u = r x f
 * (equivalently r x u = -f).  Using u x f here flips the right axis and
 * breaks winding/culling. */
static void orthonormalize(void)
{
    normalize3(g_fwd);
    cross3(g_fwd, g_up, g_right);
    normalize3(g_right);
    cross3(g_right, g_fwd, g_up);
    normalize3(g_up);
}

/* Rotate the current basis so forward points at target, preserving roll. */
static void aim_at(const float *target)
{
    float dir[3] = { target[0] - g_pos[0], target[1] - g_pos[1], target[2] - g_pos[2] };
    float len = sqrtf(dot3(dir, dir));
    if (len < 1e-4f)
        return;
    dir[0] /= len; dir[1] /= len; dir[2] /= len;

    float axis[3];
    cross3(g_fwd, dir, axis);
    float s = sqrtf(dot3(axis, axis));
    float c = dot3(g_fwd, dir);
    if (s < 1e-6f) {
        if (c < 0.0f) {
            /* Opposite direction: turn around the up axis. */
            rotate_axis(g_fwd, g_up, 3.14159265f);
            rotate_axis(g_right, g_up, 3.14159265f);
        }
        return;
    }
    axis[0] /= s; axis[1] /= s; axis[2] /= s;
    float angle = atan2f(s, c);
    rotate_axis(g_fwd, axis, angle);
    rotate_axis(g_up, axis, angle);
    rotate_axis(g_right, axis, angle);
    orthonormalize();
}

/* Keep the game's own camera pose (the matrix SetTransform was called with
 * before we replace it).  It is the chase camera, rigidly attached to the
 * player car, and therefore a usable car-relative reference. */
static void capture_game_pose(const void *transform)
{
    const float *tr = (const float *)transform;
    float r[3] = { -tr[0], -tr[1], -tr[2] };
    float u[3] = { tr[4], tr[5], tr[6] };
    float f[3] = { tr[8], tr[9], tr[10] };
    float p[3] = { tr[12], tr[13], tr[14] };

    float len_r = dot3(r, r), len_u = dot3(u, u), len_f = dot3(f, f);
    if (!(len_r >= 0.9f && len_r <= 1.1f) ||
        !(len_u >= 0.9f && len_u <= 1.1f) ||
        !(len_f >= 0.9f && len_f <= 1.1f)) {
        g_game_pose_ok = false;
        return;
    }
    for (int i = 0; i < 3; i++) {
        if (!(p[i] == p[i]) || p[i] > 1.0e6f || p[i] < -1.0e6f) {
            g_game_pose_ok = false;
            return;
        }
        g_game_pos[i] = p[i];
        g_game_right[i] = r[i];
        g_game_up[i] = u[i];
        g_game_fwd[i] = f[i];
    }
    g_game_pose_ok = true;
}

/* Place the camera in the chase-camera frame (car follow) and/or aim it at
 * the point the chase camera looks at (look-at). */
/* Follow/look-at anchor: the local car body when available, otherwise the
 * game's chase-camera pose (kept for modes where the entity is not exposed). */
static void apply_follow_and_look(void)
{
    bool body = g_car_ok;
    if (!body && !g_game_pose_ok)
        return;
    const float *ap = body ? g_car_pos : g_game_pos;
    const float *ar = body ? g_car_right : g_game_right;
    const float *au = body ? g_car_up : g_game_up;
    const float *af = body ? g_car_fwd : g_game_fwd;

    if (g_follow) {
        if (g_follow_sync) {
            float d[3] = { g_pos[0] - ap[0], g_pos[1] - ap[1], g_pos[2] - ap[2] };
            g_off[0] = dot3(d, ar);
            g_off[1] = dot3(d, au);
            g_off[2] = dot3(d, af);
            g_follow_sync = false;
            cam_log("follow: %s offset %.2f %.2f %.2f",
                    body ? "body" : "chase", g_off[0], g_off[1], g_off[2]);
        }
        for (int i = 0; i < 3; i++)
            g_pos[i] = ap[i] + ar[i] * g_off[0] + au[i] * g_off[1] + af[i] * g_off[2];
    }

    if (g_look_at) {
        float target[3];
        if (body) {
            for (int i = 0; i < 3; i++)
                target[i] = g_car_pos[i] + g_car_up[i] * g_target_height;
        } else {
            for (int i = 0; i < 3; i++)
                target[i] = g_game_pos[i] + g_game_fwd[i] * g_look_dist;
        }
        aim_at(target);
    }
}

/* Orbit: spherical position around the car, aimed at it.  yaw 0 = behind the
 * car, positive pitch raises the camera. */
static void apply_orbit(void)
{
    if (!g_car_ok)
        return;
    float cp = cosf(g_orbit_pitch), sp = sinf(g_orbit_pitch);
    float cy = cosf(g_orbit_yaw), sy = sinf(g_orbit_yaw);
    float target[3], dir[3];
    for (int i = 0; i < 3; i++) {
        target[i] = g_car_pos[i] + g_car_up[i] * g_orbit_height;
        dir[i] = -g_car_fwd[i] * cy * cp + g_car_right[i] * sy * cp + g_car_up[i] * sp;
        g_pos[i] = target[i] + dir[i] * g_orbit_dist;
        g_fwd[i] = target[i] - g_pos[i];
        g_up[i] = g_car_up[i];
    }
    orthonormalize();
}

/* ---- camera path ----------------------------------------------------- */

static float catmull_rom(float p0, float p1, float p2, float p3, float u)
{
    float u2 = u * u;
    float u3 = u2 * u;
    return 0.5f * ((2.0f * p1) +
                   (-p0 + p2) * u +
                   (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * u2 +
                   (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * u3);
}

/* Basis (right/up/forward) -> quaternion of the game transform matrix. */
static void basis_quat(const float *r, const float *u, const float *f, float *q)
{
    float m00 = -r[0], m01 = -r[1], m02 = -r[2];
    float m10 =  u[0], m11 =  u[1], m12 =  u[2];
    float m20 =  f[0], m21 =  f[1], m22 =  f[2];
    float tr = m00 + m11 + m22;
    if (tr > 0.0f) {
        float s = sqrtf(tr + 1.0f) * 2.0f;
        q[3] = 0.25f * s;
        q[0] = (m21 - m12) / s;
        q[1] = (m02 - m20) / s;
        q[2] = (m10 - m01) / s;
    } else if (m00 > m11 && m00 > m22) {
        float s = sqrtf(1.0f + m00 - m11 - m22) * 2.0f;
        q[3] = (m21 - m12) / s;
        q[0] = 0.25f * s;
        q[1] = (m01 + m10) / s;
        q[2] = (m02 + m20) / s;
    } else if (m11 > m22) {
        float s = sqrtf(1.0f + m11 - m00 - m22) * 2.0f;
        q[3] = (m02 - m20) / s;
        q[0] = (m01 + m10) / s;
        q[1] = 0.25f * s;
        q[2] = (m12 + m21) / s;
    } else {
        float s = sqrtf(1.0f + m22 - m00 - m11) * 2.0f;
        q[3] = (m10 - m01) / s;
        q[0] = (m02 + m20) / s;
        q[1] = (m12 + m21) / s;
        q[2] = 0.25f * s;
    }
}

/* Quaternion -> game transform basis. */
static void quat_basis(const float *q, float *r, float *u, float *f)
{
    float x = q[0], y = q[1], z = q[2], w = q[3];
    float xx = x * x, yy = y * y, zz = z * z;
    float xy = x * y, xz = x * z, yz = y * z;
    float wx = w * x, wy = w * y, wz = w * z;
    float m00 = 1.0f - 2.0f * (yy + zz);
    float m01 = 2.0f * (xy - wz);
    float m02 = 2.0f * (xz + wy);
    float m10 = 2.0f * (xy + wz);
    float m11 = 1.0f - 2.0f * (xx + zz);
    float m12 = 2.0f * (yz - wx);
    float m20 = 2.0f * (xz - wy);
    float m21 = 2.0f * (yz + wx);
    float m22 = 1.0f - 2.0f * (xx + yy);
    r[0] = -m00; r[1] = -m01; r[2] = -m02;
    u[0] =  m10; u[1] =  m11; u[2] =  m12;
    f[0] =  m20; f[1] =  m21; f[2] =  m22;
}

static float path_total(void)
{
    return (g_path_count > 1) ? (float)(g_path_count - 1) * g_path_seg : 0.0f;
}

/* Evaluate the path at t seconds and write it into the live camera pose. */
static void path_apply(float t)
{
    if (g_path_count < 2)
        return;
    float total = path_total();
    if (t < 0.0f) t = 0.0f;
    if (t > total) t = total;
    int seg = (int)(t / g_path_seg);
    if (seg > g_path_count - 2)
        seg = g_path_count - 2;
    float u = (t - (float)seg * g_path_seg) / g_path_seg;

    int i0 = (seg > 0) ? seg - 1 : 0;
    int i1 = seg;
    int i2 = seg + 1;
    int i3 = (seg + 2 < g_path_count) ? seg + 2 : g_path_count - 1;
    const cam_path_key *k0 = &g_path_keys[i0];
    const cam_path_key *k1 = &g_path_keys[i1];
    const cam_path_key *k2 = &g_path_keys[i2];
    const cam_path_key *k3 = &g_path_keys[i3];

    for (int c = 0; c < 3; c++)
        g_pos[c] = catmull_rom(k0->pos[c], k1->pos[c], k2->pos[c], k3->pos[c], u);
    float fov = catmull_rom(k0->fov, k1->fov, k2->fov, k3->fov, u);
    if (fov < 20.0f) fov = 20.0f;
    if (fov > 120.0f) fov = 120.0f;
    g_fov = fov;

    float q0[4], q1[4], q2[4], q3[4];
    basis_quat(k0->right, k0->up, k0->fwd, q0);
    basis_quat(k1->right, k1->up, k1->fwd, q1);
    basis_quat(k2->right, k2->up, k2->fwd, q2);
    basis_quat(k3->right, k3->up, k3->fwd, q3);
    /* Keep all four quaternions in the same hemisphere before blending. */
    float d0 = q0[0]*q1[0]+q0[1]*q1[1]+q0[2]*q1[2]+q0[3]*q1[3];
    float d2 = q2[0]*q1[0]+q2[1]*q1[1]+q2[2]*q1[2]+q2[3]*q1[3];
    float d3 = q3[0]*q1[0]+q3[1]*q1[1]+q3[2]*q1[2]+q3[3]*q1[3];
    for (int c = 0; c < 4; c++) {
        if (d0 < 0.0f) q0[c] = -q0[c];
        if (d2 < 0.0f) q2[c] = -q2[c];
        if (d3 < 0.0f) q3[c] = -q3[c];
    }
    float q[4];
    for (int c = 0; c < 4; c++)
        q[c] = catmull_rom(q0[c], q1[c], q2[c], q3[c], u);
    float qlen = sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
    if (qlen > 1e-6f) {
        for (int c = 0; c < 4; c++)
            q[c] /= qlen;
    } else {
        q[0] = q[1] = q[2] = 0.0f;
        q[3] = 1.0f;
    }
    quat_basis(q, g_right, g_up, g_fwd);
    orthonormalize();
}

static void path_save(void)
{
    char path[MAX_PATH];
    if (!data_path("hr_camera_path.txt", path, sizeof(path)))
        return;
    FILE *f = fopen(path, "wb");
    if (!f) {
        cam_log("path: cannot write %s", path);
        return;
    }
    fprintf(f, "# HR Camera Toolkit camera path\n");
    fprintf(f, "seg %.4f\n", g_path_seg);
    fprintf(f, "loop %d\n", g_path_loop ? 1 : 0);
    fprintf(f, "count %d\n", g_path_count);
    for (int i = 0; i < g_path_count; i++) {
        const cam_path_key *k = &g_path_keys[i];
        fprintf(f, "key %.9g %.9g %.9g  %.9g %.9g %.9g  %.9g %.9g %.9g  %.9g %.9g %.9g  %.9g\n",
                k->pos[0], k->pos[1], k->pos[2],
                k->right[0], k->right[1], k->right[2],
                k->up[0], k->up[1], k->up[2],
                k->fwd[0], k->fwd[1], k->fwd[2],
                k->fov);
    }
    fclose(f);
    cam_log("path: saved %d keys to %s", g_path_count, path);
}

static void path_load(void)
{
    char path[MAX_PATH];
    if (!data_path("hr_camera_path.txt", path, sizeof(path)))
        return;
    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    char line[512];
    int loaded = 0;
    while (fgets(line, sizeof(line), f)) {
        char *p = cfg_trim(line);
        if (!*p || *p == '#')
            continue;
        if (!strncmp(p, "seg ", 4)) {
            float v = (float)atof(p + 4);
            if (v >= 0.1f && v <= 60.0f)
                g_path_seg = v;
        } else if (!strncmp(p, "loop ", 5)) {
            g_path_loop = atoi(p + 5) != 0;
        } else if (!strncmp(p, "key ", 4)) {
            if (loaded >= CAM_PATH_MAX_KEYS)
                continue;
            cam_path_key *k = &g_path_keys[loaded];
            if (sscanf(p + 4,
                       "%f %f %f %f %f %f %f %f %f %f %f %f %f",
                       &k->pos[0], &k->pos[1], &k->pos[2],
                       &k->right[0], &k->right[1], &k->right[2],
                       &k->up[0], &k->up[1], &k->up[2],
                       &k->fwd[0], &k->fwd[1], &k->fwd[2],
                       &k->fov) == 13)
                loaded++;
        }
    }
    fclose(f);
    g_path_count = loaded;
    cam_log("path: loaded %d keys from %s", g_path_count, path);
}

static void path_add_key(void)
{
    if (g_path_count >= CAM_PATH_MAX_KEYS) {
        cam_log("path: key limit reached (%d)", CAM_PATH_MAX_KEYS);
        return;
    }
    cam_path_key *k = &g_path_keys[g_path_count++];
    memcpy(k->pos, g_pos, sizeof(k->pos));
    memcpy(k->right, g_right, sizeof(k->right));
    memcpy(k->up, g_up, sizeof(k->up));
    memcpy(k->fwd, g_fwd, sizeof(k->fwd));
    k->fov = g_fov;
    cam_log("path: key %d pos %.1f %.1f %.1f fov %.1f", g_path_count,
            k->pos[0], k->pos[1], k->pos[2], k->fov);
    path_save();
}

static void path_remove_last(void)
{
    if (g_path_count > 0)
        g_path_count--;
    if (g_path_count < 2)
        g_path_playing = false;
    path_save();
}

static void path_clear(void)
{
    g_path_count = 0;
    g_path_playing = false;
    g_path_time = 0.0f;
    path_save();
}

/* Matrix expected by CgsGraphics::Camera::SetTransform.  With r/u/f the real
 * camera axes (view columns), the stored transform is:
 *   row0 = (-r.x, -r.y, -r.z, 0)
 *   row1 = ( u.x,  u.y,  u.z, 0)
 *   row2 = ( f.x,  f.y,  f.z, 0)
 *   row3 = (pos.x, pos.y, pos.z, 1) */
static void build_transform(float *m)
{
    m[0] = -g_right[0]; m[1] = -g_right[1]; m[2] = -g_right[2]; m[3] = 0.0f;
    m[4] =  g_up[0];    m[5] =  g_up[1];    m[6] =  g_up[2];    m[7] = 0.0f;
    m[8] =  g_fwd[0];   m[9] =  g_fwd[1];   m[10] = g_fwd[2];   m[11] = 0.0f;
    m[12] = g_pos[0];   m[13] = g_pos[1];   m[14] = g_pos[2];   m[15] = 1.0f;
}

static bool capture_pose(void *camera)
{
    if (!camera)
        return false;

    /* The transform at camera+0x100 is the exact input SetTransform used for
     * this frame, so feeding it back reproduces the view.  Its rows carry the
     * view basis in column form (see build_transform):
     *   r = -row0, u = row1, f = row2, pos = row3.xyz */
    const float *tr = (const float *)((const char *)camera + CAM_TRANSFORM);
    cam_log("tr16: %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f",
            tr[0], tr[1], tr[2], tr[3], tr[4], tr[5], tr[6], tr[7],
            tr[8], tr[9], tr[10], tr[11], tr[12], tr[13], tr[14], tr[15]);
    {
        float *st = (float *)camera_state();
        if (st) {
            unsigned char *sb = (unsigned char *)st;
            cam_log("state: fovdeg %.3f aspect %.4f flags %02X %02X %02X %02X "
                    "prev %.3f %.3f %.3f %.3f",
                    st[32], st[33], sb[0xD0], sb[0xD1], sb[0xD3], sb[0xD4],
                    st[16], st[17], st[18], st[19]);
        }
    }
    g_right[0] = -tr[0]; g_right[1] = -tr[1]; g_right[2] = -tr[2];
    g_up[0] = tr[4];     g_up[1] = tr[5];     g_up[2] = tr[6];
    g_fwd[0] = tr[8];    g_fwd[1] = tr[9];    g_fwd[2] = tr[10];
    g_pos[0] = tr[12];   g_pos[1] = tr[13];   g_pos[2] = tr[14];

    bool finite = true;
    for (int i = 0; i < 3; i++) {
        if (!(g_pos[i] == g_pos[i]) || g_pos[i] > 1.0e6f || g_pos[i] < -1.0e6f)
            finite = false;
        if (!(g_right[i] == g_right[i]) || !(g_up[i] == g_up[i]) || !(g_fwd[i] == g_fwd[i]))
            finite = false;
    }

    float len_r = dot3(g_right, g_right);
    float len_u = dot3(g_up, g_up);
    float len_f = dot3(g_fwd, g_fwd);
    if (!finite ||
        len_r < 0.9f || len_r > 1.1f ||
        len_u < 0.9f || len_u > 1.1f ||
        len_f < 0.9f || len_f > 1.1f ||
        fabsf(dot3(g_right, g_up)) > 0.1f ||
        fabsf(dot3(g_right, g_fwd)) > 0.1f ||
        fabsf(dot3(g_up, g_fwd)) > 0.1f) {
        cam_log("capture rejected: invalid transform basis "
                "len %.3f %.3f %.3f", len_r, len_u, len_f);
        return false;
    }

    /* The not-yet-initialised camera sits at the world origin with identity
     * axes; that would drop the free camera at (0,0,0). */
    if (g_pos[0] * g_pos[0] + g_pos[1] * g_pos[1] + g_pos[2] * g_pos[2] < 1.0f) {
        cam_log("capture rejected: camera at origin");
        return false;
    }

    normalize3(g_right);
    normalize3(g_up);
    normalize3(g_fwd);
    orthonormalize();

    /* Start with the game's current horizontal FOV so enabling the free
     * camera does not zoom the image.  camera+0x140 is radians. */
    float fov_rad = *(const float *)((const char *)camera + CAM_FOV_H);
    if (fov_rad > 0.2f && fov_rad < 2.5f) {
        g_fov = fov_rad * 57.29577951f;
        if (g_fov < 20.0f) g_fov = 20.0f;
        if (g_fov > 120.0f) g_fov = 120.0f;
    }

    cam_log("capture pos %.2f %.2f %.2f fov %.1f "
            "R %.3f %.3f %.3f U %.3f %.3f %.3f F %.3f %.3f %.3f",
            g_pos[0], g_pos[1], g_pos[2], g_fov,
            g_right[0], g_right[1], g_right[2],
            g_up[0], g_up[1], g_up[2],
            g_fwd[0], g_fwd[1], g_fwd[2]);
    return true;
}

static void apply_fov(void *camera)
{
    unsigned char *c = (unsigned char *)camera;
    float aspect = *(float *)(c + CAM_ASPECT);
    if (!(aspect > 0.1f && aspect < 10.0f))
        aspect = 16.0f / 9.0f;

    float fov_h = g_fov * 3.14159265358979323846f / 180.0f;
    float tan_h = tanf(fov_h * 0.5f);
    if (tan_h < 1e-4f)
        tan_h = 1e-4f;
    float tan_v = tan_h / aspect;
    float fov_v = 2.0f * atanf(tan_v);

    *(float *)(c + CAM_FOV_H) = fov_h;
    *(float *)(c + CAM_ONE_TAN_H) = 1.0f / tan_h;
    *(float *)(c + CAM_TAN_H) = tan_h;
    *(float *)(c + CAM_FOV_V) = fov_v;
    *(float *)(c + CAM_ONE_TAN_V) = 1.0f / tan_v;
    *(float *)(c + CAM_TAN_V) = tan_v;
}

static bool key_down(int vk)
{
    if (vk <= 0 || vk > 0xFF)
        return false;
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static void update_dt(void)
{
    if (!g_timer_ok)
        return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double d = (double)(now.QuadPart - g_last.QuadPart) / (double)g_freq.QuadPart;
    g_last = now;
    if (d > 0.0 && d < 0.5)
        g_dt = (float)d;
}

/* Orbit controls: arrows orbit, forward/back change the radius, FOV keys zoom. */
static void apply_orbit_input(void)
{
    float rot = g_rot_speed * g_dt;
    if (key_down(g_key_look_left)) g_orbit_yaw -= rot;
    if (key_down(g_key_look_right)) g_orbit_yaw += rot;
    if (key_down(g_key_look_up)) g_orbit_pitch += rot;
    if (key_down(g_key_look_down)) g_orbit_pitch -= rot;
    if (g_orbit_pitch > 1.3f) g_orbit_pitch = 1.3f;
    if (g_orbit_pitch < -1.3f) g_orbit_pitch = -1.3f;
    if (g_orbit_yaw > 3.14159265f) g_orbit_yaw -= 6.28318531f;
    if (g_orbit_yaw < -3.14159265f) g_orbit_yaw += 6.28318531f;

    float d = g_move_speed * g_dt;
    if (key_down(g_key_forward)) g_orbit_dist -= d;
    if (key_down(g_key_back)) g_orbit_dist += d;
    if (g_orbit_dist < 1.0f) g_orbit_dist = 1.0f;
    if (g_orbit_dist > 80.0f) g_orbit_dist = 80.0f;

    if (key_down(g_key_fov_in)) g_fov += 30.0f * g_dt;
    if (key_down(g_key_fov_out)) g_fov -= 30.0f * g_dt;
    if (g_fov < 20.0f) g_fov = 20.0f;
    if (g_fov > 120.0f) g_fov = 120.0f;
}

static void apply_input(void)
{
    float speed = g_move_speed * g_dt;
    if (key_down(g_key_boost))
        speed *= 4.0f;

    float dx = 0.0f, dy = 0.0f, dz = 0.0f;
    if (key_down(g_key_forward)) dz += speed;
    if (key_down(g_key_back)) dz -= speed;
    if (key_down(g_key_right)) dx += speed;
    if (key_down(g_key_left)) dx -= speed;
    if (key_down(g_key_up)) dy += speed;
    if (key_down(g_key_down)) dy -= speed;

    if (g_follow && (g_car_ok || g_game_pose_ok)) {
        /* Following: the keys move the offset inside the follow anchor (car
         * body when available, chase camera otherwise).  The key delta is in
         * view space, so project it onto the anchor basis first. */
        const float *br = g_car_ok ? g_car_right : g_game_right;
        const float *bu = g_car_ok ? g_car_up : g_game_up;
        const float *bf = g_car_ok ? g_car_fwd : g_game_fwd;
        float dv[3];
        for (int i = 0; i < 3; i++)
            dv[i] = g_right[i] * dx + g_up[i] * dy + g_fwd[i] * dz;
        g_off[0] += dot3(dv, br);
        g_off[1] += dot3(dv, bu);
        g_off[2] += dot3(dv, bf);
    } else {
        for (int i = 0; i < 3; i++)
            g_pos[i] += g_right[i] * dx + g_up[i] * dy + g_fwd[i] * dz;
    }

    float rot = g_rot_speed * g_dt;
    /* Real camera axes: right, up, forward(view direction).  Pitch rotates
     * up+forward about right, yaw rotates right+forward about up, roll rotates
     * right+up about forward. */
    if (key_down(g_key_look_left)) {
        rotate_axis(g_right, g_up, rot);
        rotate_axis(g_fwd, g_up, rot);
    }
    if (key_down(g_key_look_right)) {
        rotate_axis(g_right, g_up, -rot);
        rotate_axis(g_fwd, g_up, -rot);
    }
    if (key_down(g_key_look_up)) {
        rotate_axis(g_up, g_right, rot);
        rotate_axis(g_fwd, g_right, rot);
    }
    if (key_down(g_key_look_down)) {
        rotate_axis(g_up, g_right, -rot);
        rotate_axis(g_fwd, g_right, -rot);
    }
    if (key_down(g_key_roll_left)) {
        rotate_axis(g_right, g_fwd, -rot);
        rotate_axis(g_up, g_fwd, -rot);
    }
    if (key_down(g_key_roll_right)) {
        rotate_axis(g_right, g_fwd, rot);
        rotate_axis(g_up, g_fwd, rot);
    }

    if (key_down(g_key_look_left) || key_down(g_key_look_right) ||
        key_down(g_key_look_up) || key_down(g_key_look_down) ||
        key_down(g_key_roll_left) || key_down(g_key_roll_right))
        orthonormalize();

    if (key_down(g_key_fov_in))
        g_fov += 30.0f * g_dt;
    if (key_down(g_key_fov_out))
        g_fov -= 30.0f * g_dt;
    if (g_fov < 20.0f) g_fov = 20.0f;
    if (g_fov > 120.0f) g_fov = 120.0f;
}

static void __thiscall hk_set_transform(void *camera, const void *transform)
{
    void *main_cam = main_camera();

    /* Enabling is deferred to the first hook call so the pose is captured
     * from the very frame we start overriding; capturing at the key press
     * would use the previous frame's camera and produce a visible jump. */
    if (!g_active && g_pending_enable && main_cam && camera == main_cam) {
        ((SetTransformFn)g_trampoline)(camera, transform);
        if (capture_pose(camera)) {
            update_dt();
            g_active = true;
            g_log_feed = true;
            cam_log("free camera enabled");
            log_player_chain();
        } else {
            cam_log("free camera not enabled: camera pose not ready");
        }
        g_pending_enable = false;
        return;
    }

    if (!g_active || !main_cam || camera != main_cam) {
        ((SetTransformFn)g_trampoline)(camera, transform);
        return;
    }

    update_dt();
    capture_game_pose(transform);
    car_pose();
    if (g_path_playing && g_path_count >= 2) {
        path_apply(g_path_time);
        g_path_time += g_dt;
        float total = path_total();
        if (g_path_time >= total) {
            if (g_path_loop) {
                g_path_time = (total > 0.0f) ? fmodf(g_path_time, total) : 0.0f;
            } else {
                g_path_time = total;
                g_path_playing = false;
                cam_log("path: finished");
            }
        }
    } else if (g_orbit && g_car_ok) {
        apply_orbit_input();
        apply_orbit();
    } else {
        apply_input();
        apply_follow_and_look();
    }

    {
        static unsigned int log_frame = 0;
        if ((++log_frame % 120u) == 0u) {
            cam_log("chase: pos %.2f %.2f %.2f fwd %.2f %.2f %.2f | car %s %.2f %.2f %.2f | cam %.2f %.2f %.2f",
                    g_game_pos[0], g_game_pos[1], g_game_pos[2],
                    g_game_fwd[0], g_game_fwd[1], g_game_fwd[2],
                    g_car_ok ? "yes" : "no ",
                    g_car_pos[0], g_car_pos[1], g_car_pos[2],
                    g_pos[0], g_pos[1], g_pos[2]);
        }
    }

    /* SetTransform starts with movaps on this pointer, so it must be
     * 16-byte aligned or the CPU raises #GP and the game dies. */
    float tr[16] __attribute__((aligned(16)));
    build_transform(tr);

    /* The game stores non-matrix data in the unused w slots of the transform
     * (the 16th float changes per scene and looks like a lighting/time
     * parameter).  Overwriting it with 1.0 changes the whole scene, so keep
     * whatever the game passed for this frame. */
    {
        const float *game_tr = (const float *)transform;
        tr[3] = game_tr[3];
        tr[7] = game_tr[7];
        tr[11] = game_tr[11];
        tr[15] = game_tr[15];
    }

    if (g_log_feed) {
        cam_log("feed16: %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f",
                tr[0], tr[1], tr[2], tr[3], tr[4], tr[5], tr[6], tr[7],
                tr[8], tr[9], tr[10], tr[11], tr[12], tr[13], tr[14], tr[15]);
    }

    /* Let the game derive view + camera+0x100 from our transform, exactly as
     * it does for its own camera.  Do not touch the caller's matrix. */
    ((SetTransformFn)g_trampoline)(camera, tr);

    if (g_log_feed) {
        const float *post = (const float *)((const char *)camera + CAM_TRANSFORM);
        cam_log("post16: %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f",
                post[0], post[1], post[2], post[3], post[4], post[5], post[6], post[7],
                post[8], post[9], post[10], post[11], post[12], post[13], post[14], post[15]);
        g_log_feed = false;
    }

    apply_fov(camera);
    ((UpdateProjectionFn)UPDATE_PROJECTION_VA)(camera);

    /* Publish our pose the same way the game's own photo camera does: start
     * from a freshly initialised camera state and set only transform + FOV.
     * The gameplay state carries chase-camera position / velocity / focus
     * leftovers that no longer describe this camera, and mixing them with a
     * rotated transform upsets screen-space effects. */
    float *state = (float *)camera_state();
    if (state) {
        memcpy((char *)state + STATE_TRANSFORM, tr, 16 * sizeof(float));
        memcpy((char *)state + STATE_PREV_TRANSFORM, tr, 16 * sizeof(float));
        *(float *)((char *)state + STATE_FOV_DEG) = g_fov;
    }
}

static bool install_hook(void)
{
    const unsigned char expected[7] = { 0x8B, 0x44, 0x24, 0x04, 0x0F, 0x28, 0x00 };
    unsigned char *site = (unsigned char *)SET_TRANSFORM_VA;
    if (memcmp(site, expected, sizeof(expected)) != 0) {
        cam_log("hook site mismatch: %02X %02X %02X %02X %02X %02X %02X",
                site[0], site[1], site[2], site[3], site[4], site[5], site[6]);
        return false;
    }

    g_trampoline = VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!g_trampoline)
        return false;

    unsigned char *tramp = (unsigned char *)g_trampoline;
    memcpy(tramp, site, sizeof(expected));
    tramp[7] = 0xE9;
    *(int32_t *)(tramp + 8) = (int32_t)((site + sizeof(expected)) - (tramp + 12));

    DWORD old_protect = 0;
    if (!VirtualProtect(site, sizeof(expected), PAGE_EXECUTE_READWRITE, &old_protect))
        return false;
    site[0] = 0xE9;
    *(int32_t *)(site + 1) = (int32_t)((unsigned char *)&hk_set_transform - (site + 5));
    site[5] = 0x90;
    site[6] = 0x90;
    VirtualProtect(site, sizeof(expected), old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(expected));

    cam_log("camera hook installed at 0x%p (trampoline 0x%p)", site, tramp);
    return true;
}

void hr_camera_start(void)
{
    static bool started = false;
    if (started)
        return;
    started = true;

    g_timer_ok = QueryPerformanceFrequency(&g_freq) != 0;
    QueryPerformanceCounter(&g_last);

    load_config();
    path_load();

    g_hook_ok = install_hook();
    if (!g_hook_ok)
        cam_log("camera hook not installed");
}

void hr_camera_tick(void)
{
    hud_hide_tick();

    static bool reload_down = false;
    bool reload = key_down(g_key_reload);
    if (reload && !reload_down) {
        load_config();
        cam_log("config reloaded (%s)", g_config_path);
    }
    reload_down = reload;

    static bool add_down = false;
    bool add = key_down(g_key_add);
    if (add && !add_down) {
        if (!g_active)
            cam_log("path: enable the camera before adding keys");
        else if (g_path_playing)
            cam_log("path: stop playback before adding keys");
        else
            path_add_key();
    }
    add_down = add;

    static bool play_down = false;
    bool play = key_down(g_key_play);
    if (play && !play_down) {
        if (g_path_playing) {
            g_path_playing = false;
            cam_log("path: stopped");
        } else if (g_path_count < 2) {
            cam_log("path: need at least 2 keys");
        } else if (!g_active) {
            cam_log("path: enable the camera before playing");
        } else {
            g_path_playing = true;
            g_path_time = 0.0f;
            cam_log("path: playing %d keys (%.1fs)", g_path_count, path_total());
        }
    }
    play_down = play;

    static bool toggle_down = false;
    bool toggle = key_down(g_key_camera);
    if (toggle && !toggle_down) {
        if (g_active) {
            g_active = false;
            g_pending_enable = false;
            g_path_playing = false;
            cam_log("free camera off");
        } else if (g_pending_enable) {
            g_pending_enable = false;
            cam_log("free camera enable cancelled");
        } else {
            g_pending_enable = true;
            g_follow_sync = g_follow;
            cam_log("free camera enable requested");
        }
    }
    toggle_down = toggle;
}

int hr_camera_key_toggle_ui(void)
{
    return g_key_ui;
}

int hr_camera_is_active(void)
{
    return g_active ? 1 : 0;
}

void hr_camera_draw_ui(void)
{
    if (!g_hook_ok) {
        ImGui::TextUnformatted("Camera hook: not installed (unsupported build?)");
        return;
    }

    bool active = g_active || g_pending_enable;
    if (ImGui::Checkbox("Free camera", &active)) {
        if (active && !g_active) {
            g_pending_enable = true;
            g_follow_sync = g_follow;
        } else if (!active) {
            g_active = false;
            g_pending_enable = false;
        }
    }
    ImGui::SameLine();
    ImGui::TextDisabled(g_active ? "active" : (g_pending_enable ? "enabling..." : "off"));

    ImGui::SliderFloat("FOV", &g_fov, 20.0f, 120.0f, "%.1f deg");
    ImGui::SliderFloat("Move speed", &g_move_speed, 1.0f, 120.0f, "%.1f m/s");
    ImGui::SliderFloat("Rotate speed", &g_rot_speed, 0.2f, 6.0f, "%.2f rad/s");
    ImGui::Text("Pos: %.1f %.1f %.1f", g_pos[0], g_pos[1], g_pos[2]);

    ImGui::Separator();
    ImGui::TextUnformatted("HUD");
    if (ImGui::Checkbox("Hide HUD (all)", &g_hud_hide))
        cam_log("hud hide option %s", g_hud_hide ? "on" : "off");
    ImGui::SameLine();
    {
        uint32_t base = hud_object();
        uint32_t value = 0;
        if (base && read_u32((uintptr_t)base + HUD_RENDER_FLAG_OFF, &value))
            ImGui::TextDisabled("render flag %d", (int)(value & 0xFF));
        else
            ImGui::TextDisabled(g_hud_hide ? "waiting for gameplay..." : "off");
    }

    ImGui::Separator();
    ImGui::TextUnformatted("Car");
    if (g_car_ok)
        ImGui::TextDisabled("body transform: available (%.1f %.1f %.1f)",
                            g_car_pos[0], g_car_pos[1], g_car_pos[2]);
    else
        ImGui::TextDisabled("body transform: waiting for gameplay");
    if (ImGui::Checkbox("Follow car", &g_follow) && g_follow) {
        g_follow_sync = true;
        g_orbit = false;
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("Look at car", &g_look_at) && g_look_at)
        g_orbit = false;
    if (g_follow) {
        ImGui::SliderFloat("Offset right", &g_off[0], -50.0f, 50.0f, "%.1f m");
        ImGui::SliderFloat("Offset up", &g_off[1], -50.0f, 50.0f, "%.1f m");
        ImGui::SliderFloat("Offset forward", &g_off[2], -80.0f, 80.0f, "%.1f m");
    }
    if (g_look_at) {
        ImGui::SliderFloat("Target height", &g_target_height, -2.0f, 5.0f, "%.1f m");
        if (!g_car_ok)
            ImGui::SliderFloat("Chase distance", &g_look_dist, 0.0f, 40.0f, "%.1f m");
    }
    if (ImGui::Checkbox("Orbit car", &g_orbit) && g_orbit) {
        g_follow = false;
        g_look_at = false;
    }
    if (g_orbit) {
        ImGui::SliderFloat("Orbit distance", &g_orbit_dist, 1.0f, 80.0f, "%.1f m");
        ImGui::SliderFloat("Orbit height", &g_orbit_height, -2.0f, 10.0f, "%.1f m");
        ImGui::SliderFloat("Orbit yaw", &g_orbit_yaw, -3.15f, 3.15f, "%.2f rad");
        ImGui::SliderFloat("Orbit pitch", &g_orbit_pitch, -1.3f, 1.3f, "%.2f rad");
        ImGui::TextDisabled("arrows: yaw/pitch, forward/back: distance");
    }

    ImGui::Separator();
    ImGui::TextUnformatted("Path");
    ImGui::Text("%d keys, %.1f s total", g_path_count, path_total());
    if (ImGui::Button("Add key"))
        path_add_key();
    ImGui::SameLine();
    if (ImGui::Button("Remove last"))
        path_remove_last();
    ImGui::SameLine();
    if (ImGui::Button("Clear"))
        path_clear();
    bool playing = g_path_playing;
    if (ImGui::Checkbox("Play", &playing)) {
        if (playing) {
            if (!g_active)
                cam_log("path: enable the camera before playing");
            else if (g_path_count < 2)
                cam_log("path: need at least 2 keys");
            else {
                g_path_playing = true;
                g_path_time = 0.0f;
            }
        } else {
            g_path_playing = false;
        }
    }
    ImGui::SameLine();
    ImGui::Checkbox("Loop", &g_path_loop);
    ImGui::SliderFloat("Segment", &g_path_seg, 0.2f, 10.0f, "%.2f s");
    if (g_path_playing || g_path_time > 0.0f) {
        float total = path_total();
        float frac = (total > 0.0f) ? g_path_time / total : 0.0f;
        if (frac < 0.0f) frac = 0.0f;
        if (frac > 1.0f) frac = 1.0f;
        ImGui::ProgressBar(frac, ImVec2(-1.0f, 0.0f));
    }
    if (ImGui::Button("Save path"))
        path_save();
    ImGui::SameLine();
    if (ImGui::Button("Load path"))
        path_load();

    ImGui::Separator();
    ImGui::TextDisabled("Bindings: hr_camera.ini (reload key applies without restart)");
    if (g_orbit)
        ImGui::TextUnformatted("Orbit: arrows yaw/pitch, forward/back distance, FOV keys zoom");
    else if (g_follow)
        ImGui::TextUnformatted("Follow: move keys adjust the offset, look keys rotate, FOV keys zoom");
    else
        ImGui::TextUnformatted("Free: move keys move, look keys rotate, roll keys roll, FOV keys zoom");
}
