// Co-op: two or more players, each with their own save and their own game world, sharing progress - see coop_core.h for
// what is shared and how. There are no player avatars of each other: you'll see doors opened and chests emptied, not
// the person who did it.
//
// Off unless configured (skyrecomp.ini: coop_mode = host | join, coop_addr, coop_port, coop_key; or for a test run
// LARECOMP_COOP=host:<port>:<key> | join:<addr>:<port>:<key>).
//
// Addresses are for 1.0.0 (build D824D4B1BBD45D03; g_is_skyward checks it). The flag managers are 0x4000 below where
// sshd-rando's symbols put them for 1.0.1 (checked in the disassembly: the story manager at main+0x182e1f0 has 1151
// reads, dispatching through exactly its vtable). The save's position comes from the community cheat codes in
// runtime/ui/cheats.mm, and its layout from sshd-rando's SaveFile, confirmed against a real save file. Before syncing
// anything, sane_layout() checks at run time that these agree with each other; if they don't, co-op stays off.
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../settings.h"
#include "coop.h"
#include "coop_core.h"
#include "coop_enemy.h"
#include "coop_net.h"
#include "coop_object.h"
#include "coop_pose.h"
#include "coop_upnp.h"

#define SAVE (0x7005AF0056ull - 0x5302)  // SaveFile in play: cheats.mm's SAVE_HEALTH less its offset
#define S_STORY 0x08E4
#define S_ITEM 0x09E4
#define S_DUNGEON 0x0A64
#define S_SCENE 0x1A64
#define S_TBOX 0x2A64
#define S_ENEMY 0x32F4
#define S_CAPACITY 0x5302
#define S_HEALTH 0x5306

#define M_SCENE_MGR (MAIN_BASE + 0x182def8)
#define M_SCENE (MAIN_BASE + 0x182df00)
#define M_DUNGEON (MAIN_BASE + 0x182e128)
#define M_ITEM (MAIN_BASE + 0x182e170)
#define M_TBOX (MAIN_BASE + 0x182e118)  // the current scene's; the game commits it over the save's copy
#define M_STORY (MAIN_BASE + 0x182e1f8)
#define M_ENEMY (MAIN_BASE + 0x182e2f8)
#define SCENE_MGR_INDEX 0x4A  // SceneflagMgr.sceneindex

// A save being loaded changes far more than play ever does in one frame: that's a new baseline, not news to share.
#define JUMP_WORDS 32

static CoopCore g_core;
static uint16_t g_sh_story[128], g_sh_item[64], g_sh_dungeon[COOP_SCENES * 8], g_sh_scene[COOP_SCENES * 8],
    g_sh_tbox[COOP_SCENES * 2], g_sh_enemy[4096];
static int g_state;  // 0 not started, 1 running, -1 off
static int g_mode, g_port;    // as started: 0 off, 1 hosting, 2 joining
static bool g_from_env, g_upnp_on;
static volatile int g_apply;  // (the menu, any thread: start again from the settings)
static bool g_layout_bad;

static uint16_t *at(uint64_t a) { return (uint16_t *)(uintptr_t)a; }

static bool g_test;  // LARECOMP_COOP_TEST: test keys, and every event logged

static void log_event(const char *dir, const CoopEvent *ev) {
    if (g_test) LOG("[coop] %s type %d a %d b %d c 0x%04x\n", dir, ev->type, ev->a, ev->b, ev->c);
}

static bool g_treasure_known;     // (monster parts: their counts are known, so a rise is news)
static bool g_pouch_known;        // (pouch items from chests: likewise)

static bool in_boss(void);
static void emit(const CoopEvent *ev, void *user) {
    (void)user;
    if (in_boss()) {  // (a boss area's: this player's alone)
        static int told;
        if (told++ < 20) LOG("[coop] boss area or Silent Realm: not sending type %d a %d b %d c %#x\n", ev->type, ev->a, ev->b, ev->c);
        return;
    }
    log_event("sent", ev);
    coop_net_send(ev);
}

// COOP_EV_SYNC isn't in the core: it asks the others for a snapshot, for a player whose save just came into play.
#define COOP_EV_SYNC 5

// ---- where the other player is, for the marker (runtime/ui/coop_overlay.mm). Positions go out as
// COOP_EV_POS: a a hash of the stage's name, b c d the position in units of 2 (the game's maps fit 16 bits that way).
// There's no sender in an event, so with more than two players the marker would jump between them.
#define COOP_EV_POS 8
// COOP_EV_POS_FAR: the same in units of 8, when a coordinate is past what units of 2 hold (the sky's islands go to 166000 out:
// clamped at 65534, the marker's distance went wrong and stopped changing once out there)
#define COOP_EV_POS_FAR 18
#define PLAYER_PTR 0x7001826AD0ull
#define PLAYER_VTABLE 0x7001637D28ull
#define PLAYER_POS 0x144
#define STAGE_NAME 0x7005b02398ull  // the stage being played, e.g. F000, or F001r indoors. Follows doors, unlike the scene index
#define CAM_VIEW 0x7005b30e78ull    // 3x4 view matrix, rows
#define CAM_PROJ_X 0x7005b30f44ull  // f32 projection scale
#define CAM_PROJ_Y 0x7005b30f58ull
#define POS_SEND_MS 50
#define POSE_SEND_MS 25  // (at most: Link's animation only changes each game frame)
#define POS_STALE_MS 2000
#define MARKER_HEIGHT 190  // above Link's feet

static pthread_mutex_t g_pos_lock = PTHREAD_MUTEX_INITIALIZER;
static float g_other[3];
static uint64_t g_other_at;
static uint8_t g_other_stage, g_my_stage;
static bool g_in_play;

// ---- boss areas are each player's own (the user's wish: every boss fought alone). Their stages are named B... (B100
// Ghirahim 1, B200 Scaldera, B300 Moldarach, B101 Koloktos, B301 Tentalus, B201 Ghirahim 2, as sshd-rando's heart
// container locations have them; B210, B400, and B100_1, B101_1, B201_1 besides). While this player is in one: the other isn't shown, nothing this player does there is sent (ever: the
// other fights it too), and what the other does meanwhile waits until this player leaves. The Silent Realms (S000 Skyloft,
// S100 Faron, S200 Eldin, S300 Lanayru) likewise: each player's trial is their own.
static bool in_boss(void) {
    const char *s = (const char *)(uintptr_t)STAGE_NAME;
    return (s[0] == 'B' || s[0] == 'S') && s[1] >= '0' && s[1] <= '9';
}

static uint8_t stage_hash(void) {
    const char *s = (const char *)(uintptr_t)STAGE_NAME;
    uint8_t h = 0x9d;
    for (int i = 0; i < 8 && s[i]; i++) h = (uint8_t)((h ^ (uint8_t)s[i]) * 193);
    return h;
}

static int16_t pos_unit(float v) {
    v = roundf(v / 2);  // (rounded: cut off, it put him up to a boot sole's height into the ground)
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}

static void spawn_received(const uint8_t *d, int size);
static void pins_received(const uint8_t *d, int size);
static bool g_pins_known;  // (map pins: the save's are known, so a change is news; below)
static void pins_copy_send(void);
static uint32_t *pouch(int i);
static void blob_received(const uint8_t *data, int size, void *user) {  // (what it is: its first byte)
    (void)user;
    if (size < 1) return;
    if (data[0] == COOP_BLOB_ENEMIES || data[0] == COOP_BLOB_ENEMIES_BACK) { coop_enemy_receive(data, size); return; }
    if (data[0] == COOP_BLOB_SPAWN) { spawn_received(data, size); return; }
    if (data[0] == COOP_BLOB_PINS) { pins_received(data, size); return; }
    if (data[0] == COOP_BLOB_OBJECT) { if (!in_boss()) coop_object_receive(data, size); return; }
    if (data[0] == COOP_BLOB_ENEMY_TYPES && g_mode == 2) {  // (the host's added enemy types: each line, as text)
        char text[2048];
        int n = size - 1 < (int)sizeof text - 1 ? size - 1 : (int)sizeof text - 1;
        memcpy(text, data + 1, (size_t)n), text[n] = 0;
        for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) coop_enemy_add_type(line);
        return;
    }
    if (data[0] != COOP_BLOB_POSE) return;
    if (!coop_pose_receive(data + 1, (size_t)size - 1, SDL_GetTicks()) && g_test) LOG("[coop] ignored a malformed pose\n");
}

static void pose_send_tick(void) {
    static uint64_t last;
    static uint8_t buf[1 + COOP_POSE_MAX_BYTES];
    uint64_t now = SDL_GetTicks();
    if (now - last < POSE_SEND_MS) return;
    buf[0] = COOP_BLOB_POSE;
    size_t n = coop_pose_take(buf + 1, sizeof buf - 1);
    if (!n) return;
    coop_net_send_blob(buf, (int)n + 1);
    last = now;
    if (g_test) {
        static uint64_t since, bytes, count;
        bytes += n, count++;
        if (now - since > 10000) {
            LOG("[coop] pose: %llu bytes each, %llu KB/s\n", (unsigned long long)(bytes / count),
                (unsigned long long)(bytes / (now - since ? now - since : 1)));
            since = now, bytes = count = 0;
        }
    }
}

static void pos_send_tick(void) {
    static uint64_t last;
    uint64_t now = SDL_GetTicks();
    uint8_t stage = stage_hash();
    pthread_mutex_lock(&g_pos_lock);
    g_my_stage = stage;
    g_in_play = true;
    pthread_mutex_unlock(&g_pos_lock);
    if (now - last < POS_SEND_MS) return;
    uint64_t p = *(uint64_t *)(uintptr_t)PLAYER_PTR;
    if (p < 0x7002000000ull || *(uint64_t *)(uintptr_t)p != PLAYER_VTABLE) return;  // (no Link: loading)
    const float *pos = (const float *)(uintptr_t)(p + PLAYER_POS);
    bool far = false;
    for (int k = 0; k < 3; k++) far |= fabsf(pos[k]) > 65000;
    CoopEvent ev = {COOP_EV_POS, stage, (uint16_t)pos_unit(pos[0]), (uint16_t)pos_unit(pos[1]), (uint16_t)pos_unit(pos[2])};
    if (far) {
        int16_t u[3];
        for (int k = 0; k < 3; k++) {
            const float v = roundf(pos[k] / 8);
            u[k] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
        }
        ev = (CoopEvent){COOP_EV_POS_FAR, stage, (uint16_t)u[0], (uint16_t)u[1], (uint16_t)u[2]};
    }
    coop_net_send(&ev);
    last = now;
}

// The host, when another player arrives in its stage: the game forgets a stage's kills when you leave it, so theirs spawns
// every enemy again; the host's kills there are sent again (pos_send_tick), and theirs are removed as they are live.
static volatile bool g_kills_due;

static void pos_received(const CoopEvent *ev) {
    const float unit = ev->type == COOP_EV_POS_FAR ? 8.0f : 2.0f;
    pthread_mutex_lock(&g_pos_lock);
    if ((ev->a != g_other_stage || !g_other_at) && ev->a == g_my_stage) g_kills_due = true;
    g_other[0] = (int16_t)ev->b * unit;
    g_other[1] = (int16_t)ev->c * unit;
    g_other[2] = (int16_t)ev->d * unit;
    g_other_stage = ev->a;
    g_other_at = SDL_GetTicks();
    pthread_mutex_unlock(&g_pos_lock);
}

bool coop_other_feet(float out[3]) {
    pthread_mutex_lock(&g_pos_lock);
    bool ok = g_in_play && g_other_at && SDL_GetTicks() - g_other_at < POS_STALE_MS && g_other_stage == g_my_stage;
    if (ok) memcpy(out, g_other, sizeof g_other);
    pthread_mutex_unlock(&g_pos_lock);
    return ok;
}

// An event of the game's running here (a cutscene, Fi or someone talking: a recording 2026-11-02): the count of running
// events, after a list head (self-pointing when empty) in the event manager. The other player is hidden meanwhile, and
// for half a second after (as the camera comes back).
#define EVENTS_RUNNING 0x7005b1f1c8ull
#define EVENT_SHOW_AFTER_MS 500
static bool in_event(void) {
    static volatile uint64_t until;
    uint64_t now = SDL_GetTicks();
    if (g_in_play && *(volatile uint32_t *)(uintptr_t)EVENTS_RUNNING) until = now + EVENT_SHOW_AFTER_MS;
    return now < until;
}

// The map or the pause menu open: the HUD's controller (dLytControlGame_c, its instance's pointer at main+0x183ac40 in 1.0.0) in one of
// its Map states (its current state's pointer at +0x110; the states are the game's own objects, at fixed places).
#define LYT_CONTROL_GAME 0x700183ac40ull
#define LYT_STATE 0x110
bool coop_map_open(void) {
    // (Map, _SetRes, _SyncRes, _DelRes; then the pause menu's, the same: Pause, _SetRes, _SyncRes, _DelRes)
    static const uint64_t MAP_STATES[] = {0x700164fbf0ull, 0x700164fb60ull, 0x700164fba8ull, 0x700164fc38ull,
                                          0x700164fad0ull, 0x700164fa40ull, 0x700164fa88ull, 0x700164fb18ull};
    if (!g_in_play) return false;
    uint64_t c = *(volatile uint64_t *)(uintptr_t)LYT_CONTROL_GAME;
    if (c < 0x7002000000ull || c >= 0x7100000000ull || c % 8) return false;
    uint64_t st = *(volatile uint64_t *)(uintptr_t)(c + LYT_STATE);
    for (size_t i = 0; i < sizeof MAP_STATES / sizeof *MAP_STATES; i++)
        if (st == MAP_STATES[i]) return true;
    return false;
}

// The other player's latest position, when they're in this player's stage and no cutscene is on. Any thread.
bool coop_marker_target(float out[3]) {
    if (in_event() || in_boss() || coop_map_open()) return false;  // (the map: the name tag isn't on it)
    pthread_mutex_lock(&g_pos_lock);
    bool ok = g_in_play && g_other_at && SDL_GetTicks() - g_other_at < POS_STALE_MS && g_other_stage == g_my_stage;
    if (ok) {
        out[0] = g_other[0], out[1] = g_other[1] + MARKER_HEIGHT, out[2] = g_other[2];
    }
    pthread_mutex_unlock(&g_pos_lock);
    return ok;
}

static void scene_camera(float view[12], float *proj_x, float *proj_y) {
    memcpy(view, (const void *)(uintptr_t)CAM_VIEW, 48);
    *proj_x = *(const float *)(uintptr_t)CAM_PROJ_X;
    *proj_y = *(const float *)(uintptr_t)CAM_PROJ_Y;
}

// A world position in view space (z is negative in front), and the projection's scales.
void coop_marker_view(const float world[3], float view[3], float *proj_x, float *proj_y) {
    float m[12];
    scene_camera(m, proj_x, proj_y);
    for (int r = 0; r < 3; r++)
        view[r] = m[r * 4] * world[0] + m[r * 4 + 1] * world[1] + m[r * 4 + 2] * world[2] + m[r * 4 + 3];
}

// The other player's figure (runtime/nvn/vulkan/exec.c), on the render thread: where its feet are, which way it faces and
// how far through a stride. Facing and stride come from how the position moves, so a position is all that's sent.
bool coop_figure_get(float feet[3], float *yaw, float *swing, float view[12], float *proj_x, float *proj_y) {
    static float shown[3], heading, phase, pace;
    static uint64_t last;
    static bool have;
    float target[3];
    if (!coop_marker_target(target)) { have = false; return false; }
    target[1] -= MARKER_HEIGHT;
    uint64_t now = SDL_GetTicks();
    float dt = (float)(now - last) / 1000;
    last = now;
    float dx = target[0] - shown[0], dy = target[1] - shown[1], dz = target[2] - shown[2];
    if (!have || dx * dx + dy * dy + dz * dz > 1000.0f * 1000.0f) {  // (the first sight, or a jump: no gliding across the map)
        memcpy(shown, target, sizeof shown);
        have = true;
        dx = dy = dz = 0, pace = 0;
    } else {
        float k = dt > 0.1f ? 1 : 1 - expf(-dt * 15);  // (updates come at 20 Hz; the picture is smoother)
        dx *= k, dy *= k, dz *= k;
        shown[0] += dx, shown[1] += dy, shown[2] += dz;
    }
    float moved = sqrtf(dx * dx + dz * dz);
    if (moved > 0.2f) {
        float want = atan2f(dx, dz), turn = want - heading;
        while (turn > (float)M_PI) turn -= 2 * (float)M_PI;
        while (turn < -(float)M_PI) turn += 2 * (float)M_PI;
        heading += turn * (dt > 0.1f ? 1 : 1 - expf(-dt * 10));
    }
    phase += moved * 0.035f;
    float speed = dt > 0 ? moved / dt : 0, want_pace = speed > 500 ? 1 : speed / 500;
    pace += (want_pace - pace) * (dt > 0.1f ? 1 : 1 - expf(-dt * 8));
    memcpy(feet, shown, sizeof shown);
    *yaw = heading;
    *swing = sinf(phase) * 0.7f * pace;
    scene_camera(view, proj_x, proj_y);
    return *proj_x > 0.1f && *proj_x < 10 && *proj_y > 0.1f && *proj_y < 10;
}

// Where this player's Link is standing. Render thread.
bool coop_my_position(float out[3]) {
    uint64_t p = *(uint64_t *)(uintptr_t)PLAYER_PTR;
    if (p < 0x7002000000ull || *(uint64_t *)(uintptr_t)p != PLAYER_VTABLE) return false;
    memcpy(out, (const void *)(uintptr_t)(p + PLAYER_POS), 12);
    return true;
}

// ---- what each Link wears: COOP_EV_LOOK, a the part, b red | green << 8, c blue | set << 8. Sent when it changes, and
// every few seconds for whoever joined since.
#define COOP_EV_LOOK 9
#define LOOK_RESEND_MS 3000
static uint32_t g_other_look[COOP_LOOK_PARTS];
// (and their Loftwing's: parts BIRD_LOOK_BASE + its part, so older builds - which take only Link's - pass them by)
#define BIRD_LOOK_BASE 0x40
static uint32_t g_other_bird[BIRD_LOOK_PARTS];

static void look_send_tick(void) {
    static uint32_t sent[COOP_LOOK_PARTS];
    static uint64_t last;
    uint64_t now = SDL_GetTicks();
    bool due = now - last > LOOK_RESEND_MS;
    for (int p = 0; p < COOP_LOOK_PARTS; p++) {
        uint32_t v = g_settings.coop_look[p];
        if (!due && v == sent[p]) continue;
        CoopEvent ev = {COOP_EV_LOOK, (uint8_t)p, (uint16_t)((v >> 16 & 255) | (v >> 8 & 255) << 8),
                        (uint16_t)((v & 255) | (v & COOP_LOOK_SET ? 1u << 8 : 0)), 0};
        coop_net_send(&ev);
        sent[p] = v;
    }
    static uint32_t sent_bird[BIRD_LOOK_PARTS];
    for (int p = 0; p < BIRD_LOOK_PARTS; p++) {
        uint32_t v = g_settings.bird_look[p];
        if (!due && v == sent_bird[p]) continue;
        CoopEvent ev = {COOP_EV_LOOK, (uint8_t)(BIRD_LOOK_BASE + p), (uint16_t)((v >> 16 & 255) | (v >> 8 & 255) << 8),
                        (uint16_t)((v & 255) | (v & COOP_LOOK_SET ? 1u << 8 : 0)), 0};
        coop_net_send(&ev);
        sent_bird[p] = v;
    }
    if (due) last = now;
}

static void look_received(const CoopEvent *ev) {
    uint32_t rgb = (uint32_t)(ev->b & 255) << 16 | (uint32_t)(ev->b >> 8) << 8 | (ev->c & 255);
    const uint32_t v = ev->c >> 8 & 1 ? rgb | COOP_LOOK_SET : 0;
    if (ev->a >= BIRD_LOOK_BASE && ev->a < BIRD_LOOK_BASE + BIRD_LOOK_PARTS) g_other_bird[ev->a - BIRD_LOOK_BASE] = v;
    else if (ev->a < COOP_LOOK_PARTS) g_other_look[ev->a] = v;
}

// A Loftwing's colour for one of its parts (COOP_LOOK_SET with it, 0 for its own): this player's, or the other's
uint32_t coop_bird_look(bool other, int part) {
    if (part < 0 || part >= BIRD_LOOK_PARTS) return 0;
    return other ? g_other_bird[part] : g_settings.bird_look[part];
}

// ---- the name over each Link: COOP_EV_NAME, a the chunk (0-3), b c d six bytes of it. Sent as the colors are.
#define COOP_EV_NAME 10
#define NAME_MAX 20
#define NAME_CHUNKS 4
static char g_other_name[NAME_CHUNKS * 6 + 1];

static void name_send_tick(void) {
    static char sent[NAME_CHUNKS * 6];
    static uint64_t last;
    char name[NAME_CHUNKS * 6] = {0};
    strncpy(name, g_settings.coop_name, NAME_MAX);
    uint64_t now = SDL_GetTicks();
    if (!memcmp(name, sent, sizeof name) && now - last < LOOK_RESEND_MS) return;
    for (int i = 0; i < NAME_CHUNKS; i++) {
        const uint8_t *c = (const uint8_t *)name + i * 6;
        CoopEvent ev = {COOP_EV_NAME, (uint8_t)i, (uint16_t)(c[0] | c[1] << 8), (uint16_t)(c[2] | c[3] << 8),
                        (uint16_t)(c[4] | c[5] << 8)};
        coop_net_send(&ev);
    }
    memcpy(sent, name, sizeof name);
    last = now;
}

static void name_received(const CoopEvent *ev) {
    if (ev->a >= NAME_CHUNKS) return;
    uint8_t *c = (uint8_t *)g_other_name + ev->a * 6;
    const uint16_t v[3] = {ev->b, ev->c, ev->d};
    for (int i = 0; i < 6; i++) {
        uint8_t ch = (uint8_t)(v[i / 2] >> (i % 2 * 8));
        c[i] = ch && (ch < 0x20 || ch == 0x7f) ? '?' : ch;  // (another player's text: no control characters)
    }
    g_other_name[NAME_MAX] = 0;
}

// The other player's name, for the marker and popups: theirs, or "Other player".
const char *coop_other_name(void) { return g_other_name[0] ? g_other_name : "Other player"; }

// A part's color, 0-1, for this player's Link or the other's. false: the game's own. Any thread.
bool coop_look(bool other, int part, float rgb[3]) {
    if (part < 0 || part >= COOP_LOOK_PARTS) return false;
    uint32_t v = other ? g_other_look[part] : g_settings.coop_look[part];
    if (!(v & COOP_LOOK_SET)) return false;
    rgb[0] = (v >> 16 & 255) / 255.0f, rgb[1] = (v >> 8 & 255) / 255.0f, rgb[2] = (v & 255) / 255.0f;
    return true;
}

// ---- popups: what another player's progress just gave this one (drawn by runtime/ui/coop_overlay.mm)
#define T_ITEM_TABLE 0x164a534
#define T_STORY_TABLE 0x1649bd0
#define TOAST_MS 5000
#define TOAST_MAX 4
#define QUIET_MS 5000  // after a save loads or someone joins: catching up on old progress isn't news

static struct { char text[64]; uint64_t at; } g_toasts[TOAST_MAX];
static int g_ntoasts;
static uint64_t g_quiet_until;
static pthread_mutex_t g_toast_lock = PTHREAD_MUTEX_INITIALIZER;

static void toast(const char *what) {
    uint64_t now = SDL_GetTicks();
    if (now < g_quiet_until) return;
    pthread_mutex_lock(&g_toast_lock);
    if (g_ntoasts == TOAST_MAX) {  // (the oldest makes way)
        memmove(&g_toasts[0], &g_toasts[1], sizeof g_toasts[0] * (TOAST_MAX - 1));
        g_ntoasts--;
    }
    snprintf(g_toasts[g_ntoasts].text, sizeof g_toasts[0].text, "%s", what);
    g_toasts[g_ntoasts++].at = now;
    pthread_mutex_unlock(&g_toast_lock);
}

// The popups to show now, oldest first, with how far through its life each is (0-1). Any thread.
int coop_toasts(char (*text)[64], float *age, int max) {
    uint64_t now = SDL_GetTicks();
    pthread_mutex_lock(&g_toast_lock);
    int live = 0;
    for (int i = 0; i < g_ntoasts; i++)
        if (now - g_toasts[i].at < TOAST_MS) g_toasts[live++] = g_toasts[i];
    g_ntoasts = live;
    int n = live < max ? live : max;
    for (int i = 0; i < n; i++) {
        memcpy(text[i], g_toasts[i].text, sizeof text[i]);
        age[i] = (float)(now - g_toasts[i].at) / TOAST_MS;
    }
    pthread_mutex_unlock(&g_toast_lock);
    return n;
}

bool coop_overlay_wanted(void) {
    char text[1][64];
    float age[1], at[3];
    return coop_toasts(text, age, 1) > 0 || coop_marker_target(at);
}

// Item flags that mean something was really received. (Others in the shared words only record having seen an item once:
// rupees, ammo, and pouch items, which aren't delivered.) Ids: sshd-rando's itemconstants.py and items.yaml.
static const struct { int id; const char *name; } NAMED_ITEMS[] = {
    {10, "Practice Sword"}, {11, "Goddess Sword"}, {12, "Goddess Longsword"}, {9, "Goddess White Sword"},
    {13, "Master Sword"}, {14, "True Master Sword"}, {15, "Sailcloth"}, {16, "Goddess's Harp"}, {19, "Bow"},
    {90, "Iron Bow"}, {91, "Sacred Bow"}, {20, "Clawshots"}, {49, "Gust Bellows"}, {52, "Slingshot"},
    {105, "Scattershot"}, {53, "Beetle"}, {75, "Hook Beetle"}, {76, "Quick Beetle"}, {77, "Tough Beetle"},
    {56, "Digging Mitts"}, {99, "Mogma Mitts"}, {68, "Water Dragon's Scale"}, {71, "Bug Net"}, {140, "Big Bug Net"},
    {92, "Bomb Bag"}, {137, "Whip"}, {138, "Fireshield Earrings"}, {108, "Medium Wallet"}, {109, "Big Wallet"},
    {110, "Giant Wallet"}, {111, "Tycoon Wallet"}, {112, "Adventure Pouch"}, {177, "Emerald Tablet"},
    {178, "Ruby Tablet"}, {179, "Amber Tablet"}, {180, "Stone of Trials"}, {186, "Ballad of the Goddess"},
    {187, "Farore's Courage"}, {188, "Nayru's Wisdom"}, {189, "Din's Power"}, {29, "Skyview Boss Key"},
    {30, "Earth Temple Boss Key"}, {31, "Lanayru Mining Boss Key"}, {25, "Ancient Cistern Boss Key"},
    {26, "Fire Sanctuary Boss Key"}, {27, "Sandship Boss Key"},
};

static void toast_flags(int region, int word, uint16_t gained) {
    if (region == COOP_R_DUNGEON && word % 8 == 0 && gained & 1 << 2) toast("Map");
    if (region != COOP_R_ITEM) return;
    for (size_t i = 0; i < sizeof NAMED_ITEMS / sizeof *NAMED_ITEMS; i++) {
        const uint8_t *e = (const uint8_t *)(uintptr_t)(MAIN_BASE + T_ITEM_TABLE + 2 * (uint64_t)NAMED_ITEMS[i].id);
        if (e[0] == word && gained & 1 << (e[1] >> 4)) toast(NAMED_ITEMS[i].name);
    }
}

static void toast_counter(int id) {
    static const char *const NAMES[5] = {"Heart Piece", "Pouch Expansion", "Gratitude Crystal", "Key Piece", "Extra Wallet"};
    if (id < 5) toast(NAMES[id]);
    else if ((id - 5) % 2 == 0) toast("Small Key");  // (the other nibble is a second counter, not keys)
}

// ---- chests opening in front of you. The game only reads a chest's flag as it spawns, so a chest already there is opened
// here, the way the game leaves one it opened itself. dAcTbox_c as laid out in 1.0.0, found by comparing the same chest
// opened in one running copy and closed in another; the state objects are named by their StateID_ strings.
#define TBOX_VTABLE 0x700163f4a0ull
#define TBOX_STATE_WAITOPEN 0x700163e1a8ull
#define TBOX_STATE_WAIT 0x700163e3e8ull
#define TBOX_ANM 0x4a0        // the lid's animation object; its frame is at +0x108
#define TBOX_ANM_FRAME 0x108
#define TBOX_END_FRAME 0x4b0  // f32
#define TBOX_FRAME 0x4b8      // f32, the wrapper's copy
#define TBOX_STATE 0x17d8     // u64 current state, as are the two below
#define TBOX_STATE2 0x1800
#define TBOX_STATE3 0x1810
#define TBOX_OPENED 0x1994    // u8
#define TBOX_NUMBER 0x1997    // u8, the flag: 0-31 in the current scene
#define TBOX_OPENED2 0x199c   // u8
#define TBOX_SIZE 0x19c0
#define LID_MS 1250
// Where the chests have been seen; the wider range is only searched when that finds nothing.
#define HEAP_NEAR_LO 0x7005f00000ull
#define HEAP_NEAR_HI 0x7007000000ull
#define HEAP_FAR_LO 0x7005000000ull
#define HEAP_FAR_HI 0x7020000000ull

static struct { uint64_t chest, at; } g_lids[8];
static int g_nlids;

static bool chest_is_closed(uint64_t a, int number) {
    return *(uint64_t *)(uintptr_t)a == TBOX_VTABLE && *(uint64_t *)(uintptr_t)(a + TBOX_STATE) == TBOX_STATE_WAITOPEN &&
           *(uint8_t *)(uintptr_t)(a + TBOX_OPENED) == 0 && *(uint8_t *)(uintptr_t)(a + TBOX_NUMBER) == number;
}

static uint64_t chest_find_in(uint64_t lo, uint64_t hi, int number) {
    for (uint64_t a = lo; a + TBOX_SIZE <= hi; a += 8)
        if (*(uint64_t *)(uintptr_t)a == TBOX_VTABLE && chest_is_closed(a, number)) return a;
    return 0;
}

static void chest_open_live(int number) {
    uint64_t a = chest_find_in(HEAP_NEAR_LO, HEAP_NEAR_HI, number);
    if (!a) a = chest_find_in(HEAP_FAR_LO, HEAP_FAR_HI, number);
    if (!a) {  // (usual: another room's chest, or this player is opening it right now)
        if (g_test) LOG("[coop] chest %d isn't waiting here\n", number);
        return;
    }
    if (g_nlids == 8) return;  // (it still shows open on the next visit)
    *(uint8_t *)(uintptr_t)(a + TBOX_OPENED) = 1;
    *(uint8_t *)(uintptr_t)(a + TBOX_OPENED2) = 1;
    *(uint64_t *)(uintptr_t)(a + TBOX_STATE2) = TBOX_STATE_WAIT;
    *(uint64_t *)(uintptr_t)(a + TBOX_STATE3) = TBOX_STATE_WAIT;
    *(uint64_t *)(uintptr_t)(a + TBOX_STATE) = TBOX_STATE_WAIT;
    g_lids[g_nlids].chest = a;
    g_lids[g_nlids++].at = SDL_GetTicks();
    if (g_test) LOG("[coop] chest %d opening at %llx\n", number, (unsigned long long)a);
}

// Once per frame. The state above doesn't move the lid, so it's swung here.
static void chest_lids_tick(void) {
    uint64_t now = SDL_GetTicks();
    int live = 0;
    for (int i = 0; i < g_nlids; i++) {
        uint64_t a = g_lids[i].chest;
        if (*(uint64_t *)(uintptr_t)a != TBOX_VTABLE) continue;  // (gone with its room)
        float t = (float)(now - g_lids[i].at) / LID_MS, end = *(float *)(uintptr_t)(a + TBOX_END_FRAME);
        bool done = t >= 1;
        float frame = done ? end : end * t;
        uint64_t anm = *(uint64_t *)(uintptr_t)(a + TBOX_ANM);
        if (anm) *(float *)(uintptr_t)(anm + TBOX_ANM_FRAME) = frame;
        *(float *)(uintptr_t)(a + TBOX_FRAME) = frame;
        if (!done) g_lids[live++] = g_lids[i];
    }
    g_nlids = live;
}

static void chest_flags_gained(int word, uint16_t gained) {
    if (word / 2 != g_core.scene) return;
    for (int b = 0; b < 16; b++)
        if (gained & 1 << b) chest_open_live(word % 2 * 16 + b);
}

// ---- enemies another player killed, removed in front of you. The game only reads an enemy's defeat flag as it spawns, so
// one already here is asked to delete itself (fBase_c's delete request: the game tears it down next frame, as one that died).
// Actors are found on the list linked through each actor's +0x40 (next, previous, owner), starting from Link. As laid out
// in 1.0.0: an actor's profile at +0x10 names it in the profile name table (enemies' names start E_), and an enemy's defeat
// flag is at +0x136 (bats, chuchus: the number the game sets in the scene's enemy flags when it dies).
#define ACTOR_PROFILE 0x10   // u16
#define ACTOR_LIFE 0x12      // u8: 1 alive, 2 being deleted
#define ACTOR_DELETE 0x13    // u8: fBase_c's delete request
#define ACTOR_LIST 0x40      // list node: next node, previous node, owner
#define ENEMY_FLAG 0x136     // u16
#define ACTOR_POS PLAYER_POS  // 3 f32, as Link's
#define PROFILE_NAMES (MAIN_BASE + 0x1675a40)  // char *[profile]
#define PROFILES 0x300

static bool guest_ptr(uint64_t p) { return p >= 0x7002000000ull && p < 0x7100000000ull && p % 8 == 0; }

// Each actor on the list, alive or being deleted; its profile's name (NULL if out of range).
typedef bool (*ActorFn)(uint64_t a, const char *name, void *user);  // false: stop
static void actors_each(ActorFn fn, void *user) {
    uint64_t pl = *(uint64_t *)(uintptr_t)PLAYER_PTR;
    if (!guest_ptr(pl) || *(uint64_t *)(uintptr_t)pl != PLAYER_VTABLE) return;
    uint64_t n = pl + ACTOR_LIST;
    for (int i = 0; i < 8192; i++) {  // (to the list's start)
        uint64_t prev = *(uint64_t *)(uintptr_t)(n + 8);
        if (!guest_ptr(prev)) break;
        n = prev;
    }
    for (int i = 0; i < 8192 && guest_ptr(n); i++, n = *(uint64_t *)(uintptr_t)n) {
        uint64_t a = *(uint64_t *)(uintptr_t)(n + 16);
        if (!guest_ptr(a)) continue;
        uint16_t prof = *(uint16_t *)(uintptr_t)(a + ACTOR_PROFILE);
        uint64_t name = prof < PROFILES ? *(uint64_t *)(uintptr_t)(PROFILE_NAMES + prof * 8ull) : 0;
        if (name < MAIN_BASE || name >= MAIN_BASE + 0x2000000) name = 0;
        if (!fn(a, (const char *)(uintptr_t)name, user)) return;
    }
}

static bool is_enemy(const char *name) { return name && name[0] == 'E' && name[1] == '_'; }
static bool alive(uint64_t a) { return *(uint8_t *)(uintptr_t)(a + ACTOR_LIFE) == 1; }

typedef struct { uint16_t flag; int removed; } KillWant;
static bool remove_if_killed(uint64_t a, const char *name, void *user) {
    KillWant *w = user;
    if (!is_enemy(name) || !alive(a) || *(uint16_t *)(uintptr_t)(a + ENEMY_FLAG) != w->flag) return true;
    *(uint8_t *)(uintptr_t)(a + ACTOR_DELETE) = 1;
    w->removed++;
    if (g_test) LOG("[coop] enemy %s with flag %#x removed at %llx\n", name, w->flag, (unsigned long long)a);
    return true;  // (its teardown is its death: it drops its loot here too, as the killer's did)
}

static void enemy_remove_live(uint16_t flag) {
    KillWant w = {flag, 0};
    actors_each(remove_if_killed, &w);
    if (!w.removed && g_test) LOG("[coop] no enemy with flag %#x here\n", flag);
}

// ---- a joining player gets a copy of the host's inventory and progress: once, when they first have a save in play while
// connected. Field by field through the game's own flag tables, each to the larger of theirs and the host's: so a flag is
// set if either had it, and rupees, ammo, treasures, bugs and the rest are the host's amounts unless theirs were larger.
// After that, those amounts are each player's own again (the sharing rules). Heart capacity likewise. Pouch contents
// aren't in these tables, and aren't copied.
#define COOP_EV_COPY 11      // a: COPY_ITEM / COPY_STORY / COPY_CAPACITY, b: word, c: the host's value
#define COOP_EV_COPY_END 12
enum { COPY_ITEM, COPY_STORY, COPY_CAPACITY, COPY_POUCH };  // (COPY_POUCH: b the slot, c d its value, low and high)
#define ITEM_IDS 512         // (the table goes on into other data after the items)
#define STORY_IDS 1088
static bool g_copy_done;     // a joining player: this connection's copy is in

// Bosses the host has beaten count as beaten for a joining player (their story flags come with the copy), and the copy's heart
// capacity includes those bosses' containers; the containers themselves are then gone from those rooms for them
// (boss_room_tick). The story flags of the six bosses that leave one (sshd-rando's fix-boss-doors.asm), and their rooms
// (sshd-rando's heart container locations): Ghirahim 1 B100, Scaldera B200, Moldarach B300, Koloktos B101, Ghirahim 2
// B201, Tentalus B301.
static const int BOSS_DEFEATS[6] = {0x53, 0x7, 0x32C, 0x288, 0x54, 0x3A5};
static const char *const BOSS_ROOMS[6] = {"B100", "B200", "B300", "B101", "B201", "B301"};
static bool g_copy_started;
static uint8_t g_copy_mine, g_copy_hosts;  // (bit i: BOSS_DEFEATS[i]) the joining player's before the copy, the host's (log)

static const uint8_t *story_entry(int id) { return (const uint8_t *)(uintptr_t)(MAIN_BASE + T_STORY_TABLE + 2 * (uint64_t)id); }
static uint8_t bosses_beaten(const uint16_t *story) {
    uint8_t m = 0;
    for (int i = 0; i < 6; i++) {
        const uint8_t *e = story_entry(BOSS_DEFEATS[i]);
        if (e[0] < 128 && (story[e[0]] >> (e[1] >> 4) & 1)) m |= (uint8_t)(1 << i);
    }
    return m;
}

// The game's fields in a region's word: their shift and width, from its flag table (word, shift << 4 | width - 1).
static int word_fields(int copy, int word, uint8_t shift[16], uint8_t bits[16]) {
    const uint8_t *t = (const uint8_t *)(uintptr_t)(MAIN_BASE + (copy == COPY_ITEM ? T_ITEM_TABLE : T_STORY_TABLE));
    int ids = copy == COPY_ITEM ? ITEM_IDS : STORY_IDS, n = 0;
    uint16_t covered = 0;
    for (int id = 0; id < ids && n < 16; id++) {
        if (t[id * 2] != word) continue;
        int sh = t[id * 2 + 1] >> 4, b = (t[id * 2 + 1] & 15) + 1;
        uint16_t m = (uint16_t)(((1u << b) - 1) << sh);
        if (sh + b > 16 || (covered & m)) continue;  // (a field seen already, or not one)
        covered |= m;
        shift[n] = (uint8_t)sh, bits[n] = (uint8_t)b, n++;
    }
    return n;
}

static void copy_send(void) {  // (the host, to the player just arrived or just in play)
    for (int copy = COPY_ITEM; copy <= COPY_STORY; copy++) {
        const CoopRegion *r = &g_core.region[copy == COPY_ITEM ? COOP_R_ITEM : COOP_R_STORY];
        for (int w = 0; w < r->words; w++) {
            if (!r->live[w]) continue;
            CoopEvent ev = {COOP_EV_COPY, (uint8_t)copy, (uint16_t)w, r->live[w], 0};
            coop_net_reply(&ev);
        }
    }
    for (int i = 0; i < 8; i++) {  // (the pouch: into the same slot of theirs, where theirs is empty)
        const uint32_t v = *pouch(i);
        if (!v) continue;
        CoopEvent ev = {COOP_EV_COPY, COPY_POUCH, (uint16_t)i, (uint16_t)(v & 0xffff), (uint16_t)(v >> 16)};
        coop_net_reply(&ev);
    }
    pins_copy_send();  // (before the end: they take it only while their copy is coming in)
    CoopEvent cap = {COOP_EV_COPY, COPY_CAPACITY, 0, *g_core.capacity, 0}, end = {COOP_EV_COPY_END, 0, 0, 0, 0};
    coop_net_reply(&cap);
    coop_net_reply(&end);
}

static void copy_received(const CoopEvent *ev) {  // (a joining player)
    if (g_mode != 2 || g_copy_done) return;
    if (!g_copy_started) {
        g_copy_started = true;
        g_copy_mine = bosses_beaten(g_core.region[COOP_R_STORY].live), g_copy_hosts = 0;
    }
    if (ev->a == COPY_STORY)
        for (int i = 0; i < 6; i++) {
            const uint8_t *e = story_entry(BOSS_DEFEATS[i]);
            if (e[0] == ev->b && (ev->c >> (e[1] >> 4) & 1)) g_copy_hosts |= (uint8_t)(1 << i);
        }
    if (ev->a == COPY_CAPACITY) {
        int cap = (int)ev->c;
        LOG("[coop] the host's heart capacity %d (yours %d); bosses only the host had beaten, now beaten here too: %d\n", cap,
            *g_core.capacity, __builtin_popcount(g_copy_hosts & ~g_copy_mine & 0x3f));
        if (cap > *g_core.capacity && cap <= 80 && cap % 4 == 0) *g_core.capacity = (uint16_t)cap;
        return;
    }
    if (ev->a == COPY_POUCH) {
        const uint32_t v = (uint32_t)ev->c | (uint32_t)ev->d << 16;
        if (ev->b < 8 && v && !*pouch(ev->b)) {
            *pouch(ev->b) = v;
            LOG("[coop] the host's pouch slot %d (item %u) is in yours\n", ev->b, ev->c);
        }
        return;
    }
    if (ev->a > COPY_STORY) return;
    CoopRegion *r = &g_core.region[ev->a == COPY_ITEM ? COOP_R_ITEM : COOP_R_STORY];
    if (ev->b >= r->words) return;
    uint8_t shift[16], bits[16];
    int n = word_fields(ev->a, ev->b, shift, bits);
    uint16_t v = r->live[ev->b];
    for (int i = 0; i < n; i++) {
        uint16_t m = (uint16_t)((1u << bits[i]) - 1);
        uint16_t mine = (uint16_t)(v >> shift[i] & m), theirs = (uint16_t)(ev->c >> shift[i] & m);
        if (theirs > mine) v = (uint16_t)((v & ~(m << shift[i])) | theirs << shift[i]);
    }
    if (v == r->live[ev->b]) return;
    r->live[ev->b] = v;
    if (r->mirror) r->mirror[ev->b] = v;
}

static void copy_end(void) {
    if (g_mode != 2 || g_copy_done) return;
    g_copy_done = true;
    coop_core_baseline(&g_core);  // (what came is the host's already: nothing in it to send back)
    g_treasure_known = false, g_pins_known = false;
    g_pouch_known = false;
    if (g_test) LOG("[coop] got the host's inventory and progress\n");
}

// ---- monster parts: one picked up is given to the others too. The treasures are 7-bit counters in the item flags (ids
// 421-436: monster parts, and things found otherwise, like feathers and ore). Any rise is sent: most enemies (chuchus in
// the fields, say) leave no kill flag behind, so "an enemy died lately" missed their parts. Each player's own after
// that: selling and spending stay theirs (a fall isn't sent).
#define COOP_EV_PART 13      // a: which treasure (0-15), c: how many more
#define TREASURE_FIRST 421
#define TREASURES 16
#define TREASURE_MAX 99      // (as the game lets them go)
#define TREASURE_ITEM_FIRST 161  // (the treasures' items, whose flags say they've been obtained: zeldaret/ss's ITEM_HORNET_LARVAE on)
static int g_treasure_shadow[TREASURES];
// (their names, in item flag order from 421 = 0x1a5: zeldaret/ss's counters.cpp)
static const char *const TREASURE_NAMES[TREASURES] = {
    "Hornet Larvae", "Bird Feather", "Tumbleweed", "Lizalfos Tail", "Eldin Ore", "Ancient Flower", "Amber Relic", "Dusk Relic",
    "Jelly Blob", "Monster Claw", "Monster Horn", "Ornamental Skull", "Evil Crystal", "Blue Bird Feather", "Golden Skull",
    "Goddess Plume"};

static uint16_t *treasure_word(int i, int *shift, int *bits, uint16_t **mirror) {
    const uint8_t *e = (const uint8_t *)(uintptr_t)(MAIN_BASE + T_ITEM_TABLE + 2 * (uint64_t)(TREASURE_FIRST + i));
    *shift = e[1] >> 4, *bits = (e[1] & 15) + 1;
    if (e[0] >= 64 || *shift + *bits > 16) return NULL;
    *mirror = g_core.region[COOP_R_ITEM].mirror ? &g_core.region[COOP_R_ITEM].mirror[e[0]] : NULL;
    return &g_core.region[COOP_R_ITEM].live[e[0]];
}

static int treasure_get(int i) {
    int sh, b;
    uint16_t *mirror, *w = treasure_word(i, &sh, &b, &mirror);
    return w ? (*w >> sh) & ((1 << b) - 1) : 0;
}

static void treasure_set(int i, int v) {
    int sh, b;
    uint16_t *mirror, *w = treasure_word(i, &sh, &b, &mirror);
    if (!w) return;
    uint16_t m = (uint16_t)(((1 << b) - 1) << sh);
    *w = (uint16_t)((*w & ~m) | ((v << sh) & m));
    if (mirror) *mirror = (uint16_t)((*mirror & ~m) | ((v << sh) & m));
    // ... and the item's own "obtained" flag (its item id: 161 Hornet Larvae to 176 Goddess Plume, in the counters' order):
    // the Collection screen only lists a treasure that has it, whatever its count
    const uint8_t *e = (const uint8_t *)(uintptr_t)(MAIN_BASE + T_ITEM_TABLE + 2 * (uint64_t)(TREASURE_ITEM_FIRST + i));
    const int fsh = e[1] >> 4;
    if (v > 0 && e[0] < 64 && (e[1] & 15) == 0) {
        g_core.region[COOP_R_ITEM].live[e[0]] |= (uint16_t)(1 << fsh);
        if (g_core.region[COOP_R_ITEM].mirror) g_core.region[COOP_R_ITEM].mirror[e[0]] |= (uint16_t)(1 << fsh);
        // and the Collection screen's treasures shown at all: the game sets story flags 763 (the one the screen needs: seen in
        // the game) and 847 (ON_COLLECTION_SCREEN in zeldaret/ss) on a player's first treasure, so one who'd only been given
        // theirs had nowhere to see them
        static const int STORY_FIRST_TREASURE[] = {763, 847};
        for (int k = 0; k < 2; k++) {
            const uint8_t *se = (const uint8_t *)(uintptr_t)(MAIN_BASE + T_STORY_TABLE + 2 * (uint64_t)STORY_FIRST_TREASURE[k]);
            if (se[0] >= 128 || (se[1] & 15) != 0) continue;
            g_core.region[COOP_R_STORY].live[se[0]] |= (uint16_t)(1 << (se[1] >> 4));
            if (g_core.region[COOP_R_STORY].mirror) g_core.region[COOP_R_STORY].mirror[se[0]] |= (uint16_t)(1 << (se[1] >> 4));
        }
    }
}

static void treasures_tick(void) {  // (once a frame, with a save in play)
    for (int i = 0; i < TREASURES; i++) {
        int v = treasure_get(i), d = v - g_treasure_shadow[i];
        g_treasure_shadow[i] = v;
        if (!g_treasure_known || d <= 0) continue;
        LOG("[coop] parts: this player got %d %s (treasure %d, item %d): now %d, sent\n", d, TREASURE_NAMES[i], i, TREASURE_FIRST + i, v);
        CoopEvent ev = {COOP_EV_PART, (uint8_t)i, 0, (uint16_t)d, 0};
        emit(&ev, NULL);
    }
    if (!g_treasure_known) {
        char held[160];
        int n = 0;
        held[0] = 0;
        for (int i = 0; i < TREASURES && n < (int)sizeof held - 12; i++)
            if (g_treasure_shadow[i]) n += snprintf(held + n, sizeof held - (size_t)n, " %d:%d", TREASURE_FIRST + i, g_treasure_shadow[i]);
        LOG("[coop] parts: held (item:count):%s\n", n ? held : " none");
    }
    g_treasure_known = true;
}

static void part_received(const CoopEvent *ev) {
    if (ev->a >= TREASURES || !ev->c || ev->c > TREASURE_MAX) return;
    int v = treasure_get(ev->a) + ev->c;
    treasure_set(ev->a, v > TREASURE_MAX ? TREASURE_MAX : v);
    g_treasure_shadow[ev->a] = treasure_get(ev->a);  // (theirs, not ours to send back)
    LOG("[coop] parts: the other player got %d %s (treasure %d): now %d here\n", ev->c, TREASURE_NAMES[ev->a], ev->a,
        g_treasure_shadow[ev->a]);
    char what[64];
    snprintf(what, sizeof what, "%s from the other player", TREASURE_NAMES[ev->a]);
    toast(what);
}

// ---- map pins (beacons): placing or removing one on the map is sent, and the other player's map gets it in the same
// slot. SaveFile+0x34 holds five pin positions for each of 32 map areas (3 f32 each), +0x537c a byte per area with a bit
// per placed pin (zeldaret/ss's beacon_pos and placed_beacon_flags; the layout matches HD's around them, as the pouch's).
// A new pin goes into the area's first free slot, so the two players' pins fill different ones.
#define S_BEACON_POS 0x0034
#define S_BEACON_FLAGS 0x537C
#define PIN_AREAS 32
#define PIN_SLOTS 5
#define PIN_BYTES 15  // (area, slot, placed, then x y z)
static uint8_t g_pin_flags[PIN_AREAS];
static float g_pin_pos[PIN_AREAS][PIN_SLOTS][3];
static bool g_pins_known;
static pthread_mutex_t g_pin_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_pin_in[PIN_AREAS * PIN_SLOTS * PIN_BYTES];  // (received, for the game's thread to put in)
static int g_npin_in;

static uint8_t *pin_flags(void) { return (uint8_t *)(uintptr_t)(SAVE + S_BEACON_FLAGS); }
static float *pin_pos(int area, int slot) { return (float *)(uintptr_t)(SAVE + S_BEACON_POS + 12ull * (uint64_t)(area * PIN_SLOTS + slot)); }

static void pins_received(const uint8_t *d, int size) {  // (the network's thread)
    if (size < 2 || size != 2 + d[1] * PIN_BYTES) return;
    pthread_mutex_lock(&g_pin_lock);
    for (int i = 0; i < d[1] && g_npin_in < PIN_AREAS * PIN_SLOTS; i++) {
        const uint8_t *e = d + 2 + i * PIN_BYTES;
        float p[3];
        memcpy(p, e + 3, 12);
        if (e[0] >= PIN_AREAS || e[1] >= PIN_SLOTS || e[2] > 2 || !isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2])) continue;
        if (e[2] == 2 && (g_mode != 2 || g_copy_done)) continue;  // (the host's, for a joining player's copy: not for the others)
        memcpy(g_pin_in + g_npin_in++ * PIN_BYTES, e, PIN_BYTES);
    }
    pthread_mutex_unlock(&g_pin_lock);
}

static void pins_copy_send(void) {  // (the host, in a joining player's copy: its placed pins, marked so; network thread)
    uint8_t out[2 + PIN_AREAS * PIN_SLOTS * PIN_BYTES];
    int n = 0;
    const uint8_t *flags = pin_flags();
    for (int a = 0; a < PIN_AREAS; a++)
        for (int s = 0; s < PIN_SLOTS; s++) {
            if (!(flags[a] >> s & 1)) continue;
            uint8_t *e = out + 2 + n++ * PIN_BYTES;
            e[0] = (uint8_t)a, e[1] = (uint8_t)s, e[2] = 2;
            memcpy(e + 3, pin_pos(a, s), 12);
        }
    if (!n) return;
    out[0] = COOP_BLOB_PINS, out[1] = (uint8_t)n;
    coop_net_send_blob(out, 2 + n * PIN_BYTES);
}

static void pins_tick(void) {  // (once a frame, with a save in play)
    uint8_t *flags = pin_flags();
    if (!g_pins_known) {  // (the save's own, as loaded: not news)
        memcpy(g_pin_flags, flags, sizeof g_pin_flags);
        for (int a = 0; a < PIN_AREAS; a++)
            for (int s = 0; s < PIN_SLOTS; s++) memcpy(g_pin_pos[a][s], pin_pos(a, s), 12);
        g_pins_known = true;
        return;
    }
    // The other player's, first: put in, and taken as already known (not sent back)
    pthread_mutex_lock(&g_pin_lock);
    int took = g_npin_in;
    for (int i = 0; i < g_npin_in; i++) {
        const uint8_t *e = g_pin_in + i * PIN_BYTES;
        const int a = e[0], s = e[1];
        if (e[2] == 2 && flags[a] >> s & 1) continue;  // (the join copy: only into a free slot, theirs stay)
        if (e[2]) {
            memcpy(pin_pos(a, s), e + 3, 12);
            flags[a] |= (uint8_t)(1 << s);
        } else {
            flags[a] &= (uint8_t)~(1 << s);
        }
        g_pin_flags[a] = (uint8_t)((g_pin_flags[a] & ~(1 << s)) | (flags[a] & (1 << s)));
        memcpy(g_pin_pos[a][s], pin_pos(a, s), 12);
    }
    g_npin_in = 0;
    pthread_mutex_unlock(&g_pin_lock);
    if (took) LOG("[coop] pins: %d of the other player's put on the map\n", took);
    // This player's: placed, moved or taken away since
    uint8_t out[2 + PIN_AREAS * PIN_SLOTS * PIN_BYTES];
    int n = 0;
    for (int a = 0; a < PIN_AREAS; a++)
        for (int s = 0; s < PIN_SLOTS; s++) {
            const bool now = flags[a] >> s & 1, was = g_pin_flags[a] >> s & 1;
            const float *p = pin_pos(a, s);
            if (now == was && (!now || !memcmp(p, g_pin_pos[a][s], 12))) continue;
            uint8_t *e = out + 2 + n++ * PIN_BYTES;
            e[0] = (uint8_t)a, e[1] = (uint8_t)s, e[2] = now;
            memcpy(e + 3, p, 12);
            memcpy(g_pin_pos[a][s], p, 12);
        }
    memcpy(g_pin_flags, flags, sizeof g_pin_flags);
    if (!n) return;
    out[0] = COOP_BLOB_PINS, out[1] = (uint8_t)n;
    coop_net_send_blob(out, 2 + n * PIN_BYTES);
    LOG("[coop] pins: %d of this player's placed or taken away, sent\n", n);
}

// ---- pouch items from chests: a potion, shield or medal that comes into this player's pouch while a chest they opened is
// still fresh (COOP_CHEST_WINDOW_MS, as for rupees) is given to the others too, into their first free slot. The pouch: 8 s32
// at SaveFile+0x7c0 (the zeldaret/ss decomp's pouch_items, which matches HD's save layout everywhere else this file uses):
// the item id low, something of its own high (1 in every slot seen). Slots open: 4, and one per pouch expansion (item word
// 54, bits 10-12). Bought, moved from storage or used: each player's own.
#define COOP_EV_POUCH 14    // b: item id, c: its high half
#define S_POUCH 0x07C0
#define POUCH_SLOTS 8
static uint32_t g_pouch_shadow[POUCH_SLOTS];

static uint32_t *pouch(int i) { return (uint32_t *)(uintptr_t)(SAVE + S_POUCH + 4ull * (uint64_t)i); }
static int pouch_open(void) { int n = 4 + ((*at(SAVE + S_ITEM + 54 * 2) >> 10) & 7); return n > POUCH_SLOTS ? POUCH_SLOTS : n; }

static const char *pouch_name(int id) {
    switch (id) {
    case 78: case 79: case 80: case 81: return "Heart Potion";
    case 83: return "Guardian Potion";
    case 84: case 85: return "Stamina Potion";
    case 86: case 87: return "Air Potion";
    case 88: return "Bottled Fairy";
    case 126: case 127: return "Revitalizing Potion";
    case 114: return "Life Medal";
    default: return id >= 116 && id <= 125 ? "Shield" : "Pouch item";
    }
}

static void pouch_tick(void) {  // (once a frame, with a save in play)
    for (int i = 0; i < POUCH_SLOTS; i++) {
        uint32_t v = *pouch(i), was = g_pouch_shadow[i];
        g_pouch_shadow[i] = v;
        if (!g_pouch_known || v == was || !v || (v & 0xffff) == (was & 0xffff)) continue;  // (a new item there, not a use)
        if (g_core.now_ms >= g_core.chest_until_ms) continue;  // (not from a chest, as far as we can tell)
        g_core.chest_until_ms = 0;  // (a chest holds one)
        CoopEvent ev = {COOP_EV_POUCH, 0, (uint16_t)(v & 0xffff), (uint16_t)(v >> 16), 0};
        emit(&ev, NULL);
    }
    g_pouch_known = true;
}

static void pouch_received(const CoopEvent *ev) {
    if (!ev->b || ev->b > 511) return;
    int open = pouch_open();
    for (int i = 0; i < open; i++) {
        if (*pouch(i)) continue;
        *pouch(i) = (uint32_t)ev->b | (uint32_t)ev->c << 16;
        g_pouch_shadow[i] = *pouch(i);  // (theirs: not to send back)
        toast(pouch_name(ev->b));
        return;
    }
    char text[64];
    snprintf(text, sizeof text, "%s (pouch full)", pouch_name(ev->b));
    toast(text);
}

#define DEFER_MAX 4096
static CoopEvent g_deferred[DEFER_MAX];
static int g_ndeferred;

#define COOP_EV_ENEMY_GONE 15  // b: profile, c d: the host's id for it (low, high)
#define COOP_EV_ENEMY_HP 16    // b: its health now, c d: the host's id for it (low, high)
static void send_hp(uint32_t id, uint16_t hp) {
    CoopEvent ev = {COOP_EV_ENEMY_HP, 0, hp, (uint16_t)(id & 0xffff), (uint16_t)(id >> 16)};
    emit(&ev, NULL);
}
#define COOP_EV_ENEMY_WORD 17  // a: which of its words, b: its value now (it only loses bits), c d: the host's id for it
static void send_word(uint32_t id, int k, uint16_t v) {
    CoopEvent ev = {COOP_EV_ENEMY_WORD, (uint8_t)k, v, (uint16_t)(id & 0xffff), (uint16_t)(id >> 16)};
    emit(&ev, NULL);
}
static void send_gone(uint16_t profile, uint32_t id) {
    CoopEvent ev = {COOP_EV_ENEMY_GONE, 0, profile, (uint16_t)(id & 0xffff), (uint16_t)(id >> 16)};
    emit(&ev, NULL);
}

static void on_event(const CoopEvent *ev, void *user) {
    (void)user;
    if (!g_core.baselined) return;  // we'll ask for it all when a save is in play
    // (in a boss area: the other's progress waits until this player leaves it; where they are, how they look, still come)
    if (in_boss() && ev->type != COOP_EV_POS && ev->type != COOP_EV_POS_FAR && ev->type != COOP_EV_LOOK && ev->type != COOP_EV_NAME && ev->type != COOP_EV_SYNC &&
        ev->type != COOP_EV_COPY && ev->type != COOP_EV_COPY_END) {
        if (g_ndeferred < DEFER_MAX) g_deferred[g_ndeferred++] = *ev;
        return;
    }
    if (ev->type == COOP_EV_POS || ev->type == COOP_EV_POS_FAR) { pos_received(ev); return; }
    if (ev->type == COOP_EV_LOOK) { look_received(ev); return; }
    if (ev->type == COOP_EV_NAME) { name_received(ev); return; }
    log_event("got", ev);
    if (ev->type == COOP_EV_SYNC) {
        coop_core_snapshot(&g_core);
        if (g_mode == 1) copy_send();
        return;
    }
    if (ev->type == COOP_EV_COPY) { copy_received(ev); return; }
    if (ev->type == COOP_EV_PART) { part_received(ev); return; }
    if (ev->type == COOP_EV_POUCH) { pouch_received(ev); return; }
    if (ev->type == COOP_EV_ENEMY_GONE) { coop_enemy_gone(ev->b, (uint32_t)ev->c | (uint32_t)ev->d << 16); return; }
    if (ev->type == COOP_EV_ENEMY_HP) { coop_enemy_hp((uint32_t)ev->c | (uint32_t)ev->d << 16, ev->b); return; }
    if (ev->type == COOP_EV_ENEMY_WORD) { coop_enemy_word((uint32_t)ev->c | (uint32_t)ev->d << 16, ev->a, ev->b); return; }
    if (ev->type == COOP_EV_COPY_END) { copy_end(); return; }
    // (only what this player didn't have: chests and doors have no name here, and re-sent flags are no news)
    uint16_t had = 0, hp = *g_core.health;
    bool flags = ev->type == COOP_EV_OR && ev->a < COOP_NREGIONS && ev->b < g_core.region[ev->a].words;
    if (flags) had = g_core.region[ev->a].live[ev->b];
    if (!coop_core_apply(&g_core, ev)) {
        LOG("[coop] ignored a malformed event (type %d)\n", ev->type);
        return;
    }
    if (flags) {
        uint16_t gained = (uint16_t)(g_core.region[ev->a].live[ev->b] & ~had);
        toast_flags(ev->a, ev->b, gained);
        if (ev->a == COOP_R_TBOX) chest_flags_gained(ev->b, gained);
    } else if (ev->type == COOP_EV_ADD && (int16_t)ev->c > 0) {
        toast_counter(ev->a);
    } else if (ev->type == COOP_EV_RUPEE) {
        char text[32];
        snprintf(text, sizeof text, "%d Rupees", ev->c);
        toast(text);
    } else if (ev->type == COOP_EV_HEAL && *g_core.health > hp) {
        toast("Recovery Heart");
    } else if (ev->type == COOP_EV_KILL && g_core.scene >= 0 && ev->b == (uint16_t)g_core.scene) {
        enemy_remove_live(ev->c);
    }
}

static void on_joined(void *user) {
    (void)user;
    g_quiet_until = SDL_GetTicks() + QUIET_MS;
    if (g_mode == 2) g_copy_done = false, g_copy_started = false;  // (a new connection: a copy to come)
    coop_core_snapshot(&g_core);  // (nothing, without a save in play)
    if (g_mode == 1 && g_core.baselined) copy_send();
    if (g_mode == 1) {  // (its added enemy types, for them to follow too: the file read again, for lines added meanwhile)
        coop_enemy_read_types();
        static uint8_t buf[2048];
        buf[0] = COOP_BLOB_ENEMY_TYPES;
        int n = coop_enemy_types_text((char *)buf + 1, (int)sizeof buf - 1);
        if (n) coop_net_send_blob(buf, n + 1);
    }
}

static bool save_in_play(void) {
    uint16_t cap = *at(SAVE + S_CAPACITY), hp = *at(SAVE + S_HEALTH);
    return cap >= 12 && cap <= 80 && cap % 4 == 0 && hp > 0 && hp <= cap && *at(SAVE + 0x8D4) != 0;
}

static int current_scene(void) {
    uint64_t mgr = *(uint64_t *)(uintptr_t)M_SCENE_MGR;
    if (!mgr) return -1;
    uint16_t i = *(uint16_t *)(uintptr_t)(mgr + SCENE_MGR_INDEX);
    return i < COOP_SCENES ? i : -1;
}

// The managers' working copies must mirror the save: if they don't, some address here is wrong for this game.
static bool sane_layout(void) {
    int story = 0, item = 0;
    for (int i = 0; i < 128; i++) story += *at(SAVE + S_STORY + i * 2) != *at(M_STORY + i * 2);
    for (int i = 0; i < 64; i++) item += *at(SAVE + S_ITEM + i * 2) != *at(M_ITEM + i * 2);
    bool ok = story <= 4 && item <= 4;  // (a few may be mid-commit)
    if (!ok && !g_layout_bad)
        LOG("[coop] flag managers don't match the save (%d story, %d item words differ): not syncing\n", story, item);
    g_layout_bad = !ok;
    return ok;
}

static void setup_core(void) {
    CoopCore *s = &g_core;
    s->region[COOP_R_STORY] = (CoopRegion){at(SAVE + S_STORY), at(M_STORY), 128, 0, coop_story_share};
    s->region[COOP_R_ITEM] = (CoopRegion){at(SAVE + S_ITEM), at(M_ITEM), 64, 0, coop_item_share};
    s->region[COOP_R_DUNGEON] = (CoopRegion){at(SAVE + S_DUNGEON), at(M_DUNGEON), COOP_SCENES * 8, 8, NULL};
    s->region[COOP_R_SCENE] = (CoopRegion){at(SAVE + S_SCENE), at(M_SCENE), COOP_SCENES * 8, 8, NULL};
    s->region[COOP_R_TBOX] = (CoopRegion){at(SAVE + S_TBOX), at(M_TBOX), COOP_SCENES * 2, 2, NULL};
    s->shadow[COOP_R_STORY] = g_sh_story, s->shadow[COOP_R_ITEM] = g_sh_item, s->shadow[COOP_R_DUNGEON] = g_sh_dungeon;
    s->shadow[COOP_R_SCENE] = g_sh_scene, s->shadow[COOP_R_TBOX] = g_sh_tbox;
    s->enemy_live = at(SAVE + S_ENEMY), s->enemy_mirror = at(M_ENEMY), s->enemy_shadow = g_sh_enemy;
    s->capacity = at(SAVE + S_CAPACITY), s->health = at(SAVE + S_HEALTH);
    s->scene = -1;
    s->emit = emit;
}

static void start(bool use_env) {
    char mode[16] = "", addr[256] = "", key[64] = "";
    int port = 0;
    const char *env = use_env ? getenv("LARECOMP_COOP") : NULL;
    g_from_env = env != NULL;
    if (env) {
        if (!strncmp(env, "host:", 5)) {
            strcpy(mode, "host");
            sscanf(env + 5, "%d:%63s", &port, key);
        } else if (!strncmp(env, "join:", 5)) {
            strcpy(mode, "join");
            sscanf(env + 5, "%255[^:]:%d:%63s", addr, &port, key);
        }
    } else {
        snprintf(mode, sizeof mode, "%s", g_settings.coop_mode);
        snprintf(addr, sizeof addr, "%s", g_settings.coop_addr);
        snprintf(key, sizeof key, "%s", g_settings.coop_key);
        port = g_settings.coop_port;
    }
    bool host = !strcmp(mode, "host"), join = !strcmp(mode, "join");
    char *colon = strchr(addr, ':');  // (an address copied with its port: "203.0.113.7:27183"; one colon, so not IPv6)
    if (join && colon && !strchr(colon + 1, ':') && atoi(colon + 1) > 0) port = atoi(colon + 1), *colon = 0;
    g_mode = host ? 1 : join ? 2 : 0;
    g_port = port > 0 ? port : COOP_DEFAULT_PORT;
    if ((!host && !join) || (join && !addr[0])) { g_state = -1, g_mode = 0; return; }
    if (!key[0]) LOG("[coop] no password set: anyone who can reach this port can join\n");
    setup_core();
    g_state = coop_net_start(mode, addr, port, key, on_event, on_joined, NULL) ? 1 : -1;
    coop_net_set_blob(blob_received);
    coop_enemy_set_puppets(g_state == 1 && join);  // (a joining player's bats follow the host's)
    coop_enemy_set_hosting(g_state == 1 && host);
    // The router's port: hosting from the settings, if wanted (the test launcher's copies talk over this computer)
    g_upnp_on = g_state == 1 && host && !env && g_settings.coop_upnp;
    if (g_upnp_on) coop_upnp_open(g_port);
}

static void stop(void) {
    if (g_state == 1) coop_net_stop();
    if (g_upnp_on) coop_upnp_close();
    g_upnp_on = false;
    coop_enemy_set_puppets(false);
    coop_enemy_set_hosting(false);
    g_state = -1, g_mode = 0;
    pthread_mutex_lock(&g_pos_lock);
    g_other_at = 0;  // (their marker and Link go with them)
    pthread_mutex_unlock(&g_pos_lock);
}

void coop_apply_settings(void) { g_apply = 1; }

// ---- "Wait for me!" (the Co-op tab): this player's Link to where the other player's stands, in the same area. Moved as the
// enemies' update moves him for a moment (runtime/hle/coop_enemy.c): his position and the copies of it the game keeps
// (last position, head, middle, dAcPy_c's own), his model's matrix and the global copy of his middle, all by the same amount.
// To another area it would need the game's own stage change, not found yet for 1.0.0.
static volatile int g_wait_req;
void coop_wait_for_me(void) { g_wait_req = 1; }

static void wait_tick(void) {
    if (!g_wait_req) return;
    g_wait_req = 0;
    float other[3];
    uint64_t pl = *(uint64_t *)(uintptr_t)PLAYER_PTR;
    if (in_boss() || in_event() || !coop_other_feet(other) || !guest_ptr(pl) || *(uint64_t *)(uintptr_t)pl != PLAYER_VTABLE) {
        toast("Can't reach them from here");
        return;
    }
    static const int SPOTS[] = {PLAYER_POS, 0x1b0, 0x1bc, 0x1c8, 0x3d48, 0x4124, 0x4140, 0x6654, 0x6660, 0x6678, 0x67d4};
    static const int MTX_T[3] = {0x200, 0x210, 0x220};
    float d[3];
    const float *me = (const float *)(uintptr_t)(pl + PLAYER_POS);
    for (int k = 0; k < 3; k++) d[k] = other[k] - me[k];
    d[1] += 8;  // (a little above their feet: dropped onto the ground, not into it)
    for (size_t i = 0; i < sizeof SPOTS / sizeof *SPOTS; i++)
        for (int k = 0; k < 3; k++) ((float *)(uintptr_t)(pl + SPOTS[i]))[k] += d[k];
    for (int k = 0; k < 3; k++) *(float *)(uintptr_t)(pl + MTX_T[k]) += d[k];
    float *centre = (float *)(uintptr_t)0x7001829a30ull;  // (the global copy of his middle: coop_enemy.c PLAYER_CENTRE)
    for (int k = 0; k < 3; k++) centre[k] += d[k];
    LOG("[coop] wait for me: moved %.0f %.0f %.0f to the other player\n", d[0], d[1], d[2]);
    toast("Caught up");
}

void coop_status(CoopStatus *out) {
    memset(out, 0, sizeof *out);
    out->mode = g_mode, out->from_env = g_from_env, out->port = g_port;
    float o[3];
    out->other_here = g_mode && coop_other_feet(o) && !in_boss();
    float me[3];
    if (out->other_here && coop_my_position(me))
        out->other_distance = sqrtf((o[0] - me[0]) * (o[0] - me[0]) + (o[1] - me[1]) * (o[1] - me[1]) + (o[2] - me[2]) * (o[2] - me[2]));
    CoopNetStatus n;
    coop_net_status(&n);
    if (g_mode) out->peers = n.peers, out->joining = n.joining;
    snprintf(out->error, sizeof out->error, "%s", n.error);
    out->upnp = g_upnp_on ? (int)coop_upnp_state(out->address, sizeof out->address, out->upnp_note, sizeof out->upnp_note) : UPNP_OFF;
}

// ---- test keys (LARECOMP_COOP_TEST), for trying sync without playing up to each item. They change the same memory a
// real pickup does, so the normal polling sends them. The focused window only: SDL's key state follows focus.

static void test_set_flag(uint64_t table, int id, uint64_t save, uint64_t mirror) {
    const uint8_t *e = (const uint8_t *)(uintptr_t)(MAIN_BASE + table + 2 * (uint64_t)id);  // (word, shift << 4 | bits - 1)
    uint16_t bit = (uint16_t)(1 << (e[1] >> 4));
    *at(save + e[0] * 2ull) |= bit;
    *at(mirror + e[0] * 2ull) |= bit;
}

static void test_keys(void) {
    static const struct { const char *name; int item, story; } GRANTS[] = {  // (ids: sshd-rando's itemconstants.py)
        {"Bow", 19, 944}, {"Slingshot", 52, 947}, {"Beetle", 53, 912}, {"Bomb Bag", 92, -1},
        {"Clawshots", 20, 208}, {"Sailcloth", 15, 32}, {"Digging Mitts", 56, 904},
    };
    static const SDL_Scancode KEYS[4] = {SDL_SCANCODE_F6, SDL_SCANCODE_F7, SDL_SCANCODE_F8, SDL_SCANCODE_F5};
    static bool held[4];
    static unsigned next;
    const bool *down = SDL_GetKeyboardState(NULL);
    for (int k = 0; k < 4; k++) {
        bool press = down[KEYS[k]] && !held[k];
        held[k] = down[KEYS[k]];
        if (!press) continue;
        if (k == 0 && next < sizeof GRANTS / sizeof *GRANTS) {
            LOG("[coop] test: giving %s\n", GRANTS[next].name);
            test_set_flag(T_STORY_TABLE, 30, SAVE + S_STORY, M_STORY);  // (the pouch and wheel, to see them in)
            test_set_flag(T_STORY_TABLE, 58, SAVE + S_STORY, M_STORY);
            test_set_flag(T_ITEM_TABLE, GRANTS[next].item, SAVE + S_ITEM, M_ITEM);
            if (GRANTS[next].story >= 0) test_set_flag(T_STORY_TABLE, GRANTS[next].story, SAVE + S_STORY, M_STORY);
            next++;
        } else if (k == 1) {  // (as dAcItem_c does: the count wraps as it completes a heart)
            int v = (*at(SAVE + S_ITEM + 59 * 2) & 0xf) + 1;
            LOG("[coop] test: giving a heart piece (%d)\n", v);
            if (v == 4 && *at(SAVE + S_CAPACITY) <= 76) *at(SAVE + S_CAPACITY) += 4;
            v %= 4;
            *at(SAVE + S_ITEM + 59 * 2) = (uint16_t)((*at(SAVE + S_ITEM + 59 * 2) & ~0xf) | v);
            *at(M_ITEM + 59 * 2) = (uint16_t)((*at(M_ITEM + 59 * 2) & ~0xf) | v);
        } else if (k == 3 && *at(SAVE + S_CAPACITY) <= 76) {
            LOG("[coop] test: giving a heart container (not shared)\n");
            *at(SAVE + S_CAPACITY) += 4;
        } else if (k == 2 && g_core.scene >= 0) {
            LOG("[coop] test: giving a map and a small key for scene %d\n", g_core.scene);
            *at(SAVE + S_DUNGEON + g_core.scene * 16ull) |= 1 << 2;
            *at(M_DUNGEON) |= 1 << 2;
            *at(SAVE + S_DUNGEON + g_core.scene * 16ull + 2) += 1;
            *at(M_DUNGEON + 2) += 1;
        }
    }
}

// A boss room whose boss was already beaten when this player came in (by the host, before they joined, as far as their save
// knows): its heart container, if one appears, is taken away at once. (Fought here, it was beaten after they came in: theirs.)
static bool remove_heart_container(uint64_t a, const char *name, void *user) {
    (void)user;
    // (its profile 0x282's name, as this table has it; "HeartCo" is its name in stage files: checked in the game's NSO)
    if (!name || strcmp(name, "OBJ_ITEM_HEART_CONTAINER") || !alive(a)) return true;
    *(uint8_t *)(uintptr_t)(a + ACTOR_DELETE) = 1;
    LOG("[coop] boss room: its boss was beaten before this player came in: its heart container taken away\n");
    return true;
}

static void boss_room_tick(void) {
    static char seen[8];
    static bool beaten_before;
    const char *st = (const char *)(uintptr_t)STAGE_NAME;
    if (strncmp(seen, st, sizeof seen - 1)) {
        strncpy(seen, st, sizeof seen - 1);
        beaten_before = false;
        for (int i = 0; i < 6; i++) {
            if (strcmp(seen, BOSS_ROOMS[i])) continue;
            const uint8_t *e = story_entry(BOSS_DEFEATS[i]);
            beaten_before = e[0] < 128 && (g_core.region[COOP_R_STORY].live[e[0]] >> (e[1] >> 4) & 1);
            LOG("[coop] boss room %s: its boss %s\n", seen, beaten_before ? "was beaten already" : "isn't beaten yet");
        }
    }
    static unsigned frame;
    if (beaten_before && !(frame++ & 7)) actors_each(remove_heart_container, NULL);
}

// ---- (testing) spawning an actor: an enemy in front of Link, to try each one's sync without travelling to it. The game's
// own way, as sshd-rando's spawn_actor does it (its 1.0.1 addresses; 1.0.0's found by the stores before the 167 calls to the
// same function, the data 0x4000 lower than 1.0.1's): globals the new actor's constructor reads (where, which way, its
// second parameter, room...), then allocateNewActor(profile, parent, param1, group 2), the parent its room's actor
// (room manager +0xf0 + room * 8, its tree node at +0x18), the room the actor's s8 at +0x17c (Link's, here).
#define SP_OBJINFO 0x2bfd8b0ull  // (main+) ptr
#define SP_SUBTYPE 0x2bfd8b8ull  // u8
#define SP_POS 0x2bfd8c0ull      // f32 *
#define SP_ROT 0x2bfd8c8ull      // s16 *
#define SP_SCALE 0x2bfd8d0ull    // f32 *
#define SP_REF 0x2bfd8d8ull      // ptr
#define SP_PARAM2 0x16854b8ull   // u32
#define SP_OBJFLAG 0x16854bcull  // u16
#define SP_VIEWCLIP 0x16854c0ull // u8
#define SP_ROOM 0x16854c4ull     // u32
#define ROOM_MGR 0x2bf9d90ull    // ptr
#define ALLOCATE_NEW_ACTOR 0xf101b0ull
#define ACTOR_ROOM 0x17c         // s8
#define SPAWN_AHEAD 250.0f
static volatile int g_spawn_req;
static struct { int wait; bool theirs; uint16_t prof; uint32_t p1, p2; float pos[3]; int16_t yaw; float size; } g_spawn_later[4];
static uint16_t g_spawn_prof;
static uint32_t g_spawn_p1, g_spawn_p2;
static float g_spawn_size = 1;  // (its scale's x, as the room files place them: a chuchu's size, 1-4)
static struct { bool due; uint16_t prof; uint32_t p1, p2; float pos[3]; int16_t yaw; uint8_t stage; float size; } g_spawn_theirs;
static float *g_spawn_buf;  // (guest-visible: where and which way, for the constructor to read)
RT_ON_RESET(coop_spawn_reset) { g_spawn_buf = NULL; }  // (reboot: the HLE heap it was in is gone)

void coop_spawn_request(uint16_t profile, uint32_t param1, uint32_t param2, float size) {
    g_spawn_prof = profile, g_spawn_p1 = param1, g_spawn_p2 = param2, g_spawn_size = isfinite(size) && size > 0 ? size : 1;  // (ffffffff for both: its usual ones, below)
    g_spawn_req = 1;
}

// Only a kind already here: its models come with this area's own files (each stage's files carry the object archives of
// what's placed in it); spawned where they aren't loaded, the game reads through an empty pointer and stops.
static bool profile_here(uint64_t a, const char *name, void *user) {
    (void)name;
    uint16_t *want = user;
    if (*(uint16_t *)(uintptr_t)(a + 0x10) == want[0]) { want[1] = 1; return false; }
    return true;
}

// Kinds not placed here can still come, their models loaded first: each enemy's object archives (named in the stage files'
// oarc folders: tools offline found which each needs) as loose files in a mod's romfs (Object/NX/<name>.arc; the test
// windows have CoopTestEnemies), through the game's own loader: dRawArcTable_c::getArcOrLoadFromDisk(the object archive
// manager's table, name, "Object/NX", the work-2 heap) - 1.0.0's at main+0xde7440, found by its callers that pass "Object",
// the manager (main+0x192fd50, its table at +8) and heap (main+0x1830560) as in sshd-rando's symbols, 0x4000 lower.
#define ARC_MGR 0x192fd50ull
#define WORK2_HEAP 0x1830560ull
#define ARC_LOAD 0xde7440ull
#define ARC_GET_DATA 0xde7b30ull  // dRawArcTable_c::getDataFromOarc(table, name, path): NULL if it isn't there
// An entry's own loading step, dRawArcEntry_c::ensureLoadedMaybe(entry, the table's callback): 0 mounted, 1 still reading,
// < 0 failed (main+0xde71ec: 94 callers, the read's isDone and the heap calls the decomp has; main+0xde7a84 is the table's
// decreaseRefCount, which releases it). Entries: 0x58 bytes from the table's first pointer, count u16 at +8, the callback
// at +0x10; in each the name (32 bytes), its users u16 at +0x20, the read under way at +0x28, the mounted archive at +0x30.
#define ARC_ENTRY_ENSURE 0xde71ecull
#define ARC_ENTRY_SIZE 0x58
#define SPAWN_LOAD_FRAMES 300 // (given up on after this: 5 s)
// And the parameters each is most often placed with (the room files' object entries: params1 and params2 before the name):
// spawned with ffffffff for both, a kind picks a variant from them, and a Keese read past its table of models and crashed.
static const struct { uint16_t profile; const char *arcs[3]; uint32_t p1, p2; } SPAWN_ARCS[] = {
    {0x16e, {"Degubaba"}, 0xfffffff0, 0x07ffffff}, {0x16d, {"Kiesu", "Kiesu_anime"}, 0x3fffffc0, 0x25dfffff},
    {0x155, {"Sm"}, 0xffffffff, 0xffffffff}, {0x184, {"Bocoburin_Z", "Skull"}, 0xb37d97fd, 0x25ffffff},
    {0x17f, {"Bce"}, 0xf0ffdfef, 0x21dfffff}, {0x171, {"LizarufosA", "Liza_tail"}, 0xf0affff1, 0x045fffff},
    {0x167, {"Sf"}, 0xfffffff0, 0x26ffffff}, {0x168, {"Sf4", "Skull"}, 0xffffd4ff, 0x23ffffff},
    {0x169, {"Staltula", "StalchulaThread"}, 0xffffff01, 0x25ffffff}, {0x15c, {"Or", "Bullet"}, 0xfffffffc, 0x26ffffff},
    {0xc2, {"Ph"}, 0xfffffff0, 0xffffffff}, {0x188, {"Gue"}, 0xfffffffc, 0x09ffffff}, {0x170, {"Remly"}, 0xfff14fff, 0xffffffff},
    {0x158, {"Geko"}, 0xffffffff, 0xffffffff}, {0x14f, {"Amos"}, 0xf120cfff, 0x06ffffff}, {0x156, {"Beamos"}, 0xfcfc63ff, 0x07dfffff},
    {0x190, {"StalWall"}, 0xfffffff1, 0x07ffffff}, {0x173, {"Hidokari", "HidokariS"}, 0xffeffff2, 0x25ffffff},
    {0x175, {"Hydra"}, 0xfff0703f, 0x14ffffff}, {0x163, {"Magma"}, 0xffffffff, 0xffffffff}, {0x164, {"Maguppo"}, 0xfff2efff, 0xffffffff},
    {0x185, {"Skytail"}, 0xffffffff, 0xffffffff}, {0x18d, {"Chaser_A", "Chaser_B"}, 0xf800ffff, 0xffffffff},
    {0x1a5, {"MoldoGut_Baby"}, 0xfefff2ff, 0x07ffffff}, {0xc1, {"Moriburin", "MoriburinAnm", "Moriburin_Shield"}, 0xc8ff0000, 0x04dfffff}  /* (Faron Woods' Moblin: Sky Keep's, 0xff010100, is an iron one, Moriburin_Iron) */,
    {0x18c, {"Gerock"}, 0xfffffc66, 0x14dfffff}, {0x176, {"Gunho"}, 0xffefffff, 0x14ffffff}, {0x18e, {"Hidory"}, 0xffff0007, 0x07ffffff},
    {0x6e, {"Gumarm"}, 0xffffffbc, 0x25ffffff}, {0xc0, {"Syakomaito"}, 0xf0c0c030, 0x12ffffff},
    {0xbf, {"Bullet"}, 0xffffffff, 0xffffffff}, {0x189, {"Gue"}, 0xffffffff, 0xffffffff},  // (a Guay's drop)  // (an Octorok's rock: made from the host's, coop_enemy_mirror)
    {0x17e, {NULL}, 0xf0ffff20, 0x255fffff},  // (Bc: in ObjectPack, always loaded. Faron Woods's: the commonest, d9ffd00d, are Lanayru's time-shift skeletons)
};

static bool spawn_known(uint16_t prof) {
    for (size_t i = 0; i < sizeof SPAWN_ARCS / sizeof *SPAWN_ARCS; i++) if (SPAWN_ARCS[i].profile == prof) return true;
    return false;
}

// Each of its archives read and mounted (the table's ensureLoadedMaybe, called until it's done, as a stage load does): 0 all
// ready, 1 still loading, -1 failed.
static int spawn_arcs_ready(Cpu *c, uint16_t prof) {
    uint64_t mgr = *(uint64_t *)(uintptr_t)(MAIN_BASE + ARC_MGR);
    if (!guest_ptr(mgr)) return -1;
    const uint64_t table = mgr + 8, entries = *(uint64_t *)(uintptr_t)table, callback = *(uint64_t *)(uintptr_t)(table + 0x10);
    const unsigned count = *(uint16_t *)(uintptr_t)(table + 8);
    if (!guest_ptr(entries) || count > 1024) return -1;
    int state = 0;
    for (size_t i = 0; i < sizeof SPAWN_ARCS / sizeof *SPAWN_ARCS; i++) {
        if (SPAWN_ARCS[i].profile != prof) continue;
        for (int k = 0; k < 3 && SPAWN_ARCS[i].arcs[k]; k++) {
            uint64_t e = 0;
            for (unsigned j = 0; j < count && !e; j++) {
                uint64_t x = entries + (uint64_t)j * ARC_ENTRY_SIZE;
                if (*(uint16_t *)(uintptr_t)(x + 0x20) && !strncmp((const char *)(uintptr_t)x, SPAWN_ARCS[i].arcs[k], 32)) e = x;
            }
            if (!e) { LOG("[coop] test: object archive %s isn't in the table\n", SPAWN_ARCS[i].arcs[k]); return -1; }
            if (*(uint64_t *)(uintptr_t)(e + 0x30)) continue;  // (mounted)
            Cpu t = *c;
            t.x[0] = e, t.x[1] = callback;
            guest_call(&t, MAIN_BASE + ARC_ENTRY_ENSURE);
            int r = (int)(int32_t)t.x[0];
            if (r < 0) { LOG("[coop] test: object archive %s didn't load (%d)\n", SPAWN_ARCS[i].arcs[k], r); return -1; }
            if (r == 1 || !*(uint64_t *)(uintptr_t)(e + 0x30)) state = 1;
        }
    }
    return state;
}

static void spawn_load_arcs(Cpu *c, uint16_t prof) {
    uint64_t mgr = *(uint64_t *)(uintptr_t)(MAIN_BASE + ARC_MGR), heap = *(uint64_t *)(uintptr_t)(MAIN_BASE + WORK2_HEAP);
    if (!guest_ptr(mgr) || !heap) return;
    static char *strs;  // (guest-visible: the loader reads them)
    if (!strs) strs = hle_alloc(64);
    for (size_t i = 0; i < sizeof SPAWN_ARCS / sizeof *SPAWN_ARCS; i++) {
        if (SPAWN_ARCS[i].profile != prof) continue;
        for (int k = 0; k < 3 && SPAWN_ARCS[i].arcs[k]; k++) {
            snprintf(strs, 32, "%s", SPAWN_ARCS[i].arcs[k]);
            snprintf(strs + 32, 32, "Object/NX");
            Cpu t = *c;
            t.x[0] = mgr + 8, t.x[1] = (uint64_t)(uintptr_t)strs, t.x[2] = (uint64_t)(uintptr_t)(strs + 32), t.x[3] = heap;
            guest_call(&t, MAIN_BASE + ARC_LOAD);
            LOG("[coop] test: loaded object archive %s for profile %#x: %#llx\n", SPAWN_ARCS[i].arcs[k], prof, (unsigned long long)t.x[0]);
        }
    }
}

static uint64_t spawn_actor(Cpu *c, uint16_t prof, uint32_t p1, uint32_t p2, const float pos[3], int16_t yaw, float size, int room) {
    uint16_t want[2] = {prof, 0};
    actors_each(profile_here, want);
    if (!want[1] && !spawn_known(prof)) {
        LOG("[coop] test: no %#x here, so its models aren't loaded: not spawned\n", prof);
        toast("Not loaded here: spawn only enemies already in this area");
        return 0;
    }
    uint64_t mgr = *(uint64_t *)(uintptr_t)(MAIN_BASE + ROOM_MGR);
    if (!guest_ptr(mgr) || room < 0 || room > 63) return 0;
    uint64_t room_actor = *(uint64_t *)(uintptr_t)(mgr + 0xf0 + 8ull * (uint64_t)room);
    if (!guest_ptr(room_actor)) return 0;
    if (!g_spawn_buf) g_spawn_buf = hle_alloc(48);
    float *p = g_spawn_buf;
    int16_t *r = (int16_t *)(p + 4);
    memcpy(p, pos, 12), r[0] = 0, r[1] = yaw, r[2] = 0;
    p[8] = size, p[9] = 1, p[10] = 1;  // (scale: x only, as the room files have it)
    *(uint64_t *)(uintptr_t)(MAIN_BASE + SP_POS) = (uint64_t)(uintptr_t)p;
    *(uint64_t *)(uintptr_t)(MAIN_BASE + SP_ROT) = (uint64_t)(uintptr_t)r;
    *(uint64_t *)(uintptr_t)(MAIN_BASE + SP_SCALE) = size != 1 ? (uint64_t)(uintptr_t)(p + 8) : 0;
    *(uint16_t *)(uintptr_t)(MAIN_BASE + SP_OBJFLAG) = 0xFFFF;
    *(uint8_t *)(uintptr_t)(MAIN_BASE + SP_VIEWCLIP) = 0xFF;
    *(uint32_t *)(uintptr_t)(MAIN_BASE + SP_PARAM2) = p2;
    *(uint32_t *)(uintptr_t)(MAIN_BASE + SP_ROOM) = (uint32_t)room;
    *(uint64_t *)(uintptr_t)(MAIN_BASE + SP_REF) = 0;
    *(uint8_t *)(uintptr_t)(MAIN_BASE + SP_SUBTYPE) = 0;
    *(uint64_t *)(uintptr_t)(MAIN_BASE + SP_OBJINFO) = 0;
    Cpu t = *c;  // (inside a call of the game's: the stack below is free)
    t.x[0] = prof, t.x[1] = room_actor + 0x18, t.x[2] = p1, t.x[3] = 2;
    guest_call(&t, MAIN_BASE + ALLOCATE_NEW_ACTOR);
    *(uint32_t *)(uintptr_t)(MAIN_BASE + SP_PARAM2) = 0xFFFFFFFF;  // (as the game leaves them)
    *(uint64_t *)(uintptr_t)(MAIN_BASE + SP_POS) = 0, *(uint64_t *)(uintptr_t)(MAIN_BASE + SP_ROT) = 0;
    *(uint64_t *)(uintptr_t)(MAIN_BASE + SP_SCALE) = 0;
    LOG("[coop] test: spawned profile %#x (params %#x %#x, size %g) in room %d at %.0f %.0f %.0f: %llx\n", prof, p1, p2, size, room,
        pos[0], pos[1], pos[2], (unsigned long long)t.x[0]);
    return t.x[0];
}

static void spawn_received(const uint8_t *d, int size) {  // [kind][stage][prof u16][p1 u32][p2 u32][pos 3 f32][yaw s16][size f32]
    if (size != 1 + 1 + 2 + 4 + 4 + 12 + 2 + 4) return;
    g_spawn_theirs.stage = d[1];
    memcpy(&g_spawn_theirs.prof, d + 2, 2), memcpy(&g_spawn_theirs.p1, d + 4, 4), memcpy(&g_spawn_theirs.p2, d + 8, 4);
    memcpy(g_spawn_theirs.pos, d + 12, 12), memcpy(&g_spawn_theirs.yaw, d + 24, 2), memcpy(&g_spawn_theirs.size, d + 26, 4);
    bool sane = g_spawn_theirs.prof < 0x300;
    for (int k = 0; k < 3; k++) sane &= isfinite(g_spawn_theirs.pos[k]);
    sane &= isfinite(g_spawn_theirs.size) && g_spawn_theirs.size > 0 && g_spawn_theirs.size <= 8;
    g_spawn_theirs.due = sane;
}

// Once per frame, with the game's own call in hand (runtime/hle/input.c): what needs the game's functions.
static uint64_t mirror_spawn(Cpu *c, uint16_t prof, uint32_t p1, uint32_t p2, const float pos[3], int16_t yaw) {
    uint64_t pl = *(uint64_t *)(uintptr_t)PLAYER_PTR;
    if (!guest_ptr(pl) || *(uint64_t *)(uintptr_t)pl != PLAYER_VTABLE) return 0;
    return spawn_actor(c, prof, p1, p2, pos, yaw, 1, *(int8_t *)(uintptr_t)(pl + ACTOR_ROOM));
}

void coop_game_tick(Cpu *c) {
    extern void coop_enemy_mirror(Cpu *c, uint64_t (*spawn)(Cpu *, uint16_t, uint32_t, uint32_t, const float[3], int16_t));
    if (g_state == 1 && g_core.baselined) coop_enemy_mirror(c, mirror_spawn);  // (the host's projectiles, made here)
    coop_object_set_on(g_state == 1 && g_core.baselined && !in_boss());  // (pots, crates, barrels: broken in both games)
    if (g_state == 1 && g_core.baselined) coop_object_tick(c);
    if (!g_test || g_state != 1 || !g_core.baselined) { g_spawn_req = 0, g_spawn_theirs.due = false; return; }
    uint64_t pl = *(uint64_t *)(uintptr_t)PLAYER_PTR;
    if (!guest_ptr(pl) || *(uint64_t *)(uintptr_t)pl != PLAYER_VTABLE) return;
    const int room = *(int8_t *)(uintptr_t)(pl + ACTOR_ROOM);
    if (g_spawn_req) {
        g_spawn_req = 0;
        if (g_spawn_p1 == 0xffffffff && g_spawn_p2 == 0xffffffff)  // (its usual parameters)
            for (size_t i = 0; i < sizeof SPAWN_ARCS / sizeof *SPAWN_ARCS; i++)
                if (SPAWN_ARCS[i].profile == g_spawn_prof) g_spawn_p1 = SPAWN_ARCS[i].p1, g_spawn_p2 = SPAWN_ARCS[i].p2;
        const float *me = (const float *)(uintptr_t)(pl + PLAYER_POS);
        const int16_t yaw = *(int16_t *)(uintptr_t)(pl + 0x13e);
        const float a = yaw * (float)M_PI / 32768.0f;
        float pos[3] = {me[0] + sinf(a) * SPAWN_AHEAD, me[1] + 20, me[2] + cosf(a) * SPAWN_AHEAD};
        const int16_t face = (int16_t)(yaw + 0x8000);  // (facing Link)
        spawn_load_arcs(c, g_spawn_prof);
        for (int i = 0; i < 4; i++)
            if (!g_spawn_later[i].wait) {
                g_spawn_later[i] = (typeof(g_spawn_later[0])){SPAWN_LOAD_FRAMES, false, g_spawn_prof, g_spawn_p1, g_spawn_p2,
                                                               {pos[0], pos[1], pos[2]}, face, g_spawn_size};
                break;
            }
        uint8_t b[30];
        b[0] = COOP_BLOB_SPAWN, b[1] = stage_hash();
        memcpy(b + 2, &g_spawn_prof, 2), memcpy(b + 4, &g_spawn_p1, 4), memcpy(b + 8, &g_spawn_p2, 4), memcpy(b + 12, pos, 12),
            memcpy(b + 24, &face, 2), memcpy(b + 26, &g_spawn_size, 4);
        coop_net_send_blob(b, sizeof b);
    }
    if (g_spawn_theirs.due) {
        g_spawn_theirs.due = false;
        if (g_spawn_theirs.stage == stage_hash()) {
            spawn_load_arcs(c, g_spawn_theirs.prof);
            for (int i = 0; i < 4; i++)
                if (!g_spawn_later[i].wait) {
                    g_spawn_later[i] = (typeof(g_spawn_later[0])){SPAWN_LOAD_FRAMES, true, g_spawn_theirs.prof, g_spawn_theirs.p1,
                                                                   g_spawn_theirs.p2, {g_spawn_theirs.pos[0], g_spawn_theirs.pos[1],
                                                                   g_spawn_theirs.pos[2]}, g_spawn_theirs.yaw, g_spawn_theirs.size};
                    break;
                }
        }
        else LOG("[coop] test: the other player spawned profile %#x in another area\n", g_spawn_theirs.prof);
    }
    for (int i = 0; i < 4; i++) {  // (their archives loading: spawned once they're all mounted)
        if (!g_spawn_later[i].wait) continue;
        int r = spawn_arcs_ready(c, g_spawn_later[i].prof);
        if (r == 0) {
            LOG("[coop] test: archives ready after %d frames\n", SPAWN_LOAD_FRAMES - g_spawn_later[i].wait);
            {  // (what a lookup finds: its model, and a model that's always loaded, for comparison)
                uint64_t mgr = *(uint64_t *)(uintptr_t)(MAIN_BASE + ARC_MGR);
                static char *q;
                if (!q) q = hle_alloc(96);
                const char *tries[][2] = {{"Bc", "g3d/model.brres"}, {NULL, "g3d/model.brres"}};
                for (int k = 0; k < 2; k++) {
                    const char *arc = tries[k][0];
                    for (size_t j = 0; !arc && j < sizeof SPAWN_ARCS / sizeof *SPAWN_ARCS; j++)
                        if (SPAWN_ARCS[j].profile == g_spawn_later[i].prof) arc = SPAWN_ARCS[j].arcs[0];
                    if (!arc) continue;
                    snprintf(q, 32, "%s", arc), snprintf(q + 32, 64, "%s", tries[k][1]);
                    Cpu t = *c;
                    t.x[0] = mgr + 8, t.x[1] = (uint64_t)(uintptr_t)q, t.x[2] = (uint64_t)(uintptr_t)(q + 32);
                    guest_call(&t, MAIN_BASE + ARC_GET_DATA);
                    LOG("[coop] test: lookup %s / %s: %#llx\n", q, q + 32, (unsigned long long)t.x[0]);
                    if (k == 1 && !t.x[0]) { toast("Its model isn't findable: not spawned"); g_spawn_later[i].wait = 0; }
                }
                if (!g_spawn_later[i].wait) continue;
            }
            g_spawn_later[i].wait = 0;
            spawn_actor(c, g_spawn_later[i].prof, g_spawn_later[i].p1, g_spawn_later[i].p2, g_spawn_later[i].pos, g_spawn_later[i].yaw,
                        g_spawn_later[i].size, room);
        } else if (r < 0 || !--g_spawn_later[i].wait) {
            if (r > 0) LOG("[coop] test: archives for %#x still not loaded: not spawned\n", g_spawn_later[i].prof);
            g_spawn_later[i].wait = 0;
            toast("Couldn't load its models");
        }
    }
}

// Once per frame, on the game thread (runtime/hle/input.c).
void coop_tick(void) {
    if (g_state == 0) {
        g_test = getenv("LARECOMP_COOP_TEST") != NULL;
        coop_enemy_init(stage_hash);
        coop_object_init(stage_hash);
        coop_enemy_set_gone_sender(send_gone);
        coop_enemy_set_hp_sender(send_hp);
        coop_enemy_set_word_sender(send_word);
        start(true);
    }
    if (g_apply) {
        g_apply = 0;
        stop();
        start(false);
        LOG("[coop] settings applied: %s\n", g_mode == 1 ? "hosting" : g_mode == 2 ? "joining" : "off");
    }
    if (g_state != 1) return;
    coop_net_poll();
    if (g_ndeferred && !in_boss() && g_core.baselined) {  // (out of a boss area: what the other did meanwhile)
        int n = g_ndeferred;
        g_ndeferred = 0;
        LOG("[coop] out of the boss area or Silent Realm: %d of the other player's changes now\n", n);
        for (int i = 0; i < n; i++) on_event(&g_deferred[i], NULL);
    }
    if (!save_in_play()) {
        if (g_core.baselined) LOG("[coop] save left play\n");
        g_nlids = 0;
        pthread_mutex_lock(&g_pos_lock);
        g_in_play = false;
        pthread_mutex_unlock(&g_pos_lock);
        g_core.baselined = false;
        g_treasure_known = false, g_pins_known = false;
        g_pouch_known = false;
        g_ndeferred = 0;  // (a save coming into play asks for everything anyway)
        return;
    }
    if (!g_core.baselined) {
        if (!sane_layout()) return;
        g_core.scene = current_scene();
        coop_core_baseline(&g_core);
        g_quiet_until = SDL_GetTicks() + QUIET_MS;
        LOG("[coop] save in play, scene %d: syncing with %d player(s)\n", g_core.scene, coop_net_peers());
        coop_core_snapshot(&g_core);
        CoopEvent ask = {COOP_EV_SYNC, 0, 0, 0, 0};
        coop_net_send(&ask);
        return;
    }
    chest_lids_tick();
    boss_room_tick();
    wait_tick();
    pos_send_tick();
    pose_send_tick();
    coop_enemy_tick();
    if (g_mode == 1 && g_kills_due && g_core.scene >= 0 && !in_boss()) {
        g_kills_due = false;
        int n = 0;
        for (int w = 0; w < 4096; w++)
            for (int b = 0; b < 16; b++)
                if (g_core.enemy_live[w] & 1 << b) {
                    CoopEvent kill = {COOP_EV_KILL, 0, (uint16_t)g_core.scene, (uint16_t)(w * 16 + b), 0};
                    coop_net_send(&kill);
                    n++;
                }
        if (g_test) LOG("[coop] another player came into this stage: sent its %d kills again\n", n);
    }
    {  // (the host: its enemies, for the others' to follow; a joining player: those holding them, for the host's)
        static uint8_t ebuf[16384];  // (3 + MAX_ENEMIES * SNAP_BYTES: coop_enemy_take sends nothing if they might not fit)
        int n = in_boss() ? 0 : coop_enemy_take(ebuf, sizeof ebuf);
        if (n) coop_net_send_blob(ebuf, n);
    }
    look_send_tick();
    name_send_tick();
    int changed = 0;
    for (int r = 0; r < COOP_NREGIONS; r++)
        for (int w = 0; w < g_core.region[r].words; w++) changed += g_core.region[r].live[w] != g_core.shadow[r][w];
    if (changed > JUMP_WORDS) {
        LOG("[coop] %d words changed at once: another save loaded? Taking it as the new start\n", changed);
        g_core.baselined = false;  // (next frame: baseline and snapshot, as for any save coming into play)
        g_treasure_known = false, g_pins_known = false;
        g_pouch_known = false;
        return;
    }
    if (g_test) {
        test_keys();
        static int last_rupees = -1;
        int rupees = *at(SAVE + S_ITEM + 61 * 2) & 0x3fff;
        if (last_rupees >= 0 && rupees != last_rupees) LOG("[coop] test: rupees %d -> %d\n", last_rupees, rupees);
        last_rupees = rupees;
    }
    int scene = current_scene();
    if (scene != g_core.scene) LOG("[coop] scene %d -> %d\n", g_core.scene, scene);
    g_core.now_ms = SDL_GetTicks();
    coop_core_poll(&g_core, scene);
    treasures_tick();
    pouch_tick();
    pins_tick();
}
