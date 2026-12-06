// Co-op objects: what one player breaks (pots, big pots, crates, barrels) breaks in the other player's game too, through that
// game's own break - its shards, its sound, its scene flag and what it drops there (each player picks up their own).
//
// Each kind's break, found in 1.0.0's code (static: ~/.cache/skyrecomp-debug/static, the main module unpacked and relocated):
// the function playing its break sound (SE_Tubo_BREAK 0xa47, SE_BigTubo_BREAK 0x9b7, SE_Kibako_BREAK 0x9eb, SE_Barrel_BROKEN
// 0xb3e - the Wii's numbers, the same here) near its profile's build function, the actor alone its argument (dAcOtubo_c::destroy
// in the decompilation). One from the other player is run here through it. A break here is seen rather than caught (the game
// calls these directly, past any override): one alive last frame asking to be deleted, or a pot gone into its Rebirth (the
// kind that grows back, in the sky's houses), was broken.
//
// An object is known in both games by its profile, its room and its place in the room's file (dAcBase_c's mObjID, +0x136; the
// enemies' "flag"), and where it was placed (mPositionCopy, +0x120: it may have been carried since). One made by the game
// rather than placed (mObjID 0xffff) by its profile and where it was placed alone.
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "coop_enemy.h"
#include "coop_net.h"
#include "coop_object.h"

#define ACTOR_PROFILE 0x10
#define ACTOR_LIFE 0x12
#define ACTOR_DELETE 0x13
#define ACTOR_HOME 0x120    // f32 x3: where it was placed (mPositionCopy)
#define ACTOR_OBJ_ID 0x136  // u16: its place in its room's file (0xffff: none)
#define ACTOR_ROOM 0x138    // s8 (mRoomIDCopy)
#define ACTOR_LIST 0x40
#define PLAYER_PTR 0x7001826AD0ull
#define PLAYER_VTABLE 0x7001637D28ull
#define MATCH_NEAR 60.0f    // (where it was placed, in either game: the same file, so the same, give or take rounding)

// rebirth: its state (state, the state machine's current state's pointer) when broken but growing back (0: none known)
typedef struct { const char *name; uint16_t profile; uint64_t brk; int state; uint64_t rebirth; } Kind;
static const Kind KINDS[] = {
    {"pot", 0x1f0, 0x70009b649cull, 0xba8, 0x700162efb0ull},  // OBJ_TUBO (its state machine at +0xb88)
    {"big pot", 0x1f1, 0x70009ba7ccull},    // OBJ_TUBO_BIG
    {"crate", 0x14, 0x7000821dbcull},       // OBJ_KIBAKO
    {"barrel", 0x209, 0x70007164a8ull},     // OBJ_BARREL
};
#define NKINDS (int)(sizeof KINDS / sizeof *KINDS)
static GuestFn g_orig[NKINDS];
static uint8_t (*g_stage)(void);
static bool g_on, g_test;

// On the wire (COOP_BLOB_OBJECT): [blob][what: 0 broken][stage][kind][room s8][obj id u16][home 3 f32] = 19 bytes
enum { OBJ_BROKEN = 0 };
#define MSG_BYTES 19
typedef struct { uint8_t what, stage, kind; int8_t room; uint16_t id; float home[3]; } ObjMsg;
#define QUEUE 32
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static ObjMsg g_queue[QUEUE];
static int g_nqueue;

static bool guest_ptr(uint64_t p) { return p >= 0x7002000000ull && p < 0x7100000000ull && p % 8 == 0; }

static void send_broken(int k, uint64_t self) {
    uint8_t b[1 + MSG_BYTES];
    b[0] = COOP_BLOB_OBJECT, b[1] = OBJ_BROKEN, b[2] = g_stage ? g_stage() : 0, b[3] = (uint8_t)k;
    b[4] = *(uint8_t *)(uintptr_t)(self + ACTOR_ROOM);
    memcpy(b + 5, (const void *)(uintptr_t)(self + ACTOR_OBJ_ID), 2);
    memcpy(b + 7, (const void *)(uintptr_t)(self + ACTOR_HOME), 12);
    coop_net_send_blob(b, sizeof b);
    if (g_test) {
        const float *h = (const float *)(uintptr_t)(self + ACTOR_HOME), *p = (const float *)(uintptr_t)(self + 0x144);
        LOG("[coop] objects: a %s broke here (room %d, id %#x, placed at %.0f %.0f %.0f, now at %.0f %.0f %.0f): sent\n", KINDS[k].name,
            (int8_t)b[4], *(uint16_t *)(uintptr_t)(self + ACTOR_OBJ_ID), h[0], h[1], h[2], p[0], p[1], p[2]);
    }
}

// What's here of each kind, as last seen (by address and the game's id for it, +0x8: a new one is often where an old one was)
#define TRACK 512
static struct { uint64_t a; uint32_t id; uint8_t kind; bool broken; uint64_t frame; } g_track[TRACK];
static int g_ntrack;
static uint64_t g_frame;
static uint8_t g_track_stage;

static bool is_broken(int k, uint64_t a) {
    if (*(uint8_t *)(uintptr_t)(a + ACTOR_DELETE)) return true;
    return KINDS[k].state && *(uint64_t *)(uintptr_t)(a + KINDS[k].state) == KINDS[k].rebirth;
}

static int kind_of(uint16_t profile) {
    for (int k = 0; k < NKINDS; k++) if (KINDS[k].profile == profile) return k;
    return -1;
}

// Once a frame: each of these broken since the last (sent), unless the other player's break did it (applied: by address)
static void watch(uint64_t applied[], int napplied) {
    const uint64_t pl = *(uint64_t *)(uintptr_t)PLAYER_PTR;
    if (!guest_ptr(pl) || *(uint64_t *)(uintptr_t)pl != PLAYER_VTABLE) return;
    const uint8_t stage = g_stage ? g_stage() : 0;
    if (stage != g_track_stage) g_ntrack = 0, g_track_stage = stage;  // (a new stage: what was here is gone, not broken)
    g_frame++;
    uint64_t n = pl + ACTOR_LIST;
    for (int i = 0; i < 8192; i++) {
        const uint64_t prev = *(uint64_t *)(uintptr_t)(n + 8);
        if (!guest_ptr(prev)) break;
        n = prev;
    }
    for (int i = 0; i < 8192 && guest_ptr(n); i++, n = *(uint64_t *)(uintptr_t)n) {
        const uint64_t a = *(uint64_t *)(uintptr_t)(n + 16);
        if (!guest_ptr(a)) continue;
        const int k = kind_of(*(uint16_t *)(uintptr_t)(a + ACTOR_PROFILE));
        if (k < 0) continue;
        const uint32_t id = *(uint32_t *)(uintptr_t)(a + 8);
        int t = -1;
        for (int j = 0; j < g_ntrack && t < 0; j++) if (g_track[j].a == a && g_track[j].id == id) t = j;
        const bool broken = is_broken(k, a);
        if (t < 0) {
            if (g_ntrack == TRACK) continue;
            t = g_ntrack++;
            g_track[t].a = a, g_track[t].id = id, g_track[t].kind = (uint8_t)k, g_track[t].broken = broken;  // (as first seen: not news)
        } else if (broken && !g_track[t].broken) {
            g_track[t].broken = true;
            bool theirs = false;
            for (int j = 0; j < napplied; j++) theirs |= applied[j] == a;
            if (g_on && !theirs && *(uint8_t *)(uintptr_t)(a + ACTOR_LIFE) == 1) send_broken(k, a);
        } else if (!broken) g_track[t].broken = false;  // (grown back)
        g_track[t].frame = g_frame;
    }
    for (int j = 0; j < g_ntrack;)  // (gone from the list: forgotten)
        if (g_track[j].frame != g_frame) g_track[j] = g_track[--g_ntrack];
        else j++;
}

void coop_object_init(uint8_t (*stage)(void)) {
    g_stage = stage;
    g_test = getenv("LARECOMP_COOP_TEST") != NULL;
}

void coop_object_set_on(bool on) { g_on = on; }

void coop_object_receive(const uint8_t *d, int size) {  // (the network's thread; untrusted)
    if (size != 1 + MSG_BYTES || d[1] != OBJ_BROKEN || d[3] >= NKINDS) return;
    ObjMsg m = {d[1], d[2], d[3], (int8_t)d[4], 0, {0}};
    memcpy(&m.id, d + 5, 2), memcpy(m.home, d + 7, 12);
    for (int i = 0; i < 3; i++) if (!isfinite(m.home[i]) || fabsf(m.home[i]) > 1e6f) return;
    pthread_mutex_lock(&g_lock);
    if (g_nqueue < QUEUE) g_queue[g_nqueue++] = m;
    pthread_mutex_unlock(&g_lock);
}

// The one of this kind the message names, alive and not on its way out (0: none here)
static uint64_t find(const ObjMsg *m) {
    const uint64_t pl = *(uint64_t *)(uintptr_t)PLAYER_PTR;
    if (!guest_ptr(pl) || *(uint64_t *)(uintptr_t)pl != PLAYER_VTABLE) return 0;
    uint64_t n = pl + ACTOR_LIST;
    for (int i = 0; i < 8192; i++) {
        const uint64_t prev = *(uint64_t *)(uintptr_t)(n + 8);
        if (!guest_ptr(prev)) break;
        n = prev;
    }
    uint64_t best = 0;
    float best_d = MATCH_NEAR * MATCH_NEAR;
    for (int i = 0; i < 8192 && guest_ptr(n); i++, n = *(uint64_t *)(uintptr_t)n) {
        const uint64_t a = *(uint64_t *)(uintptr_t)(n + 16);
        if (!guest_ptr(a) || *(uint16_t *)(uintptr_t)(a + ACTOR_PROFILE) != KINDS[m->kind].profile) continue;
        if (*(uint8_t *)(uintptr_t)(a + ACTOR_LIFE) != 1 || *(uint8_t *)(uintptr_t)(a + ACTOR_DELETE)) continue;
        if (*(uint16_t *)(uintptr_t)(a + ACTOR_OBJ_ID) != m->id || *(int8_t *)(uintptr_t)(a + ACTOR_ROOM) != m->room) continue;
        const float *h = (const float *)(uintptr_t)(a + ACTOR_HOME);
        float d = 0;
        for (int k = 0; k < 3; k++) d += (h[k] - m->home[k]) * (h[k] - m->home[k]);
        if (d < best_d) best_d = d, best = a;
    }
    return best;
}

void coop_object_tick(Cpu *c) {  // (the game's thread, once a frame with a save in play)
    static bool looked;
    if (!looked) {
        looked = true;
        for (int k = 0; k < NKINDS; k++)
            if (!(g_orig[k] = dispatch_lookup(KINDS[k].brk))) LOG("[coop] objects: the %s's break isn't found: not shared\n", KINDS[k].name);
    }
    uint64_t applied[QUEUE];
    int napplied = 0;
    ObjMsg q[QUEUE];
    pthread_mutex_lock(&g_lock);
    const int n = g_nqueue;
    memcpy(q, g_queue, sizeof *q * (size_t)n);
    g_nqueue = 0;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < n; i++) {
        const ObjMsg *m = &q[i];
        if (!g_orig[m->kind] || !g_stage || m->stage != g_stage()) continue;
        const uint64_t a = find(m);
        if (g_test)
            LOG("[coop] objects: the other player broke a %s (room %d, id %#x, placed at %.0f %.0f %.0f): %s\n", KINDS[m->kind].name, m->room,
                m->id, m->home[0], m->home[1], m->home[2], a ? "broken here too" : "not here");
        if (!a) continue;
        Cpu t = *c;
        t.x[0] = a;
        applied[napplied++] = a;
        g_orig[m->kind](&t);
    }
    watch(applied, napplied);
}
