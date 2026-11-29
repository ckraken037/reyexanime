// w3dproto — stage 3: streamed world (tiles load on the second core), sky,
// fog, water, ground collision, and a streaming benchmark.
//
// Stage 4 adds a login screen (bottom screen): server, account, realm and
// character selection; the camera then starts at the character's position.
//
// Stage 5 (online): walking moves the character on the server (MSG_MOVE_*,
// server speeds, B = jump); world objects from SMSG_UPDATE_OBJECT are drawn as
// coloured markers and listed on the bottom screen. SELECT switches to a free
// flying camera; the character stays where it stopped.
//
// Controls offline / free camera: Circle Pad move, C-Stick/D-Pad look, L/R down/up (fly), hold B fast,
//           SELECT walk/fly, X draw distance, A doodads, ZR fog, ZL doodad detail, Y 40 s streaming benchmark,
//           START quit. Online walking: the controller scheme of pad.hpp (New 3DS or Old 3DS, START menu).
#include <unordered_map>
#include "audio.hpp"
#include "audio_core.hpp"
#include "cinematic.hpp"
#include "unit_state.hpp"
#include "w3d_worldobj.h"
#include "sound_world.hpp"
#include "voice.hpp"
#include "portrait.hpp"
#include "spell_view.hpp"
#include "world.h"
#include "w3d_collision.h"
#include "vram_guard.hpp"
#include "glue_data.hpp"
#include "login.hpp"
#include "creature_view.hpp"
#include "game_ui.hpp"
#include "hud_game.hpp"
#include "zone_banner.hpp"
#include "pad.hpp"
#include "pacer.hpp"
#include "autodetail.hpp"
#include "stick_cal.hpp"
#include "portal.hpp"
#include "swim.hpp"
#include "action_layout.hpp"
#include "ui_style.hpp"
#include "ui_assets.hpp"
#include "ui_render.hpp"
#include "fsr_scene.hpp"
#include "crash.hpp"
#include "perflog.hpp"
#include "pvs.hpp"
#include "sky.hpp"
#include "hlod.hpp"

#include <math.h>
#include <dirent.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <algorithm>
#include <utility>
#include <vector>

#include <malloc.h>  // after <stdlib.h> (pulled in above): newlib declares calloc twice

#define DISPLAY_TRANSFER_FLAGS                                                                        \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |                  \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |    \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))
// 6.49: the top screen's targets hold 3 bytes of colour and 3 of depth (was RGBA8 + DEPTH24_STENCIL8, 4 + 4): the frame's alpha and
// the stencil are never used (no destination-alpha blend, no stencil test), the screen shows 24-bit colour, the depth keeps its 24 bits -
// the picture is the same, the targets take 25% less VRAM (800x240: 2.25 MB instead of 3 MB with the 400x240 one) and the GPU writes
// fewer bytes per pixel.
#define TOP_COLOR_FMT GPU_RB_RGB8
#define TOP_DEPTH_FMT GPU_RB_DEPTH24
#define TOP_BYTES_PER_PIXEL 6   // colour + depth
// C3D_RenderTargetClear fills the colour with the low bytes of its value: an RGBA8 colour 0xRRGGBBAA becomes 0x00RRGGBB for RGB8
static inline u32 topClearColor(u32 rgba) { return rgba >> 8; }
// The touch screen keeps the console's RGB565 framebuffer (login and debug pages print to it).
#define BOTTOM_TRANSFER_FLAGS                                                                         \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |                  \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

// Memory split: source/heaps.cpp (6.32) - heap 24 MB under the Homebrew Launcher (124 MB region), 48 MB from the CIA (178 MB);
// everything else is the linear heap, where terrain, models and texture staging live.

static char kOutDir[96] = "sdmc:/3ds/w3dproto";
static const float kDrawDists[5] = {120, 250, 400, 533, 800};
static const float kHorizons[3] = {0, 800, 1200};   // 6.34b: Settings -> Interface -> Horizon (off / 800 / 1200 yd)

struct Bench {
    bool running = false;
    u64 startTick = 0;
    u32 warmup = 0;
    std::vector<float> frameMs, cpuMs, gpuMs;
    u32 maxTris = 0, maxDraws = 0, missingGroundFrames = 0;
    u32 tileLoadsAtStart = 0;
    double sumTileMsAtStart = 0;
    u32 minLinearFree = 0xFFFFFFFF;
};

// 6.46: the GPU test (/gputest in the chat): the character stands still while one thing at a time is left out, kGtSettle + kGtMeasure
// seconds each; what the GPU needs a frame (C3D_GetDrawingTime + the early kick's lead, as perf.csv f_gpu_span) and the frame, CPU,
// draws and triangles go to gputest.txt and perf_events.txt. The difference from the baseline is what that thing costs the GPU.
// rangeMul 0: unchanged (6.51). vram (6.52): 0 none, 1 a 1.5 MB VRAM reserve held empty, 2 the reserve filled with copies of the
// vertex / index buffers drawn (streamerGtVram); settle 0: kGtSettle
struct GpuTestPhase { const char* name; uint32_t off; int doodads, creatures, fog, forceLod, effects; float rangeMul; int vram; float settle; };   // -1: unchanged
static const GpuTestPhase kGpuTestPhases[] = {
    {"baseline", 0, -1, -1, -1, -1, -1},
    {"no texture fetches (all white)", kGtTextures, -1, -1, -1, -1, -1},
    {"terrain: base layer only", kGtTerrainLayers, -1, -1, -1, -1, -1},
    {"no terrain", kGtTerrain, -1, -1, -1, -1, -1},
    {"no buildings (WMO)", kGtBuildings, -1, -1, -1, -1, -1},
    {"no doodads", 0, 0, -1, -1, -1, -1},
    {"doodads: no alpha-keyed parts", kGtAlphaKey, -1, -1, -1, -1, -1},   // 6.51
    {"doodads: view distance x0.5", 0, -1, -1, -1, -1, -1, 0.5f},          // 6.51
    {"PVS off (6.54)", kGtPvsOff, -1, -1, -1, -1, -1},
    {"interiors: near only (before 6.56)", kGtInteriorNear, -1, -1, -1, -1, -1},
    {"horizon meshes off (6.57)", kGtHlodOff, -1, -1, -1, -1, -1},
    {"no units", 0, -1, 0, -1, -1, -1},
    {"no water / transparent / particles", kGtAlpha, -1, -1, -1, -1, 0},
    {"no fog", 0, -1, -1, 0, -1, -1},
    {"lightest LOD everywhere", 0, -1, -1, -1, 2, -1},
    {"baseline again", 0, -1, -1, -1, -1, -1},
    // 6.52: last, so that the textures moved out for the reserve spoil no other phase; compare the two with each other
    {"VRAM: 1.5 MB reserve, unused (control)", 0, -1, -1, -1, -1, -1, 0, 1, 1.5f},
    {"VRAM: vertex / index buffers in it", 0, -1, -1, -1, -1, -1, 0, 2, 3.0f},
};
constexpr int kGpuTestCount = (int)(sizeof kGpuTestPhases / sizeof kGpuTestPhases[0]);
constexpr float kGtSettle = 1.0f, kGtMeasure = 3.0f;
static float gtSettle(int k) { return kGpuTestPhases[k].settle > 0 ? kGpuTestPhases[k].settle : kGtSettle; }
static float gtTotalSec() { float s = 0; for (int k = 0; k < kGpuTestCount; ++k) s += gtSettle(k) + kGtMeasure; return s; }
struct GpuTest {
    bool running = false;
    int phase = 0;
    u64 phaseStart = 0;
    float cam0[3] = {0, 0, 0}, yaw0 = 0;   // where the camera was at the start (moving spoils the comparison)
    bool moved = false;
    bool baseDoodads = true, baseCreatures = true, baseFog = true;
    int baseLod = -1, baseEffects = 2;
    struct Acc { double gpu = 0, frame = 0, cpu = 0, draws = 0, tris = 0, vramTris = 0; int n = 0; bool moved = false; } acc[kGpuTestCount];
    GtVramStats vram;   // 6.52: the reserve and the copies at the end of the last VRAM phase
};
static GpuTest g_gpuTest;

struct Report {
    char packPath[128] = {0};
    int tilesInPack = 0;
    double firstFrameMs = 0;
    u32 linearAtStart = 0, vramAtStart = 0, appRegion = 0;
    // stage 5.32: frames in the world (FPS) and what the effects cost
    u32 worldFrames = 0, slowFrames = 0, fxFrames = 0, fxPeakQuads = 0, fxPeakParticles = 0;
    double worldMs = 0, fxMs = 0, fxPeakMs = 0, gpuMs = 0;
};
static Report g_report;
extern "C" void gxCmdQueueInterrupt(GSPGPU_Event irq);
extern "C" {
extern u32 __ctru_heap_size, __ctru_linear_heap_size;   // (source/heaps.cpp)
}   // libctru gxqueue.c (not in its headers): what a GX "done" does
static bool g_kickBroken = false;   // stage 6.7: the GPU queue got stuck with the early kick on (see the wait in the loop)
static const SpellView* g_spellViewPtr = nullptr;   // stage 5.33: for report.txt
static LoginFlow g_login;

// Marker colours (0xAABBGGRR).
static const u32 kColUnit = 0xFF2896FF, kColNpc = 0xFF60E0A0, kColDead = 0xFF707070, kColPlayer = 0xFFFF8C3C,
                 kColSelf = 0xFF40FF40, kColObject = 0xFF3CDCE6;

// A fishing bobber (stage 5.26) rides the waves, and dips when a fish bites (SMSG_GAMEOBJECT_CUSTOM_ANIM).
static float goBob(const w3n::WorldObject& o, uint32_t nowMs) {
    if (o.field(w3n::UF::GAMEOBJECT_TYPE_ID) != 17) return 0.0f;
    float z = 0.05f * sinf((float)(nowMs % 2000) / 2000.0f * 6.2831853f);
    if (o.customAnimMs && nowMs - o.customAnimMs < 900) z -= 0.25f * sinf((float)(nowMs - o.customAnimMs) / 900.0f * 3.14159265f);
    return z;
}

// Units with a creature display in the pack, nearest first. Stage 6.12: up to kCreatureRange each is animated on its own
// (at most kMaxCreatures), beyond it - to farRange (the draw distance, at most kFarRange) - up to kMaxFarCreatures more, posed
// together with the others of their model and drawn with the lighter meshes (render.cpp); no markers in their place.
static constexpr float kCreatureRange = kCreatureFullAnimRange;
static constexpr float kFarRange = 150.0f;
static constexpr size_t kMaxCreatures = 40, kMaxFarCreatures = 10;
static constexpr size_t kMaxActiveCreatures = kMaxCreatures + kMaxFarCreatures;
static float g_farRange = kCreatureRange;   // this frame's (main loop: min(draw distance, kFarRange))
// Opacity at the far edge: the last 15% of farRange.
static float farFadeAt(float d2) {
    const float lim = g_farRange * 0.85f;
    if (d2 <= lim * lim) return 1.0f;
    return std::max(0.0f, (g_farRange - sqrtf(d2)) / (g_farRange - lim));
}
// 6.83: creatures stand on OUR ground. The server's Z comes from its own height maps (or, without them, from a straight line between
// two path points), which is not the ground the client draws: mobs hung in the air or sank on slopes. A walking creature is put on the
// floor the client knows under it (terrain, building floors, platforms); its height eases there. Not for flyers, swimmers, units on a
// transport, riders, or where the floor is far from the server's Z (caves, cities inside mountains: the server is right there).
// A new unit whose tile is not loaded yet is not drawn for up to 2.5 s instead of appearing at a wrong height and jumping.
struct GroundMemo {
    float z = 0, target = 0, tx = 0, ty = 0;
    uint32_t seenMs = 0, queryMs = 0, firstMs = 0, frame = 0;
    bool have = false, init = false, noData = false;
};
static std::unordered_map<uint64_t, GroundMemo> g_groundMemo;
static uint32_t g_groundFrame = 0;
// 6.99: the height a unit is drawn at (its snapped ground), for what is drawn at its feet - the selection circle
static float drawnZ(uint64_t guid, float serverZ) {
    auto it = g_groundMemo.find(guid);
    return it != g_groundMemo.end() && it->second.have && it->second.init && g_groundFrame - it->second.frame <= 1 ? it->second.z : serverZ;   // (snapped this frame: the counter moved on after it)
}
static bool snapToGround(const w3n::WorldObject& o, CreatureSeen& c, uint32_t nowMs) {
    GroundMemo& m = g_groundMemo[o.guid];
    const uint32_t dt = m.seenMs ? nowMs - m.seenMs : 0;
    if (!m.seenMs) m.firstMs = nowMs ? nowMs : 1;
    m.seenMs = nowMs ? nowMs : 1;
    m.frame = g_groundFrame;
    const uint32_t kNoSnap = w3n::MoveFlag::Flying | w3n::MoveFlag::CanFly | w3n::MoveFlag::Levitating | w3n::MoveFlag::Swimming |
                             w3n::MoveFlag::OnTransport;
    if (o.carried || o.taxiFlight() || (o.mv.flags & kNoSnap) || (o.pathActive && o.pathSmooth) || c.swimming || c.flying ||
        c.mountDisplay) {
        m.have = m.init = false;
        m.queryMs = 0;
        return true;
    }
    const float x = c.pos[0], y = c.pos[1];
    const float mx = x - m.tx, my = y - m.ty;
    if (!m.queryMs || mx * mx + my * my > 0.36f || nowMs - m.queryMs > 400) {
        float g = 0;
        bool onF = false, held = false;
        const bool ok = streamerFloorHeight(x, y, c.pos[2] + 1.0f, &g, &onF, &held) && !held;
        m.queryMs = nowMs ? nowMs : 1;
        m.tx = x; m.ty = y;
        // 6.99: a unit standing still is not pulled DOWN more than a little: its Z is the spawn's, taken from the real game, and a
        // floor of ours far below it means it stands on something we have no floor for (Turtle WoW's new platforms, tents,
        // decks - their doodads carry no collision here): pulled down onto the terrain under them it sank to the waist, its
        // selection circle (at the server's Z) round its middle. Walking ones still follow our ground (a path's straight line).
        const bool still = !o.pathActive;
        if (ok && still && g < c.pos[2] - 0.75f) {
            m.target = c.pos[2]; m.have = true; m.noData = false;
        } else if (ok && std::fabs(g - c.pos[2]) <= 15.0f) {
            m.target = g; m.have = true; m.noData = false;
        } else {
            float tg;
            m.have = false;
            m.noData = !ok && !held && !streamerGroundHeight(x, y, &tg);
        }
    }
    if (!m.have) {
        m.init = false;
        return !(m.noData && nowMs - m.firstMs < 2500);   // the ground is not there yet: wait a little, hidden
    }
    if (!m.init || dt > 1000 || std::fabs(m.z - m.target) > 3.0f) m.z = m.target;
    else m.z += (m.target - m.z) * std::min(1.0f, (float)dt * 0.02f);
    m.init = true;
    c.pos[2] = m.z;
    return true;
}

// Players are included (stage 5.5): drawn from their race model + appearance when they are in
// their own shape (display == native display), else from the creature display (forms, ghosts).
// The own character only when the camera is free (in walking mode the camera is its eyes).
static void collectCreatures(w3n::GameSession& g, uint32_t nowMs, const float camPos[3], bool withSelf,
                             std::vector<CreatureSeen>& out, bool selfAirborne = false, float selfVerticalSpeed = 0) {
    out.clear();
    struct Cand { float d2; CreatureSeen c; };
    static std::vector<Cand> cand;
    cand.clear();
    for (auto& [guid, o] : g.objects.all()) {
        if (!o.hasPos || (o.self && !withSelf)) continue;
        if (o.type != w3n::ObjType::Unit && o.type != w3n::ObjType::Player) continue;
        CreatureSeen c;
        c.guid = guid;
        c.localPlayer = o.self;
        c.displayId = o.displayId();
        c.look = 0;
        c.lookParts = W3dLook{};
        if (o.type == w3n::ObjType::Player && o.fields.size() > w3n::UF::PLAYER_BYTES_2 &&
            c.displayId == o.field(w3n::UF::UNIT_NATIVEDISPLAYID)) {
            c.lookParts = w3d_look_from_fields(o.field(w3n::UF::UNIT_BYTES_0), o.field(w3n::UF::PLAYER_BYTES),
                                               o.field(w3n::UF::PLAYER_BYTES_2));
            if (c.lookParts.race) c.look = w3d_look_key(&c.lookParts);
        }
        if (!c.displayId && !c.look) continue;
        // On a taxi / Charge the server's spline is the truth, for us too; otherwise our own position is the one we send.
        const bool serverMove = o.self && o.pathActive;
        if (o.self && !serverMove) {
            const w3n::MovementInfo& me = g.mover.info();
            c.pos[0] = me.x; c.pos[1] = me.y; c.pos[2] = me.z;
            c.yaw = me.o;
        } else {
            o.positionAt(nowMs, c.pos, &c.yaw);
        }
        float dx = c.pos[0] - camPos[0], dy = c.pos[1] - camPos[1], dz = c.pos[2] - camPos[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > g_farRange * g_farRange) continue;
        c.farFade = farFadeAt(d2);
        float scale = o.fieldF(w3n::UF::OBJECT_SCALE_X);
        c.scale = (scale > 0.05f && scale < 20.0f) ? scale : 1.0f;
        c.speed = o.self && !serverMove
                      ? ((g.mover.info().flags & w3n::MoveFlag::MaskMoving) ? g.mover.speeds.forFlags(g.mover.info().flags) : 0.0f)
                      : o.groundSpeedAt(nowMs);
        fillUnitState(g, o, nowMs, c);   // the animation stage: everything the unit is doing
        if (o.self) {
            c.localAirborne = selfAirborne;
            c.verticalSpeed = selfVerticalSpeed;
        }
        if (!o.self && o.type == w3n::ObjType::Unit && !snapToGround(o, c, nowMs)) continue;   // 6.83
        // 6.62: ghosts (PLAYER_FLAGS_GHOST: we ourselves, or another ghost we can see) and spirit healers / guides are translucent
        if (o.type == w3n::ObjType::Player) c.ghost = o.self ? g.life() == w3n::Life::Ghost : (o.field(w3n::UF::PLAYER_FLAGS) & 0x10) != 0;
        else c.ghost = w3n::UF::unitHasSpiritNpcFlags(o.field(w3n::UF::UNIT_NPC_FLAGS)) && !o.dead();
        cand.push_back({d2, c});
    }
    // Ships and zeppelins (stage 5.21): GAMEOBJECT_TYPE_MO_TRANSPORT objects whose pose ObjectTable::tickTransports computed
    // from the path; their models are CDSP entries under 0x80000000 | GameObjectDisplayInfo id.
    for (auto& [guid, pose] : g.objects.transportPoses()) {
        const w3n::WorldObject* o = g.objects.find(guid);
        if (!o || !o->displayId()) continue;
        if (o->isPathTransport() && pose.map != g.mapId()) continue;
        CreatureSeen c;
        c.guid = guid;
        c.displayId = 0x80000000u | o->displayId();
        c.pos[0] = pose.x; c.pos[1] = pose.y; c.pos[2] = pose.z;
        c.yaw = pose.o;
        float dx = c.pos[0] - camPos[0], dy = c.pos[1] - camPos[1], dz = c.pos[2] - camPos[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > g_farRange * g_farRange) continue;
        float scale = o->fieldF(w3n::UF::OBJECT_SCALE_X);
        c.scale = (scale > 0.05f && scale < 20.0f) ? scale : 1.0f;
        cand.push_back({d2, c});
    }
    // 7.26: a transport whose progress has no usable pose this frame (a stop between path segments, or a path that does
    // not cover the current progress) still has the server's position. Draw it there instead of hiding it until it
    // departs. Objects without transport progress are already drawn by the ordinary game-object loop below.
    for (auto& [guid, o] : g.objects.all()) {
        if (o.type != w3n::ObjType::GameObject || o.goType() != 15 || !o.hasTransportProgress || !o.hasPos || !o.displayId()) continue;
        if (o.transportOutOfRange) continue;   // only a computed pose can place a retained ship
        if (g.objects.transportPose(guid)) continue;
        CreatureSeen c;
        c.guid = guid;
        c.displayId = 0x80000000u | o.displayId();
        c.pos[0] = o.mv.x; c.pos[1] = o.mv.y; c.pos[2] = o.mv.z;
        c.yaw = o.mv.o;
        float dx = c.pos[0] - camPos[0], dy = c.pos[1] - camPos[1], dz = c.pos[2] - camPos[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > g_farRange * g_farRange) continue;
        float scale = o.fieldF(w3n::UF::OBJECT_SCALE_X);
        c.scale = (scale > 0.05f && scale < 20.0f) ? scale : 1.0f;
        cand.push_back({d2, c});
    }
    // Ordinary game objects (stage 5.23: event decorations, chests, lamps ...) whose model is in the pack; the others stay markers.
    for (auto& [guid, o] : g.objects.all()) {
        if (o.type != w3n::ObjType::GameObject || !o.hasPos || !o.displayId() || o.hasTransportProgress) continue;
        const uint32_t did = 0x80000000u | o.displayId();
        float p[3], yaw;
        o.positionAt(nowMs, p, &yaw);
        float dx = p[0] - camPos[0], dy = p[1] - camPos[1], dz = p[2] - camPos[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > g_farRange * g_farRange) continue;
        if (!streamerHasDisplay(did)) continue;
        CreatureSeen c;
        c.guid = guid;
        c.displayId = did;
        c.pos[0] = p[0]; c.pos[1] = p[1]; c.pos[2] = p[2] + goBob(o, nowMs);
        c.yaw = yaw;
        c.farFade = farFadeAt(d2);
        float scale = o.fieldF(w3n::UF::OBJECT_SCALE_X);
        c.scale = (scale > 0.05f && scale < 20.0f) ? scale : 1.0f;
        fillGameObjectState(o, c);   // stage 5.41: open / closed, tilt
        cand.push_back({d2, c});
    }
    // Corpses (stage 5.41): the dead body of a player, lying where it fell, with the look and gear it had.
    for (auto& [guid, o] : g.objects.all()) {
        if (o.type != w3n::ObjType::Corpse || !o.hasPos) continue;
        CreatureSeen c;
        c.guid = guid;
        if (!fillCorpse(o, c)) continue;
        c.pos[0] = o.mv.x; c.pos[1] = o.mv.y; c.pos[2] = o.mv.z;
        c.yaw = o.mv.o;
        float dx = c.pos[0] - camPos[0], dy = c.pos[1] - camPos[1], dz = c.pos[2] - camPos[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > kCreatureRange * kCreatureRange) continue;
        c.scale = 1.0f;
        cand.push_back({d2, c});
    }
    if (++g_groundFrame % 120 == 0)   // 6.83: forget units that have not been seen for a while
        for (auto it = g_groundMemo.begin(); it != g_groundMemo.end();) it = g_groundFrame - it->second.frame > 60 ? g_groundMemo.erase(it) : std::next(it);
    // Keep only the nearest entries from each distance band; kMaxFarCreatures is the far-ring budget.
    const float nearLimit2 = kCreatureRange * kCreatureRange;
    const auto farBegin = std::partition(cand.begin(), cand.end(), [nearLimit2](const Cand& c) { return c.d2 <= nearLimit2; });
    const size_t nearCount = (size_t)(farBegin - cand.begin());
    const size_t farCount = (size_t)(cand.end() - farBegin);
    const size_t keepNear = std::min(nearCount, kMaxCreatures);
    const size_t keepFar = std::min(farCount, std::min(kMaxFarCreatures, kMaxActiveCreatures - keepNear));
    const auto nearer = [](const Cand& a, const Cand& b) { return a.d2 < b.d2; };
    std::partial_sort(cand.begin(), cand.begin() + (long)keepNear, farBegin, nearer);
    std::partial_sort(farBegin, farBegin + (long)keepFar, cand.end(), nearer);
    for (size_t i = 0; i < keepNear; ++i) out.push_back(cand[i].c);
    for (size_t i = 0; i < keepFar; ++i) out.push_back((farBegin + (long)i)->c);
}

// Closed doors and gates near the walker (stage 5.41): GAMEOBJECT_TYPE_DOOR in state READY (closed) whose model is drawn; each is an
// oriented box from the model's bounds. The world's own collision has no doors, and the server does not stop a client that walks
// through - the original client blocks them itself.
static void collectDoorBoxes(w3n::GameSession& g, const CreatureView& view, const float pl[3], std::vector<W3dBlockBox>& out) {
    out.clear();
    for (auto& [guid, o] : g.objects.all()) {
        if (o.type != w3n::ObjType::GameObject || !o.hasPos || o.goType() != 0 || o.goState() != 1) continue;
        if (std::fabs(o.mv.x - pl[0]) > 30.0f || std::fabs(o.mv.y - pl[1]) > 30.0f) continue;
        float bmin[3], bmax[3];
        if (!view.bounds(guid, bmin, bmax)) continue;
        float scale = o.fieldF(w3n::UF::OBJECT_SCALE_X);
        if (!(scale > 0.05f && scale < 20.0f)) scale = 1.0f;
        const float p[3] = {o.mv.x, o.mv.y, o.mv.z};
        out.push_back(w3d_block_from_bounds(bmin, bmax, p, o.mv.o, scale, 0.25f));
        if (out.size() >= 16) break;
    }
}

// 6.14: platforms among the ordinary objects (bridges, docks, rafts, stages) near us: the server places them, the world's own
// collision does not know them. Their model's flat collision floor (an "S" line of transports.txt) is a floor for the walker.
struct StaticDeck { float pos[3]; float yaw, scale; const w3n::DeckInfo* deck; };
static void collectStaticDecks(w3n::GameSession& g, const float pl[3], std::vector<StaticDeck>& out) {
    out.clear();
    if (!g.objects.transports.staticDeckCount()) return;
    for (auto& [guid, o] : g.objects.all()) {
        if (o.type != w3n::ObjType::GameObject || !o.hasPos) continue;
        if (std::fabs(o.mv.x - pl[0]) > 60.0f || std::fabs(o.mv.y - pl[1]) > 60.0f) continue;
        if (g.objects.transportPose(guid)) continue;   // a ship, an elevator: its own deck, carried
        if (o.goType() == 0 && o.goState() == 1) continue;   // (a closed door is a box that blocks, not a floor)
        const w3n::DeckInfo* d = g.objects.transports.staticDeck(o.displayId());
        if (!d) continue;
        float scale = o.fieldF(w3n::UF::OBJECT_SCALE_X);
        if (!(scale > 0.05f && scale < 20.0f)) scale = 1.0f;
        StaticDeck sd;
        sd.pos[0] = o.mv.x; sd.pos[1] = o.mv.y; sd.pos[2] = o.mv.z;
        sd.yaw = o.mv.o;
        sd.scale = scale;
        sd.deck = d;
        out.push_back(sd);
        if (out.size() >= 24) break;
    }
}

static float rs_markerSpin(uint32_t nowMs) { return (float)(nowMs % 3000) / 3000.0f * 6.2831853f; }

static void buildMarkers(w3n::GameSession& g, uint32_t nowMs, const float camPos[3], bool showSelf, float range,
                         const CreatureView& view, std::vector<Marker>& out) {
    out.clear();
    const float r2 = range * range;
    for (auto& [guid, o] : g.objects.all()) {
        if (!o.hasPos || o.self) continue;
        bool unit = o.isUnitLike();
        if (!unit && o.type != w3n::ObjType::GameObject) continue;
        if (view.drawn(guid)) continue;   // drawn as an animated model
        // Stage 6.12: no stand-in while a model loads or for a unit too far / over the crowd limit - only what has no model
        // in the pack at all gets a marker (near): a unit whose display is missing, an object not converted.
        if (unit ? !view.missing(guid) : (o.displayId() && (streamerHasDisplay(0x80000000u | o.displayId()) ||
                                                            streamerHasObjWmo(0x80000000u | o.displayId())))) continue;   // (6.59)
        if (!unit) {   // 6.95: scenery objects (braziers, campfires, traps, spell foci, cameras, area damage ...) are never "used": a model
            // missing from the pack leaves them invisible instead of a yellow diamond (every Orgrimmar brazier showed one)
            switch (o.field(w3n::UF::GAMEOBJECT_TYPE_ID)) {
                case 5: case 6: case 8: case 12: case 13: case 14: case 16: case 21: case 22: case 30: continue;
                default: break;
            }
        }
        Marker mk;
        float yaw;
        o.positionAt(nowMs, mk.pos, &yaw);
        if (!unit) mk.pos[2] += goBob(o, nowMs);
        float dx = mk.pos[0] - camPos[0], dy = mk.pos[1] - camPos[1];
        if (dx * dx + dy * dy > std::min(r2, kCreatureRange * kCreatureRange)) continue;
        mk.yaw = yaw;
        float scale = o.fieldF(w3n::UF::OBJECT_SCALE_X);
        if (!(scale > 0.05f && scale < 20.0f)) scale = 1.0f;
        if (unit) {
            float rad = o.fieldF(w3n::UF::UNIT_BOUNDINGRADIUS);
            if (!(rad > 0.05f && rad < 10.0f)) rad = 0.4f;
            mk.height = 2.0f * scale;
            mk.width = std::max(0.35f, rad * scale);
            mk.color = o.dead() ? kColDead : o.type == w3n::ObjType::Player ? kColPlayer
                       : o.field(w3n::UF::UNIT_NPC_FLAGS) ? kColNpc : kColUnit;
        } else {
            mk.height = 0.8f * scale;
            mk.width = 0.5f * scale;
            mk.color = kColObject;
        }
        out.push_back(mk);
        if (out.size() >= 256) break;
    }
    // Ground spells of everyone (stage 5.41, DynamicObject): a ring of the spell's radius on the ground - green for ours,
    // red for a creature's, amber for another player's - and our own corpse as a tall beacon (visible from far).
    for (auto& [guid, o] : g.objects.all()) {
        if (!o.hasPos || out.size() >= 256) continue;
        if (o.type == w3n::ObjType::DynamicObject) {
            const float rad = o.dynRadius();
            if (!(rad > 0.5f && rad < 60.0f)) continue;
            Marker mk;
            mk.pos[0] = o.mv.x; mk.pos[1] = o.mv.y; mk.pos[2] = o.mv.z + 0.15f;
            const float dx = mk.pos[0] - camPos[0], dy = mk.pos[1] - camPos[1];
            if (dx * dx + dy * dy > (range + rad) * (range + rad)) continue;
            const uint64_t caster = o.dynCaster();
            const w3n::WorldObject* cw = caster ? g.objects.find(caster) : nullptr;
            mk.color = caster == g.objects.self() ? 0xFF50E050 : (cw && cw->type == w3n::ObjType::Unit) ? 0xFF3030FF : 0xFF30B0FF;
            mk.yaw = 0;
            mk.height = 0.3f;
            mk.width = rad * (1.0f + 0.03f * sinf((float)(nowMs % 1200) / 1200.0f * 6.2831853f));
            mk.shape = 2;
            out.push_back(mk);
        } else if (o.type == w3n::ObjType::Corpse && o.corpseOwner() == g.objects.self() && g.life() == w3n::Life::Ghost && !o.corpseBones()) {   // 6.79: only while we are a ghost looking for the body (the server keeps the corpse as bones after the resurrection)
            Marker mk;
            mk.pos[0] = o.mv.x; mk.pos[1] = o.mv.y; mk.pos[2] = o.mv.z;
            mk.yaw = rs_markerSpin(nowMs);
            mk.height = 7.0f;
            mk.width = 0.6f;
            mk.color = 0xFFF0F0F0;
            out.push_back(mk);
        }
    }
    if (const w3n::WorldObject* t = g.target() ? g.objects.find(g.target()) : nullptr) {   // the target: red diamond above it
        if (t->hasPos) {
            Marker mk;
            t->positionAt(nowMs, mk.pos);
            mk.pos[2] += view.drawn(g.target()) ? 2.6f : 2.3f;
            mk.yaw = rs_markerSpin(nowMs);
            mk.height = 0.5f;
            mk.width = 0.3f;
            mk.color = t->dead() ? 0xFF808080 : 0xFF2020FF;
            out.push_back(mk);
            // the selection circle on the ground (stage 5.44; WoWee's look: a thin ring and a faint disc, no pulse): under units and
            // players only - a door, a chest or a mailbox is used, not selected. Red hostile, yellow neutral, green friendly
            // and ourselves, grey dead; the radius from the bounding radius
            if (t->isUnitLike() && out.size() + 2 <= 256) {
                Marker rg;
                t->positionAt(nowMs, rg.pos);
                rg.pos[2] = drawnZ(t->guid, rg.pos[2]) + 0.17f;   // 6.99: where the model stands, not the server's Z
                rg.yaw = 0;
                rg.height = 1.0f;
                float br = t->fieldF(w3n::UF::UNIT_BOUNDINGRADIUS);
                if (!(br > 0.05f && br < 20.0f)) br = 0.5f;
                rg.width = std::clamp(br * 1.5f + 0.35f, 0.8f, 8.0f);
                const w3n::Rank rk = g.shownReaction(*t);
                rg.color = t->dead() ? 0xFF909090 : t->self ? 0xFF40D040 : (g.enemyLike(*t) || (uint8_t)rk <= (uint8_t)w3n::Rank::Hostile) ? 0xFF3030FF
                           : rk == w3n::Rank::Neutral ? 0xFF30D8FF : 0xFF40D040;
                rg.shape = 3;
                out.push_back(rg);
                rg.color = (rg.color & 0x00FFFFFFu) | 0x30000000u;   // the disc: the same colour, alpha ~19 % (alpha-blended), as WoWee's inner glow
                rg.shape = 4;
                out.push_back(rg);
            }
        }
    }
    if (showSelf && !view.drawn(g.objects.self())) {
        const w3n::MovementInfo& me = g.mover.info();
        Marker mk = {{me.x, me.y, me.z}, me.o, 2.0f, 0.45f, kColSelf};
        out.push_back(mk);
    }
}

static ZoneBanner g_zoneBanner;   // stage 5.45
static std::string zoneNameOf(uint32_t id) { const std::string* z = g_login.glueTexts().zone(id); return z ? *z : std::string(); }
static uint32_t zoneParentOf(uint32_t id) { return g_login.glueTexts().zoneParent(id); }

// 7.04: the zone of the terrain at a world point (the continent map picks and lights zones by their shape): the area grid of
// the map (areas_<map>.bin, written with the sound) -> the AreaTable top parent. A table of its own - the sound thread's
// one fills its grids lazily and must not be touched from here.
static snd::MusicTable g_mapAreas;
static uint32_t zoneAtPoint(uint32_t mapId, float x, float y) {
    static bool tried = false, ok = false;
    if (!tried) { tried = true; ok = g_mapAreas.load((std::string(kOutDir) + "/sound").c_str()); }
    if (!ok) return 0;
    uint32_t a = g_mapAreas.areaAt(mapId, x, y);
    for (int i = 0; a && i < 3; ++i) {
        const uint32_t p = zoneParentOf(a);
        if (!p || p == a) break;
        a = p;
    }
    return a;
}

static bool hasFile(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

static bool isMapPackName(const char* name) {
    if (strncmp(name, "map", 3) != 0) return false;
    const char* p = name + 3;
    if (*p < '0' || *p > '9') return false;
    while (*p >= '0' && *p <= '9') ++p;
    return strcmp(p, ".w3dp") == 0;
}

static bool hasAnyMapPack(const char* dir) {
    DIR* d = opendir(dir);
    if (!d) return false;
    bool found = false;
    char path[160];
    while (dirent* e = readdir(d)) {
        if (!isMapPackName(e->d_name)) continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (hasFile(path)) { found = true; break; }
    }
    closedir(d);
    return found;
}

static void selectDataDir() {
    const bool hasSdPack = hasAnyMapPack("sdmc:/3ds/w3dproto");
    const bool hasLocalPack = hasAnyMapPack(".");
    if (!hasSdPack && (hasLocalPack || hasFile("ui.w3dp") || hasFile("talents.txt") || hasFile("sound/sounds.txt")))
        snprintf(kOutDir, sizeof kOutDir, ".");
}

static const char* findPack() {
    // map0.w3dp: the Eastern Kingdoms of 'w3dconv --all' (stage 5.27, with the shared pool common*.w3dp); test.w3dp: a region
    static const char* names[] = {"map0.w3dp", "test.w3dp", "synth.w3dp"};
    static char path[128];
    for (const char* name : names) {
        snprintf(path, sizeof path, "%s/%s", kOutDir, name);
        const char* p = path;
        FILE* f = fopen(p, "rb");
        if (f) { fclose(f); return p; }
    }
    if (DIR* d = opendir(kOutDir)) {
        while (dirent* e = readdir(d)) {
            if (!isMapPackName(e->d_name)) continue;
            snprintf(path, sizeof path, "%s/%s", kOutDir, e->d_name);
            if (!hasFile(path)) continue;
            closedir(d);
            return path;
        }
        closedir(d);
    }
    if (FILE* f = fopen("romfs:/synth.w3dp", "rb")) { fclose(f); return "romfs:/synth.w3dp"; }
    return nullptr;
}

static void writeReport(const Bench* b, float drawDist, const RenderSettings& rs) {
    mkdir("sdmc:/3ds", 0777);
    mkdir(kOutDir, 0777);
    char path[128];
    snprintf(path, sizeof path, "%s/report.txt", kOutDir);
    FILE* f = fopen(path, "w");
    if (!f) return;
    const StreamStats& s = streamerStats();
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    fprintf(f, "w3dproto stage-3 report\npack: %s (%d tiles)\nconsole: %s\n", g_report.packPath, g_report.tilesInPack,
            n3ds ? "New 3DS" : "Old 3DS/2DS");
    fprintf(f, "IO thread: %s\n", s.workerCore == 2 ? "core 2" : s.workerCore == 1 ? "core 1 (30%)" :
                                  s.workerCore == 0 ? "core 0 (shared)" : "synchronous");
    fprintf(f, "terrain pool: %d slots\ntextures that had to wait for memory: %u total, %d now (drawn white until it frees)\ntextures white because not in the pack: %u, because the read failed: %u\n", s.slotsTotal,
            (unsigned)s.texOomTotal, s.texOom, (unsigned)s.texNotInPack, (unsigned)s.texReadFailed);
    fprintf(f, "time to first frame: %.0f ms\n", g_report.firstFrameMs);
    fprintf(f, "far ground (6.24): %d tiles%s, %d drawn last frame, %d vertex buffers\n", s.farTiles,
            s.farTiles ? "" : " (the pack has none: convert again)", s.farDrawn, s.farCached);
    fprintf(f, "far buildings (6.29): %d in the map%s, %d drawn last frame, %d tile buffers\n", s.farObjects,
            s.farObjects ? "" : " (the pack has none: convert again)", s.farObjDrawn, s.farObjTiles);
    fprintf(f, "APPLICATION region available: %lu KB\n\n", (unsigned long)(g_report.appRegion / 1024));
    fprintf(f, "now resident: %d tiles, %d models, %d textures\n", s.tilesReady, s.models, s.textures);
    fprintf(f, "  textures %lu KB VRAM + %lu KB linear, geometry %lu KB\n", (unsigned long)(s.texVram / 1024),
            (unsigned long)(s.texLinear / 1024), (unsigned long)(s.geomBytes / 1024));
    fprintf(f, "  linear used since start %lu KB, VRAM used %lu KB\n",
            (unsigned long)((g_report.linearAtStart - linearSpaceFree()) / 1024),
            (unsigned long)((g_report.vramAtStart - vramSpaceFree()) / 1024));
    fprintf(f, "  heap (6.31): %lu KB free now, tiles kept to 3 x 3 for want of it %lu times%s, COLL in linear memory %lu times\n",
            (unsigned long)(s.heapFree / 1024), (unsigned long)s.heapShrinks, s.heapShrunk ? " (now)" : "", (unsigned long)s.collHeapMiss);
    fprintf(f, "tile loads so far: %lu, ground shown after avg %.0f ms, max %.0f ms (request -> terrain drawn)\n", (unsigned long)s.tileLoads,
            s.tileLoads ? s.sumTileMs / s.tileLoads : 0.0, s.maxTileMs);
    fprintf(f, "  complete (every model and texture): %lu tiles, avg %.0f ms, max %.0f ms; models waiting for textures now %d\n",
            (unsigned long)s.tileFullLoads, s.tileFullLoads ? s.sumTileFullMs / s.tileFullLoads : 0.0, s.maxTileFullMs,
            s.modelsWaiting);
    fprintf(f, "  read queue: longest %d, now %d; reads dropped (no longer needed) %lu\n", s.maxQueued, s.jobsQueued,
            (unsigned long)s.jobsCancelled);
    if (g_report.worldFrames)
        fprintf(f, "in the world: %lu frames, avg FPS %.1f, GPU avg %.1f ms, frames over 33 ms %lu\n", (unsigned long)g_report.worldFrames,
                1000.0 * g_report.worldFrames / std::max(g_report.worldMs, 1.0), g_report.gpuMs / g_report.worldFrames,
                (unsigned long)g_report.slowFrames);
    if (g_spellViewPtr) {
        const sfx::Stats& ss = g_spellViewPtr->stats();
        fprintf(f, "spell effects (stage 5.33): table %s, %lu started (%lu missiles, %lu impacts), %lu effect models loaded, "
                   "skipped: %lu too far, %lu over the limit\n", g_spellViewPtr->loaded() ? "loaded" : "NOT in the pack (convert again)",
                (unsigned long)ss.started, (unsigned long)ss.missiles, (unsigned long)ss.impacts, (unsigned long)g_spellViewPtr->models(),
                (unsigned long)ss.skippedFar, (unsigned long)ss.skippedFull);
        fprintf(f, "  events: %lu with a visual looked at, %lu spells without one in the table, %lu casters unknown\n",
                (unsigned long)ss.events, (unsigned long)ss.noVisual, (unsigned long)ss.noCaster);
        static const char* kKind[3] = {"start", "go", "fail"};
        static const char* kRes[7] = {"no table", "no visual", "fail", "caster unknown", "too far", "STARTED", "nothing to start"};
        for (int i = 0; i < g_spellViewPtr->logCount(); ++i) {
            const SpellView::EvLog* l = g_spellViewPtr->log(i);
            fprintf(f, "    spell %lu %s by %s, %u targets, visual %s, %.0f yd: %s\n", (unsigned long)l->spell, kKind[l->kind % 3],
                    l->self ? "me" : "other", l->targets, l->hasVisual ? "yes" : "no", l->dist, kRes[l->result % 7]);
        }
        const sfx::Lasting& la = g_spellViewPtr->lasting();
        fprintf(f, "  lasting (stage 5.34): now %lu auras, %lu channels, %lu loot sparkles; level-up flashes %lu\n",
                (unsigned long)la.auras(), (unsigned long)la.channels(), (unsigned long)la.loot(), (unsigned long)la.levelUps());
    }
    {   // 5.35i: icon / map pages of the interface (a load is a read from the SD card on the main thread)
        const UiTexStats& u = uiTexStats();
        fprintf(f, "interface pages: %d resident (%lu KB), %d loads, %d evictions, %d failed\n", u.resident,
                (unsigned long)(u.bytes / 1024), u.loads, u.evictions, u.failed);
    }
    fprintf(f, "effects (stage 5.32, level %d): %lu frames with particles / glows, CPU avg %.2f ms, max %.2f ms; peak %lu quads, %lu particles\n\n",
            rs.effects, (unsigned long)g_report.fxFrames, g_report.fxFrames ? g_report.fxMs / g_report.fxFrames : 0.0, g_report.fxPeakMs,
            (unsigned long)g_report.fxPeakQuads, (unsigned long)g_report.fxPeakParticles);
    if (g_login.authTimings().authTotal > 0) {
        const w3n::Timings& a = g_login.authTimings();
        const w3n::Timings& w = g_login.worldTimings();
        fprintf(f, "network (stage 4): login server connect %.0f ms, SRP %.0f ms, login total %.0f ms, realm list %.0f ms\n",
                a.authConnect, a.srp, a.authTotal, a.realmList);
        fprintf(f, "  world: connect %.0f ms, session auth %.0f ms, character list %.0f ms, enter world %.0f ms\n",
                w.worldConnect, w.worldAuth, w.charEnum, w.enterWorld);
        if (g_login.online()) {
            fprintf(f, "  in world as %s: map %lu, latency %lu ms, %llu bytes received, %u opcodes seen\n",
                    g_login.characterName().c_str(), (unsigned long)g_login.mapId(), (unsigned long)g_login.latencyMs(),
                    (unsigned long long)g_login.bytesReceived(), (unsigned)g_login.opcodesSeen());
            {   // 5.35d: every ping of the session (one per 30 s, as the real client; the first right after entering the world)
                const w3n::WorldClient& wc = g_login.worldClient();
                fprintf(f, "  ping: %lu samples, min %lu / avg %lu / max %lu ms (includes up to one frame of waiting); Wi-Fi exclusive: %s\n",
                        (unsigned long)wc.pongs(), (unsigned long)wc.latencyMin(), (unsigned long)wc.latencyAvg(),
                        (unsigned long)wc.latencyMax(), w3n::netRadioExclusive() ? "yes" : "no");
            }
            fprintf(f, "  UI stage 8: %s\n", portrait::status());
            w3n::GameSession& g = g_login.game();
            const w3n::ObjectStats& os = g.objects.stats;
            fprintf(f, "  stage 5: objects %u (players %u, units %u, gameobjects %u), update packets %lu + %lu compressed, failed %lu%s%s\n",
                    (unsigned)g.objects.all().size(), (unsigned)g.objects.count(w3n::ObjType::Player),
                    (unsigned)g.objects.count(w3n::ObjType::Unit), (unsigned)g.objects.count(w3n::ObjType::GameObject),
                    (unsigned long)os.updatePackets, (unsigned long)os.compressedPackets, (unsigned long)os.failedPackets,
                    os.lastError.empty() ? "" : ", last error: ", os.lastError.c_str());
            {   // stage 5.41: what the world objects are doing - the first thing to look at when a door, a lift or a corpse is missing
                unsigned doors = 0, closed = 0, doorsModel = 0, lifts = 0, liftsMoving = 0, liftsModel = 0, tilted = 0, areas = 0, corpses = 0, corpsesOwn = 0;
                for (auto& [guid, o] : g.objects.all()) {
                    if (o.type == w3n::ObjType::GameObject) {
                        float q[4];
                        tilted += o.goTilt(q);
                        const bool model = o.displayId() && streamerHasDisplay(0x80000000u | o.displayId());
                        if (o.goType() == 0) { ++doors; closed += o.goState() == 1; doorsModel += model; }
                        else if (o.goType() == 11) { ++lifts; liftsMoving += g.objects.transportPose(guid) != nullptr; liftsModel += model; }
                    } else if (o.type == w3n::ObjType::DynamicObject) ++areas;
                    else if (o.type == w3n::ObjType::Corpse) { ++corpses; corpsesOwn += o.corpseOwner() == g.objects.self(); }
                }
                fprintf(f, "  stage 5.41 world objects: doors %u (closed %u, model in the pack %u), lifts/trams %u (moving %u, model %u, key points loaded %s), "
                           "tilted objects %u, ground-spell areas %u, corpses %u (ours %u)\n", doors, closed, doorsModel, lifts, liftsMoving, liftsModel,
                        g.objects.transports.loaded() ? "yes" : "no (transports.txt missing or without A lines)", tilted, areas, corpses, corpsesOwn);
            }
            {   // 6.95: ships and zeppelins one by one: where does the chain break (template / path / pose / model)?
                int shown = 0;
                for (auto& [guid, o] : g.objects.all()) {
                    if (o.type != w3n::ObjType::GameObject || !(o.hasTransportProgress || o.goType() == 15)) continue;
                    if (o.goType() == 11 || shown >= 8) continue;
                    ++shown;
                    const w3n::ObjectTable::GoInfo* gi = g.objects.goInfo(o.entry());
                    const w3n::TransportPose* tp = g.objects.transportPose(guid);
                    const bool cdsp = o.displayId() && streamerHasDisplay(0x80000000u | o.displayId());
                    const bool owmo = o.displayId() && streamerHasObjWmo(0x80000000u | o.displayId());
                    const char* model = cdsp ? (owmo ? "CDSP+OWMO" : "CDSP") : owmo ? "OWMO" : "NO";
                    fprintf(f, "  transport entry %u display %u: progress %s (%u), template %s (type %u, path %u), path in transports.txt %s, "
                               "pose %s, model in the pack %s, files %s\n",
                            (unsigned)o.entry(), (unsigned)o.displayId(), o.hasTransportProgress ? "yes" : "NO", (unsigned)o.transportProgress,
                            gi ? "yes" : "NO", gi ? (unsigned)gi->type : 0u, gi ? (unsigned)gi->data[0] : 0u,
                            gi && g.objects.transports.loaded() && g.objects.transports.path(gi->data[0], (float)gi->data[1], (float)gi->data[2]) ? "yes" : "NO",
                            tp ? "yes" : "NO", model, g.objects.transports.loaded() ? "loaded" : "transports.txt NOT loaded");
                }
                if (!shown) fprintf(f, "  transports: none known (no GO of type 15 / with transport progress seen yet)\n");
            }
            fprintf(f, "  monster moves %lu (failed %lu), player moves %lu, own movement packets %lu, teleports %lu, speed changes %lu\n\n",
                    (unsigned long)os.monsterMoves, (unsigned long)os.monsterMoveFails, (unsigned long)os.playerMoves,
                    (unsigned long)g.mover.packetsSent, (unsigned long)g.stats.teleports, (unsigned long)g.stats.speedChanges);
        }
    }

    if (b && !b->frameMs.empty()) {
        std::vector<float> sorted = b->frameMs;
        std::sort(sorted.begin(), sorted.end());
        size_t n = sorted.size();
        double sum = 0, cpu = 0, gpu = 0;
        float cpuMax = 0, gpuMax = 0;
        u32 over33 = 0, over50 = 0;
        for (size_t i = 0; i < n; ++i) {
            sum += b->frameMs[i];
            cpu += b->cpuMs[i];
            gpu += b->gpuMs[i];
            cpuMax = std::max(cpuMax, b->cpuMs[i]);
            gpuMax = std::max(gpuMax, b->gpuMs[i]);
            over33 += b->frameMs[i] > 33.4f;
            over50 += b->frameMs[i] > 50.0f;
        }
        float p99 = sorted[std::min(n - 1, (size_t)(n * 0.99))];
        float worst = sorted.back();
        double avgFps = 1000.0 * n / sum;
        u32 loads = s.tileLoads - b->tileLoadsAtStart;
        double loadAvg = loads ? (s.sumTileMs - b->sumTileMsAtStart) / loads : 0;
        fprintf(f, "benchmark: 40 s circuit across tile borders (~59 yd/s), draw distance %.0f yd, doodads %s (range x%.0f), fog %s\n",
                drawDist, rs.doodads ? "on" : "off", rs.doodadRange, rs.fog ? "on" : "off");
        fprintf(f, "  frames %u: avg FPS %.1f, 1%% low %.1f FPS, worst frame %.1f ms\n", (unsigned)n, avgFps,
                1000.0f / p99, worst);
        fprintf(f, "  frames over 33 ms: %lu, over 50 ms: %lu\n", (unsigned long)over33, (unsigned long)over50);
        fprintf(f, "  CPU avg %.2f ms (max %.2f), GPU avg %.2f ms (max %.2f)\n", cpu / n, cpuMax, gpu / n, gpuMax);
        fprintf(f, "  peak tris/frame %lu, peak draw calls %lu\n", (unsigned long)b->maxTris, (unsigned long)b->maxDraws);
        fprintf(f, "  tiles streamed during run: %lu, avg latency %.0f ms\n", (unsigned long)loads, loadAvg);
        fprintf(f, "  frames with the camera's tile not yet loaded: %lu\n", (unsigned long)b->missingGroundFrames);
        fprintf(f, "  lowest free linear heap during run: %lu KB\n", (unsigned long)(b->minLinearFree / 1024));
        bool go = avgFps >= 25.0 && 1000.0f / p99 >= 20.0f && worst < 100.0f && b->missingGroundFrames == 0;
        fprintf(f, "\nGO/NO-GO (stage 3: avg >=25 FPS, 1%% low >=20, no frame >=100 ms, never standing on an unloaded tile): %s\n",
                go ? "GO" : "NO-GO");
        if (g_report.tilesInPack < 4)
            fprintf(f, "note: the pack has fewer than 4 tiles, so the run barely exercises streaming. Convert with --tiles.\n");

        snprintf(path, sizeof path, "%s/bench.csv", kOutDir);
        FILE* c = fopen(path, "w");
        if (c) {
            fprintf(c, "frame,frame_ms,cpu_ms,gpu_ms\n");
            for (size_t i = 0; i < n; ++i)
                fprintf(c, "%u,%.3f,%.3f,%.3f\n", (unsigned)i, b->frameMs[i], b->cpuMs[i], b->gpuMs[i]);
            fclose(c);
        }
    }
    fclose(f);
}

static void fail(const char* msg) {
    printf("\x1b[1;1HFailed:\n%s\n\nSTART to exit.", msg);
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gspWaitForVBlank();
    }
}

// A common-time snapshot of server-announced ships, including their REAL GUIDs. Validate its clock against a ship
// announced this session before restoring missing ones. Legacy T lines have stale times and no GUID: do not use them.
using TransportCacheLine = w3n::ObjectTable::TransportMemory;
static const char* kTransportCachePath = "sdmc:/3ds/w3dproto/transport_cache.txt";
static uint32_t cacheSavedAt = 0, cacheSaveMs = 0;
static std::vector<TransportCacheLine> cacheLines;
static bool cacheApplied = false, cacheTrusted = true;

static void loadTransportCache() {
    cacheLines.clear();
    cacheSavedAt = 0;
    FILE* f = fopen(kTransportCachePath, "rb");
    if (!f) return;
    char line[200];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == 'S') {
            unsigned t = 0;
            if (sscanf(line + 1, "%u", &t) == 1) cacheSavedAt = t;
        } else if (line[0] == 'R') {
            unsigned e = 0, d = 0, p = 0;
            unsigned long long guid = 0;
            // Ignore the obsolete guessed phase-correction column from the previous build.
            if (sscanf(line + 1, "%u %u %u %llx", &e, &d, &p, &guid) == 4 && e && d && (guid >> 48) == 0x1FC0u)
                cacheLines.push_back(TransportCacheLine{e, d, p, (uint64_t)guid});
        }
    }
    fclose(f);
}

static void saveTransportCache(w3n::GameSession* g) {
    if (!g) return;
    const auto items = g->objects.transportMemory(g_login.sessionMs());
    if (items.empty()) return;   // a failed login must not wipe what we remember
    FILE* f = fopen(kTransportCachePath, "wb");
    if (!f) return;
    fprintf(f, "S %u\n", (unsigned)time(nullptr));
    for (const auto& m : items) fprintf(f, "R %u %u %u %llx\n", (unsigned)m.entry, (unsigned)m.display,
                                      (unsigned)m.progress, (unsigned long long)m.guid);
    fclose(f);
}

// 6.59: game objects whose model is a building (OWMO entries: Turtle WoW's houses, towers, ruins) - their parts (groups and furniture)
// at the object's place, turn and scale, drawn through the scene models with the world's building light. Up to the draw distance
// (+ the building's radius); unused ones are let go by the streamer after 30 s.
static void addObjectBuildings(w3n::GameSession& g, uint32_t nowMs, const float camPos[3], float drawDist, std::vector<SceneModel>& out) {
    streamerObjWmoTick(nowMs);
    // 7.27: one line per transport per second - where the client puts it, whether its model is in the pack and loaded,
    // and how far it is from us. (7.26 wrote one line a second shared by all of them: only the first transport in the
    // table's order ever reached the log, which made a transport look absent when it was not.)
    static uint32_t lastDump = 0;
    const bool dumpNow = nowMs - lastDump > 1000;
    if (dumpNow) lastDump = nowMs;
    for (auto& [guid, o] : g.objects.all()) {
        if (o.type != w3n::ObjType::GameObject || !o.hasPos || !o.displayId()) continue;
        const uint32_t did = 0x80000000u | o.displayId();
        const bool owmo = streamerHasObjWmo(did);
        const w3n::TransportPose* shipPose = g.objects.transportPose(guid);
        if (o.isPathTransport() && shipPose && shipPose->map != g.mapId()) continue;
        if (o.transportOutOfRange && !shipPose) continue;
        float p[3], yaw;
        o.positionAt(nowMs, p, &yaw);
        const ObjWmo* w = owmo ? streamerObjWmo(did, p, nowMs) : nullptr;   // also starts the load
        if (o.predicted) {   // 7.28: our own guess - only in the map its phase puts it in
            const w3n::TransportPose* tp = g.objects.transportPose(guid);
            if (!tp || tp->map != g.mapId()) continue;
        }
        if (dumpNow && o.hasTransportProgress) {
            const float dx = p[0] - camPos[0], dy = p[1] - camPos[1], dz = p[2] - camPos[2];
            const w3n::TransportPose* tp = g.objects.transportPose(guid);
            uint32_t period = 0, generatedPeriod = 0;
            if (const w3n::ObjectTable::GoInfo* gi = g.objects.goInfo(o.entry()))
                if (const w3n::TransportPath* path = g.objects.transports.path(gi->data[0], (float)gi->data[1], (float)gi->data[2])) {
                    generatedPeriod = path->period();
                    period = g.objects.transports.period(o.entry(), generatedPeriod);
                }
            const uint32_t phase = period ? (o.transportProgress + (nowMs - o.posMs)) % period : 0;
            perf::event("transport %llx entry %u display %u at %.1f %.1f %.1f, pose map %u (we are %u), phase %u of %u, "
                        "%.0f yd, moving %d, model %s, generated period %u",
                        (unsigned long long)guid, (unsigned)o.entry(), (unsigned)o.displayId(), p[0], p[1], p[2],
                        tp ? (unsigned)tp->map : 0u, (unsigned)g.mapId(), (unsigned)phase,
                        (unsigned)period, sqrtf(dx * dx + dy * dy + dz * dz), tp && tp->moving ? 1 : 0, !w ? "NONE" : "loaded",
                        (unsigned)generatedPeriod);
        }
        if (!w) continue;
        float scale = o.fieldF(w3n::UF::OBJECT_SCALE_X);
        if (!(scale > 0.05f && scale < 20.0f)) scale = 1.0f;
        streamerObjWmoPlace(w, p, yaw, scale, guid);   // its floors and walls for this frame's walking (7.08: and whose they are)
        const float dx = p[0] - camPos[0], dy = p[1] - camPos[1], dz = p[2] - camPos[2];
        const float reach = drawDist + w->radius * scale;
        if (dx * dx + dy * dy + dz * dz > reach * reach) continue;
        const float c = cosf(yaw), s = sinf(yaw);
        for (size_t k = 0; k < w->parts.size(); ++k) {
            const ObjWmoPart& part = w->parts[k];
            SceneModel sm;
            sm.model = part.model;
            const float lx = part.pos[0] * scale, ly = part.pos[1] * scale, lz = part.pos[2] * scale;
            sm.pos[0] = p[0] + c * lx - s * ly;
            sm.pos[1] = p[1] + s * lx + c * ly;
            sm.pos[2] = p[2] + lz;
            sm.rot[0] = part.rot[0]; sm.rot[1] = part.rot[1]; sm.rot[2] = part.rot[2] + yaw;   // Rz(yaw) * Rz Ry Rx
            sm.scale = part.scale * scale;
            sm.fxKey = 0x40000000u | ((uint32_t)(guid & 0xFFFFFu) << 10) | (uint32_t)(k & 0x3FFu);   // (lamps' flames; never an address)
            sm.building = true;
            out.push_back(sm);
        }
    }
}

int main() {
    crashInstall();   // 6.31: crash.txt on a CPU exception
    osSetSpeedupEnable(true);  // 804 MHz + L2 on New 3DS
    gfxInitDefault();
    romfsInit();
    selectDataDir();
    PrintConsole bottom;
    consoleInit(GFX_BOTTOM, &bottom);
    {   // 6.32b: the memory the system gave (a CIA in the 178 MB mode: region 182272 KB, heap 49152 KB) - on the touch screen
        // until the game draws there, so a launch that stops early still says how far it got
        printf("w3dproto: region %lu KB, heap %lu KB, linear %lu KB\n%s\n", (unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) / 1024),
               (unsigned long)(__ctru_heap_size / 1024), (unsigned long)(__ctru_linear_heap_size / 1024),
               envIsHomebrew() ? "(3dsx)" : "(CIA)");
    }
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 8);   // 2 MB: thousands of draws per frame

    C3D_RenderTarget* top = C3D_RenderTargetCreate(240, 400, TOP_COLOR_FMT, TOP_DEPTH_FMT);
    C3D_RenderTargetSetOutput(top, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
    rendererInit();
    // UI stages 1/7: the touch screen through the GPU while in the game; ui.w3dp (optional) gives the skin
    C3D_RenderTarget* bottomT = C3D_RenderTargetCreate(240, 320, GPU_RB_RGBA8, C3D_DEPTHTYPE(-1));
    if (bottomT) C3D_RenderTargetSetOutput(bottomT, GFX_BOTTOM, GFX_LEFT, BOTTOM_TRANSFER_FLAGS);
    uiRenderInit();
    fsrScene::init();   // 7.27: FSR-lite blit shader (no VRAM until a mode is chosen)
    portrait::init();   // UI stage 8: the unit frames' portraits (two 64x64 textures in VRAM, before the streamer fills it)
    {
        char uiPath[96];
        snprintf(uiPath, sizeof uiPath, "%s/ui.w3dp", kOutDir);
        if (!ui::assets().open(uiPath)) {
            if (strcmp(kOutDir, ".") != 0) ui::assets().open("ui.w3dp");
            else ui::assets().open("sdmc:/3ds/w3dproto/ui.w3dp");
        }
    }
    bool bottomGpu = false;   // the GPU drew the touch screen last (the console must clear it before printing)

    g_report.linearAtStart = linearSpaceFree();
    g_report.vramAtStart = vramSpaceFree();
    g_report.appRegion = osGetMemRegionSize(MEMREGION_APPLICATION);

    PackIndex index;
    char err[160] = "no pack found (put test.w3dp in sdmc:/3ds/w3dproto/)";
    const char* packPath = findPack();
    bool ok = packPath && index.open(packPath, err, sizeof err) && streamerInit(&index, err, sizeof err);
    if (ok) pvs::load(index.path, index.buildId);   // 6.54
    if (ok) hlod::load(index.path, index.buildId);   // 6.57
    if (!ok) {
        fail(err);
        fsrScene::shutdown();
        rendererShutdown();
        C3D_Fini();
        romfsExit();
        gfxExit();
        return 0;
    }
    snprintf(g_report.packPath, sizeof g_report.packPath, "%s", packPath);
    for (const W3dEntry& e : index.entries) g_report.tilesInPack += e.type == W3D_ENTRY_TERRAIN;

    // Spawn above the centre of the region.
    int ctx = (index.minTileX + index.maxTileX) / 2, cty = (index.minTileY + index.maxTileY) / 2;
    if (!index.hasTile(ctx, cty))
        for (const W3dEntry& e : index.entries)
            if (e.type == W3D_ENTRY_TERRAIN) { ctx = (int)(e.id / 64); cty = (int)(e.id % 64); break; }
    Camera cam;
    cam.pos[0] = (32.0f - cty - 0.5f) * kTileSize;
    cam.pos[1] = (32.0f - ctx - 0.5f) * kTileSize;
    cam.pos[2] = 0;
    int distIdx = 1;
    cam.drawDist = kDrawDists[distIdx];
    rendererSetProjection(cam.drawDist);
    const float spawn[2] = {cam.pos[0], cam.pos[1]};

    // 6.37: no wait for a tile here any more. Up to 6.36 the start waited (up to 20 s) for the tile in the middle of the pack -
    // a place nobody plays at - and then streamed the world around it behind the login screens, reading the card and filling
    // VRAM the glue scene needed. The login screens now stream nothing of the world (streamerSetWorldWanted, main loop); the
    // offline flight puts the camera over the ground once that tile is in (camPlaced).
    bool camPlaced = false;
    const u64 t0 = svcGetSystemTick();
    float ground = 0;   // (scratch, used further down)
    consoleClear();

    g_login.init();
    std::string netNote;

    RenderSettings rs;
    int detailIdx = 1;
    bool walk = false;
    // Online character state (stage 5): feet position, jump, last held direction.
    float pl[3] = {0, 0, 0}, plVz = 0;
    float fallFromZ = 0; bool airborne = false, jumped = false, wasOnlineWalk = false, onFloor = false, wasServerMove = false, wasServerMoveSent = false;
    swim::State swimState;           // stage 5.26: momentum of a plunge, floating back up
    bool wallHit = false;          // a wall stopped/deflected this frame's step (HUD)
    std::vector<W3dBlockBox> doorBoxes;   // stage 5.41: closed doors near us
    std::vector<StaticDeck> staticDecksNear;   // 6.14: platforms among the objects near us
    // 6.14: the last place where the character stood on solid ground for a moment: where a fall into nothing (no terrain, no
    // floor, no object under us) puts it back.
    float safePos[3] = {0, 0, 0};
    bool safeValid = false;
    float groundedFor = 0;
    uint32_t fallRescues = 0;
    bool floorHeldLogged = false;   // 6.16
    float wallUs = 0, wallUsShown = 0;   // wall test time accumulated per HUD refresh
    uint32_t heldDir = 0;
    // Third-person camera (online walking): orbits the character's eyes at camDist yards along the look
    // direction; D-pad up/down zooms, 0 = first person. eye = smoothed head position.
    float camDist = 5.0f, eye[3] = {0, 0, 0};
    bool eyeValid = false;
    // Riding a ship or zeppelin (stage 5.21): offset on the transport; the world position is derived from it every frame.
    struct Ride { uint64_t guid = 0; float lx = 0, ly = 0, lz = 0, lo = 0, shipO = 0; } ride;
    uint32_t rideSeenStamp = 0;
    // 7.24: a zeppelin that carries us to another continent sends the position ON the transport in SMSG_NEW_WORLD. The
    // transport object arrives in the new map a little later; until it does, the ride is parked here and the world waits.
    struct PendingTransport { bool active = false; uint32_t entry = 0; float lx = 0, ly = 0, lz = 0, lo = 0; uint64_t oldGuid = 0; } pendingTransport;
    std::vector<Marker> markers;
    markers.reserve(260);
    CreatureView creatureView;
    // Stage 5.29: the 3D scene of the login screens (a GLUE entry: a static backdrop model, its camera and the character's
    // mark) and the character standing in it.
    struct GlueStage {
        uint32_t id = ~0u;
        W3dGlueScene g{};
        bool have = false;
        Model* model = nullptr;
        bool active() const { return id != ~0u; }
        void set(uint32_t sceneId) {
            if (sceneId == id) return;
            release();
            id = sceneId;
            have = streamerReadEntry(W3D_ENTRY_GLUE, sceneId, &g, sizeof g) && g.modelId;
            // 6.99: Turtle WoW's races in a pack without their scene: the nearest one (Goblin - the Orcs' Durotar, High Elf - the
            // Night Elves' forest) instead of the character alone on the clear colour
            if (!have && (sceneId == 9 || sceneId == 10))
                have = streamerReadEntry(W3D_ENTRY_GLUE, sceneId == 9 ? 2u : 4u, &g, sizeof g) && g.modelId;
            if (have) model = streamerAcquireItemModel(g.modelId);
        }
        bool ready() const { return model && model->h && model->state == AssetState::Ready && model->texturesReady(); }
        void release() {
            if (model) streamerReleaseItemModel(model);
            model = nullptr;
            have = false;
            id = ~0u;
        }
    } glueStage;
    CreatureView glueView;
    std::vector<CreatureSeen> glueSeen;
    std::vector<CreatureInstance> glueCreatures;
    std::vector<SceneModel> glueModels;
    uint32_t glueRevShown = 0;
    GameUi gameUi;
    SoundWorld soundWorld;           // melee, spells, deaths, aggro, footsteps -> positioned sounds
    VoiceDirector voices;            // UI stage 8: what NPCs and our character say
    SpellView spellView;             // stage 5.33: what spells look like
    std::vector<SceneModel> spellModels;
    g_spellViewPtr = &spellView;
    std::vector<SoundReq> soundReqs;
    // Controller (stage 5.11): scheme + settings from pad.txt (an Old 3DS without ZL/ZR/C-Stick defaults to Old 3DS),
    // hotbars per character, the character's own facing (New 3DS: separate from the camera).
    PadConfig padCfg;
    {
        bool isNew = true;
        APT_CheckNew3DS(&isNew);
        if (!isNew) padCfg.scheme = PadScheme::Old3DS;
    }
    char padPath[96];
    snprintf(padPath, sizeof padPath, "%s/pad.txt", kOutDir);
    padCfg.load(padPath);
    rendererSetHorizon(kHorizons[std::clamp(padCfg.horizon, 0, 2)]);   // 6.34b
    rendererSetProjection(cam.drawDist);
    ui::setLanguage(padCfg.lang);   // 6.20: the language from the first frame on (the main menu too); 7.15: loads lang_<code>.txt
    rs.effects = padCfg.effects;
    perf::init(kOutDir, padCfg.perfLog);   // stage 6: perf.csv (a row a second) + perf_events.txt
    perf::event("PVS: %s", pvs::status());   // 6.54
    perf::event("horizon: %s", hlod::status());   // 6.57
    perf::event("pack %s: %d tiles, %lu index entries", g_report.packPath, g_report.tilesInPack, (unsigned long)index.entries.size());
    // Top screen mode (Settings): 800x240 wide, or stereoscopic 3D with a second target for the right eye.
    C3D_RenderTarget* topWide = nullptr;
    C3D_RenderTarget* topRight = nullptr;
    int topModeNow = 0;
    // Stage 6.5: no VRAM held back for the other modes any more (5.31 kept 1.5 MB free in 400x240 for switching to 800x240:
    // perf log - 476 textures, 2.4 MB, in the slower linear memory meanwhile). A target that does not fit now moves the
    // farthest textures out of VRAM (streamerEvictVram, a GX copy each) and tries again.
    constexpr size_t kWideBytes = 240 * 800 * TOP_BYTES_PER_PIXEL, kRightBytes = 240 * 400 * TOP_BYTES_PER_PIXEL;
    constexpr size_t kTopBytes = 240 * 400 * TOP_BYTES_PER_PIXEL;   // 6.49b: the 400x240 target is made again after the wide mode
    auto makeTarget = [&](int w, size_t bytes) -> C3D_RenderTarget* {
        // 6.43: never the last bytes of VRAM (vram_guard.hpp): without room it is made only after textures moved out
        C3D_RenderTarget* t = vramRoomFor((u32)bytes) ? C3D_RenderTargetCreate(240, w, TOP_COLOR_FMT, TOP_DEPTH_FMT) : nullptr;
        if (!t) {   // colour (RGB8) and depth (24): two blocks of 240 x w x 3 bytes, each in one piece (6.49; were 4 + 4)
            const uint32_t blocks[2] = {240u * (uint32_t)w * 3u, 240u * (uint32_t)w * 3u};
            const uint32_t moved = streamerEvictVram(blocks, 2);
            t = vramRoomFor((u32)bytes) ? C3D_RenderTargetCreate(240, w, TOP_COLOR_FMT, TOP_DEPTH_FMT) : nullptr;
            perf::event("VRAM for a %dx240 target: %lu KB of textures moved to linear memory - %s", w, (unsigned long)(moved / 1024),
                        t ? "created" : "STILL no room");
        }
        return t;
    };
    auto applyTopMode = [&](int want) {
        if (want == topModeNow) return;
        // leave the old mode
        if (topModeNow == 1) {
            // 6.49b: the 400x240 target was freed for the wide one; made again in the VRAM the wide one leaves (always room: 1125 KB
            // freed, 562 needed). Should it still fail, the wide target comes back and the mode stays wide.
            gfxSetWide(false);
            C3D_RenderTargetDetachOutput(topWide);
            C3D_RenderTargetDelete(topWide);
            topWide = nullptr;
            if (!top) top = makeTarget(400, kTopBytes);
            if (!top) {
                topWide = makeTarget(800, kWideBytes);
                if (topWide) {
                    gfxSetWide(true);
                    C3D_RenderTargetSetOutput(topWide, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
                    netNote = "400x240: not enough VRAM";
                    return;   // (still wide)
                }
                // neither: nothing to draw on - should not happen; the next frame retries through the menu
                netNote = "top screen: not enough VRAM";
                return;
            }
            C3D_RenderTargetSetOutput(top, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
        } else if (topModeNow == 2) {
            gfxSet3D(false);
            C3D_RenderTargetDetachOutput(topRight);
            C3D_RenderTargetDelete(topRight);
            topRight = nullptr;
            rendererSetEye(0);
        }
        topModeNow = 0;
        if (want == 1) {
            topWide = makeTarget(800, kWideBytes);
            if (!topWide && top) {   // 6.49b: the 400x240 target goes anyway in wide mode - free it first and try again
                C3D_RenderTargetDetachOutput(top);
                C3D_RenderTargetDelete(top);
                top = nullptr;
                topWide = makeTarget(800, kWideBytes);
                if (!topWide) {
                    top = makeTarget(400, kTopBytes);
                    if (top) C3D_RenderTargetSetOutput(top, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
                }
            }
            if (topWide) {
                gfxSetWide(true);
                // 6.49b: the 400x240 target is not drawn on in wide mode: its 562 KB of VRAM go to textures (it was kept, idle)
                if (top) {
                    C3D_RenderTargetDetachOutput(top);
                    C3D_RenderTargetDelete(top);
                    top = nullptr;
                }
                C3D_RenderTargetSetOutput(topWide, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
                topModeNow = 1;
            } else {
                netNote = "800x240: not enough VRAM";
            }
        } else if (want == 2) {
            topRight = makeTarget(400, kRightBytes);
            if (topRight) {
                gfxSet3D(true);
                C3D_RenderTargetSetOutput(topRight, GFX_TOP, GFX_RIGHT, DISPLAY_TRANSFER_FLAGS);
                topModeNow = 2;
            } else {
                netNote = "3D: not enough VRAM";
            }
        }
    };
    // 7.27: FSR-lite scene target. The chosen width is in the 400-wide HUD
    // space; the wide 800x240 mode doubles it so the extra horizontal samples
    // are kept. A mode change is applied on the fly (outside C3D_FrameBegin).
    auto fsrUpdate = [&]() -> bool {
        const int mode = std::clamp(padCfg.fsr, 0, 4);
        if (mode == 0) {
            fsrScene::release();
            return false;
        }
        if (!fsrScene::init()) {
            netNote = "FSR: shader failed";
            return false;
        }
        static const int kLogical[5] = {0, 400, 320, 240, 200};   // sharp, 320, 240, 200
        const int logical = kLogical[mode];
        const int mul = topModeNow == 1 ? 2 : 1;   // wide: twice the horizontal samples, same aspect
        const int w = logical * mul, h = logical * 3 / 5;
        if (fsrScene::ensure(w, h)) return true;
        u32 blocks[2];
        fsrScene::vramBlocks(w, h, blocks);
        const uint32_t moved = streamerEvictVram(blocks, 2);
        if (fsrScene::ensure(w, h)) {
            perf::event("FSR %dx%d (%s): %lu KB of textures moved to linear memory", w, h,
                        topModeNow == 1 ? "wide" : "normal", (unsigned long)(moved / 1024));
            return true;
        }
        perf::event("FSR %dx%d: not enough VRAM after moving %lu KB - direct rendering", w, h, (unsigned long)(moved / 1024));
        netNote = "FSR: not enough VRAM";
        return false;
    };
    applyTopMode(padCfg.topMode);
    fsrUpdate();
    // Sound: sdmc:/3ds/w3dproto/sound/ from w3dconv --sound (else built-in blips); the DSP firmware is OpenDSP, linked in
    std::string soundDir = std::string(kOutDir) + "/sound";
    if (!hasFile((soundDir + "/sounds.txt").c_str())) {
        const char* sdSound = "sdmc:/3ds/w3dproto/sound/sounds.txt";
        if (hasFile(sdSound)) soundDir = "sdmc:/3ds/w3dproto/sound";
        else if (hasFile("sound/sounds.txt")) soundDir = "sound";
    }
    audio::init(soundDir.c_str());
    audio::setVolumes(padCfg.musicVol, padCfg.sfxVol, padCfg.ambVol);
    soundWorld.load(audio::soundsTxt());
    Pad pad;
    ActionLayout bars;
    std::string barsPath;
    float charYaw = 0;
    float portalHold = 0;   // seconds the portal has been closed without a new map
    HudList hud;   // top-screen game HUD (stage 5.9), rebuilt every frame while online
    // 7.04: intro cinematics (sound/cinematics.txt of w3dconv --sound): the camera flies the intro's path, the narration plays,
    // A or B skips; the server hears CMSG_COMPLETE_CINEMATIC when it ends. Without the file the intro is answered at once.
    cine::Table cineTable;
    const bool haveCine = cineTable.load(soundDir + "/cinematics.txt");
    perf::event("cinematics: %s", haveCine ? "sound/cinematics.txt read" : "no sound/cinematics.txt - intros are skipped");
    struct CinePlay { const cine::Sequence* s = nullptr; uint32_t id = 0, startMs = 0; size_t nextSound = 0; float yaw = 0, pitch = 0; };
    CinePlay cinPlay;
    HudList cineHud;
    std::vector<CreatureSeen> seen;
    std::vector<CreatureInstance> creatures;
    CreatureInstance portraitInst[2] = {};                  // UI stage 8: ours and the target's, for the portraits
    const CreatureInstance* portraitUnit[2] = {nullptr, nullptr};
    uint64_t portraitGuid[2] = {0, 0};
    Bench bench;
    u64 lastTick = svcGetSystemTick(), fpsStart = lastTick, startTick = lastTick;
    u64 lastRealMs = osGetTime();
    u32 fpsFrames = 0;
    float fps = 0;
    double cpuMsLast = 0;
    FrameCounters fc;

    // Map change (Azeroth <-> Kalimdor, ship/zeppelin crossings, portals): every map is its own pack
    // Portal effect of a map change (stage 5.24). While the map pack is swapped the world cannot be drawn, so the
    // wait loops draw the swirl alone on both screens; in the normal frame it covers the top screen's world.
    PortalFx portal;
    const char* portalText = "";
    // Loading (stage 5.25): after entering the world or any teleport the character is frozen under the map's loading screen
    // until the ground and the collision under it are ready, so nobody falls through floors that are not streamed yet.
    bool loadingWorld = false;
    float loadElapsed = 0, loadShown = 0;
    auto beginLoading = [&](uint32_t mapId, bool alreadyClosed) {
        portal.setPicture(ui::assets().loadingScreen(mapId));
        portal.setProgress(0.0f);
        portalText = "Loading...";
        if (alreadyClosed) portal.startClosed();
        else portal.start();
        loadingWorld = true;
        loadElapsed = 0;
        loadShown = 0;
    };
    auto drawPortalFrame = [&](float dt) {
        portal.update(dt);
        HudList a, b;
        portal.build(a, kHudW, kHudH, portalText);
        portal.build(b, kTouchW, kTouchH, portalText);
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        for (int eye = 0; eye < (topModeNow == 2 && topRight ? 2 : 1); ++eye) {
            C3D_RenderTarget* t = eye == 1 ? topRight : (topModeNow == 1 ? topWide : top);
            if (!t) continue;   // (6.49b: no top target after a failed mode switch)
            C3D_RenderTargetClear(t, C3D_CLEAR_ALL, topClearColor(0x240A0EFF), 0);
            C3D_FrameDrawOn(t);
            uiDraw(a, kHudW);
        }
        if (bottomT) {
            C3D_RenderTargetClear(bottomT, C3D_CLEAR_COLOR, 0x240A0EFF, 0);
            C3D_FrameDrawOn(bottomT);
            uiDraw(b, kTouchW);
        }
        C3D_FrameEnd(0);
        uiEndFrame();
    };
    u64 portalTick = svcGetSystemTick();
    auto portalDt = [&]() {
        u64 now = svcGetSystemTick();
        float d = std::min((float)ticksToMs(now - portalTick) / 1000.0f, 0.1f);
        portalTick = now;
        return d;
    };

    // (sdmc:/3ds/w3dproto/map<N>.w3dp; map 0 is test.w3dp or map0.w3dp). The streamer is shut down and started again on
    // the new pack. Without a pack for the map the old one stays and the HUD note says so.
    uint32_t curMap = 0;
    auto ensureMap = [&](uint32_t m, const float at[3]) -> bool {
        if (m == curMap) return true;
        char path[128];
        snprintf(path, sizeof path, "%s/map%lu.w3dp", kOutDir, (unsigned long)m);
        if (m == 0) {
            const char* fp = findPack();
            if (fp) snprintf(path, sizeof path, "%s", fp);
        }
        FILE* probe = fopen(path, "rb");
        if (!probe) {
            char note[96];
            snprintf(note, sizeof note, "no pack for map %lu (%s)", (unsigned long)m, path);
            netNote = note;
            return false;
        }
        fclose(probe);
        perf::Scope perfScope(perf::kMapLoad);   // the whole swap is a wait of its own in the perf log
        streamerSetWorldWanted(true);   // 6.37 (its wait below streams the tile under the character)
        const u64 perfT0 = svcGetSystemTick();
        char oldPath[128];
        snprintf(oldPath, sizeof oldPath, "%s", index.path);
        creatureView.clear();
        spellView.clear();
        spellModels.clear();
        streamerShutdown();
        index = PackIndex();
        char e[160];
        bool good = index.open(path, e, sizeof e) && streamerInit(&index, e, sizeof e);
        if (!good) {   // go back to the previous map's pack
            index = PackIndex();
            char e2[160];
            if (!(index.open(oldPath, e2, sizeof e2) && streamerInit(&index, e2, sizeof e2))) {
                fail(e2);
                exit(0);
            }
            pvs::load(index.path, index.buildId);   // 6.54
            hlod::load(index.path, index.buildId);   // 6.57
            netNote = std::string("map pack failed: ") + e;
            return false;
        }
        pvs::load(index.path, index.buildId);   // 6.54: map<ID>.pvs of the new map (or none)
        perf::event("PVS: %s", pvs::status());
        hlod::load(index.path, index.buildId);   // 6.57: map<ID>.hlod (or none)
        perf::event("horizon: %s", hlod::status());
        curMap = m;
        snprintf(g_report.packPath, sizeof g_report.packPath, "%s", path);
        g_report.tilesInPack = 0;
        for (const W3dEntry& en : index.entries) g_report.tilesInPack += en.type == W3D_ENTRY_TERRAIN;
        // wait (briefly) for the tile under the character; the network is not serviced meanwhile
        u64 w0 = svcGetSystemTick();
        float wp[3] = {at[0], at[1], at[2]};
        // the tile and its collision (a dungeon floor is only collision: without it the character would fall through)
        portalTick = svcGetSystemTick();
        streamerSetBoost(true);
        while (aptMainLoop() && !(streamerTileReadyAt(wp[0], wp[1]) && streamerCollisionReadyAt(wp[0], wp[1])) &&
               ticksToMs(svcGetSystemTick() - w0) < 10000) {
            streamerUpdate(wp, cam.drawDist);
            streamerEndFrame();
            if (portal.active()) {
                portal.setProgress(0.1f + (streamerTileReadyAt(wp[0], wp[1]) ? 0.45f : 0.0f) + (streamerCollisionReadyAt(wp[0], wp[1]) ? 0.35f : 0.0f));
                drawPortalFrame(portalDt());
            }
            else gspWaitForVBlank();
        }
        perf::event("map %lu: pack %s opened and the tile under the character waited for: %.0f ms (ground %s, collision %s); %d tiles in the pack",
                    (unsigned long)m, path, ticksToMs(svcGetSystemTick() - perfT0), streamerTileReadyAt(wp[0], wp[1]) ? "ready" : "NOT ready",
                    streamerCollisionReadyAt(wp[0], wp[1]) ? "ready" : "NOT ready", g_report.tilesInPack);
        return true;
    };

    static FramePacer pacer;   // 6.71
    static AutoDetail autoDetail;   // 6.72
    static u64 pacedAt = 0;    // the blank the last paced frame began on
    loadTransportCache();      // 7.28: where the ships were last time
    while (aptMainLoop()) {
        u64 frameStart = svcGetSystemTick();
        const u64 realNowMs = osGetTime();
        float frameMs = (float)ticksToMs(frameStart - lastTick);
        pacer.setMode(padCfg.pace);
        float dt = std::min((float)(realNowMs - lastRealMs) / 1000.0f, 0.1f);
        lastTick = frameStart;
        lastRealMs = realNowMs;
        rs.timeSec = (float)ticksToMs(frameStart - startTick) / 1000.0f;
        // (perf log: the frame's marks start in perf::endFrame of the previous one, so nothing between frames is lost)

        perf::mark("input");
        hidScanInput();
        u32 down = hidKeysDown(), held = hidKeysHeld();
        const u32 padDown = down;   // 7.08: as pressed (the game below takes A / B from 'down' while walking: the intro's skip never saw them)
        if ((down & KEY_START) && g_login.phase() == LoginFlow::Phase::Offline) break;   // flying offline: START quits
        // The login screens (stage 4; the original client's screens since stage 5.29) own both screens and the buttons
        // until the world: login, realms, the characters and their creation.
        touchPosition glueTouch{};
        const bool glueTouching = (held & KEY_TOUCH) != 0;
        if (glueTouching) hidTouchRead(&glueTouch);
        perf::lap(perf::kInput);
        perf::mark("login / network");
        const bool loginUi = g_login.update(down, held, glueTouching, glueTouch.px, glueTouch.py, dt);
        perf::mark("game UI");
        perf::lap(perf::kNet);
        if (g_login.quitRequested()) break;
        if (loginUi) { down = 0; held = 0; }
        else if (glueStage.active()) {   // left the screens: their scene and character go before any map change
            glueStage.release();
            glueView.clear();
        }
        if (g_login.justEnteredWorld()) {
            const float* p = g_login.worldPosition();
            memcpy(pl, p, sizeof pl);   // the character, whether or not its tile is in the pack
            charYaw = g_login.orientation();
            perf::event("login spawn: map %lu at %.1f %.1f %.1f, facing %.2f", (unsigned long)g_login.mapId(),
                        p[0], p[1], p[2], g_login.orientation());
            pad.reset();
            barsPath = std::string(kOutDir) + "/bars_" + g_login.characterName() + ".txt";
            bars.clear();
            bars.load(barsPath.c_str());
            airborne = false;
            heldDir = 0;
            int ttx = (int)floorf(32.0f - p[1] / kTileSize), tty = (int)floorf(32.0f - p[0] / kTileSize);
            char note[96];
            if (ensureMap(g_login.mapId(), p) && index.hasTile(ttx, tty)) {
                cam.pos[0] = p[0];   // server coordinates are render coordinates
                cam.pos[1] = p[1];
                cam.pos[2] = p[2] + 1.7f;
                cam.yaw = g_login.orientation();
                cam.pitch = -0.1f;
                walk = true;
                snprintf(note, sizeof note, "%s at tile %d_%d", g_login.characterName().c_str(), ttx, tty);
            } else {
                snprintf(note, sizeof note, "map %lu tile %d_%d not in pack",
                         (unsigned long)g_login.mapId(), ttx, tty);
            }
            netNote = note;
            eyeValid = false;
            gameUi.reset();
            soundWorld.reset();
            voices.reset();
            consoleClear();
            beginLoading(g_login.mapId(), true);   // the loading screen stays until the ground under the character is ready
        }
        // Game UI on the bottom screen and the controller scheme (stages 5.6-5.11) while online.
        circlePosition cpRaw{}, csRaw{};
        hidCircleRead(&cpRaw);
        hidCstickRead(&csRaw);
        {   // 6.57i: a C-Stick that rests off centre (drift): its rest position is learned and taken off
            static StickCal csCal;
            int ox, oy;
            csCal.apply(csRaw.dx, csRaw.dy, dt, ox, oy);
            csRaw.dx = (s16)ox;
            csRaw.dy = (s16)oy;
        }
        PadOut po;
        GameUi::Output uiOut;
        GameUi::Input uiIn{};
        if (!g_login.online()) { audio::setPlace(0, 0, 0, false); g_zoneBanner.reset(); }   // menus: music and ambience fade out
        if (g_login.online()) {
            w3n::GameSession& gs = g_login.game();
            touchPosition tp{};
            if (held & KEY_TOUCH) hidTouchRead(&tp);
            PadInput pi;
            pi.down = down;
            pi.held = held;
            pi.up = hidKeysUp();
            pi.lx = std::clamp(cpRaw.dx / 156.0f, -1.0f, 1.0f);
            pi.ly = std::clamp(cpRaw.dy / 156.0f, -1.0f, 1.0f);
            pi.rx = std::clamp(csRaw.dx / 156.0f, -1.0f, 1.0f);
            pi.ry = std::clamp(csRaw.dy / 156.0f, -1.0f, 1.0f);
            po = pad.update(pi, padCfg, gs.inCombat(), cam.yaw, dt);
            uiIn = {down, (down & KEY_TOUCH) != 0, tp.px, tp.py, pl, charYaw, g_login.sessionMs(),
                    g_login.characterName().c_str(), &po, &padCfg, &bars};
            uiIn.touchHeld = (held & KEY_TOUCH) != 0;
            uiIn.touchUp = (hidKeysUp() & KEY_TOUCH) != 0;
            uiIn.mapId = g_login.mapId();
            {   // 6.94: the zone we stand in: the top parent of the terrain's area (the map picks its picture by it)
                uint32_t zone = audio::area();
                if (zone == ~0u) zone = 0;
                for (int i = 0; zone && i < 3; ++i) {
                    const uint32_t p = zoneParentOf(zone);
                    if (!p || p == zone) break;
                    zone = p;
                }
                uiIn.zone = zone;
                uiIn.zoneAtPoint = zoneAtPoint;
            }
            {   // UI stage 10: the ground spells' ring - the C-Stick (with its dead zone), the camera, the ground.
                // 7.21: the Old 3DS has no C-Stick: while a ring is being aimed the Circle Pad moves it instead (and the
                // character stands still, so the stick is not also walking; the camera is already frozen by uiOut.placing).
                const bool oldAim = padCfg.scheme == PadScheme::Old3DS && gameUi.placing();
                circlePosition aim = oldAim ? cpRaw : csRaw;
                const int aimDead = oldAim ? 18 : 24;
                if (aim.dx * aim.dx + aim.dy * aim.dy < aimDead * aimDead) { aim.dx = 0; aim.dy = 0; }
                const float sx = aim.dx / 156.0f, sy = aim.dy / 156.0f;
                const bool live = sx * sx + sy * sy > padCfg.stickDead * padCfg.stickDead;
                uiIn.stickX = live ? std::clamp(sx, -1.0f, 1.0f) : 0.0f;
                uiIn.stickY = live ? std::clamp(sy, -1.0f, 1.0f) * (padCfg.invertY ? -1.0f : 1.0f) : 0.0f;
                uiIn.camYaw = cam.yaw;
                uiIn.groundAt = [](float x, float y, float zRef, float* z) { return streamerFloorHeight(x, y, zRef, z); };
            }
            uiOut = gameUi.update(gs, uiIn, walk);
            if (uiOut.placing && padCfg.scheme == PadScheme::Old3DS) { po.dir = 0; po.turn = 0; }   // the Circle Pad aims, not walks
            for (const char* e : uiOut.sounds) audio::play(e);
            if (uiOut.soundChanged) audio::setVolumes(padCfg.musicVol, padCfg.sfxVol, padCfg.ambVol);
            audio::setPlace(g_login.mapId(), pl[0], pl[1], true);
            {   // stage 5.45: the zone banner and the names of explored areas (glue.txt "Z" lines, AreaTable)
                if (!gs.areaName) gs.areaName = zoneNameOf;
                g_zoneBanner.update(g_login.mapId(), audio::area(), g_login.sessionMs(), zoneNameOf, zoneParentOf);
                if (g_zoneBanner.zone()) gs.updateDefaultChannels(g_zoneBanner.zone(), zoneNameOf(g_zoneBanner.zone()), g_login.sessionMs());   // the original's General / Trade / LocalDefense / LFG
            }
            if (uiOut.faceYaw && walk) {   // turn to the target (spell, loot, BADFACING); the camera follows
                charYaw = uiOut.yaw;
                cam.yaw = uiOut.yaw;
            }
            if (uiOut.keyboardShown) { lastTick = svcGetSystemTick(); lastRealMs = osGetTime(); }   // the keyboard took seconds: no huge dt
            if (uiOut.configChanged) { uiWriteFileAsync(padPath, padCfg.text()); perf::setEnabled(padCfg.perfLog); }   // (6.5: in the background)
            if (uiOut.graphicsChanged) {   // the Settings tab: draw distance, world objects
                distIdx = std::clamp(padCfg.drawDist, 0, 3);
                cam.drawDist = kDrawDists[distIdx];
                rendererSetHorizon(kHorizons[std::clamp(padCfg.horizon, 0, 2)]);   // 6.34b
                rendererSetProjection(cam.drawDist);
                rs.doodads = padCfg.doodads;
                rs.effects = padCfg.effects;
                applyTopMode(padCfg.topMode);
                fsrUpdate();   // 7.27: FSR mode or the top-screen mode changed - live
            }
            if (bars.empty() && !gs.spells.empty() && bars.autofill(gs)) uiOut.layoutChanged = true;
            if (uiOut.layoutChanged && !barsPath.empty()) bars.save(barsPath.c_str());
            if (uiOut.quit) break;
            if (uiOut.characters) {   // START menu: log out; the timer runs, the character list comes when it ends
                if (g_login.requestCharacterList()) gs.addSystem(ui::tr("Logging out... move to cancel.", "Выход... двиньтесь, чтобы отменить."), g_login.sessionMs());
            }
            if (g_login.logoutPending() && (po.dir || po.jump)) {   // as the original: moving cancels the logout
                g_login.cancelLogout();
                gs.addSystem(ui::tr("Logout cancelled.", "Выход отменён."), g_login.sessionMs());
            }
            if (uiOut.freeCamera) {
                walk = !walk;
                if (walk) {   // back into the character
                    cam.pos[0] = pl[0];
                    cam.pos[1] = pl[1];
                    cam.pos[2] = pl[2] + 1.7f;
                    eyeValid = false;
                }
            }
            // The game owns the buttons while walking; the developer keys work in the free camera.
            down &= ~(u32)(KEY_SELECT | KEY_START);
            if (walk) down &= ~(u32)(KEY_A | KEY_B | KEY_X | KEY_Y | KEY_L | KEY_R | KEY_ZL | KEY_ZR);
        }
        if (down & KEY_A) rs.doodads = !rs.doodads;
        if (down & KEY_ZR) rs.fog = !rs.fog;
        if (down & KEY_ZL) {   // doodad detail: near / normal / far
            detailIdx = (detailIdx + 1) % 3;   // (6.51: the range itself is set every frame, below)
        }
        if (down & KEY_SELECT) walk = !walk;   // offline (online: the game menu / SELECT via the pad)
        const bool online = g_login.online();
        w3n::GameSession* game = online ? &g_login.game() : nullptr;
        const uint32_t netMs = online ? g_login.sessionMs() : 0;
        g_login.worldClientMut().playCinematics = haveCine;   // 7.04 (the connection may be a new one)
        if (online) {   // 7.04: an intro the server started, and the one playing
            w3n::WorldClient& wcm = g_login.worldClientMut();
            if (const uint32_t id = wcm.takeCinematic()) {
                const cine::Sequence* s = id != ~0u ? cineTable.find(id) : nullptr;
                if (s && !cinPlay.s) {
                    cinPlay = CinePlay();
                    cinPlay.s = s;
                    cinPlay.id = id;
                    cinPlay.startMs = netMs;
                    cinPlay.yaw = cam.yaw;
                    cinPlay.pitch = cam.pitch;
                    perf::event("cinematic %u: playing, %.1f s, %zu narration files", (unsigned)id, s->totalMs / 1000.0, s->sounds.size());
                } else {
                    wcm.completeCinematic();
                    perf::event("cinematic %u: not in cinematics.txt - answered at once", (unsigned)id);
                }
            }
            if (cinPlay.s && loadingWorld) cinPlay.startMs = netMs;   // (it starts when the world under the loading screen is there)
            if (cinPlay.s) {
                const uint32_t t = netMs - cinPlay.startMs;
                while (cinPlay.nextSound < cinPlay.s->sounds.size() && cinPlay.s->sounds[cinPlay.nextSound].startMs <= t) {
                    const cine::Sound& sn = cinPlay.s->sounds[cinPlay.nextSound++];
                    audio::playCinematic(sn.file.c_str(), sn.volume);
                }
                const bool skip = !loginUi && (padDown & (KEY_A | KEY_B)) && t > 500;   // 7.08: the raw press (see padDown)
                if (skip || t >= cinPlay.s->totalMs + 300) {
                    audio::playCinematic(nullptr);
                    wcm.completeCinematic();
                    perf::event("cinematic %u: %s after %.1f s", (unsigned)cinPlay.id, skip ? "skipped" : "over", t / 1000.0);
                    cam.yaw = cinPlay.yaw;
                    cam.pitch = cinPlay.pitch;
                    cinPlay = CinePlay();
                } else {
                    uiOut.blockMove = true;   // the character stays put while the camera is away (the original's too)
                    uiOut.blockJump = true;
                }
            }
        } else if (cinPlay.s) {
            audio::playCinematic(nullptr);
            cinPlay = CinePlay();
        }
        if (online) {   // the server announced a map change (instance door, portal, ship to another continent)
            uint32_t pendingMap;
            if (game->takeTransferPending(&pendingMap) && pendingMap != curMap && !loadingWorld) {
                pendingTransport = PendingTransport();   // 7.24: a new transfer supersedes one whose transport never came
                portal.setPicture(ui::assets().loadingScreen(pendingMap));
                portal.setProgress(0.0f);
                portalText = "Loading...";
                portal.start();
            }
        }
        if (portal.phase() == PortalFx::Phase::Hold && !loadingWorld) portalHold += dt;
        else portalHold = 0;
        // 7.24: a transport transfer is finished in two steps - the new world tells the offset on the transport, and the
        // transport object arrives in the new map a little later. Both helpers are used by the teleport below.
        auto transportFor = [&](uint32_t entry, uint64_t prefer) -> std::pair<uint64_t, const w3n::TransportPose*> {
            auto destinationPose = [&](uint64_t guid) -> const w3n::TransportPose* {
                const auto* go = game->objects.find(guid);
                if (!go || go->entry() != entry) return nullptr;
                const auto* p = game->objects.transportPose(guid);
                return p && p->map == game->mapId() ? p : nullptr;
            };
            if (prefer) {
                if (const auto* p = destinationPose(prefer)) return {prefer, p};
            }
            for (auto& [g, o] : game->objects.all()) {
                if (o.type != w3n::ObjType::GameObject || o.entry() != entry) continue;
                if (const auto* p = destinationPose(g)) return {g, p};
            }
            return {0, nullptr};
        };
        auto applyServerTeleport = [&](const float tp[3], float to, bool keepTransport, uint64_t guid, float lx, float ly, float lz, float lo,
                                       const w3n::TransportPose* pose) {
            const bool mapChange = game->mapId() != curMap;
            // 7.03: perf log - a server teleport drops the ride (a server that does not take our place on a zeppelin puts us back)
            perf::event("teleport by the server: map %lu -> %lu, %.1f %.1f %.1f -> %.1f %.1f %.1f, riding %llx (keep %d)",
                        (unsigned long)curMap, (unsigned long)game->mapId(), pl[0], pl[1], pl[2], tp[0], tp[1], tp[2],
                        (unsigned long long)ride.guid, keepTransport ? 1 : 0);
            if (mapChange) {   // close the loading screen over the old world first, then swap the pack under it
                portal.setPicture(ui::assets().loadingScreen(game->mapId()));
                portal.setProgress(0.0f);
                portal.start();
                portalText = "Loading...";
                portalTick = svcGetSystemTick();
                perf::Scope perfScope(perf::kMapLoad);
                while (aptMainLoop() && !portal.closed()) drawPortalFrame(portalDt());
            }
            ensureMap(game->mapId(), tp);   // a new map: its pack and streamer (no-op within the same map)
            if (mapChange || !(streamerTileReadyAt(tp[0], tp[1]) && streamerCollisionReadyAt(tp[0], tp[1])))
                beginLoading(game->mapId(), false);   // the destination is not streamed yet: wait for it
            if (keepTransport && guid && pose) {   // 7.24: the world position came from the transport's own pose
                ride = Ride{guid, lx, ly, lz, lo, pose->o};
                game->mover.reset(tp[0], tp[1], tp[2], to, netMs);   // forgets the old transport and queued packets
                game->mover.setTransport(guid, lx, ly, lz, lo, netMs);
            } else {
                game->mover.reset(tp[0], tp[1], tp[2], to, netMs);
                ride.guid = 0;
            }
            memcpy(pl, tp, sizeof pl);
            charYaw = to;
            game->confirmMover(netMs);   // a teleport can leave the server without our mover: it would drop all movement
            safeValid = false;   // 6.14/6.16: the safe place of the fall rescue was in the old place
            groundedFor = 0;
            swimState = swim::State();   // (the mover's reset dropped the swimming flag: the water there decides again)
            airborne = jumped = false;
            plVz = 0;
            heldDir = 0;
            eyeValid = false;
            if (walk) {
                cam.yaw = to;
                cam.pos[0] = pl[0];
                cam.pos[1] = pl[1];
                cam.pos[2] = pl[2] + 1.7f;
            }
            pendingTransport = PendingTransport();
        };
        if (portalHold > 25.0f) {   // the transfer never arrived (aborted)
            if (pendingTransport.active) {   // an offset on a missing ship is NEVER a world-space fallback
                perf::event("transport transfer: still waiting for entry %u on map %u; keeping passenger offset (not world coordinates)",
                            (unsigned)pendingTransport.entry, (unsigned)game->mapId());
                portalText = "Waiting for transport...";
            } else {
                portal.finish();
            }
            portalHold = 0;
        }
        if (loadingWorld) {   // wait for the ground and its collision under the character
            const float* lp = walk ? pl : cam.pos;
            loadElapsed += dt;
            const bool tileOk = streamerTileReadyAt(lp[0], lp[1]);
            const bool collOk = streamerCollisionReadyAt(lp[0], lp[1]);
            const bool quiet = streamerStats().tilesLoading == 0;
            float target = 0.1f + (tileOk ? 0.45f : 0.0f) + (collOk ? 0.35f : 0.0f) + (quiet ? 0.1f : 0.0f);
            loadShown += (target - loadShown) * std::min(1.0f, dt * 6.0f);
            portal.setProgress(loadShown);
            // Stage 5.28: the tile and its collision being "ready" is not enough (the floor of a building can come from a
            // neighbouring tile's data, or the collision grid of the tile still be empty): there must be a floor under the
            // feet within reach of where the server put us, or a long wait (10 s) has passed. Never release into the void.
            float gz = 0;
            bool heldHere = false;   // (6.16: "keep the height" is not a floor to wait for)
            const bool groundOk = streamerFloorHeight(lp[0], lp[1], lp[2] + 0.5f, &gz, nullptr, &heldHere) && !heldHere &&
                                  std::fabs(gz - lp[2]) < 4.0f;
            // 7.24: on a zeppelin the deck at the feet is the floor (the terrain may be the sea far below it)
            const bool onDeck = ride.guid && game->objects.transportPose(ride.guid) != nullptr;
            if ((tileOk && collOk && (quiet || loadElapsed > 3.0f) && (groundOk || onDeck || loadElapsed > 10.0f)) || loadElapsed > 25.0f) {
                loadingWorld = false;
                portal.setProgress(1.0f);
                portal.finish();
                eyeValid = false;
                lastTick = svcGetSystemTick();   // no huge dt after the wait
                lastRealMs = osGetTime();
            }
        }
        portal.update(dt);
        if (online) game->objects.tickTransports(netMs);   // ships and zeppelins along their paths, their passengers with them
        if (!online) cacheApplied = false;
        if (online && !cacheApplied) {   // 7.28: transports of the last session that the server has not sent us yet
            const uint32_t nowSec = (uint32_t)time(nullptr);
            if (cacheTrusted && !cacheLines.empty() && cacheSavedAt && nowSec >= cacheSavedAt && nowSec - cacheSavedAt < 6 * 3600) {
                const uint32_t syncMs = g_login.sessionMs();   // a loading stall may have made netMs stale
                const uint32_t elapsedMs = (nowSec - cacheSavedAt) * 1000u;
                bool validated = false;
                for (const auto& m : cacheLines) {
                    const auto* live = game->objects.find(m.guid);
                    if (!live || live->entry() != m.entry || !live->hasTransportProgress || live->restoredTransport || live->predicted) continue;
                    const int32_t off = (int32_t)((live->transportProgress + (syncMs - live->posMs)) - (m.progress + elapsedMs));
                    if (off > 10000 || off < -10000) {
                        perf::event("transport cache: clock mismatch for entry %u (%ld ms); ignoring snapshot",
                                    (unsigned)m.entry, (long)off);
                        cacheTrusted = false;
                        break;
                    }
                    validated = true;
                }
                if (!cacheTrusted) cacheApplied = true;
                else if (validated) {
                    cacheApplied = true;
                    for (auto m : cacheLines) {
                        m.progress += elapsedMs;
                        if (game->objects.restoreTransport(m, syncMs))
                            perf::event("transport restored: real guid %llx entry %u display %u progress %u (snapshot clock validated)",
                                        (unsigned long long)m.guid, (unsigned)m.entry, (unsigned)m.display, (unsigned)m.progress);
                    }
                }
            } else cacheApplied = true;
            if (cacheApplied) cacheSaveMs = netMs;
        }
        if (online && cacheApplied && netMs - cacheSaveMs > 30000) {   // 7.28: remember where everything is, for next time
            cacheSaveMs = netMs;
            saveTransportCache(game);
        }
        if (online) {   // 7.27: when the client got or lost a transport object (perf log, not the renderer)
            static const char* kTransportEvent[5] = {"create", "out of range", "destroyed", "replaced", "retained out of range"};
            for (const auto& e : game->objects.takeTransportEvents()) {
                const float dx = e.x - pl[0], dy = e.y - pl[1], dz = e.z - pl[2];
                perf::event("transport %s: guid %llx entry %u display %u progress %u at %.1f %.1f %.1f, %.0f yd from us",
                            kTransportEvent[e.kind < 5 ? e.kind : 1], (unsigned long long)e.guid, (unsigned)e.entry, (unsigned)e.display,
                            (unsigned)e.progress, e.x, e.y, e.z, sqrtf(dx * dx + dy * dy + dz * dz));
                if (!cacheTrusted || (e.kind != 0 && e.kind != 3) || !cacheSavedAt) continue;
                for (const auto& m : cacheLines) {   // 7.28: a realm restart resets the progress - drop the memory
                    if (m.entry != e.entry) continue;
                    const uint32_t nowSec = (uint32_t)time(nullptr);
                    const uint32_t expect = m.progress + (nowSec > cacheSavedAt ? (nowSec - cacheSavedAt) * 1000u : 0u);
                    const uint32_t observed = e.progress + (g_login.sessionMs() - e.ms);
                    const int32_t off = (int32_t)(observed - expect);
                    if (e.guid != m.guid || off > 10000 || off < -10000) {
                        perf::event("transport: entry %u is where the last session cannot explain it (server %u, expected %u) - "
                                    "the realm restarted, dropping the guess",
                                    (unsigned)e.entry, (unsigned)e.progress, (unsigned)expect);
                        cacheTrusted = false;
                        game->objects.dropPredictedTransports(0);
                        game->objects.dropRestoredTransports();
                    }
                    break;
                }
            }
        }
        if (online) {   // 7.28: what each SMSG_UPDATE_OBJECT really carried (block by block)
            static const char* kBlock[5] = {"values", "movement", "create", "out of range", "near"};
            for (const auto& b : game->objects.takeBlockNotes()) {
                if (b.kind == 1)
                    perf::event("update packet: %u blocks, %u bytes", (unsigned)b.entry, (unsigned)b.size);
                else if (b.type == 2)
                    perf::event("update create: guid %llx type %u entry %u display %u",
                                (unsigned long long)b.guid, (unsigned)b.objType, (unsigned)b.entry, (unsigned)b.display);
                else
                    perf::event("update block: %s guid %llx", kBlock[b.type & 7], (unsigned long long)b.guid);
            }
        }
        if (online) {   // the server moved us (teleport / new map), in any camera mode
            float tp[3], to;
            if (game->takeTeleport(tp, &to)) applyServerTeleport(tp, to, false, 0, 0, 0, 0, 0, nullptr);
            // 7.24: a transport carried us to another map. The new world gave the offset on it; the transport object
            // itself arrives a little later, and only then is there a world position to load the ground around.
            w3n::GameSession::TransportSpawn ts;
            if (game->takeTransportSpawn(&ts)) {
                pendingTransport = PendingTransport{true, ts.entry, ts.lx, ts.ly, ts.lz, ts.lo, ride.guid};
                perf::event("transport transfer: map %lu, entry %u, offset on it %.1f %.1f %.1f, old ride %llx",
                            (unsigned long)game->mapId(), (unsigned)ts.entry, ts.lx, ts.ly, ts.lz, (unsigned long long)ride.guid);
                uiOut.blockMove = true;
                uiOut.blockJump = true;
            }
            if (pendingTransport.active) {
                auto [guid, pose] = transportFor(pendingTransport.entry, pendingTransport.oldGuid);
                if (guid && pose) {
                    float w[3], wo;
                    w3n::transportToWorld(*pose, pendingTransport.lx, pendingTransport.ly, pendingTransport.lz, pendingTransport.lo, w, &wo);
                    perf::event("transport transfer: entry %u is %llx at %.1f %.1f %.1f; offset %.1f %.1f %.1f -> world %.1f %.1f %.1f",
                                (unsigned)pendingTransport.entry, (unsigned long long)guid, pose->x, pose->y, pose->z,
                                pendingTransport.lx, pendingTransport.ly, pendingTransport.lz, w[0], w[1], w[2]);
                    applyServerTeleport(w, wo, true, guid, pendingTransport.lx, pendingTransport.ly, pendingTransport.lz,
                                        pendingTransport.lo, pose);
                } else {
                    uiOut.blockMove = true;   // the portal is down: the character waits, not walks in the old world
                    uiOut.blockJump = true;
                }
            }
        }
        if (down & KEY_X) {
            distIdx = (distIdx + 1) % 5;
            cam.drawDist = kDrawDists[distIdx];
            rendererSetProjection(cam.drawDist);
        }
        if ((down & KEY_Y) && !bench.running) {
            bench = Bench();
            bench.running = true;
            bench.startTick = frameStart;
            bench.tileLoadsAtStart = streamerStats().tileLoads;
            bench.sumTileMsAtStart = streamerStats().sumTileMs;
            perf::event("benchmark started (40 s circuit, draw distance %.0f)", cam.drawDist);
        }

        perf::lap(perf::kUi);
        perf::mark("camera / movement");
        // --- camera
        if (bench.running) {
            if (online && wasOnlineWalk) {   // the camera leaves the character: stop it on the server
                game->mover.stopAll(netMs);
                wasOnlineWalk = false;
                heldDir = 0;
            }
            float t = (float)ticksToMs(frameStart - bench.startTick) / 1000.0f;
            float a = t / 40.0f * 6.2831853f;
            cam.pos[0] = spawn[0] + cosf(a) * kTileSize * 0.7f;
            cam.pos[1] = spawn[1] + sinf(a) * kTileSize * 0.7f;
            if (streamerGroundHeight(cam.pos[0], cam.pos[1], &ground)) cam.pos[2] = ground + 15.0f;
            cam.yaw = a + 1.5707963f;
            cam.pitch = -0.12f;
            if (t >= 40.0f) {
                bench.running = false;
                writeReport(&bench, cam.drawDist, rs);
                perf::event("benchmark finished (report.txt, bench.csv)");
            }
        } else {
            circlePosition cp = cpRaw, cs = csRaw;
            // Dead zones: a resting C-Stick reads a few units off centre and turned the camera slowly.
            auto dead = [](circlePosition& c, int r) {
                if (c.dx * c.dx + c.dy * c.dy < r * r) { c.dx = 0; c.dy = 0; }
            };
            dead(cp, 18);
            dead(cs, 24);
            const bool onlineWalk = online && walk;
            if (onlineWalk) {   // camera and facing from the controller scheme
                if (!uiOut.placing) {   // (UI stage 10: while a ground spell is aimed the C-Stick moves its ring)
                    cam.yaw += po.camYaw;
                    cam.pitch = std::clamp(cam.pitch + po.camPitch, -1.4f, 1.4f);
                }
                if (po.zoom) camDist = std::clamp(camDist + po.zoom * 8.0f * dt, 0.0f, 15.0f);
                if (po.centerCamera) { cam.yaw = charYaw; cam.pitch = -0.1f; }
                if (padCfg.scheme == PadScheme::Old3DS) {
                    charYaw = cam.yaw;                       // the camera is the character
                } else if (po.faceYaw && !uiOut.blockMove) {   // turn towards the stick / camera, quickly but not in one frame
                    float d = remainderf(po.yaw - charYaw, 6.2831853f);
                    float step = 14.0f * dt;
                    charYaw += std::clamp(d, -step, step);
                }
            } else {
                float lookX = cs.dx / 156.0f, lookY = cs.dy / 156.0f;
                if (held & KEY_DLEFT) lookX = -1;
                if (held & KEY_DRIGHT) lookX = 1;
                if (held & KEY_DUP) lookY = 1;
                if (held & KEY_DDOWN) lookY = -1;
                cam.yaw -= lookX * 1.8f * dt;
                cam.pitch = std::clamp(cam.pitch + lookY * 1.2f * dt, -1.4f, 1.4f);
            }
            if (online && !onlineWalk && wasOnlineWalk) {   // left the character: release the keys on the server
                game->mover.stopAll(netMs);
                heldDir = 0;
            }
            wasOnlineWalk = onlineWalk;
            wallHit = false;
            if (onlineWalk) {
                collectDoorBoxes(*game, creatureView, pl, doorBoxes);
                collectStaticDecks(*game, pl, staticDecksNear);
            } else {
                doorBoxes.clear();
                staticDecksNear.clear();
            }
            // Server-driven movement (stage 5.20 taxi, 7.13 Charge): the server flies / charges us along a spline
            // (SMSG_MONSTER_MOVE on our own object). We send no movement, follow the spline; a taxi also puts the camera
            // behind the mount. Charge uses the normal third-person camera.
            bool serverMoveNow = false, taxiNow = false;
            float fpos[3] = {0, 0, 0}, fyaw = 0;
            if (onlineWalk) serverMoveNow = game->selfServerMove(netMs, fpos, &fyaw, &taxiNow);
            if (wasServerMove && !serverMoveNow && onlineWalk) {   // landed / charge ended: stand on the ground where it ended
                game->endSelfServerMove(pl, charYaw, netMs);   // puts the mover at the exact end of the spline
                const w3n::MovementInfo& end = game->mover.info();
                pl[0] = end.x; pl[1] = end.y; pl[2] = end.z; charYaw = end.o;
                float gz;
                if (streamerFloorHeight(pl[0], pl[1], pl[2] + 3.0f, &gz)) pl[2] = gz;
                game->mover.reset(pl[0], pl[1], pl[2], charYaw, netMs);
                airborne = jumped = false;
                plVz = 0;
                heldDir = 0;
                eyeValid = false;
            }
            wasServerMove = serverMoveNow;
            const w3n::TransportPose* ridePose = onlineWalk && ride.guid ? game->objects.transportPose(ride.guid) : nullptr;
            const w3n::WorldObject* rideObject = ridePose ? game->objects.find(ride.guid) : nullptr;
            const bool transportMapWait = onlineWalk && (pendingTransport.active ||
                (rideObject && rideObject->isPathTransport() && ridePose->map != game->mapId()));
            static bool wasTransportMapWait = false;
            if (transportMapWait && !wasTransportMapWait)
                perf::event("ride: waiting for server map transfer, guid %llx, client map %u, path map %u; keeping passenger offset",
                            (unsigned long long)ride.guid, (unsigned)game->mapId(), ridePose ? (unsigned)ridePose->map : 0u);
            wasTransportMapWait = transportMapWait;
            // Stage 5.28: walking into a dungeon door / the tram entrance / any area trigger tells the server (CMSG_AREATRIGGER);
            // not while a map is loading, not on a taxi (the server ignores those anyway), not under the transfer screen.
            if (game && onlineWalk && !serverMoveNow && !transportMapWait && !loadingWorld && portal.phase() == PortalFx::Phase::Idle) game->checkAreaTriggers(pl, netMs);
            if (serverMoveNow) {
                if (!wasServerMoveSent) { game->mover.stopAll(netMs); wasServerMoveSent = true; game->stopFollow(netMs, false); }
                pl[0] = fpos[0]; pl[1] = fpos[1]; pl[2] = fpos[2];
                charYaw = fyaw;
                airborne = jumped = false;
                plVz = 0;
                heldDir = 0;
                eye[0] = pl[0]; eye[1] = pl[1]; eye[2] = pl[2] + (taxiNow ? 2.2f : 1.7f);   // above the mount's back / our head
                eyeValid = true;
                const float d = taxiNow ? std::max(camDist, 9.0f) : camDist;
                float fw[3] = {cosf(cam.pitch) * cosf(cam.yaw), cosf(cam.pitch) * sinf(cam.yaw), sinf(cam.pitch)};
                cam.pos[0] = eye[0] - fw[0] * d;
                cam.pos[1] = eye[1] - fw[1] * d;
                cam.pos[2] = eye[2] - fw[2] * d + 0.4f;
                audio::setListener(pl[0], pl[1], pl[2], cam.yaw);
            } else {
                wasServerMoveSent = false;
            }
            if (serverMoveNow) {
                // handled above
            } else if (transportMapWait) {
                // A path changing continent is NOT permission to relocate the player. Wait for SMSG_NEW_WORLD,
                // without falling through the now-hidden deck, clearing ONTRANSPORT, or sending remote-map XYZ
                // as movement in the old world. The network/UI keep running.
                airborne = jumped = false;
                plVz = 0;
                heldDir = 0;
            } else if (onlineWalk) {
                soundReqs.clear();   // this frame's sounds (the movement below may add a splash)
                // --- ships: the server may have put us on one (login, a zeppelin transfer); we carry our offset with it.
                // 7.24: while a transport map change waits for the transport object, the old ride is meaningless.
                if (!pendingTransport.active) {
                    if (!ride.guid) {
                        const w3n::WorldObject* me = game->objects.find(game->selfGuid());
                        if (me && (me->mv.flags & w3n::MoveFlag::OnTransport) && me->mv.time != rideSeenStamp && me->mv.transportGuid &&
                            game->objects.transportPose(me->mv.transportGuid)) {
                            rideSeenStamp = me->mv.time;
                            ride.guid = me->mv.transportGuid;
                            ride.lx = me->mv.tx; ride.ly = me->mv.ty; ride.lz = me->mv.tz; ride.lo = me->mv.to;
                            ride.shipO = game->objects.transportPose(ride.guid)->o;
                            game->mover.setTransport(ride.guid, ride.lx, ride.ly, ride.lz, ride.lo, netMs);
                        }
                    }
                    if (ride.guid) {
                        const w3n::TransportPose* tp = game->objects.transportPose(ride.guid);
                        if (!tp) {   // the ship is gone (out of range, zoned): stay where we are
                            perf::event("ride: transport %llx has no pose any more - off it", (unsigned long long)ride.guid);
                            ride.guid = 0;
                            game->mover.clearTransport(netMs);
                        } else {
                            float w[3], wo;
                            w3n::transportToWorld(*tp, ride.lx, ride.ly, ride.lz, ride.lo, w, &wo);
                            pl[0] = w[0]; pl[1] = w[1]; pl[2] = w[2];
                            charYaw += tp->o - ride.shipO;   // the ship turns, we turn with it
                            ride.shipO = tp->o;
                        }
                    }
                }
                // Ground under (x, y): a deck at about the feet height first (also from the quay: boarding), else the world.
                // 6.14: a falling walker (or a slow frame) must not skip a deck between two samples: the deck counts down to the
                // distance fallen this frame below the usual window.
                const float fallDrop = airborne && plVz < 0 ? -plVz * dt + 0.5f : 0.0f;
                auto floorQ = [&](float x, float y, float zref, float* g, bool* onF = nullptr) -> bool {
                    for (auto& [guid, pose] : game->objects.transportPoses()) {
                        const w3n::WorldObject* go = game->objects.find(guid);
                        if (!go || go->predicted) continue;   // 7.28: a guess is drawn, not walked on
                        if (go->isPathTransport() && pose.map != game->mapId()) continue;
                        const w3n::DeckInfo* dk = game->objects.transports.deck(go->displayId());
                        if (!dk) continue;
                        float l[3];
                        w3n::worldToTransport(pose, x, y, zref, 0, l, nullptr);
                        const float mg = ride.guid == guid ? 1.0f : 0.0f;   // 6.95: the deck we ride on is 1 yd wider (no slipping off its edge)
                        if (!(l[0] >= dk->x0 - mg && l[0] <= dk->x1 + mg && l[1] >= dk->y0 - mg && l[1] <= dk->y1 + mg)) continue;
                        const float dz = pose.z + dk->z;
                        if (w3n::deckReaches(dz, zref, ride.guid == guid ? 3.0f : 1.6f, fallDrop)) {
                            *g = dz;
                            if (onF) *onF = true;
                            return true;
                        }
                    }
                    // platforms among the objects: the highest one the feet can reach, unless the world's own floor is higher
                    float sg = 0;
                    bool haveS = false;
                    for (const StaticDeck& sd : staticDecksNear) {
                        float dz;
                        if (!w3n::staticDeckAt(*sd.deck, sd.pos, sd.yaw, sd.scale, x, y, &dz)) continue;
                        if (!w3n::deckReaches(dz, zref, kStepHeight, fallDrop)) continue;
                        if (!haveS || dz > sg) { sg = dz; haveS = true; }
                    }
                    bool w = streamerFloorHeight(x, y, zref, g, onF);
                    if (haveS && (!w || sg > *g)) {
                        *g = sg;
                        if (onF) *onF = true;
                        return true;
                    }
                    return w;
                };
                // Water walking (ghosts, the spell): the surface of a liquid is a floor to walk on (stage 5.26).
                const bool waterWalker = (game->mover.info().flags & w3n::MoveFlag::WaterWalking) != 0;
                auto floorW = [&](float x, float y, float zref, float* g, bool* onF = nullptr) -> bool {
                    bool ok = floorQ(x, y, zref, g, onF);
                    if (waterWalker && !ride.guid) {
                        LiquidHere lq;
                        if (streamerLiquidAt(x, y, zref, &lq) && (!ok || lq.level > *g) && zref >= lq.level - 1.0f) {
                            *g = lq.level;
                            if (onF) *onF = false;
                            ok = true;
                        }
                    }
                    return ok;
                };
                // UI stage 9: following another unit (the target menu's Follow): the client runs after it; any move,
                // jump or turn of our own, death, a taxi or a loading screen ends it (like the original's auto-follow)
                if (game->following) {
                    if (po.dir || po.jump || po.turn != 0 || uiOut.blockMove || loadingWorld || game->life() != w3n::Life::Alive) {
                        game->stopFollow(netMs);
                    } else {
                        float fy = charYaw;
                        if (game->followStep(pl, &fy, netMs)) {
                            po.dir = w3n::MoveFlag::Forward;
                            po.walk = false;
                        }
                        charYaw = fy;
                    }
                }
                // WoW movement is digital: keys (from the stick by pad.cpp), walk or run. Keys are frozen in the air.
                uint32_t dir = 0;
                if (!airborne) {
                    dir = po.dir;
                    heldDir = dir;
                } else {
                    dir = heldDir;
                }
                if (game->mover.rooted() || uiOut.blockMove || loadingWorld) dir = 0;   // dead bodies do not walk; nor does anyone under a loading screen
                if (dir || po.jump || airborne) game->cancelConsumableAnimation(netMs);
                if (dir) {
                    const w3n::WorldObject* me = game->objects.find(game->selfGuid());
                    if (me && me->standState() != 0) {
                        game->setStandState(0, netMs);
                    }
                }
                if (dir && !airborne) game->mover.setWalk(po.walk, netMs);
                uint32_t other = game->mover.info().flags & ~(uint32_t)w3n::MoveFlag::MaskMoving;
                float speed = game->mover.speeds.forFlags(dir | other);
                if (game->mover.swimming() && !ride.guid && !loadingWorld) {
                    // --- swimming (stage 5.26): swim.cpp moves us; the surface, walls and the bottom bound it
                    swim::World sw;
                    sw.floor = [&](float x, float y, float z, float* g) { return floorQ(x, y, z, g); };
                    sw.liquid = [&](float x, float y, float z, float* lv, uint8_t* fl) {
                        LiquidHere lq;
                        if (!streamerLiquidAt(x, y, z, &lq)) return false;
                        *lv = lq.level; *fl = lq.flags;
                        return true;
                    };
                    sw.walls = [&](float fx, float fy, float z, float* tx, float* ty) {
                        u64 w0 = svcGetSystemTick();
                        wallHit |= streamerCollideMove(fx, fy, z, tx, ty);
                        if (!doorBoxes.empty()) wallHit |= w3d_block_boxes_move(doorBoxes.data(), (int)doorBoxes.size(), fx, fy, z, tx, ty, kWalkerRadius) != 0;
                        wallUs += (float)(ticksToMs(svcGetSystemTick() - w0) * 1000.0);
                    };
                    swim::Input si;
                    si.dt = dt;
                    memcpy(si.pos, pl, sizeof si.pos);
                    si.yaw = charYaw;
                    si.dir = dir;
                    si.speed = dir ? speed : game->mover.speeds.swim;   // swimming straight up: the swim speed
                    si.camPitch = cam.pitch;
                    si.ascend = po.ascend && !uiOut.blockJump;
                    si.jump = po.jump && !uiOut.blockJump;
                    si.rooted = game->mover.rooted();
                    swim::Result sr = swim::step(swimState, sw, si);
                    if (sr.jumpOut) {   // out of the water with a jump: STOP_SWIM, then JUMP
                        game->mover.stopSwim(netMs);
                        game->mover.update(dir, pl[0], pl[1], pl[2], charYaw, netMs);
                        game->mover.jump(netMs);
                        airborne = jumped = true;
                        plVz = 7.9555473f;
                        heldDir = dir;
                    } else {
                        memcpy(pl, sr.pos, sizeof pl);
                        if (sr.stop) {
                            game->mover.stopSwim(netMs);
                            if (floorQ(pl[0], pl[1], pl[2], &ground) && ground < pl[2] - 1.0f) {
                                airborne = true; jumped = false; plVz = 0;
                                game->mover.update(dir, pl[0], pl[1], pl[2], charYaw, netMs);
                                game->mover.fall(netMs);
                            }
                            else if (floorQ(pl[0], pl[1], pl[2], &ground)) pl[2] = ground;
                            swimState = swim::State();
                        } else {
                            game->mover.setSwimPitch(sr.pitch, netMs);
                        }
                    }
                } else {
                if (dir) {
                    float fx = (dir & w3n::MoveFlag::Forward) ? 1.f : (dir & w3n::MoveFlag::Backward) ? -1.f : 0.f;
                    float sx = (dir & w3n::MoveFlag::StrafeLeft) ? 1.f : (dir & w3n::MoveFlag::StrafeRight) ? -1.f : 0.f;
                    float a = charYaw + atan2f(sx, fx);
                    float nx = pl[0] + cosf(a) * speed * dt, ny = pl[1] + sinf(a) * speed * dt;
                    // Walls first (the corrected position is what the server gets), then the floor there.
                    u64 w0 = svcGetSystemTick();
                    wallHit = ride.guid ? false : streamerCollideMove(pl[0], pl[1], pl[2], &nx, &ny);   // no walls on a ship (yet)
                    if (!ride.guid && !doorBoxes.empty())
                        wallHit |= w3d_block_boxes_move(doorBoxes.data(), (int)doorBoxes.size(), pl[0], pl[1], pl[2], &nx, &ny, kWalkerRadius) != 0;
                    // 6.18c: no climbing a 50+ degree slope; 6.95: not by jumping either - in the air the same limit holds while the feet are within a
                    // jump's height (2.4 yd) of the ground ahead (bunny-hopping up a cliff): the walker slides along the slope
                    if (!ride.guid) wallHit |= streamerSlopeMove(pl[0], pl[1], pl[2], &nx, &ny, airborne ? 2.4f : -1.0f);
                    wallUs += (float)(ticksToMs(svcGetSystemTick() - w0) * 1000.0);
                    // 7.12c: a step whose ground is far ABOVE the feet (more than a step + 1 yd) has nothing to stand on at the feet's height:
                    // only a cave's roof or the hill over it (a gap in a cave's wall: the walker slipped through it along the wall and was
                    // lifted onto the hillside). Such a point is a wall: the move slides along it (x or y alone) or stops. Only from a
                    // place with proper ground under the feet - a walker already under everything (fallen through) still gets lifted.
                    // 7.12d: nor a step onto a point where the height is only HELD (7.12b: nothing under the feet, a building's floor
                    // near): through a gap in a cave's wall that held the walker inside the rock - out of the server's line of sight,
                    // nobody could hit anybody (melee, ranged), the mobs could not reach it. A walker already held may step out.
                    const float liftMax = kStepHeight + 1.0f;
                    auto badStep = [&](float x, float y, float* g) {
                        if (!floorW(x, y, pl[2], g)) return false;   // (an unloaded tile: the old rule below)
                        if (*g > pl[2] + liftMax) return true;
                        bool held = false;
                        float gs = 0;
                        streamerFloorHeight(x, y, pl[2], &gs, nullptr, &held);
                        return held && fabsf(*g - pl[2]) < 1e-3f;   // (an object's platform there is a real floor)
                    };
                    float gHere = 0;
                    if (!ride.guid && badStep(nx, ny, &ground) && !badStep(pl[0], pl[1], &gHere)) {
                        float g1 = 0;
                        if (!badStep(nx, pl[1], &g1)) ny = pl[1];
                        else if (!badStep(pl[0], ny, &g1)) nx = pl[0];
                        else { nx = pl[0]; ny = pl[1]; }
                        wallHit = true;
                        static uint32_t lastLiftLog = 0;
                        if (netMs - lastLiftLog > 3000) {
                            lastLiftLog = netMs;
                            perf::event("step refused: nothing to stand on at the feet's height there (ground %.1f yd above the feet, 0 = height only held), z %.1f at %.1f %.1f",
                                        ground - pl[2], pl[2], pl[0], pl[1]);
                        }
                    }
                    if (floorW(nx, ny, pl[2], &ground)) { pl[0] = nx; pl[1] = ny; }
                    else if (!airborne) dir = 0;   // never walk onto an unloaded tile
                }
                // Ground = terrain or a building floor within a step of the feet (stairs, upper floors).
                bool haveGround = floorW(pl[0], pl[1], pl[2], &ground, &onFloor);
                {   // 6.19b: what the feet stand on, every 3 s in the perf log (the sinking-into-the-ground reports)
                    static uint32_t lastGroundLog = 0;
                    if (!ride.guid && !loadingWorld && netMs - lastGroundLog > 3000) {
                        lastGroundLog = netMs;
                        float tz = 0; bool th = false;
                        const bool haveT = streamerGroundHeightEx(pl[0], pl[1], &tz, &th);
                        perf::event("feet z %.2f at %.1f %.1f: ground used %.2f (%s), terrain(GRND) %s%.2f%s, airborne %d",
                                    pl[2], pl[0], pl[1], ground, onFloor ? "floor" : "terrain", haveT ? "" : "none ", haveT ? tz : 0.0f,
                                    th ? " HOLE" : "", (int)airborne);
                        float fz[8]; uint16_t ff[8];
                        const int nf = streamerFloorsAt(pl[0], pl[1], 8, fz, ff);
                        if (nf) {
                            char fb[200]; int o = 0;
                            for (int i = 0; i < nf && o < 170; ++i) o += snprintf(fb + o, sizeof fb - o, " %.2f%s", fz[i], (ff[i] & W3D_COLL_M2) ? "(doodad)" : "(building)");
                            perf::event("  floor triangles here:%s", fb);
                        }
                        // 6.20b: the other things that can carry the feet or stop them: platforms among the objects (static
                        // decks) and closed doors, with the objects within 6 yd (the "hanging in the air" reports)
                        for (const StaticDeck& sd : staticDecksNear) {
                            float dz;
                            if (w3n::staticDeckAt(*sd.deck, sd.pos, sd.yaw, sd.scale, pl[0], pl[1], &dz))
                                perf::event("  object platform here: z %.2f (object at %.1f %.1f %.1f)", dz, sd.pos[0], sd.pos[1], sd.pos[2]);
                        }
                        if (!doorBoxes.empty()) perf::event("  closed doors near: %d", (int)doorBoxes.size());
                        for (auto& [guid, o] : game->objects.all()) {   // 6.44c: the creatures within 15 yd and what they play (T-poses)
                            if (o.type != w3n::ObjType::Unit || !o.hasPos) continue;
                            const float ddx = o.mv.x - pl[0], ddy = o.mv.y - pl[1];
                            if (ddx * ddx + ddy * ddy > 225.0f) continue;
                            char ub[200];
                            if (creatureView.describeUnit(guid, ub, sizeof ub))
                                perf::event("  unit near: entry %u at %.1f %.1f %.1f, %s", (unsigned)o.entry(), o.mv.x, o.mv.y, o.mv.z, ub);
                        }
                        for (auto& [guid, o] : game->objects.all()) {
                            if (o.type != w3n::ObjType::GameObject || !o.hasPos) continue;
                            const float ddx = o.mv.x - pl[0], ddy = o.mv.y - pl[1];
                            if (ddx * ddx + ddy * ddy > 36.0f) continue;
                            perf::event("  object near: entry %u display %u type %u state %u at %.1f %.1f %.1f%s", (unsigned)o.entry(), (unsigned)o.displayId(),
                                        (unsigned)o.goType(), (unsigned)o.goState(), o.mv.x, o.mv.y, o.mv.z,
                                        game->objects.transports.staticDeck(o.displayId()) ? " (platform)" : "");
                        }
                    }
                }
                {   // 6.16: standing on nothing with a surface far above (a cave or a city in a mountain whose floor is missing):
                    // the height is kept; say so once per episode in the perf log, with what the streamer had there
                    float gz2;
                    bool heldNow = false;
                    if (!ride.guid) streamerFloorHeight(pl[0], pl[1], pl[2], &gz2, nullptr, &heldNow);
                    if (heldNow && !floorHeldLogged)
                        perf::event("no floor under the feet at %.1f %.1f %.1f (map %lu), a surface far above: height kept; tile %s, "
                                    "collision %s, COLL failed so far %lu",
                                    pl[0], pl[1], pl[2], (unsigned long)curMap, streamerTileReadyAt(pl[0], pl[1]) ? "ready" : "not ready",
                                    streamerCollisionReadyAt(pl[0], pl[1]) ? "ready" : "not ready", (unsigned long)streamerStats().collFailed);
                    floorHeldLogged = heldNow;
                }
                if (loadingWorld) { haveGround = false; airborne = false; plVz = 0; }   // frozen until the ground is there
                if (po.jump && !uiOut.blockJump && !airborne && !game->mover.rooted() && !loadingWorld) {
                    game->mover.update(dir, pl[0], pl[1], pl[2], charYaw, netMs);
                    game->mover.jump(netMs);
                    airborne = jumped = true;
                    plVz = 7.9555473f;
                }
                // 6.22: the ground under the feet may drop away for a frame or two while climbing - the seam between two stair
                // treads or a building's floor and the terrain, a slope's triangles at a tile edge - and the walker "fell" for
                // that moment: the jump / fall animation flashed on stairs and slopes (and a fall packet went to the server).
                // A real ledge stays a ledge: the drop must last LEDGE_HOLD seconds (the height is kept meanwhile, the walker
                // keeps moving over it) before the fall starts. A flicker that ends sooner is noted in the perf log.
                static float ledgeT = 0, ledgeDrop = 0;
                const bool dropNow = !airborne && haveGround && ground < pl[2] - 1.0f;
                bool holdLedge = false;
                if (dropNow) {
                    ledgeT += dt;
                    ledgeDrop = std::max(ledgeDrop, pl[2] - ground);
                    holdLedge = ledgeT < 0.12f;
                } else {
                    if (ledgeT > 0 && ledgeT < 0.12f)
                        perf::event("ledge flicker ignored: the ground dropped up to %.1f yd for %.0f ms at %.1f %.1f %.1f", ledgeDrop,
                                    ledgeT * 1000.0f, pl[0], pl[1], pl[2]);
                    ledgeT = 0;
                    ledgeDrop = 0;
                }
                if (dropNow && !holdLedge) {   // walked off a ledge: fall
                    ledgeT = 0;
                    ledgeDrop = 0;
                    airborne = true;
                    jumped = false;
                    plVz = 0;
                    if (!ride.guid && !loadingWorld) {   // 6.18d: the server learns of the fall (fall damage is its business)
                        game->mover.update(dir, pl[0], pl[1], pl[2], charYaw, netMs);
                        game->mover.fall(netMs);
                    }
                    fallFromZ = pl[2];
                    perf::event("fall: off a ledge at z %.1f (ground below %.1f), sent=%d", pl[2], ground, (int)game->mover.airborne());
                }
                // Into the water (stage 5.26): feet deeper than W3D_SWIM_DEPTH under a surface - walking down a lake's
                // bed, or falling / jumping in (the fall ends with START_SWIM: no landing, no fall damage).
                LiquidHere lq;
                auto deepWater = [&]() {
                    return !ride.guid && !loadingWorld && !waterWalker && !game->mover.rooted() &&
                           streamerLiquidAt(pl[0], pl[1], pl[2], &lq) && swim::deepEnough(lq.level, pl[2]);
                };
                if (airborne && !streamerCollisionReadyAt(pl[0], pl[1]) && !haveGround) {
                    plVz = 0;   // stage 5.28: the data under us is not loaded (yet): hang here instead of dropping through the world
                } else if (airborne) {
                    plVz -= 19.291105f * dt;   // the client's gravity
                    {   // 6.42: a jump stops under a ceiling (a low roof, a bridge's deck): the head does not pass through it
                        float ceilZ = 0;
                        const bool haveCeil = plVz > 0 && !ride.guid && streamerCeilingAbove(pl[0], pl[1], pl[2] + kCeilingFrom, &ceilZ);
                        int hitCeil = 0;
                        pl[2] = w3d_rise_under_ceiling(pl[2], plVz * dt, kHeadHeight, haveCeil, ceilZ, &hitCeil);
                        if (hitCeil) plVz = 0;   // (the next frame falls)
                    }
                    if (plVz < 0 && !ride.guid && game->mover.airborne()) {   // 6.19b: falling: FALLINGFAR for the server's fall damage
                        game->mover.update(dir, pl[0], pl[1], pl[2], charYaw, netMs);
                        game->mover.descend(netMs);
                    }
                    if (deepWater()) {
                        swimState = swim::State();
                        swimState.vz = std::max(plVz * 0.5f, -12.0f);   // the plunge carries on a little
                        swimState.surfacing = true;
                        game->mover.update(dir, pl[0], pl[1], pl[2], charYaw, netMs);
                        game->mover.startSwim(netMs);
                        soundWorld.splash(pl, -plVz, netMs, soundReqs);
                        airborne = jumped = false;
                        plVz = 0;
                    } else if (haveGround && plVz < 0 && pl[2] <= ground) {
                        pl[2] = ground;
                        airborne = false;
                        const bool sendLand = jumped || game->mover.airborne();
                        if (sendLand) game->mover.land(ground, netMs);   // (6.18d: a fall off a ledge too)
                        if (sendLand && fallFromZ - ground > 8.0f)
                            perf::event("land: fell %.1f yd (z %.1f -> %.1f), FALL_LAND sent", fallFromZ - ground, fallFromZ, ground);
                        jumped = false;
                    }
                } else if (haveGround && !holdLedge) {
                    pl[2] = ground;
                    if (deepWater()) {   // waded in deep enough: float up to the surface
                        swimState = swim::State();
                        swimState.surfacing = true;
                        game->mover.update(dir, pl[0], pl[1], pl[2], charYaw, netMs);
                        game->mover.startSwim(netMs);
                        soundWorld.splash(pl, 2.0f, netMs, soundReqs);
                    }
                }
                // 6.14: standing on solid ground for a moment makes a safe place; a fall into nothing (no terrain, no floor, no
                // object under us, 80 yards below the safe place) puts the character back there instead of dropping for ever.
                if (!airborne && haveGround && !holdLedge && !ride.guid && !loadingWorld) {
                    groundedFor += dt;
                    if (groundedFor >= 0.4f) { memcpy(safePos, pl, sizeof safePos); safeValid = true; }
                } else {
                    groundedFor = 0;
                }
                // (an instance map has a stand-in terrain 300 yards below its building: landing on that is no landing either)
                if (airborne && (!haveGround || (!onFloor && streamerGroundIsStandIn(pl[0], pl[1]))) && !ride.guid && !loadingWorld &&
                    safeValid && pl[2] < safePos[2] - 80.0f) {
                    ++fallRescues;
                    perf::event("fall rescue #%lu: feet at %.1f %.1f %.1f, nothing solid under them 80+ yards below the last safe place (%.1f %.1f %.1f)",
                                (unsigned long)fallRescues, pl[0], pl[1], pl[2], safePos[0], safePos[1], safePos[2]);
                    memcpy(pl, safePos, sizeof pl);
                    pl[2] += 0.1f;
                    airborne = jumped = false;
                    plVz = 0;
                    heldDir = 0;
                    eyeValid = false;
                    groundedFor = 0;
                    game->mover.reset(pl[0], pl[1], pl[2], charYaw, netMs);
                }
                }   // not swimming
                // Which ship are we on? (standing on a deck, or still in the air above the one we were on)
                if (!pendingTransport.active) {   // 7.24: while the transport object of the new map is missing, the old ride is stale
                    uint64_t on = 0;
                    const w3n::TransportPose* onPose = nullptr;
                    // 7.08: the ship's own floor holds us (its model's collision, placed where the ship is): we are on it. The deck box of
                    // transports.txt was the only test before - a zeppelin without one, or whose real floor is not where its box says,
                    // carried nobody: the walker stood on the moving floor bound to the world ("floor"), slid back across it and fell
                    // off unless it walked along with the ship.
                    {
                        uint64_t owner = !airborne ? streamerObjFloorOwner(pl[0], pl[1], pl[2]) : 0;
                        float fz;
                        // in the air (a jump, a lurch): still ours while its floor is under us within 12 yd
                        if (!owner && airborne && ride.guid && streamerObjFloorOf(ride.guid, pl[0], pl[1], pl[2], 12.0f, &fz)) owner = ride.guid;
                        // standing still on the floor we ride: the carried position may be a hair above it this frame
                        if (!owner && ride.guid && streamerObjFloorOf(ride.guid, pl[0], pl[1], pl[2], 2.0f, &fz)) owner = ride.guid;
                        if (owner)
                            if (const w3n::TransportPose* tp = game->objects.transportPose(owner)) { on = owner; onPose = tp; }
                    }
                    if (!on)
                    for (auto& [guid, pose] : game->objects.transportPoses()) {
                        const w3n::WorldObject* go = game->objects.find(guid);
                        if (!go || go->predicted) continue;   // 7.28: a guess is drawn, but nobody stands on it
                        if (go->isPathTransport() && pose.map != game->mapId()) continue;
                        const w3n::DeckInfo* dk = game->objects.transports.deck(go->displayId());
                        if (!dk) {   // no rectangular deck; WMO floor ownership above may still allow boarding
                            static std::vector<uint32_t> told;
                            const float ddx = pose.x - pl[0], ddy = pose.y - pl[1];
                            if (go && ddx * ddx + ddy * ddy < 900.0f &&
                                std::find(told.begin(), told.end(), go->displayId()) == told.end()) {
                                told.push_back(go->displayId());
                                perf::event("ride: transport %llx display %u entry %u has no rectangular deck (WMO collision may provide floor; pose %.1f %.1f %.1f, %.0f yd)",
                                            (unsigned long long)guid, (unsigned)go->displayId(), (unsigned)go->entry(),
                                            pose.x, pose.y, pose.z, sqrtf(ddx * ddx + ddy * ddy));
                            }
                            continue;
                        }
                        float l[3];
                        w3n::worldToTransport(pose, pl[0], pl[1], pl[2], 0, l, nullptr);
                        // 6.95: the ship we ride keeps us while we stay near it (1.5 yd past the deck's edge, up to 4 yd above the plane
                        // on foot): a cabin, stairs or a rail a little off the flat deck, or a lurch as it casts off, no longer drops us
                        const bool mine = ride.guid == guid;
                        // 7.03: boarding is as lenient as the floor that holds us (floorQ: within 1.6 yd of the deck, in its rectangle):
                        // a walker the deck carried but this test did not take on board stood still while the zeppelin left -
                        // slid across its deck and fell off when it started moving
                        const float m = mine ? 1.5f : 0.0f;
                        const float above = pl[2] - (pose.z + dk->z);
                        {   // 7.03: perf log - a walker within 30 yd of a moving transport and not on it: where is it on its deck?
                            static uint32_t lastNear = 0;
                            const float ddx = pose.x - pl[0], ddy = pose.y - pl[1];
                            if (!mine && pose.moving && ddx * ddx + ddy * ddy < 900.0f && netMs - lastNear > 1000) {
                                lastNear = netMs;
                                perf::event("ride: transport %llx display %u moving, not on it: local %.1f %.1f, deck x %.1f..%.1f y %.1f..%.1f, "
                                            "feet %.2f above the deck, airborne %d, riding %llx",
                                            (unsigned long long)guid, (unsigned)go->displayId(), l[0], l[1], dk->x0, dk->x1, dk->y0, dk->y1,
                                            above, (int)airborne, (unsigned long long)ride.guid);
                            }
                        }
                        if (!(l[0] >= dk->x0 - m && l[0] <= dk->x1 + m && l[1] >= dk->y0 - m && l[1] <= dk->y1 + m)) continue;
                        if ((!airborne && std::fabs(above) < 1.6f) ||
                            (mine && !airborne && above > -2.0f && above < 4.0f) ||
                            (airborne && mine && above > -2.0f && above < 12.0f)) {
                            on = guid;
                            onPose = &pose;
                            break;
                        }
                    }
                    if (on != ride.guid) {
                        if (on) {
                            float l[3], lo;
                            w3n::worldToTransport(*onPose, pl[0], pl[1], pl[2], charYaw, l, &lo);
                            perf::event("ride: on transport %llx (moving %d) at local %.1f %.1f %.1f", (unsigned long long)on,
                                        (int)onPose->moving, l[0], l[1], l[2]);
                            ride = Ride{on, l[0], l[1], l[2], lo, onPose->o};
                            game->mover.setTransport(on, l[0], l[1], l[2], lo, netMs);
                        } else {
                            perf::event("ride: off transport %llx at %.1f %.1f %.1f (local %.1f %.1f %.1f), airborne %d",
                                        (unsigned long long)ride.guid, pl[0], pl[1], pl[2], ride.lx, ride.ly, ride.lz, (int)airborne);
                            ride.guid = 0;
                            game->mover.clearTransport(netMs);
                        }
                    }
                    if (ride.guid && onPose) {
                        const float beforeX = ride.lx, beforeY = ride.ly, beforeZ = ride.lz;
                        float l[3], lo;
                        w3n::worldToTransport(*onPose, pl[0], pl[1], pl[2], charYaw, l, &lo);
                        ride.lx = l[0]; ride.ly = l[1]; ride.lz = l[2]; ride.lo = lo;
                        if (game->mover.onTransport()) game->mover.setTransportOffset(l[0], l[1], l[2], lo);
                        else game->mover.setTransport(ride.guid, l[0], l[1], l[2], lo, netMs);   // after a reset
                        // A carried walker must keep its offset exactly: a few hundredths per frame is a slide
                        // across the deck that ends in the sea after a minute of flight.
                        static uint32_t lastRideLog = 0;
                        const float drift = std::fabs(l[0] - beforeX) + std::fabs(l[1] - beforeY) + std::fabs(l[2] - beforeZ);
                        if (netMs - lastRideLog > 1000 || drift > 0.25f) {
                            lastRideLog = netMs;
                            perf::event("ride: local %.2f %.2f %.2f (this frame moved %.3f), world %.1f %.1f %.1f, dir %u, airborne %d",
                                        l[0], l[1], l[2], drift, pl[0], pl[1], pl[2], (unsigned)dir, (int)airborne);
                        }
                    }
                }
                if (!pendingTransport.active) game->mover.update(dir, pl[0], pl[1], pl[2], charYaw, netMs);
                // Sounds of the world around the character (heard from the character, facing the camera's way)
                audio::setListener(pl[0], pl[1], pl[2], cam.yaw);
                int inWater = game->mover.swimming() ? 2 : 0;
                if (!inWater) {
                    LiquidHere lw;
                    if (streamerLiquidAt(pl[0], pl[1], pl[2], &lw) && lw.level > pl[2] + 0.15f && lw.kind() <= W3D_LIQUID_OCEAN) inWater = 1;
                }
                perf::lap(perf::kMove);
                if (rs.effects > 0) spellView.update(*game, netMs, cam.pos, spellModels);   // before the sounds take the events
                else spellModels.clear();
                addObjectBuildings(*game, netMs, cam.pos, cam.drawDist, spellModels);   // 6.59: game objects that are buildings
                perf::lap(perf::kSpells);
                soundWorld.update(*game, pl, dir != 0, !airborne, po.walk, netMs, soundReqs, inWater);
                voices.update(*game, soundWorld.tables(), netMs, soundReqs);   // UI stage 8: NPC greetings, our error lines, emotes
                for (const SoundReq& q : soundReqs) {
                    if (q.stop) audio::stopTag(q.tag);
                    else if (q.event) audio::play(q.event);
                    else audio::playAt(q.sound, q.x, q.y, q.z, q.self, q.tag, q.gain, q.loopMs);
                }
                perf::lap(perf::kSound);
                // Eyes: x/y follow exactly, height smoothed on stairs (not in the air).
                float target = pl[2] + 1.7f;
                if (!eyeValid) { eye[2] = target; eyeValid = true; }
                eye[0] = pl[0];
                eye[1] = pl[1];
                eye[2] = airborne ? target : eye[2] + (target - eye[2]) * std::min(1.0f, dt * 12.0f);
                float d = camDist < 0.8f ? 0.0f : camDist;
                float fw[3] = {cosf(cam.pitch) * cosf(cam.yaw), cosf(cam.pitch) * sinf(cam.yaw), sinf(cam.pitch)};
                float cp3[3] = {eye[0] - fw[0] * d, eye[1] - fw[1] * d, eye[2] - fw[2] * d + (d > 0 ? 0.4f : 0.0f)};
                if (d > 0) {
                    // Not through walls (the camera slides along them like a walker at head height)
                    // and never under the ground.
                    streamerCollideMove(eye[0], eye[1], eye[2] - 1.2f, &cp3[0], &cp3[1]);
                    // 6.16: the terrain is the ground only where it is not far above the character's head (10 yd). Inside a city under a
                    // mountain (Ironforge: the tram exit, Tinker Town), a cave, a cellar, the terrain is the mountain's surface
                    // high above: the camera was put up there. Then the floor under the camera is what it must stay above.
                    // 7.12: and not at all while the character itself is under the terrain (a cave, a crypt, a cellar: the terrain over
                    // the character more than 2 yd above the feet, or a hole in it): a shallow cave is less than 10 yd under the surface,
                    // the old rule put the camera up on the hill over it, looking down through the rock.
                    float tc;
                    bool tcHole = false;
                    const bool charUnder = !streamerGroundHeightEx(pl[0], pl[1], &tc, &tcHole) || tcHole || tc > pl[2] + 2.0f;
                    float g;
                    bool gHole = false;   // (6.17: the membrane over a terrain hole - Ironforge's gate - is not ground either)
                    if (!charUnder && streamerGroundHeightEx(cp3[0], cp3[1], &g, &gHole) && !gHole && g < eye[2] + 10.0f) {   // (a hill behind us still holds it up)
                        if (cp3[2] < g + 0.5f) cp3[2] = g + 0.5f;
                    } else {
                        float fz;
                        bool fOn = false, fHeld = false;
                        if (streamerFloorHeight(cp3[0], cp3[1], std::min(cp3[2], eye[2]), &fz, &fOn, &fHeld) && (fOn || charUnder) && !fHeld &&
                            fz <= eye[2] + 0.5f && cp3[2] < fz + 0.5f)
                            cp3[2] = fz + 0.5f;
                    }
                }
                cam.pos[0] = cp3[0];
                cam.pos[1] = cp3[1];
                cam.pos[2] = cp3[2];
            } else {
                float speed = walk ? ((held & KEY_B) ? 14.0f : 7.0f) : ((held & KEY_B) ? 80.0f : 20.0f);
                float mf = cp.dy / 156.0f, ms = cp.dx / 156.0f;
                float cy = cosf(cam.yaw), sy = sinf(cam.yaw);
                float nx = cam.pos[0] + (cy * mf + sy * ms) * speed * dt;
                float ny = cam.pos[1] + (sy * mf - cy * ms) * speed * dt;
                if (walk) {   // offline walking: the same walls (flying goes through everything)
                    u64 w0 = svcGetSystemTick();
                    wallHit = streamerCollideMove(cam.pos[0], cam.pos[1], cam.pos[2] - 1.7f, &nx, &ny);
                    wallUs += (float)(ticksToMs(svcGetSystemTick() - w0) * 1000.0);
                }
                bool haveGround = streamerGroundHeight(nx, ny, &ground);
                if (!walk || haveGround) {   // walking never steps onto an unloaded tile
                    cam.pos[0] = nx;
                    cam.pos[1] = ny;
                }
                if (walk) {
                    if (streamerFloorHeight(cam.pos[0], cam.pos[1], cam.pos[2] - 1.7f, &ground, &onFloor)) {
                        float target = ground + 1.7f;
                        cam.pos[2] += (target - cam.pos[2]) * std::min(1.0f, dt * 12.0f);
                    }
                } else {
                    if (held & KEY_R) cam.pos[2] += speed * dt;
                    if (held & KEY_L) cam.pos[2] -= speed * dt;
                    if (haveGround && cam.pos[2] < ground + 1.0f) cam.pos[2] = ground + 1.0f;
                }
            }
        }
        // 7.10: not under the loading screen. The streamer loads around cam.pos, the loading screen waits for the ground under the
        // CHARACTER: with the camera already at the intro's start (often far off) that ground was never read - the wait ran to its
        // 25 s limit while the intro's clock stood at 0 ("the intro is stuck at its start, later it plays"). Now the character's place
        // loads first, then the camera flies (the intro's clock starts then too, line ~1377).
        if (cinPlay.s && !loadingWorld) {   // 7.04: the intro's camera (the streamer loads around it: cam.pos)
            float p[3], tg[3];
            cinPlay.s->at(netMs - cinPlay.startMs, p, tg);
            memcpy(cam.pos, p, sizeof p);
            cine::lookAngles(p, tg, &cam.yaw, &cam.pitch);
        }
        perf::lap(perf::kMove);
        perf::mark("game update / units");
        static double gameSplit[4] = {0, 0, 0, 0};   // 7.05: where the game phase goes (perf.csv g_update / g_collect / g_view / g_markers)
        if (online) {
            u64 gs0 = svcGetSystemTick();
            game->update(netMs);   // movement packets, name/creature queries
            u64 gs1 = svcGetSystemTick();
            gameSplit[0] = ticksToMs(gs1 - gs0);
            const bool selfVisible = !walk || camDist >= 0.8f;   // free camera or third person
            g_farRange = std::max(kCreatureRange, std::min(cam.drawDist, kFarRange));   // stage 6.12
            creatureView.fadeIn = padCfg.fadeIn;
            collectCreatures(*game, netMs, cam.pos, true, seen, airborne, plVz);   // ourselves always: the portrait needs the model
            gs0 = svcGetSystemTick();
            gameSplit[1] = ticksToMs(gs0 - gs1);
            creatureView.update(seen, netMs, creatures);
            gs1 = svcGetSystemTick();
            gameSplit[2] = ticksToMs(gs1 - gs0);
            for (const std::string& d : creatureView.takeDiag()) perf::event("%s", d.c_str());   // 6.36: models that cannot move
            {   // UI stage 8: the units of the two portraits (copies: the list is cut below), then ourselves out of the
                // world in first person
                const uint64_t want[2] = {game->selfGuid(), game->target()};
                for (int k = 0; k < 2; ++k) {
                    portraitUnit[k] = nullptr;
                    portraitGuid[k] = want[k];
                    for (const CreatureInstance& c : creatures)
                        if (want[k] && c.guid == want[k]) { portraitInst[k] = c; portraitUnit[k] = &portraitInst[k]; break; }
                }
                if (!selfVisible)
                    creatures.erase(std::remove_if(creatures.begin(), creatures.end(),
                                                   [&](const CreatureInstance& c) { return c.guid && c.guid == want[0]; }),
                                    creatures.end());
            }
            {   // the Settings tab's crowd limit: the nearest N creatures
                static const size_t kCrowd[4] = {10, 20, 40, 1000};
                size_t cap = kCrowd[std::clamp(padCfg.crowd, 0, 3)];
                const size_t nearCap = std::min<size_t>(cap, 20);
                // Cap fully detailed creatures to 20 within 45 yd; keep the existing medium and far rings separately limited.
                auto d2 = [&](const CreatureInstance& c) {
                    float dx = c.pos[0] - cam.pos[0], dy = c.pos[1] - cam.pos[1];
                    return dx * dx + dy * dy;
                };
                const float near45Limit2 = 45.0f * 45.0f;
                const float nearLimit2 = kCreatureRange * kCreatureRange;
                size_t nNear45 = 0, nMid = 0, nFar = 0;
                for (const CreatureInstance& c : creatures) {
                    const float distance2 = d2(c);
                    if (distance2 <= near45Limit2) ++nNear45;
                    else if (distance2 <= nearLimit2) ++nMid;
                    else ++nFar;
                }
                const size_t farCap = std::min(cap, kMaxFarCreatures);
                const size_t keepNear45 = std::min(nNear45, nearCap);
                const size_t midCap = cap > keepNear45 ? cap - keepNear45 : 0;
                if (nNear45 > nearCap || nMid > midCap || nFar > farCap) {
                    const auto near45 = std::partition(creatures.begin(), creatures.end(), [&](const CreatureInstance& c) {
                        return d2(c) <= near45Limit2;
                    });
                    const auto mid = std::partition(near45, creatures.end(), [&](const CreatureInstance& c) {
                        return d2(c) <= nearLimit2;
                    });
                    const size_t keepMid = std::min(nMid, midCap);
                    const size_t keepFar = std::min(nFar, farCap);
                    const auto nearer = [&](const CreatureInstance& a, const CreatureInstance& b) { return d2(a) < d2(b); };
                    std::partial_sort(creatures.begin(), creatures.begin() + (long)keepNear45, near45, nearer);
                    std::partial_sort(near45, near45 + (long)keepMid, mid, nearer);
                    std::partial_sort(mid, mid + (long)keepFar, creatures.end(), nearer);
                    static std::vector<CreatureInstance> keep;
                    keep.clear();
                    keep.insert(keep.end(), creatures.begin(), creatures.begin() + (long)keepNear45);
                    keep.insert(keep.end(), near45, near45 + (long)keepMid);
                    keep.insert(keep.end(), mid, mid + (long)keepFar);
                    creatures.swap(keep);
                }
            }
            buildMarkers(*game, netMs, cam.pos, selfVisible, std::min(cam.drawDist, 200.0f), creatureView, markers);
            gameSplit[3] = ticksToMs(svcGetSystemTick() - gs1);   // (the crowd limit and the markers)
            if (walk && uiOut.placing) {   // UI stage 10: where the ground spell will land - a ring of its radius
                Marker rg;
                rg.pos[0] = uiOut.placePos[0]; rg.pos[1] = uiOut.placePos[1]; rg.pos[2] = uiOut.placePos[2] + 0.15f;
                rg.yaw = 0;
                rg.height = 1.0f;
                rg.width = std::max(1.0f, uiOut.placeRadius);
                rg.color = ((netMs / 250) & 1) ? 0xFF40C0FF : 0xFF2090E0;   // amber, pulsing
                rg.shape = 2;
                markers.push_back(rg);
            }
            if (walk && po.mode != PadOut::None) {   // L / R held: a ring under the character, the arrow at the aim (or the facing)
                Marker rg;
                rg.pos[0] = pl[0]; rg.pos[1] = pl[1]; rg.pos[2] = pl[2] + 0.12f;
                rg.yaw = po.aiming ? po.aimYaw : charYaw;
                rg.height = 1.0f;
                rg.width = 1.3f;
                rg.color = po.mode == PadOut::Enemy ? 0xFF3030FF : 0xFF40D040;   // red: enemies, green: friends
                rg.shape = 1;
                markers.push_back(rg);
            }
        } else {
            markers.clear();
            creatures.clear();
            if (creatureView.tracked()) creatureView.clear();
            if (spellView.loaded() || !spellModels.empty()) { spellView.clear(); spellModels.clear(); }
        }

        perf::lap(perf::kGame);
        if (online && !loginUi && !bench.running) {   // 7.05: the units' poses on core 2 while the HUD, the touch screen and the streamer run here
            RenderSettings prs = rs;
            prs.nowMs = streamerNowMs();
            rendererPosesStart(cam, prs, &creatures);
        }
        perf::mark("HUD lists");
        // --- top-screen HUD: unit frames, minimap, name plates, cast bar, chat
        if (online && !bench.running) {
            HudInput hi;
            hi.game = game;
            hi.nowMs = netMs;
            memcpy(hi.camPos, cam.pos, sizeof hi.camPos);
            hi.camYaw = cam.yaw;
            hi.camPitch = cam.pitch;
            hi.selfName = g_login.characterName().c_str();
            static HudPadView pv;
            pv = HudPadView();
            if (walk && gameUi.gamePage()) {   // UI stage 2: the crossbar in both schemes
                pv.show = true;
                pv.set = gameUi.shownSet();
                pv.page = bars.page;
                pv.mode = po.mode;
                pv.aim = gameUi.aimed();
                pv.binding = gameUi.binding();
                for (int b = 0; b < kPadButtons; ++b) {
                    int slot = pv.set * kPadButtons + b;
                    HudBarCell& c = pv.cells[b];
                    // set 0 of the New 3DS scheme, and every set of the Old 3DS scheme: the face buttons are the fixed actions
                    if (b >= 4 && (padCfg.scheme == PadScheme::Old3DS || pv.set == 0)) {
                        c.name = padFixedName(b, padCfg.scheme == PadScheme::Old3DS);
                        c.fixed = true;
                        continue;
                    }
                    const ActionSlot& a = bars.at(slot);
                    if (a.type == ActionSlot::Empty) continue;
                    c.name = bars.label(*game, slot);
                    if (a.type == ActionSlot::Spell) {   // UI stage 12: own cooldown and the GCD apart
                        c.cdMs = game->cooldownLeftMs(a.id, netMs);
                        c.cdTotalMs = game->cooldownTotalMs(a.id);
                        if (a.id != w3n::kSpellAttack) c.gcdMs = game->gcdLeftMs(netMs);
                    } else if (a.type == ActionSlot::PetSpell) {   // UI stage 13: the pet's spells
                        c.cdMs = game->petCooldownLeftMs(a.id, netMs);
                        c.cdTotalMs = game->petCooldownTotalMs(a.id);
                    } else if (a.type == ActionSlot::Item) {
                        c.cdMs = game->itemCooldownLeftMs(a.id, netMs);
                        c.cdTotalMs = game->itemCooldownTotalMs(a.id);
                    }
                    if (a.type == ActionSlot::Spell) {
                        c.icon = gameUi.shownSpellIcon(a.id);   // 6.99: Attack / Shoot show the weapon in hand
                        c.cdKey = a.id;
                    } else if (a.type == ActionSlot::PetCmd) {
                        c.icon = ui::assets().namedIcon(petCmdIcon(a.id));
                    } else if (a.type == ActionSlot::PetSpell) {
                        c.icon = ui::assets().spellIcon(a.id);
                        c.cdKey = a.id | 0x40000000u;
                    } else {
                        const w3n::ItemInfo* info = game->itemInfoIfKnown(a.id);
                        if (info) c.icon = ui::assets().itemIcon(info->displayId);
                        c.cdKey = a.id | 0x80000000u;
                        size_t x = c.name.rfind(" x");
                        if (x != std::string::npos) { c.count = (uint32_t)atoi(c.name.c_str() + x + 2); c.name.resize(x); }
                    }
                    c.active = a.type == ActionSlot::Spell && ((game->cast.active && game->cast.spell == a.id) ||
                                                              (a.id == w3n::kSpellAttack && game->attackWanted()));
                    if (a.type == ActionSlot::PetCmd) c.active = petCmdActive(*game, a.id);   // the pet's current order is lit
                    if (a.type == ActionSlot::PetSpell) c.active = game->petAutocast(a.id);
                }
                {   // UI stage 12: running cooldowns (3 s and more) of actions bound elsewhere - other sets, other pages
                    hi.cooldowns.clear();
                    std::vector<uint32_t> keys;
                    for (int b = 0; b < 8; ++b) if (pv.cells[b].cdKey) keys.push_back(pv.cells[b].cdKey);
                    for (int pg = 0; pg < ActionLayout::kPages; ++pg)
                        for (int slot = 0; slot < kPadSlots; ++slot) {
                            const ActionSlot& a = bars.atPage(pg, slot);
                            if (a.type == ActionSlot::Empty || a.type > ActionSlot::Item) continue;
                            const uint32_t key = a.type == ActionSlot::Spell ? a.id : (a.id | 0x80000000u);
                            if (std::find(keys.begin(), keys.end(), key) != keys.end()) continue;
                            keys.push_back(key);
                            HudCooldown hc;
                            if (a.type == ActionSlot::Spell) {
                                hc.ms = game->cooldownLeftMs(a.id, netMs);
                                hc.totalMs = game->cooldownTotalMs(a.id);
                                hc.icon = gameUi.shownSpellIcon(a.id);
                                hc.name = game->spellNames.name(a.id);
                            } else {
                                hc.ms = game->itemCooldownLeftMs(a.id, netMs);
                                hc.totalMs = game->itemCooldownTotalMs(a.id);
                                if (const w3n::ItemInfo* info = game->itemInfoIfKnown(a.id)) { hc.icon = ui::assets().itemIcon(info->displayId); hc.name = info->name; }
                            }
                            if (hc.ms >= 3000) hi.cooldowns.push_back(hc);
                        }
                    std::sort(hi.cooldowns.begin(), hi.cooldowns.end(), [](const HudCooldown& x, const HudCooldown& y) { return x.ms < y.ms; });
                    if (hi.cooldowns.size() > 6) hi.cooldowns.resize(6);
                }
                if (game->life() == w3n::Life::Alive && !game->lootWindow.open && !game->gossip.open && !game->vendor.open &&
                    !game->questDialog.open())
                    pv.soft = game->softInteract(pl, charYaw, netMs, &pv.softVerb);
            }
            hi.pad = &pv;
            hi.old3ds = padCfg.scheme == PadScheme::Old3DS;   // 7.21: the control hints follow the scheme
            hi.interactKey = hi.old3ds ? "A" : "Y";
            hi.questTracker = padCfg.questTracker;
            hi.followed = &gameUi.followedQuests();   // 6.63
            hi.dim = padCfg.dimHud;
            hi.chatBubbles = padCfg.chatBubbles;   // 6.67
            hi.selfVisible = !walk || camDist >= 0.8f;   // 6.89: our own bubble over our head, or at the top in first person
            hi.showStats = padCfg.showStats;
            hi.fps = fps;
            hi.pingMs = g_login.latencyMs();
            hi.fading = (int)fc.fading;
            hi.drawDistYd = autoDetail.level() > 0 ? (int)lroundf(cam.drawDist) : 0;   // 6.72: shown with the FPS while trimmed
            hi.detailPct = (int)lroundf(100.0f * (1.0f - autoDetail.level()));   // stage 6.12: the last frame's (fc is reset after the HUD is built)
            if (uiOut.placing) {   // UI stage 10: how to cast the ground spell
                static std::string placeHint;
                placeHint = uiOut.placeName;
                hi.placeHint = placeHint.c_str();
            }
            hi.zoneAlpha = g_zoneBanner.alpha(netMs);
            hi.zoneBig = g_zoneBanner.big().c_str();
            hi.zoneSmall = g_zoneBanner.small().c_str();
            hi.charSheet = gameUi.charSheetOpen(*game);   // UI stage 14: the Equipment tab = the character window up here
            if (hi.charSheet) hi.doll = portrait::doll(game->selfGuid());
            hi.portrait[0] = portrait::image(0, game->selfGuid());
            hi.portrait[1] = portrait::image(1, game->target());
            hudBuildGame(hud, hi);
        } else {
            hud.clear();
        }
        portal.build(hud, kHudW, kHudH);
        perf::lap(perf::kHud);
        perf::mark("touch screen list");

        // --- the touch screen's draw list (game page: GPU; login / debug pages: the console)
        bool bottomDirty = uiPagesArrived();   // (stage 6.2: an icon page read in the background came in: draw it)
        if (loginUi) {   // the login screens' touch screen, when it changed
            bottomDirty = bottomDirty || !bottomGpu || g_login.glueRevision() != glueRevShown;
            glueRevShown = g_login.glueRevision();
            bottomGpu = true;
        } else if (g_login.online() && gameUi.gamePage()) {
            uiIn.pos = pl;
            uiIn.nowMs = g_login.sessionMs();
            bottomDirty = gameUi.draw(g_login.game(), uiIn, fps, g_login.latencyMs()) || !bottomGpu || bottomDirty;
            bottomGpu = true;
        } else {
            bottomDirty = false;   // the console's pages (debug, offline): never the GPU's list over them
            if (bottomGpu) {
                bottomGpu = false;
                consoleClear();
            }
        }

        perf::lap(perf::kTouch);
        perf::mark("liquid / glue");
        // --- under a liquid's surface? (stage 5.26: fog in the water's colour, short sight)
        {
            LiquidHere lc;
            rs.underwater = streamerLiquidAt(cam.pos[0], cam.pos[1], cam.pos[2], &lc) && cam.pos[2] < lc.level - 0.05f;
            if (rs.underwater) {
                memcpy(rs.waterFog, lc.look.fog, 3);
                rs.waterFogEnd = lc.look.fogEnd;
            }
        }
        // --- 6.62: the spirit world: the sky and the fog go grey while we are a ghost (a little for the body before the spirit is released)
        float ghostAmt = 0.0f;
        if (online && !loginUi) {
            const w3n::Life lf = game->life();
            ghostAmt = lf == w3n::Life::Ghost ? 1.0f : lf == w3n::Life::Dead ? 0.35f : 0.0f;
        }
        rendererSetGhostFog(padCfg.ghostFog);   // 6.80
        rendererSetGhost(ghostAmt);
        // --- 6.60: the sky's and the fog's colours for this place and the SERVER's time of day (sky.txt from w3dconv; without it the
        // fixed sky stays). A few times a second: the dome is coloured again only when a colour moved.
        {
            static sky::SkyTable skyTab;
            static bool skyOpened = false;
            static uint32_t skyNextMs = 0, skyMap = 0xFFFFFFFFu;
            static float skyHourShown = -2.0f;
            static uint32_t skyBoxId = 0;
            static Model* skyBoxModel = nullptr;
            const uint32_t nowS = streamerNowMs();
            if (online && !loginUi && !rs.underwater && (int32_t)(nowS - skyNextMs) >= 0) {
                skyNextMs = nowS + 500;
                if (!skyOpened) {
                    skyOpened = true;
                    const bool ok = skyTab.open("sdmc:/3ds/w3dproto/sky.txt");
                    perf::event("sky: %s", ok ? "sky.txt found" : "no sky.txt (the fixed sky; run w3dconv again)");
                }
                {   // 6.61: the sun and the moon follow the same hour whether or not there is a sky.txt
                    float h = padCfg.skyHour >= 0.0f ? padCfg.skyHour : game->gameHour(netMs);
                    if (h < 0.0f) h = 12.0f;
                    const sky::Body sn = sky::sun(h), mn = sky::moon(h);
                    rendererSetCelestial(sn.dir, sn.strength * (1.0f - 0.85f * ghostAmt), mn.dir, mn.strength * (1.0f - 0.5f * ghostAmt));
                }
                if (skyTab.opened()) {
                    if (game->mapId() != skyMap) {
                        skyMap = game->mapId();
                        const bool ok = skyTab.setMap(skyMap);
                        perf::event("sky: map %lu, %lu light volumes%s", (unsigned long)skyMap, (unsigned long)skyTab.volumes(),
                                    ok ? "" : " (none: the fixed sky)");
                    }
                    {   // 6.61: the sky model of the place (SKYB in the pool), kept acquired while it is the one in use
                        const uint32_t want = skyTab.skyboxAt(cam.pos[0], cam.pos[1]);
                        if (want != skyBoxId) {
                            rendererSetSkyModel(nullptr);
                            if (skyBoxModel) streamerReleaseItemModel(skyBoxModel);
                            skyBoxModel = nullptr;
                            skyBoxId = want;
                            W3dSkybox e{};
                            if (want && streamerReadEntry(W3D_ENTRY_SKYBOX, want, &e, sizeof e) && e.modelId) skyBoxModel = streamerAcquireItemModel(e.modelId);
                            perf::event("sky: model %lu %s", (unsigned long)want, skyBoxModel ? "(read)" : want ? "(not in the pack)" : "(none)");
                        }
                        rendererSetSkyModel(skyBoxModel);
                    }
                    float hour = padCfg.skyHour >= 0.0f ? padCfg.skyHour : game->gameHour(netMs);
                    const bool serverClock = hour >= 0.0f;
                    if (!serverClock) hour = 12.0f;   // the server has not said yet
                    sky::Colors sc;
                    if (skyTab.colors(cam.pos[0], cam.pos[1], hour, &sc)) {
                        rendererSetSky(&sc.top.r, &sc.mid.r, &sc.band1.r, &sc.band2.r, &sc.fog.r);
                        if (std::fabs(hour - skyHourShown) > 1.0f || skyHourShown < -1.0f) {
                            skyHourShown = hour;
                            perf::event("sky: hour %.1f (%s)", hour, padCfg.skyHour >= 0.0f ? "pad.txt skyhour" : serverClock ? "server clock" : "no server clock yet");
                        }
                    }
                }
            }
        }
        // --- the login screens' scene (stage 5.29): the backdrop of the screen (the Dark Portal, a racial home) seen through
        // its own camera; on the character screens the character stands on the scene's mark, framed like WoWee's preview
        // (the scene camera's direction, the distance from the character's height), turned with L / R
        Camera glueCam;
        float glueFov = 50.0f, glueNear = 0.3f, glueFar = 600.0f;
        bool glueScene = false;
        glueModels.clear();
        glueCreatures.clear();
        if (loginUi) {
            perf::mark("glue: scene setup");
            const LoginFlow::Scene sc = g_login.scene();
            glueStage.set(sc.id);
            // a pack without the scenes (older conversions): the character alone, on the clear colour, seen from the front
            static const W3dGlueScene kBare = {0, {3.0f, 0.0f, 1.2f}, {0.0f, 0.0f, 1.0f}, 0.0f, 0.3f, 100.0f, {0, 0, 0},
                                               W3D_GLUE_HAS_CAMERA | W3D_GLUE_HAS_STAND, 2.0f, {0, 0, 0}};
            const bool bare = !glueStage.have && sc.character;
            if (glueStage.ready() || bare) {
                const W3dGlueScene& g = bare ? kBare : glueStage.g;
                if (!bare) {
                    SceneModel smod;
                    smod.model = glueStage.model;
                    glueModels.push_back(smod);
                }
                float dir[3] = {1, 0, 0.15f};   // from the target towards the camera
                if (g.flags & W3D_GLUE_HAS_CAMERA)
                    for (int k = 0; k < 3; ++k) dir[k] = g.camPos[k] - g.camTarget[k];
                float dl = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
                if (dl < 1e-3f) { dir[0] = 1; dir[1] = 0; dir[2] = 0; dl = 1; }
                for (float& d : dir) d /= dl;
                // the M2 camera's field of view is diagonal: the vertical one of a 400x240 screen
                if (g.fov > 0.2f && g.fov < 2.8f)
                    glueFov = 2.0f * atanf(tanf(g.fov * 0.5f) * 240.0f / 466.5f) * 180.0f / 3.14159265f;
                glueFov = std::clamp(glueFov, 25.0f, 75.0f);
                float eyePos[3], target[3];
                if (!sc.character) {   // the login screen: the artist's own camera
                    for (int k = 0; k < 3; ++k) { eyePos[k] = g.camPos[k]; target[k] = g.camTarget[k]; }
                    glueFar = std::max(600.0f, g.radius * 2.5f);
                } else {
                    const glue::RaceInfo* ri = glue::race(sc.look.race);
                    float height = ri ? ri->height[sc.look.sex & 1] : 1.9f;
                    float yaw = atan2f(dir[1], dir[0]) + sc.yaw;   // facing the camera, plus the player's turn
                    CreatureSeen c;
                    c.guid = 0xFFFF000000000001ull;
                    c.look = w3d_look_key(&sc.look);
                    c.lookParts = sc.look;
                    memcpy(c.pos, g.stand, sizeof c.pos);
                    c.yaw = yaw;
                    memcpy(c.equip, sc.equip, sizeof c.equip);
                    memcpy(c.equipInv, sc.equipInv, sizeof c.equipInv);
                    glueSeen.assign(1, c);
                    perf::mark("glue: character view");
                    glueView.update(glueSeen, (uint32_t)(ticksToMs(frameStart - startTick)), glueCreatures);
                    if (!glueCreatures.empty() && glueCreatures[0].disp && glueCreatures[0].disp->ready()) {
                        const W3dCreatureHeader* h = glueCreatures[0].disp->model->h;
                        const float sh = (h->bmax[2] - h->bmin[2]) * glueCreatures[0].disp->d.scale;
                        if (sh > 0.3f && sh < 6.0f) height = sh;
                    }
                    const float tanV = tanf(glueFov * 0.5f * 3.14159265f / 180.0f);
                    const float dist = (height * 1.3f * 0.5f) / tanV;
                    // the character list takes the right of the screen: the character stands left of the middle
                    const float shift = g_login.phase() == LoginFlow::Phase::CharCreate ? 0.0f : 0.33f;
                    const float right[3] = {-dir[1], dir[0], 0};   // the camera's right: forward (-dir) x up
                    const float hw = dist * tanV * 400.0f / 240.0f;  // half the visible width at the character
                    for (int k = 0; k < 3; ++k) {
                        target[k] = g.stand[k] + (k == 2 ? height * 0.52f : 0.0f) + right[k] * shift * hw;
                        eyePos[k] = target[k] + dir[k] * dist;
                    }
                    glueNear = std::max(0.2f, dist * 0.08f);
                    glueFar = std::max(400.0f, g.radius * 2.5f);
                }
                float f[3] = {target[0] - eyePos[0], target[1] - eyePos[1], target[2] - eyePos[2]};
                const float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
                if (fl > 1e-4f) {
                    memcpy(glueCam.pos, eyePos, sizeof glueCam.pos);
                    glueCam.yaw = atan2f(f[1], f[0]);
                    glueCam.pitch = asinf(std::clamp(f[2] / fl, -1.0f, 1.0f));
                    glueCam.drawDist = glueFar;
                    glueScene = true;
                }
            }
            g_login.setSceneDrawn(glueScene);
        }

        // --- stream, then draw (stage 5.30: reads in front of the camera first; under a loading screen textures may take
        // most of the frame)
        perf::lap(perf::kGlue);
        perf::mark("streamerUpdate");
        streamerSetView(cam.yaw);
        streamerSetBoost(loadingWorld || portal.active() || (cinPlay.s && netMs - cinPlay.startMs < 4000));   // 7.10: the intro's first place
        streamerSetWorldWanted(!loginUi || loadingWorld);   // 6.37: the login screens read nothing of the world
        float streamDist = cam.drawDist;
        {   // 6.72: the automatic draw distance (autodetail.hpp): aims at the pacer's frame time (30 FPS with the pacer off); the
            // streamer keeps the chosen distance, the renderer gets the shortened one (fog, buildings, ground; doodads below)
            const float chosen = kDrawDists[distIdx];
            const bool on = padCfg.autoDetail && !loginUi && !bench.running && !g_gpuTest.running && !loadingWorld && !portal.active();
            const float target = pacer.active() ? (float)pacer.interval() * FramePacer::kPeriodMs : 2.0f * FramePacer::kPeriodMs;
            const float cost = pacer.active() ? pacer.busyMs() : frameMs;
            const bool wasTrimming = autoDetail.level() > 0;
            autoDetail.update(cost, target, on);
            const float want = on ? std::max(std::min(chosen, 120.0f), chosen * autoDetail.distMul()) : chosen;
            if (std::fabs(want - cam.drawDist) > 0.5f || (want == chosen && cam.drawDist != chosen)) {
                cam.drawDist = want;
                rendererSetProjection(cam.drawDist);
            }
            if (wasTrimming != (autoDetail.level() > 0))
                perf::event("auto detail: %s (frame %.1f ms against %.1f)", autoDetail.level() > 0 ? "trimming starts" : "full detail again", autoDetail.cost(), target);
            streamDist = chosen;
        }
        streamerUpdate(cam.pos, streamDist, true);   // (texture uploads: below, inside the frame)
        if (!camPlaced && !loginUi && !walk) {   // 6.37: the offline flight starts 25 yd over the ground, once that tile is in
            float gz0 = 0;
            if (streamerGroundHeight(cam.pos[0], cam.pos[1], &gz0)) {
                cam.pos[2] = gz0 + 25.0f;
                camPlaced = true;
                g_report.firstFrameMs = ticksToMs(svcGetSystemTick() - t0);
            }
        }
        fc = FrameCounters();
        for (int k = 0; k < 4; ++k) fc.gameSplitMs[k] = online ? gameSplit[k] : 0.0;   // 7.05 (measured before the reset)
        perf::lap(perf::kStream);
        // Stage 6.4: what is visible, decided while the GPU still draws the previous frame (before the wait below)
        perf::mark("rendererPrepare");
        float gtRangeMul = 1.0f;   // 6.51: the GPU test's doodad distance phase
        {   // 6.46: the GPU test - start / stop, this phase's switches
            GpuTest& gt = g_gpuTest;
            if (gameUiTakeGpuTest()) {
                if (gt.running) {
                    gt.running = false;
                    perf::event("GPU test stopped by the player");
                    if (game) game->notice("GPU test stopped", netMs);
                } else if (online && !loginUi) {
                    const bool keepDood = rs.doodads, keepCre = rs.creatures, keepFog = rs.fog;
                    const int keepLod = rs.forceLod, keepFx = rs.effects;
                    gt = GpuTest();
                    gt.running = true;
                    gt.phaseStart = frameStart;
                    memcpy(gt.cam0, cam.pos, sizeof gt.cam0);
                    gt.yaw0 = cam.yaw;
                    gt.baseDoodads = keepDood; gt.baseCreatures = keepCre; gt.baseFog = keepFog; gt.baseLod = keepLod; gt.baseEffects = keepFx;
                    perf::event("GPU test started: %d phases, %.0f s, top screen %s, draw distance %.0f", kGpuTestCount, gtTotalSec(),
                                topModeNow == 1 ? "800x240" : "400x240", cam.drawDist);
                    if (game) { char gm[64]; snprintf(gm, sizeof gm, "GPU test: stand still for %d s (results: gputest.txt)", (int)(gtTotalSec() + 0.5f)); game->notice(gm, netMs); }
                }
            }
            if (gt.running && (!online || loginUi)) gt.running = false;
            // restore what the test changed, then this phase's switches
            rs.gpuTestOff = 0;
            if (gt.running || gt.phase > 0) {
                rs.doodads = gt.baseDoodads; rs.creatures = gt.baseCreatures; rs.fog = gt.baseFog;
                rs.forceLod = gt.baseLod; rs.effects = gt.baseEffects;
                if (!gt.running) gt.phase = 0;
            }
            if (gt.running) {
                const float tPh = (float)ticksToMs(frameStart - gt.phaseStart) / 1000.0f;
                if (tPh >= gtSettle(gt.phase) + kGtMeasure) {
                    const GpuTest::Acc& a = gt.acc[gt.phase];
                    const double n = a.n ? a.n : 1;
                    perf::event("GPU test %2d %-36s GPU %5.2f ms  frame %5.2f  CPU %5.2f  draws %5.0f  tris %6.0f (VRAM %6.0f)%s", gt.phase,
                                kGpuTestPhases[gt.phase].name, a.gpu / n, a.frame / n, a.cpu / n, a.draws / n, a.tris / n, a.vramTris / n,
                                a.moved ? "  (moved!)" : "");
                    if (kGpuTestPhases[gt.phase].vram) {   // 6.52
                        gt.vram = streamerGtVramStats();
                        perf::event("GPU test VRAM: reserve %lu KB (textures moved out %lu KB), %lu buffers %lu KB copied, %lu did not fit",
                                    (unsigned long)(gt.vram.reserveBytes / 1024), (unsigned long)(gt.vram.movedTexBytes / 1024),
                                    (unsigned long)gt.vram.buffers, (unsigned long)(gt.vram.bytesUsed / 1024), (unsigned long)gt.vram.misses);
                    }
                    ++gt.phase;
                    gt.phaseStart = frameStart;
                    if (gt.phase >= kGpuTestCount) {   // done: the table
                        gt.running = false;
                        char path[96];
                        snprintf(path, sizeof path, "%s/gputest.txt", kOutDir);
                        if (FILE* f = fopen(path, "w")) {
                            const GpuTest::Acc& b = gt.acc[0];
                            const double bg = b.n ? b.gpu / b.n : 0;
                            fprintf(f, "GPU test (6.46): top screen %s, draw distance %.0f, at %.1f %.1f %.1f map %lu, camera yaw %.0f pitch %.0f deg\n",
                                    topModeNow == 1 ? "800x240" : "400x240", cam.drawDist, gt.cam0[0], gt.cam0[1], gt.cam0[2], (unsigned long)curMap,
                                    cam.yaw * 57.29578f, cam.pitch * 57.29578f);   // (6.48: two runs compare only with the same view)
                            fprintf(f, "GPU ms = what the GPU needs a frame (C3D drawing time + the early kick's lead); saved = baseline - this\n\n");
                            fprintf(f, "%-40s %8s %8s %8s %8s %7s %8s %8s\n", "phase", "GPU ms", "saved", "frame", "CPU", "draws", "tris", "VRAM tri");
                            for (int k = 0; k < kGpuTestCount; ++k) {
                                const GpuTest::Acc& a = gt.acc[k];
                                const double n = a.n ? a.n : 1;
                                fprintf(f, "%-40s %8.2f %8.2f %8.2f %8.2f %7.0f %8.0f %8.0f%s\n", kGpuTestPhases[k].name, a.gpu / n, bg - a.gpu / n,
                                        a.frame / n, a.cpu / n, a.draws / n, a.tris / n, a.vramTris / n, a.moved ? "  (camera moved: not comparable)" : "");
                            }
                            {   // 6.52: the two VRAM phases against each other
                                const GpuTest::Acc* c = nullptr; const GpuTest::Acc* v = nullptr;
                                for (int k = 0; k < kGpuTestCount; ++k) {
                                    if (kGpuTestPhases[k].vram == 1) c = &gt.acc[k];
                                    if (kGpuTestPhases[k].vram == 2) v = &gt.acc[k];
                                }
                                if (c && v && c->n && v->n) {
                                    const double gc = c->gpu / c->n, gv = v->gpu / v->n, tv = v->tris / v->n, vt = v->vramTris / v->n;
                                    fprintf(f, "\nVRAM vertices (6.52): GPU %.2f -> %.2f ms (%+.2f) with %.0f of %.0f triangles (%.0f%%) drawn from VRAM\n",
                                            gc, gv, gv - gc, vt, tv, tv > 0 ? 100.0 * vt / tv : 0.0);
                                    fprintf(f, "  reserve %lu KB (textures moved out for it %lu KB), %lu buffers %lu KB copied, %lu did not fit\n",
                                            (unsigned long)(gt.vram.reserveBytes / 1024), (unsigned long)(gt.vram.movedTexBytes / 1024),
                                            (unsigned long)gt.vram.buffers, (unsigned long)(gt.vram.bytesUsed / 1024), (unsigned long)gt.vram.misses);
                                    fprintf(f, "  the control phase vs the baseline: %+.2f ms - what the textures moved out cost\n", gc - bg);
                                }
                            }
                            fclose(f);
                        }
                        perf::event("GPU test finished (gputest.txt)");
                        if (game) game->notice("GPU test finished: gputest.txt", netMs);
                    }
                }
            }
            if (gt.running) {
                const GpuTestPhase& ph = kGpuTestPhases[gt.phase];
                rs.gpuTestOff = ph.off;
                if (ph.doodads >= 0) rs.doodads = ph.doodads != 0;
                if (ph.creatures >= 0) rs.creatures = ph.creatures != 0;
                if (ph.fog >= 0) rs.fog = ph.fog != 0;
                if (ph.forceLod >= 0) rs.forceLod = ph.forceLod;
                if (ph.effects >= 0) rs.effects = ph.effects;
                if (ph.rangeMul > 0) gtRangeMul = ph.rangeMul;
            }
            streamerGtVram(gt.running ? kGpuTestPhases[gt.phase].vram : 0);   // 6.52 (outside a frame: the eviction waits for the GPU)
        }
        {   // 6.51: the doodad distance: pad.txt, less in the wide mode, the debug key's near / normal / far, the GPU test's phase
            static const float kDetailMul[3] = {25.0f / 45.0f, 1.0f, 80.0f / 45.0f};
            rs.doodadRange = padCfg.doodadRange * (topModeNow == 1 ? padCfg.doodadWide : 1.0f) * kDetailMul[detailIdx] * gtRangeMul;
            // 6.72: shortened in heavy scenes, but not under the PVS file's limit when it held before (the PVS would switch off)
            const float trimmed = rs.doodadRange * autoDetail.doodadMul(), occ = pvs::occRange();
            rs.doodadRange = (occ > 0 && rs.doodadRange >= occ) ? std::max(trimmed, occ) : trimmed;
        }
        rs.fadeIn = padCfg.fadeIn;   // stage 6.11
        rs.staticBatch = padCfg.staticBatch;   // 6.44
        rs.interiorFar = padCfg.interiorFar && !(rs.gpuTestOff & kGtInteriorNear);   // 6.56
        rs.dbgBldg = padCfg.dbgBldg;   // 6.57e
        rs.lodPixels = padCfg.lodPixels;       // 6.47
        rs.wide = topModeNow == 1;
        rs.nowMs = streamerNowMs();
        {   // 6.54: the PVS of the camera's cell (pad.txt 'pvs'; the GPU test's "PVS off" phase)
            const pvs::FrameInfo pf = pvs::frame(cam.pos, cam.drawDist, streamerReadyTiles(),
                                                 padCfg.pvs && !(rs.gpuTestOff & kGtPvsOff) && !loginUi, rs);
            fc.pvsOn = pf.on ? 1 : 0;
            fc.pvsRead = pf.read ? 1 : 0;   // (pvsBldg / pvsFar: counted by the renderer)
        }
        {   // 6.57: the horizon (pad.txt 'hlod': the switch distance; the GPU test's "horizon meshes off" phase) - after the PVS (its stamps)
            const float reach = std::max(cam.drawDist, kHorizons[std::clamp(padCfg.horizon, 0, 2)]);
            const float sw = (loginUi || (rs.gpuTestOff & kGtHlodOff)) ? 0.0f : (float)padCfg.hlod;
            const hlod::FrameInfo hf = hlod::frame(cam.pos, reach, sw, streamerReadyTiles(), rs);
            fc.hlodBlocks = hf.blocks; fc.hlodHidden = hf.hidden; fc.hlodTris = hf.tris; fc.hlodTiles = hf.tiles; fc.hlodKB = hf.bytes / 1024;
        }
        {   // 6.42: the character's room (a yard above the feet) seeds the portal walk too
            const float viewer[3] = {pl[0], pl[1], pl[2] + 1.0f};
            rendererSetViewer(loginUi ? nullptr : viewer);
        }
        if (!loginUi) rendererPrepare(cam, rs, fc, &spellModels, &creatures);
        perf::mark("C3D_FrameBegin (waiting for the GPU)");
        perf::lap(perf::kPrepare);
        u64 beforeWait = svcGetSystemTick();
        // Stage 6.4: C3D_FRAME_SYNCDRAW waits for a vertical blank before every frame: a frame of 18-20 ms of work then
        // took 33.3 ms (perf log: p50 exactly 33.4 ms for seconds, 30 FPS). Without it only the GPU is waited for; a frame
        // shorter than ~16 ms still waits for the blank (no more than 60 FPS: the screen would get two frames between blanks).
        static u64 lastBegin = 0;
        if (pacer.active()) {
            // 6.71: the frame pacer - begin on a vertical blank, a fixed number of blanks after the last frame began (pacer.hpp)
            const u64 t0 = svcGetSystemTick();
            const float busy = pacedAt ? (float)ticksToMs(t0 - pacedAt) : 0.0f;
            int k = 0;
            u64 t = t0;
            for (int guard = 0; guard < 8; ++guard) {
                gspWaitForVBlank();
                t = svcGetSystemTick();
                k = pacedAt ? (int)lroundf((float)ticksToMs(t - pacedAt) / FramePacer::kPeriodMs) : pacer.interval();
                if (k >= pacer.interval()) break;
            }
            if (pacedAt && pacer.frameDone(k, busy, padCfg.autoDetail && autoDetail.canTrim()))
                perf::event("frame pacer: %s (%.1f ms of work before the wait)", pacer.blanks() == 1 ? "60 FPS" : "30 FPS", busy);
            pacedAt = t;
        } else {
            pacedAt = 0;
            if (padCfg.vsync || (lastBegin && ticksToMs(svcGetSystemTick() - lastBegin) < 15.5)) C3D_FrameSync();
        }
        // Stage 6.7: the wait for the GPU, watched. 6f/6g froze here (perf_stall.txt: "C3D_FrameBegin (waiting for the GPU)")
        // with the early GPU kick on. After 1 s the queue's state goes into the watchdog's mark (how many commands, how many
        // sent to the GPU, how many reported done, which kind is outstanding); after 2.5 s the missing "done" is faked once:
        // if the game goes on, the GPU had finished and an interrupt was lost (logged; the early kick is switched off for the
        // session); if not, the GPU itself hangs.
        {
            const u64 w0 = svcGetSystemTick();
            bool faked = false;
            static char stuck[200];
            while (!C3D_FrameBegin(C3D_FRAME_NONBLOCK)) {
                const double waited = ticksToMs(svcGetSystemTick() - w0);
                gxCmdQueue_s* q = rendererGxQueue();
                if (waited > 1000.0 && q) {
                    const unsigned le = q->lastEntry, ce = q->curEntry, ne = q->numEntries;
                    const unsigned kind = le < ne ? (q->entries[le].data[0] & 0xFF) : 0xFF;
                    static const char* kKind[6] = {"DMA", "command list", "memory fill", "display transfer", "texture copy", "cache flush"};
                    snprintf(stuck, sizeof stuck, "C3D_FrameBegin: GPU queue stuck %.1f s - %u commands, %u sent, %u done, waiting on %s%s", waited / 1000.0,
                             ne, ce, le, kind < 6 ? kKind[kind] : "?", faked ? " (a done was faked: no effect)" : "");
                    perf::mark(stuck);
                    if (waited > 2500.0 && !faked && le < ce) {
                        faked = true;
                        perf::event("%s - faking its done once (early GPU kick %s)", stuck, rs.gpuKick ? "ON" : "off");
                        gxCmdQueueInterrupt(kind == 1 ? GSPGPU_EVENT_P3D : kind == 2 ? GSPGPU_EVENT_PSC0 : GSPGPU_EVENT_PPF);
                    }
                }
                gspWaitForAnyEvent();
            }
            if (faked) {
                perf::event("GPU queue moved again after the faked done: a lost interrupt, not a hung GPU; early GPU kick off for this session");
                g_kickBroken = true;
            }
        }
        crashCheckCmdBuf();   // 6.31
        lastBegin = svcGetSystemTick();
        u64 afterWait = svcGetSystemTick();
        perf::lap(perf::kWait);
        // Stage 6: players' bodies and texture uploads inside the frame - the GX copies queue ahead of this frame's drawing
        // instead of each waiting for the GPU to finish the previous frame (perf log: 15 ms a texture, 20 FPS while a
        // district's textures came in)
        perf::mark("texture uploads");
        streamerUploadTextures();
        perf::lap(perf::kStream);
        perf::mark("portraits");
        if (online && !loginUi && !bench.running) portrait::frame(portraitUnit, portraitGuid, netMs, fc);   // (its own targets)
        {   // UI stage 14: the figure of the character window (only while it is shown; nothing is drawn otherwise)
            static bool dollShown = false;
            const bool want = online && !loginUi && !bench.running && game && gameUi.charSheetOpen(*game);
            if (want) portrait::frameDoll(portraitUnit[0], portraitGuid[0], 0.0f, netMs, fc);
            else if (dollShown) portrait::dollForget();
            dollShown = want;
        }
        perf::lap(perf::kPortrait);
        {
            C3D_RenderTarget* left = topModeNow == 1 ? topWide : top;   // wide: the 400-wide HUD layout is stretched x2 (pixels are half as wide)
            const float slider = topModeNow == 2 ? osGet3DSliderState() : 0.0f;
            const bool stereo = slider > 0.02f && topRight;
            const float iod = slider * 0.30f;   // yards (6.27: stronger, was 0.12); the zero-parallax plane is 5 yd away (render.cpp)
            rs.gpuKick = padCfg.gpuKick && !stereo && !g_kickBroken;   // stage 6.3 (two eyes share the passes' buffers: no early kick)
            // 7.27: FSR-lite. The scene goes into fsrScene's smaller texture and is upscaled to the top screen before the HUD,
            // so the UI stays at 400/800x240. The wide mode doubles the internal width (see fsrUpdate), the 3D mode keeps it.
            const bool fsrOn = padCfg.fsr > 0 && fsrScene::ready();
            const int fsrOutW = topModeNow == 1 ? 800 : 400;
            const u32 clearRgba = loginUi ? 0x05080CFF : rendererClearColor(rs);
            rendererSetOffscreen(fsrOn);   // 7.27: the scene texture is landscape; the screen target is sideways (no tilt)
            for (int eye = 0; eye < (stereo ? 2 : 1); ++eye) {
                C3D_RenderTarget* t = eye == 0 ? left : topRight;
                if (!t) continue;   // (6.49b: no top target after a failed mode switch)
                if (stereo) rendererSetEye(eye == 0 ? -iod : iod);
                if (fsrOn) {   // RGBA8 scene target: the colour is used as it is (no RGB8 shift)
                    C3D_RenderTargetClear(fsrScene::target(), C3D_CLEAR_ALL, clearRgba, 0);
                    fsrScene::beginPass();
                } else {
                    C3D_RenderTargetClear(t, C3D_CLEAR_ALL, topClearColor(clearRgba), 0);
                    C3D_FrameDrawOn(t);
                }
                if (loginUi) {   // the login screens: their scene, then their frames
                    perf::mark("glue: scene draw");
                    if (glueScene) rendererDrawScene(glueCam, glueFov, glueNear, glueFar, glueModels, &glueCreatures, fc);
                    if (fsrOn) {
                        C3D_FrameDrawOn(t);
                        fsrScene::upscale(t, fsrOutW, kHudH, padCfg.fsr == 1);
                    }
                    perf::lap(perf::kWorld);
                    perf::mark("glue: top screen UI");
                    uiDraw(g_login.glueTop(), kHudW);
                } else {
                    perf::mark("rendererDraw");
                    rendererDraw(fsrOn ? fsrScene::target() : t, cam, rs, fc, &markers, &creatures, &spellModels);
                    if (fsrOn) {
                        perf::mark("FSR upscale");
                        C3D_FrameDrawOn(t);
                        fsrScene::upscale(t, fsrOutW, kHudH, padCfg.fsr == 1);
                    }
                    perf::mark("HUD draw");
                    perf::lap(perf::kWorld);
                    if (cinPlay.s) {   // 7.04: no HUD over the intro, only how to skip it
                        cineHud.clear();
                        cineHud.textRight(kHudW - 6, kHudH - 16, "A / B: skip", hudRgba(255, 255, 255, 170), true);
                        uiDraw(cineHud, kHudW);
                    } else {
                        uiDraw(hud, kHudW);
                    }
                }
                perf::lap(perf::kHudDraw);
            }
            if (stereo) rendererSetEye(0);
            rendererEndFrame();   // stage 6.4: the prepared visibility goes (every eye has used it)
        }
        perf::mark("touch screen draw");
        if (bottomDirty && bottomT) {   // the touch screen only when its list changed
            C3D_RenderTargetClear(bottomT, C3D_CLEAR_COLOR, 0x080B0EFF, 0);
            C3D_FrameDrawOn(bottomT);
            uiDraw(loginUi ? g_login.glueBottom() : gameUi.screen(), kTouchW);
        }
        perf::lap(perf::kTouchDraw);
        rendererBeforeFrameEnd(fc);   // stage 6.3: after an early kick the last list goes out at once - flush first
        perf::mark("C3D_FrameEnd");
        C3D_FrameEnd(fc.kicks ? GX_CMDLIST_FLUSH : 0);   // (stage 6.8: after a kick the last list must be flushed by GSP, see render.cpp)
        perf::mark("after the frame (UI pages, deferred frees, debug page)");
        uiEndFrame();
        perf::mark("after the frame: streamer (deferred frees)");
        streamerEndFrame();
        perf::mark("between frames");
        perf::lap(perf::kFlush);
        cpuMsLast = ticksToMs((beforeWait - frameStart) + (svcGetSystemTick() - afterWait));
        if (g_login.online() && !loadingWorld && dt > 0 && dt < 0.5f) {   // stage 5.32: FPS and effect costs for report.txt
            ++g_report.worldFrames;
            g_report.worldMs += dt * 1000.0;
            g_report.gpuMs += C3D_GetDrawingTime();
            g_report.slowFrames += dt > 0.0334f;
            if (fc.fxQuads) {
                ++g_report.fxFrames;
                g_report.fxMs += fc.fxMs;
                g_report.fxPeakMs = std::max(g_report.fxPeakMs, fc.fxMs);
                g_report.fxPeakQuads = std::max(g_report.fxPeakQuads, fc.fxQuads);
                g_report.fxPeakParticles = std::max(g_report.fxPeakParticles, fc.fxParticles);
            }
        }

        if (g_gpuTest.running) {   // 6.46: the GPU test - this frame into its phase (after the settling second)
            GpuTest& gt = g_gpuTest;
            const float tPh = (float)ticksToMs(frameStart - gt.phaseStart) / 1000.0f;
            const float dx = cam.pos[0] - gt.cam0[0], dy = cam.pos[1] - gt.cam0[1], dz = cam.pos[2] - gt.cam0[2];
            const bool movedNow = dx * dx + dy * dy + dz * dz > 0.25f || fabsf(cam.yaw - gt.yaw0) > 0.05f;
            if (gt.phase < kGpuTestCount && tPh >= gtSettle(gt.phase)) {
                GpuTest::Acc& a = gt.acc[gt.phase];
                a.vramTris += fc.vramTris;   // 6.52
                a.gpu += C3D_GetDrawingTime() + (fc.kicks ? fc.kickLeadMs : 0.0f);
                a.frame += frameMs;
                a.cpu += cpuMsLast;
                a.draws += fc.drawCalls;
                a.tris += fc.tris;
                ++a.n;
                a.moved |= movedNow;
            }
        }
        if (bench.running && ++bench.warmup > 3) {
            bench.frameMs.push_back(frameMs);
            bench.cpuMs.push_back((float)cpuMsLast);
            bench.gpuMs.push_back(C3D_GetDrawingTime());
            bench.maxTris = std::max(bench.maxTris, fc.tris);
            bench.maxDraws = std::max(bench.maxDraws, fc.drawCalls);
            if (!streamerTileReadyAt(cam.pos[0], cam.pos[1])) bench.missingGroundFrames++;
            bench.minLinearFree = std::min(bench.minLinearFree, (u32)linearSpaceFree());
        }

        // --- HUD (twice a second)
        ++fpsFrames;
        double windowMs = ticksToMs(svcGetSystemTick() - fpsStart);
        const bool gamePage = g_login.online() && gameUi.gamePage();
        if (windowMs >= 500.0 && !loginUi && gamePage) {   // keep the counters running
            fps = (float)(fpsFrames * 1000.0 / windowMs);
            wallUsShown = wallUs / (float)std::max<u32>(1, fpsFrames);
            wallUs = 0;
            fpsFrames = 0;
            fpsStart = svcGetSystemTick();
        } else if (windowMs >= 500.0 && !loginUi) {
            fps = (float)(fpsFrames * 1000.0 / windowMs);
            wallUsShown = wallUs / (float)std::max<u32>(1, fpsFrames);   // walls: microseconds per frame
            wallUs = 0;
            fpsFrames = 0;
            fpsStart = svcGetSystemTick();
            const StreamStats& s = streamerStats();
            int tx = (int)floorf(32.0f - cam.pos[1] / kTileSize), ty = (int)floorf(32.0f - cam.pos[0] / kTileSize);
            printf("\x1b[1;1Hw3dproto  stage 5: world          ");
            printf("\x1b[3;1HFPS %5.1f  CPU %5.2f  GPU %5.2f ms  ", fps, cpuMsLast, C3D_GetDrawingTime());
            printf("\x1b[4;1Htris %6lu draws %4lu binds %3lu     ", (unsigned long)fc.tris, (unsigned long)fc.drawCalls,
                   (unsigned long)fc.texBinds);
            printf("\x1b[5;1Hbatch %3lu wat %3lu dood %4lu bld %3lu ", (unsigned long)fc.visibleBatches,
                   (unsigned long)fc.waterBatches, (unsigned long)fc.visibleInstances, (unsigned long)fc.buildings);
            printf("\x1b[7;1Htile %d_%d  ready %d  loading %d  slots %d/%d  ", tx, ty, s.tilesReady, s.tilesLoading,
                   s.slotsUsed, s.slotsTotal);
            printf("\x1b[8;1Hjobs %3d uploads %3d (%.1f ms) core %d  ", s.jobsQueued, s.uploadsPending,
                   s.uploadMsLastFrame, s.workerCore);
            printf("\x1b[9;1Hloads %lu grd %4.0f full %5.0f wait %3d ", (unsigned long)s.tileLoads, s.lastTileMs,
                   s.lastTileFullMs, s.modelsWaiting);
            printf("\x1b[10;1Hmodels %3d tex %3d crt %2lu/%2d %4.1fms ", s.models, s.textures,
                   (unsigned long)fc.creatures, creatureView.ready(), fc.poseMs);
            printf("\x1b[11;1HVRAM tex %4lu KB  geom %5lu KB      ", (unsigned long)(s.texVram / 1024),
                   (unsigned long)(s.geomBytes / 1024));
            printf("\x1b[12;1Hlinear free %6lu KB  VRAM free %5lu KB ", (unsigned long)(linearSpaceFree() / 1024),
                   (unsigned long)(vramSpaceFree() / 1024));
            printf("\x1b[6;1Hterrain LOD 0/1/2: %3lu/%3lu/%3lu batches  ", (unsigned long)fc.lodBatches[0],
                   (unsigned long)fc.lodBatches[1], (unsigned long)fc.lodBatches[2]);
            printf("\x1b[13;1Hwalls %-7s %4.0fus coll %4luKB%s     ", walk ? (wallHit ? "CONTACT" : "clear") : "off",
                   wallUsShown, (unsigned long)(s.collBytes / 1024), s.collFailed ? " NOMEM" : "");
            static const char* kDetail[3] = {"near", "norm", "far"};
            printf("\x1b[14;1H%s dist %3.0f doodads %-3s %-4s fog %-3s  ",
                   walk ? (g_login.online() && g_login.game().mover.swimming() ? "SWIM " : onFloor ? "FLOOR" : "WALK ") : "FLY  ", cam.drawDist,
                   rs.doodads ? "on" : "off", kDetail[detailIdx], rs.fog ? "on" : "off");
            printf("\x1b[15;1Hfx %3lu prt %3lu glow %3lu %4.1fms sp %2lu ", (unsigned long)fc.fxQuads, (unsigned long)fc.fxParticles,
                   (unsigned long)fc.fxGlows, fc.fxMs, (unsigned long)spellView.active());
            if (spellView.logCount()) {   // 5.35b: the last spell event and what became of it
                static const char* kRes[7] = {"no table", "no visual", "fail", "no caster", "too far", "STARTED", "nothing"};
                const SpellView::EvLog* l = spellView.log(spellView.logCount() - 1);
                printf("\x1b[16;1Hspell %-6lu %s %-5s %3.0fyd %-10s    ", (unsigned long)l->spell, l->self ? "me" : "ot",
                       l->kind == 0 ? "start" : l->kind == 1 ? "go" : "fail", l->dist, kRes[l->result % 7]);
            }

            printf("\x1b[17;1HCirclePad move/turn CStick look   ");
            printf("\x1b[18;1HL/R down/up  B fast%s SELECT walk/fly", g_login.online() ? "/jump" : "     ");
            printf("\x1b[19;1HX dist  A doodads  ZR fog  ZL detail   ");
            printf("\x1b[20;1HSTART quit                             ");
            if (g_login.online()) {
                printf("\x1b[22;1HNET %-22.22s %4lu ms %5llu KB ", netNote.c_str(), (unsigned long)g_login.latencyMs(),
                       (unsigned long long)(g_login.bytesReceived() / 1024));
                w3n::GameSession& g = g_login.game();
                const w3n::ObjectStats& os = g.objects.stats;
                printf("\x1b[23;1HOBJ pl %3u npc %3u go %3u  upd %4lu bad %lu  ", (unsigned)g.objects.count(w3n::ObjType::Player),
                       (unsigned)g.objects.count(w3n::ObjType::Unit), (unsigned)g.objects.count(w3n::ObjType::GameObject),
                       (unsigned long)(os.updatePackets + os.compressedPackets), (unsigned long)os.failedPackets);
                printf("\x1b[24;1HMOVE sent %5lu tp %lu run %4.1f %s %s  ", (unsigned long)g.mover.packetsSent,
                       (unsigned long)g.stats.teleports, g.mover.speeds.run, g.mover.rooted() ? "ROOT" : "    ",
                       g_login.logging() ? "LOG" : "   ");
                // nearest units / players
                struct Near { float d; const w3n::WorldObject* o; };
                static std::vector<Near> near;
                near.clear();
                const uint32_t now = g_login.sessionMs();
                for (auto& [guid, o] : g.objects.all()) {
                    if (o.self || !o.hasPos || !o.isUnitLike()) continue;
                    float q[3];
                    o.positionAt(now, q);
                    float d = sqrtf((q[0] - pl[0]) * (q[0] - pl[0]) + (q[1] - pl[1]) * (q[1] - pl[1]) + (q[2] - pl[2]) * (q[2] - pl[2]));
                    near.push_back({d, &o});
                }
                int nn = (int)std::min<size_t>(5, near.size());
                std::partial_sort(near.begin(), near.begin() + nn, near.end(), [](const Near& x, const Near& y) { return x.d < y.d; });
                const Near* nearest = near.data();
                for (int i = 0; i < 5; ++i) {
                    if (i < nn) {
                        const w3n::WorldObject& o = *nearest[i].o;
                        unsigned pct = o.maxHealth() ? (unsigned)(100ull * o.health() / o.maxHealth()) : 0;
                        printf("\x1b[%d;1H%5.1f %-19.19s L%-2lu %3u%%%s      ", 25 + i, nearest[i].d,
                               o.name.empty() ? "..." : o.name.c_str(), (unsigned long)o.level(), pct,
                               o.type == w3n::ObjType::Player ? " P" : "  ");
                    } else {
                        printf("\x1b[%d;1H%-39s", 25 + i, "");
                    }
                }
            }
            else if (g_login.phase() == LoginFlow::Phase::Offline)
                printf("\x1b[22;1HNET offline                              ");
        }

        // --- stage 6: the perf log (perf.csv a row a second, perf_events.txt)
        perf::endFrame(fc);
        if (perf::due()) {
            perf::Context pc;
            pc.phase = bench.running ? "bench" : loginUi ? "login" : loadingWorld ? "loading" : portal.active() ? "portal" :
                       online ? "world" : "offline";
            pc.map = curMap;
            pc.tileX = (int)floorf(32.0f - cam.pos[1] / kTileSize);
            pc.tileY = (int)floorf(32.0f - cam.pos[0] / kTileSize);
            memcpy(pc.pos, walk && online ? pl : cam.pos, sizeof pc.pos);
            pc.yaw = cam.yaw;
            pc.pitch = cam.pitch;
            const bool swimming = online && game->mover.swimming();
            pc.move = !walk ? "fly" : wasServerMove ? "spline" : ride.guid ? "ship" : swimming ? "swim" : onFloor ? "floor" : "walk";
            pc.drawDist = cam.drawDist;
            pc.doodadRange = rs.doodadRange;
            pc.doodads = rs.doodads;
            pc.fog = rs.fog;
            pc.underwater = rs.underwater;
            pc.effects = rs.effects;
            {
                static const int kCrowd[4] = {10, 20, 40, 1000};
                pc.crowdCap = kCrowd[std::clamp(padCfg.crowd, 0, 3)];
            }
            pc.topMode = topModeNow;
            pc.scheme = padCfg.scheme == PadScheme::Old3DS ? 1 : 0;
            pc.slider = osGet3DSliderState();
            pc.stereo = topModeNow == 2 && topRight && pc.slider > 0.02f;
            pc.gpuKick = padCfg.gpuKick;
            pc.vsync = padCfg.vsync;
            pc.fadeIn = padCfg.fadeIn;
            pc.unitsSeen = (int)seen.size();
            pc.unitsDrawn = (int)creatures.size();
            pc.unitsReady = creatureView.ready();
            pc.unitsTracked = creatureView.tracked();
            pc.markers = (int)markers.size();
            pc.spellActive = (int)spellView.active();
            pc.spellModels = (int)spellView.models();
            pc.auras = (int)spellView.lasting().auras();
            pc.channels = (int)spellView.lasting().channels();
            pc.online = online;
            if (online) {
                const w3n::WorldClient& wc = g_login.worldClient();
                pc.netBytesIn = wc.bytesReceived();
                pc.netBytesOut = wc.bytesSent();
                pc.netPacketsIn = wc.packetsReceived();
                pc.netPacketsOut = wc.packetsSent();
                pc.netPending = (uint32_t)wc.pendingBytes();
                pc.latencyMs = g_login.latencyMs();
                pc.pongs = wc.pongs();
                pc.objects = (uint32_t)game->objects.all().size();
                pc.players = (uint32_t)game->objects.count(w3n::ObjType::Player);
                pc.units = (uint32_t)game->objects.count(w3n::ObjType::Unit);
                pc.gameObjects = (uint32_t)game->objects.count(w3n::ObjType::GameObject);
                const w3n::ObjectStats& os = game->objects.stats;
                pc.updatePackets = (uint32_t)(os.updatePackets + os.compressedPackets);
                pc.updateFailed = (uint32_t)os.failedPackets;
                pc.monsterMoves = (uint32_t)os.monsterMoves;
                pc.moveSent = (uint32_t)game->mover.packetsSent;
                pc.inCombat = game->inCombat();
            }
            // VRAM the main loop holds: the top target (colour + depth), the touch screen's, 800x240 / the right eye, the
            // reserve for the other modes, the two portraits (colour + depth24)
            pc.vramTargets = (top ? 240 * 400 * TOP_BYTES_PER_PIXEL : 0) + (bottomT ? 240 * 320 * 4 : 0) + (topWide ? 240 * 800 * TOP_BYTES_PER_PIXEL : 0) +
                             (topRight ? 240 * 400 * TOP_BYTES_PER_PIXEL : 0);
            pc.vramReserve = 0;   // (stage 6.5: no reserve any more)
            pc.vramPortraits = portrait::vramBytes();   // 6.98: what is really held (was the full size even when off)
            pc.cmdBufBytes = C3D_DEFAULT_CMDBUF_SIZE * 8;
            perf::second(pc);
        }
    }

    perf::event("quit");
    if (g_login.online()) saveTransportCache(&g_login.game());   // 7.28: where the ships were, for the next session
    perf::shutdown();
    writeReport(bench.frameMs.empty() ? nullptr : &bench, cam.drawDist, rs);
    g_login.shutdown();
    creatureView.clear();
    spellView.clear();
    spellModels.clear();
    streamerShutdown();
    audio::shutdown();
    portrait::shutdown();
    uiRenderShutdown();
    fsrScene::shutdown();
    rendererShutdown();
    C3D_Fini();
    romfsExit();
    gfxExit();
    return 0;
}
