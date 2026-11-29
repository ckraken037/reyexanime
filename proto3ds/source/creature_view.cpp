#include "creature_view.hpp"

#include <stdio.h>

#include <initializer_list>

#include "perflog.hpp"
#include "w3d_anim.h"

namespace {

// The first of the ids the model has - 6.43: a sequence that would show the bind pose (w3d_seq_broken: no keys for it) counts as missing
int findSeq(const uint8_t* blob, std::initializer_list<uint16_t> ids) {
    for (uint16_t id : ids) {
        int s = w3d_find_seq(blob, id);
        if (s >= 0 && !w3d_seq_broken(blob, s)) return s;
    }
    return -1;
}
int findSeqOne(const uint8_t* blob, uint16_t id) {   // (an emote / emote state by its id: the same test)
    const int s = w3d_find_seq(blob, id);
    return s >= 0 && !w3d_seq_broken(blob, s) ? s : -1;
}

const W3dAnimSeq* seqAt(const uint8_t* blob, int s) {
    const W3dCreatureHeader* h = w3d_creature(blob);
    return s >= 0 && (uint32_t)s < h->seqCount ? (const W3dAnimSeq*)(blob + h->offSeqs) + s : nullptr;
}

float moveRate(const uint8_t* blob, int s, float speed) {
    const W3dAnimSeq* sq = seqAt(blob, s);
    if (!sq || sq->moveSpeed <= 0.1f) return 1.0f;
    float r = speed / sq->moveSpeed;
    return r < 0.3f ? 0.3f : r > 3.0f ? 3.0f : r;
}

constexpr uint32_t kBackward = 0x2, kStrafeLeft = 0x4, kStrafeRight = 0x8, kForward = 0x1;
constexpr uint32_t kJumping = 0x2000, kFallingFar = 0x4000;
constexpr uint32_t kLatchMs = 600, kCatchUpMs = 150;   // 6.64
constexpr uint8_t kPrioReact = 1, kPrioEmote = 2, kPrioCast = 3, kPrioAttack = 4, kPrioTransition = 5;

int attackSeq(const uint8_t* blob, CreatureWeapon w, bool off) {
    if (off) {
        int s = findSeq(blob, {W3D_ANIM_ATTACK_OFF});
        if (s >= 0) return s;
    }
    switch (w) {
        case CreatureWeapon::TwoHand: return findSeq(blob, {W3D_ANIM_ATTACK_2H, W3D_ANIM_ATTACK_2HL, W3D_ANIM_ATTACK_1H, W3D_ANIM_ATTACK_UNARMED});
        case CreatureWeapon::TwoHandLoose: return findSeq(blob, {W3D_ANIM_ATTACK_2HL, W3D_ANIM_ATTACK_2H, W3D_ANIM_ATTACK_1H, W3D_ANIM_ATTACK_UNARMED});
        case CreatureWeapon::Unarmed: return findSeq(blob, {W3D_ANIM_ATTACK_UNARMED, W3D_ANIM_ATTACK_1H, W3D_ANIM_ATTACK_2H, W3D_ANIM_ATTACK_2HL});
        default: return findSeq(blob, {W3D_ANIM_ATTACK_1H, W3D_ANIM_ATTACK_UNARMED, W3D_ANIM_ATTACK_2H, W3D_ANIM_ATTACK_2HL});
    }
}

int readySeq(const uint8_t* blob, CreatureWeapon w) {
    switch (w) {
        case CreatureWeapon::TwoHand: return findSeq(blob, {W3D_ANIM_READY_2H, W3D_ANIM_READY_2HL, W3D_ANIM_READY_1H, W3D_ANIM_READY_UNARMED});
        case CreatureWeapon::TwoHandLoose: return findSeq(blob, {W3D_ANIM_READY_2HL, W3D_ANIM_READY_2H, W3D_ANIM_READY_1H, W3D_ANIM_READY_UNARMED});
        case CreatureWeapon::Bow: return findSeq(blob, {W3D_ANIM_READY_BOW, W3D_ANIM_READY_1H, W3D_ANIM_READY_UNARMED});
        case CreatureWeapon::Rifle: return findSeq(blob, {W3D_ANIM_READY_RIFLE, W3D_ANIM_READY_BOW, W3D_ANIM_READY_1H, W3D_ANIM_READY_UNARMED});
        case CreatureWeapon::Thrown: return findSeq(blob, {W3D_ANIM_READY_THROWN, W3D_ANIM_READY_1H, W3D_ANIM_READY_UNARMED});
        case CreatureWeapon::Unarmed: return findSeq(blob, {W3D_ANIM_READY_UNARMED, W3D_ANIM_READY_1H});
        default: return findSeq(blob, {W3D_ANIM_READY_1H, W3D_ANIM_READY_UNARMED});
    }
}

int reactSeq(const uint8_t* blob, uint8_t react, CreatureWeapon w) {
    switch (react) {
        case 1: return findSeq(blob, {W3D_ANIM_COMBAT_WOUND});
        case 2: return findSeq(blob, {W3D_ANIM_COMBAT_CRITICAL, W3D_ANIM_COMBAT_WOUND});
        case 3: return findSeq(blob, {W3D_ANIM_DODGE});
        case 4:
            switch (w) {
                case CreatureWeapon::TwoHand: return findSeq(blob, {W3D_ANIM_PARRY_2H, W3D_ANIM_PARRY_1H});
                case CreatureWeapon::TwoHandLoose: return findSeq(blob, {W3D_ANIM_PARRY_2HL, W3D_ANIM_PARRY_2H, W3D_ANIM_PARRY_1H});
                case CreatureWeapon::Unarmed: return findSeq(blob, {W3D_ANIM_PARRY_UNARMED, W3D_ANIM_PARRY_1H});
                default: return findSeq(blob, {W3D_ANIM_PARRY_1H, W3D_ANIM_PARRY_UNARMED});
            }
        case 5: return findSeq(blob, {W3D_ANIM_SHIELD_BLOCK, W3D_ANIM_BLOCK});
        default: return -1;
    }
}

int castGoSeq(const uint8_t* blob, CastLook look, bool directed) {
    switch (look) {
        case CastLook::Bow: return findSeq(blob, {W3D_ANIM_FIRE_BOW, W3D_ANIM_ATTACK_BOW, W3D_ANIM_ATTACK_RIFLE});
        case CastLook::Rifle: return findSeq(blob, {W3D_ANIM_ATTACK_RIFLE, W3D_ANIM_FIRE_BOW, W3D_ANIM_ATTACK_BOW});
        case CastLook::Thrown: return findSeq(blob, {W3D_ANIM_ATTACK_THROWN, W3D_ANIM_ATTACK_1H});
        default:
            return directed ? findSeq(blob, {W3D_ANIM_SPELL_CAST_DIRECTED, W3D_ANIM_SPELL_CAST, W3D_ANIM_SPELL_CAST_OMNI})
                            : findSeq(blob, {W3D_ANIM_SPELL_CAST_OMNI, W3D_ANIM_SPELL_CAST, W3D_ANIM_SPELL_CAST_DIRECTED});
    }
}

// Loops of a unit standing still, in order: casting, its stand state, its emote state, looting, combat, swimming.
int idleSeq(const uint8_t* blob, const CreatureSeen& c) {
    int s = -1;
    if (c.rangedStance != CastLook::Spell && !c.casting) {   // 6.87: aiming / between shots: the ranged ready stance
        switch (c.rangedStance) {
            case CastLook::Bow: s = findSeq(blob, {W3D_ANIM_READY_BOW, W3D_ANIM_READY_RIFLE}); break;
            case CastLook::Rifle: s = findSeq(blob, {W3D_ANIM_READY_RIFLE, W3D_ANIM_READY_BOW}); break;
            case CastLook::Thrown: s = findSeq(blob, {W3D_ANIM_READY_THROWN, W3D_ANIM_READY_1H}); break;
            default: break;
        }
        if (s >= 0) return s;
    }
    switch (c.casting) {
        case 1: s = findSeq(blob, {W3D_ANIM_READY_SPELL_DIRECTED, W3D_ANIM_SPELL_PRECAST, W3D_ANIM_READY_SPELL_OMNI}); break;
        case 2: s = findSeq(blob, {W3D_ANIM_READY_SPELL_OMNI, W3D_ANIM_SPELL_PRECAST, W3D_ANIM_READY_SPELL_DIRECTED}); break;
        case 3: s = findSeq(blob, {W3D_ANIM_CHANNEL_CAST_DIRECTED, W3D_ANIM_READY_SPELL_DIRECTED, W3D_ANIM_SPELL_PRECAST}); break;
        case 4: s = findSeq(blob, {W3D_ANIM_CHANNEL_CAST_OMNI, W3D_ANIM_READY_SPELL_OMNI, W3D_ANIM_SPELL_PRECAST}); break;
        // 6.36: opening / gathering at a game object: kneeling, as the original does (not the spell-casting hands)
        case 5: s = findSeq(blob, {W3D_ANIM_KNEEL_LOOP, W3D_ANIM_LOOT, W3D_ANIM_READY_SPELL_OMNI, W3D_ANIM_SPELL_PRECAST}); break;
        default: break;
    }
    if (s >= 0) return s;
    switch (c.standState) {
        case 1: s = findSeq(blob, {W3D_ANIM_SIT_GROUND, 72}); break;
        case 2: case 5: s = findSeq(blob, {W3D_ANIM_SIT_CHAIR_MED, W3D_ANIM_SIT_CHAIR_LOW, W3D_ANIM_SIT_GROUND}); break;
        case 4: s = findSeq(blob, {W3D_ANIM_SIT_CHAIR_LOW, W3D_ANIM_SIT_CHAIR_MED, W3D_ANIM_SIT_GROUND}); break;
        case 6: s = findSeq(blob, {W3D_ANIM_SIT_CHAIR_HIGH, W3D_ANIM_SIT_CHAIR_MED, W3D_ANIM_SIT_GROUND}); break;
        case 3: s = findSeq(blob, {W3D_ANIM_SLEEP, 71}); break;
        case 7: s = findSeq(blob, {W3D_ANIM_DEAD}); break;
        case 8: s = findSeq(blob, {W3D_ANIM_KNEEL_LOOP, 75}); break;
        default: break;
    }
    if (s >= 0) return s;
    if (c.loopAnim) {
        s = findSeqOne(blob, c.loopAnim);
        if (s >= 0) return s;
    }
    if (c.looting) {
        // 6.20c: the kneel loop first. "Loot" (50) is the one-shot bend-down of the original (kneel start, the hand
        // reaching): played as a loop for as long as the window is open it looked like the character picking things up
        // over and over. The kneeling pose holds still; only a model without it falls back to the one-shot.
        s = findSeq(blob, {W3D_ANIM_KNEEL_LOOP, W3D_ANIM_LOOT});
        if (s >= 0) return s;
    }
    if (c.inCombat) {
        s = readySeq(blob, c.weapon);
        if (s >= 0) return s;
    }
    if (c.swimming) {
        s = findSeq(blob, {W3D_ANIM_SWIM_IDLE});
        if (s >= 0) return s;
    }
    return findSeq(blob, {W3D_ANIM_STAND});
}

// Moving: swimming, backwards, strafing, walking, running (playback follows the ground speed).
int moveSeq(const uint8_t* blob, const CreatureSeen& c, float* rate) {
    const bool back = (c.moveFlags & kBackward) && !(c.moveFlags & kForward);
    const bool strafeOnly = (c.moveFlags & (kStrafeLeft | kStrafeRight)) && !(c.moveFlags & (kForward | kBackward));
    const bool left = (c.moveFlags & kStrafeLeft) != 0;
    int s = -1;
    if (c.swimming) {
        if (back) s = findSeq(blob, {W3D_ANIM_SWIM_BACKWARDS, W3D_ANIM_SWIM});
        else if (strafeOnly) s = findSeq(blob, {(uint16_t)(left ? W3D_ANIM_SWIM_LEFT : W3D_ANIM_SWIM_RIGHT), W3D_ANIM_SWIM});
        if (s < 0) s = findSeq(blob, {W3D_ANIM_SWIM});   // else walks / runs below
    } else if (back) {
        s = findSeq(blob, {W3D_ANIM_WALK_BACKWARDS, W3D_ANIM_WALK, W3D_ANIM_RUN});
    } else if (strafeOnly) {
        s = findSeq(blob, {(uint16_t)(left ? W3D_ANIM_SHUFFLE_LEFT : W3D_ANIM_SHUFFLE_RIGHT)});
        if (s >= 0) {   // shuffling is authored slow: speed it up rather than sliding
            *rate = c.speed > 4.5f ? 1.6f : 1.0f;
            return s;
        }
    }
    if (s < 0) s = c.speed < 4.5f ? findSeq(blob, {W3D_ANIM_WALK, W3D_ANIM_RUN}) : findSeq(blob, {W3D_ANIM_RUN, W3D_ANIM_WALK});
    *rate = moveRate(blob, s, c.speed);
    return s;
}

}  // namespace

int creaturePickSeq(const uint8_t* blob, bool dead, float speed, bool swimming, bool attacking, float* rate, bool* loop) {
    *rate = 1.0f;
    *loop = true;
    if (dead) {
        int s = findSeq(blob, {W3D_ANIM_DEATH});
        if (s >= 0) { *loop = false; return s; }
        return findSeq(blob, {W3D_ANIM_STAND});
    }
    if (attacking && speed <= 0.1f) {
        int s = attackSeq(blob, CreatureWeapon::OneHand, false);
        if (s >= 0) { *loop = false; return s; }
    }
    if (speed > 0.1f) {
        CreatureSeen c;
        c.speed = speed;
        c.swimming = swimming;
        c.moveFlags = kForward;
        int s = moveSeq(blob, c, rate);
        if (s >= 0) return s;
    }
    if (swimming) {
        int s = findSeq(blob, {W3D_ANIM_SWIM_IDLE});
        if (s >= 0) return s;
    }
    return findSeq(blob, {W3D_ANIM_STAND});
}

// ------------------------------------------------------------------ UnitAnimator
void UnitAnimator::startOneShot(const uint8_t* blob, int seq, uint8_t prio, uint32_t nowMs, uint32_t skipMs) {
    const W3dAnimSeq* sq = seqAt(blob, seq);
    if (!sq || !sq->durationMs) return;
    if (oneSeq_ >= 0 && nowMs - oneStart_ < oneDur_ && prio < onePrio_) return;   // something more important plays
    oneSeq_ = seq;
    onePrio_ = prio;
    if (skipMs > sq->durationMs / 2) skipMs = sq->durationMs / 2;
    oneSkip_ = skipMs;
    oneStart_ = nowMs - skipMs;   // 6.64: the event is older than this frame by skipMs
    oneDur_ = sq->durationMs;
    oneCancelOnMove_ = prio == kPrioReact || prio == kPrioEmote;
    seq_ = -4;   // restart the clock
}

// AnimationData.dbc ids of doors and chests (stage 5.41): 146 Close, 147 Closed, 148 Open, 149 Opened.
namespace { constexpr uint16_t kAnimClose = W3D_ANIM_CLOSE, kAnimClosed = W3D_ANIM_CLOSED, kAnimOpen = W3D_ANIM_OPEN, kAnimOpened = W3D_ANIM_OPENED; }

AnimChoice UnitAnimator::updateGo(const uint8_t* blob, const CreatureSeen& c, uint32_t nowMs) {
    AnimChoice a;
    started_ = true;
    lastMs_ = nowMs;
    const bool active = c.goState == 0;
    const int stand = w3d_find_seq(blob, W3D_ANIM_STAND);
    const int trans = w3d_find_seq(blob, active ? kAnimOpen : kAnimClose);
    const int pose = w3d_find_seq(blob, active ? kAnimOpened : kAnimClosed);
    const float idleT = (float)(nowMs % 1000000u);
    int s;
    float t;
    bool loop = true;
    const W3dAnimSeq* ts = seqAt(blob, trans);
    if (ts && ts->durationMs && c.goStateMs && (uint32_t)(nowMs - c.goStateMs) < ts->durationMs) {   // the change we just saw
        s = trans;
        t = (float)(uint32_t)(nowMs - c.goStateMs);
        loop = false;
    } else if (pose >= 0) {                         // the object's own resting pose for this state
        s = pose;
        t = idleT;
    } else if (trans >= 0 && (active || c.goStateMs)) {   // none: stay at the end of the transition (closed + never changed = the bind pose)
        s = trans;
        t = 1e9f;
        loop = false;
    } else {
        s = stand;
        t = idleT;
    }
    a.seq = s;
    a.loop = loop;
    a.rate = 1.0f;
    seq_ = s;
    timeMs_ = t;
    if (const W3dAnimSeq* sq = seqAt(blob, s)) a.animId = sq->animId;
    return a;
}

AnimChoice UnitAnimator::update(const uint8_t* blob, const CreatureSeen& c, bool riding, uint32_t nowMs) {
    if (c.isGo) return updateGo(blob, c, nowMs);
    AnimChoice a;
    float dt = started_ ? (float)(int32_t)(nowMs - lastMs_) : 0.0f;
    if (dt < 0 || dt > 1000) dt = 0;
    lastMs_ = nowMs;
    const bool moving = c.speed > 0.1f;
    const bool airborne = (c.localPlayer ? c.localAirborne : (c.moveFlags & (kJumping | kFallingFar)) != 0) && !c.swimming;
    const bool rising = c.localPlayer ? c.verticalSpeed > 0.0f : (c.moveFlags & kJumping) != 0;
    if (!started_) {   // the first look: no events from the past, a dead unit lies already
        started_ = true;
        firstSeenDead_ = c.dead;
        lastStand_ = c.standState;
        lastSwing_ = c.swingMs;
        lastHit_ = c.hitMs;
        lastEmote_ = c.emoteMs;
        lastCastGo_ = c.castGoMs;
        lastCasting_ = c.casting;
        wasAirborne_ = airborne;
        wasRising_ = !c.localPlayer && airborne && rising;
    }

    // ---- events
    if (c.dead) {
        oneSeq_ = -1;
        jumpStartSeq_ = -1;
        wasRising_ = false;
        pendSwing_ = pendHit_ = pendCast_ = pendEmote_ = 0;
    } else {
        if (c.standState != lastStand_) {   // sitting down / getting up / lying down / kneeling
            const uint8_t from = lastStand_, to = c.standState;
            lastStand_ = to;
            int s = -1;
            if (to == 1) s = findSeq(blob, {W3D_ANIM_SIT_GROUND_DOWN});
            else if (to == 3) s = findSeq(blob, {W3D_ANIM_SLEEP_DOWN});
            else if (to == 8) s = findSeq(blob, {W3D_ANIM_KNEEL_START});
            else if (to == 0 && from == 1) s = findSeq(blob, {W3D_ANIM_SIT_GROUND_UP});
            else if (to == 0 && from == 3) s = findSeq(blob, {W3D_ANIM_SLEEP_UP});
            else if (to == 0 && from == 8) s = findSeq(blob, {W3D_ANIM_KNEEL_END});
            if (s >= 0 && !moving) startOneShot(blob, s, kPrioTransition, nowMs);
        }
        if (c.casting != lastCasting_) {   // 6.36: kneeling down to open / gather something
            if (c.casting == 5 && lastCasting_ != 5) {
                int s = findSeq(blob, {W3D_ANIM_KNEEL_START});
                if (s >= 0 && !moving) startOneShot(blob, s, kPrioTransition, nowMs);
            }
            lastCasting_ = c.casting;
        }
        if (airborne && rising && !wasRising_ && !riding) {
            jumpStartSeq_ = findSeq(blob, {W3D_ANIM_JUMP_START, W3D_ANIM_JUMP});
            if (jumpStartSeq_ >= 0) startOneShot(blob, jumpStartSeq_, kPrioTransition, nowMs);
        } else if (c.localPlayer && airborne && !rising && wasRising_ && !riding) {
            if (oneSeq_ == jumpStartSeq_) { oneSeq_ = -1; onePrio_ = 0; }
            jumpStartSeq_ = -1;
        } else if (!airborne && wasAirborne_ && !riding) {
            if (jumpStartSeq_ >= 0 && oneSeq_ == jumpStartSeq_) { oneSeq_ = -1; onePrio_ = 0; }
            int s = findSeq(blob, {W3D_ANIM_JUMP_END, W3D_ANIM_JUMP});
            if (s >= 0) {
                startOneShot(blob, s, kPrioTransition, nowMs);
                if (oneSeq_ == s) oneCancelOnMove_ = true;
            }
            jumpStartSeq_ = -1;
        }
        // 6.64: smoothing under ping. An event is latched until it can play (the unit stands still, nothing of equal rank is
        // mid-swing) for up to kLatchMs, and starts as far in as it has aged (up to kCatchUpMs), so that a late packet
        // or a unit still extrapolated as moving does not lose or delay the blow.
        auto latch = [&](uint32_t stamp, uint32_t last, uint32_t& pend, uint32_t& seenAt) {
            if (stamp && stamp != last) { pend = stamp; seenAt = nowMs; }
            if (pend && nowMs - seenAt > kLatchMs) pend = 0;   // waited too long: the moment has passed
        };
        auto age = [&](uint32_t pend) { uint32_t a = nowMs - pend; return a > kCatchUpMs ? (a < 1000 ? kCatchUpMs : 0u) : a; };
        latch(c.swingMs, lastSwing_, pendSwing_, seenAt_[0]);
        latch(c.castGoMs, lastCastGo_, pendCast_, seenAt_[1]);
        latch(c.hitMs, lastHit_, pendHit_, seenAt_[2]);
        latch(c.emoteMs, lastEmote_, pendEmote_, seenAt_[3]);
        if (c.consuming) pendEmote_ = 0;
        if (pendSwing_ && !moving) {
            const bool midSwing = oneSeq_ >= 0 && onePrio_ == kPrioAttack && nowMs - oneStart_ < oneDur_;
            if (!midSwing) {   // an equal swing does not cut the one playing: it follows it
                int s = attackSeq(blob, c.weapon, c.swingOff);
                if (s >= 0) startOneShot(blob, s, kPrioAttack, nowMs, age(pendSwing_));
                pendSwing_ = 0;
            }
        }
        if (pendCast_ && !moving) {
            // 6.36: a cast that opened / gathered a game object ends with getting up, not with a spell release
            int s = c.castGoObject ? findSeq(blob, {W3D_ANIM_KNEEL_END}) : castGoSeq(blob, c.castGoLook, c.castGoDirected);
            if (s >= 0) startOneShot(blob, s, kPrioCast, nowMs, age(pendCast_));
            pendCast_ = 0;
        }
        if (pendHit_ && !moving) {
            int s = reactSeq(blob, c.hitReact, c.weapon);
            if (s >= 0) startOneShot(blob, s, kPrioReact, nowMs, age(pendHit_));
            pendHit_ = 0;
        }
        if (pendEmote_ && c.emoteAnim && !moving && !c.consuming) {
            int s = findSeqOne(blob, c.emoteAnim);
            if (s >= 0) startOneShot(blob, s, kPrioEmote, nowMs, age(pendEmote_));
            pendEmote_ = 0;
        }
    }
    lastSwing_ = c.swingMs;
    lastCastGo_ = c.castGoMs;
    lastHit_ = c.hitMs;
    lastEmote_ = c.emoteMs;
    wasAirborne_ = airborne;
    wasRising_ = airborne && rising;
    if (oneSeq_ >= 0 && (nowMs - oneStart_ >= oneDur_ || (moving && oneCancelOnMove_) || c.stunned)) oneSeq_ = -1;

    // ---- 6.93: drawing / sheathing the weapons. The reach animation is the same both ways (89 for a weapon on the back, 90 for the
    // hip); the weapon changes place at the middle of it. No reach (moving, mounted, no such sequence, nothing to sheathe): at once.
    if (!drawInit_) { drawInit_ = true; drawn_ = want_ = c.inCombat; }
    if (c.inCombat != want_) {
        want_ = c.inCombat;
        drawSwapAt_ = 0;
        int s = -1;
        const bool main = c.equip[W3D_EQ_MAINHAND] != 0, off = c.equip[W3D_EQ_OFFHAND] != 0, rng = c.equip[W3D_EQ_RANGED] != 0;
        if (c.look && !c.dead && !moving && !riding && (main || off || rng)) {
            const bool back = (main && c.equipInv[W3D_EQ_MAINHAND] == 17) || (!main && !off);
            s = back ? findSeq(blob, {W3D_ANIM_SHEATHE, W3D_ANIM_HIP_SHEATHE}) : findSeq(blob, {W3D_ANIM_HIP_SHEATHE, W3D_ANIM_SHEATHE});
        }
        if (s >= 0) {
            startOneShot(blob, s, kPrioTransition, nowMs);
            if (oneSeq_ == s) { oneCancelOnMove_ = true; drawSwapAt_ = oneStart_ + oneDur_ * 2 / 5; }
        }
        if (!drawSwapAt_) drawn_ = want_;
    }
    if (drawSwapAt_ && ((int32_t)(nowMs - drawSwapAt_) >= 0 || oneSeq_ < 0 || c.dead)) { drawn_ = want_; drawSwapAt_ = 0; }

    // ---- the state
    int s = -1;
    if (c.dead) {
        s = findSeq(blob, {W3D_ANIM_DEATH});
        a.loop = false;
        if (s < 0) { s = findSeq(blob, {W3D_ANIM_DEAD, W3D_ANIM_STAND}); a.loop = true; }
    } else if (riding) {
        s = findSeq(blob, {W3D_ANIM_MOUNT, W3D_ANIM_SIT_GROUND, W3D_ANIM_STAND});
    } else if (c.flying) {   // a taxi mount in the air
        s = findSeq(blob, {W3D_ANIM_FLY, W3D_ANIM_RUN, W3D_ANIM_WALK, W3D_ANIM_STAND});
    } else if (c.stunned) {
        s = findSeq(blob, {W3D_ANIM_STUN, W3D_ANIM_STAND});
    } else if (oneSeq_ >= 0) {
        s = oneSeq_;
        a.loop = false;
    } else if (c.consuming && c.emoteAnim && !moving) {
        s = findSeqOne(blob, c.emoteAnim);
        if (s >= 0) a.loop = true;
    } else if (airborne) {
        if (c.localPlayer)
            s = rising ? findSeq(blob, {W3D_ANIM_JUMP, W3D_ANIM_JUMP_START, W3D_ANIM_FALL})
                       : findSeq(blob, {W3D_ANIM_FALL, W3D_ANIM_JUMP});
        else
            s = (c.moveFlags & kFallingFar) ? findSeq(blob, {W3D_ANIM_FALL, W3D_ANIM_JUMP}) : findSeq(blob, {W3D_ANIM_JUMP, W3D_ANIM_FALL});
        if (s < 0) s = moving ? moveSeq(blob, c, &a.rate) : idleSeq(blob, c);
    } else if (moving) {
        s = moveSeq(blob, c, &a.rate);
    } else {
        s = idleSeq(blob, c);
    }
    a.seq = s;
    if (s != seq_) {
        // A unit first seen dead lies at the end of its death animation.
        timeMs_ = (c.dead && firstSeenDead_) ? 1e9f : (oneSeq_ >= 0 && s == oneSeq_ ? (float)oneSkip_ : 0.0f);
        seq_ = s;
    } else {
        timeMs_ += dt * a.rate;
        if (a.loop && timeMs_ > 1e7f) timeMs_ = 0;   // keep float precision
    }
    if (!c.dead) firstSeenDead_ = false;
    wasDead_ = c.dead;
    if (const W3dAnimSeq* sq = seqAt(blob, s)) a.animId = sq->animId;
    return a;
}

namespace {

// ------------------------------------------------------------------ worn items (stage 5.19)
// Where an item hangs on its bearer: attachment candidates in order (W3dAttachId); none = not drawn.
// Players sheathe their weapons out of combat (hip, back) and draw them in combat; creatures always hold theirs.
// side: shoulders 0 = left, 1 = right. shooting: a bow / gun / throw is being fired (the ranged weapon is in hand).
int wornAttach(const CreatureSeen& c, int slot, int side, bool shooting, bool drawn, int out[3]) {
    const int inv = c.equipInv[slot];
    const bool player = c.look != 0;
    const bool handsFree = !player || drawn;   // weapons in hand (6.93: players' follow the reach animation, not the flag)
    int n = 0;
    auto add = [&](int a) { out[n++] = a; };
    switch (slot) {
        case W3D_EQ_HEAD: add(W3D_ATT_HELM); break;
        case W3D_EQ_SHOULDERS: add(side ? W3D_ATT_RSHOULDER : W3D_ATT_LSHOULDER); break;
        case W3D_EQ_MAINHAND:
            if (shooting) break;
            if (handsFree) { add(W3D_ATT_RHAND); }
            // 6.92, as WoWee: a two-hander on the back (attachment 12, with an extra turn); a one-hander on the left hip (32);
            // the "sheath" points 26 / 27 carry no orientation of their own and stay as the last resort
            else if (inv == 17) { add(W3D_ATT_BACK); add(W3D_ATT_LARGE_LEFT); add(W3D_ATT_LARGE_RIGHT); }
            else { add(W3D_ATT_HIP_LEFT); add(W3D_ATT_HIP_RIGHT); add(W3D_ATT_SHEATH_MAIN); }
            break;
        case W3D_EQ_OFFHAND:
            if (inv == 14) {   // shield: its own sheath point (28), else the back
                if (handsFree) add(W3D_ATT_SHIELD);
                else { add(W3D_ATT_SHEATH_SHIELD); add(W3D_ATT_BACK); }
            } else if (inv == 23) {   // held in off hand (book, orb): only in hand
                if (handsFree && !shooting) add(W3D_ATT_LHAND);
            } else if (!shooting) {
                if (handsFree) add(W3D_ATT_LHAND);
                else { add(W3D_ATT_HIP_RIGHT); add(W3D_ATT_HIP_LEFT); add(W3D_ATT_SHEATH_OFF); }
            }
            break;
        case W3D_EQ_RANGED:
            if (shooting) { add(inv == 15 ? W3D_ATT_LHAND : W3D_ATT_RHAND); }                  // bow / crossbow in the left hand
            else if (inv == 15 || (inv == 26 && !player)) { add(W3D_ATT_BACK); add(W3D_ATT_LARGE_RIGHT); add(W3D_ATT_LARGE_LEFT); }   // bows, guns on the back
            else if (inv == 26) { add(W3D_ATT_BACK); add(W3D_ATT_LARGE_RIGHT); add(W3D_ATT_LARGE_LEFT); }
            break;
        default: break;
    }
    return n;
}

bool findAttach(const uint8_t* blob, const int* ids, int n, CreatureInstance::Worn* w) {
    const W3dCreatureHeader* h = w3d_creature(blob);
    if (!h->attachCount || !h->offAttach) return false;
    const W3dAttach* at = (const W3dAttach*)(blob + h->offAttach);
    for (int i = 0; i < n; ++i)
        for (uint32_t k = 0; k < h->attachCount; ++k)
            if (at[k].id == ids[i] && at[k].bone >= 0 && (uint32_t)at[k].bone < h->boneCount) {
                w->bone = at[k].bone;
                w->pos[0] = at[k].pos[0]; w->pos[1] = at[k].pos[1]; w->pos[2] = at[k].pos[2];
                w->backFix = at[k].id == W3D_ATT_BACK;
                return true;
            }
    return false;
}

constexpr int kWornEq[5] = {W3D_EQ_HEAD, W3D_EQ_SHOULDERS, W3D_EQ_MAINHAND, W3D_EQ_OFFHAND, W3D_EQ_RANGED};

void releaseWorn(UnitWorn& w) {
    for (Model*& m : w.model) if (m) { streamerReleaseItemModel(m); m = nullptr; }
    if (w.item) streamerReleaseItem(w.item);
    w = UnitWorn();
}

// Models of the item in 'slot' of a unit: acquired once its ITEM entry is in. Helmets are per race / sex.
void updateWorn(UnitWorn& w, const CreatureSeen& c, int slot) {
    const uint32_t want = c.equip[slot];
    if (w.disp != want) {
        releaseWorn(w);
        w.disp = want;
        w.item = want ? streamerAcquireItem(want) : nullptr;
    }
    if (!w.item || w.resolved || w.item->state != AssetState::Ready) return;
    w.resolved = true;
    if (!w.item->ok) return;
    const W3dItemDisplay& d = w.item->d;
    uint32_t id[2] = {0, 0};
    if (slot == W3D_EQ_HEAD) {
        if (c.lookParts.race >= 1 && c.lookParts.race <= 11 && c.lookParts.race != 9)
            id[0] = d.helm[(c.lookParts.race - 1) * 2 + (c.lookParts.sex & 1)];
    } else if (slot == W3D_EQ_SHOULDERS) {
        id[0] = d.model[0] ? d.model[0] : d.model[1];
        id[1] = d.model[1] ? d.model[1] : d.model[0];
    } else {
        id[0] = d.model[0];
    }
    for (int i = 0; i < 2; ++i) w.model[i] = id[i] ? streamerAcquireItemModel(id[i]) : nullptr;
}

}  // namespace

// ------------------------------------------------------------------ CreatureView
bool CreatureView::seatPosition(const uint8_t* blob, int seq, float timeMs, bool loop, const float pos[3], float yaw,
                                float scale, float out[3]) {
    const W3dCreatureHeader* h = w3d_creature(blob);
    if (h->seatBone < 0 || (uint32_t)h->seatBone >= h->boneCount) return false;
    static std::vector<W3dMat34> pose;
    if (pose.size() < h->boneCount) pose.resize(h->boneCount);
    w3d_anim_pose(blob, seq, timeMs, loop ? 1 : 0, pose.data());
    const float* M = pose[h->seatBone].m;
    float p[3];
    for (int r = 0; r < 3; ++r) p[r] = (M[r * 4] * h->seat[0] + M[r * 4 + 1] * h->seat[1] + M[r * 4 + 2] * h->seat[2] + M[r * 4 + 3]) * scale;
    const float cy = cosf(yaw), sy = sinf(yaw);
    out[0] = pos[0] + p[0] * cy - p[1] * sy;
    out[1] = pos[1] + p[0] * sy + p[1] * cy;
    out[2] = pos[2] + p[2];
    return true;
}

void CreatureView::noteModel(const uint8_t* blob, uint32_t displayId) {
    if (noted_.size() >= 512 || !noted_.insert(blob).second) return;
    const W3dCreatureHeader* h = w3d_creature(blob);
    char buf[200];
    const unsigned long disp = displayId, seqs = h->seqCount, bones = h->boneCount;
    const int stand = w3d_find_seq(blob, W3D_ANIM_STAND);
    if (h->seqCount == 0)
        snprintf(buf, sizeof buf, "ANIM MODEL display %lu: no animation sequences (%lu bones) - it stands in its bind pose", disp, bones);
    else if (stand < 0)
        snprintf(buf, sizeof buf, "ANIM MODEL display %lu: no Stand sequence (%lu sequences, %lu bones)", disp, seqs, bones);
    else if (!w3d_seq_animated(blob, stand)) {
        const W3dAnimSeq* sq = seqAt(blob, stand);
        snprintf(buf, sizeof buf, "ANIM MODEL display %lu: Stand is a still pose (%lu frames, %lu ms; %lu sequences, %lu bones) - it will not move",
                 disp, sq ? (unsigned long)sq->frames : 0ul, sq ? (unsigned long)sq->durationMs : 0ul, seqs, bones);
    } else {
        // 6.43: sequences that would show the bind pose (skipped by findSeq: the unit plays Stand instead)
        int o = snprintf(buf, sizeof buf, "ANIM MODEL display %lu: sequences without keys (bind pose, Stand played instead):", disp);
        int found = 0;
        const W3dAnimSeq* sq = (const W3dAnimSeq*)(blob + h->offSeqs);
        for (uint32_t i = 0; i < h->seqCount && o < (int)sizeof buf - 24; ++i)
            if (w3d_seq_broken(blob, (int)i)) {
                o += snprintf(buf + o, sizeof buf - o, " %u (%lu of %lu bones)", (unsigned)sq[i].animId,
                              (unsigned long)w3d_seq_posed_bones(blob, (int)i), (unsigned long)w3d_seq_posed_bones(blob, stand));
                ++found;
            }
        if (!found) return;
    }
    if (diag_.size() < 64) diag_.push_back(buf);
}

// 6.36: a unit that stands still and is shown with something other than its Stand loop (stunned, a stand state, a looping emote,
// a cast, moving flags without speed): one line per model, so a frozen unit can be told from a still model
void CreatureView::noteUnit(const CreatureSeen& c) {
    if (c.isGo || c.dead || c.look || c.speed > 0.1f) return;
    const bool odd = c.stunned || c.standState || c.loopAnim || c.casting || c.inCombat;
    if (!odd || notedDisplays_.size() >= 48 || !notedDisplays_.insert(c.displayId).second) return;
    char buf[200];
    snprintf(buf, sizeof buf, "ANIM UNIT display %lu: idle is not Stand - stunned %d, stand state %d, looping emote %d, casting %d, in combat %d, move flags 0x%lX",
             (unsigned long)c.displayId, (int)c.stunned, (int)c.standState, (int)c.loopAnim, (int)c.casting, (int)c.inCombat,
             (unsigned long)c.moveFlags);
    if (diag_.size() < 64) diag_.push_back(buf);
}

// 6.43c: the first time a display is drawn, what it plays: the animation, its frames and how many bones it poses against Stand (a model in its
// bind pose - the wind riders' T-pose - shows "poses 0 of N" or "seq -1")
void CreatureView::notePlay(const CreatureSeen& c, const uint8_t* blob, const AnimChoice& a, bool riding) {
    if (notedPlay_.size() >= 400 || !notedPlay_.insert(c.displayId | (c.isGo ? 0x80000000u : 0u)).second) return;
    const W3dCreatureHeader* h = w3d_creature(blob);
    const W3dAnimSeq* sq = seqAt(blob, a.seq);
    const int stand = w3d_find_seq(blob, W3D_ANIM_STAND);
    char buf[240];
    snprintf(buf, sizeof buf, "ANIM PLAY %s display %lu: anim %d (seq %d of %lu, %lu frames, %lu ms, poses %lu of %lu bones; Stand %s, poses %lu) "
             "stand state %d, flying %d, riding %d, move flags 0x%lX",
             c.isGo ? "object" : "unit", (unsigned long)c.displayId, sq ? (int)sq->animId : -1, a.seq, (unsigned long)h->seqCount,
             sq ? (unsigned long)sq->frames : 0ul, sq ? (unsigned long)sq->durationMs : 0ul, (unsigned long)w3d_seq_posed_bones(blob, a.seq),
             (unsigned long)h->boneCount, stand < 0 ? "missing" : w3d_seq_animated(blob, stand) ? "moves" : "still",
             (unsigned long)w3d_seq_posed_bones(blob, stand), (int)c.standState, (int)c.flying, (int)riding, (unsigned long)c.moveFlags);
    if (diag_.size() < 400) diag_.push_back(buf);
}

bool CreatureView::describeUnit(uint64_t guid, char* buf, size_t n) const {
    auto it = units_.find(guid);
    if (it == units_.end() || !it->second.lastBlob || !it->second.drawn) return false;
    const Unit& u = it->second;
    const W3dCreatureHeader* h = w3d_creature(u.lastBlob);
    const W3dAnimSeq* sq = seqAt(u.lastBlob, u.last.seq);
    const int stand = w3d_find_seq(u.lastBlob, W3D_ANIM_STAND);
    snprintf(buf, n, "display %lu: anim %d (seq %d of %lu, %lu frames, poses %lu of %lu bones; Stand poses %lu)%s", (unsigned long)u.displayId,
             sq ? (int)sq->animId : -1, u.last.seq, (unsigned long)h->seqCount, sq ? (unsigned long)sq->frames : 0ul,
             (unsigned long)w3d_seq_posed_bones(u.lastBlob, u.last.seq), (unsigned long)h->boneCount,
             (unsigned long)w3d_seq_posed_bones(u.lastBlob, stand), u.mount ? " (mounted)" : "");
    return true;
}

void CreatureView::update(const std::vector<CreatureSeen>& seen, uint32_t nowMs, std::vector<CreatureInstance>& out) {
    out.clear();
    ++frame_;
    ready_ = 0;
    for (const CreatureSeen& c : seen) {
        Unit& u = units_[c.guid];
        u.frame = frame_;
        u.drawn = false;
        const bool fresh = !u.disp && !u.missing;
        const uint64_t eqKey = c.look ? w3d_equip_key(c.equip) : 0;
        if (u.displayId != c.displayId || u.look != c.look || fresh) {   // new, morph, new look
            if (u.disp) streamerReleaseDisplay(u.disp);
            if (u.next) streamerReleaseDisplay(u.next);
            u.next = nullptr;
            u.displayId = c.displayId;
            u.look = c.look;
            u.eqKey = eqKey;
            if (c.look) {   // a player in its own shape; no race model in the pack -> its creature display
                u.disp = streamerAcquirePlayerDisplay(c.lookParts, c.equip);
                if (!u.disp && c.displayId) u.disp = streamerAcquireDisplay(c.displayId);
            } else {
                u.disp = c.displayId ? streamerAcquireDisplay(c.displayId) : nullptr;
            }
            u.missing = !u.disp;
            u.anim.reset();
            u.shownMs = 0;   // (6.12: a new or changed display fades in again)
        } else if (c.look && u.eqKey != eqKey) {
            // armour changed (or its item info arrived): build the new display while the old one is still drawn
            if (u.next) streamerReleaseDisplay(u.next);
            u.eqKey = eqKey;
            u.next = streamerAcquirePlayerDisplay(c.lookParts, c.equip);
            if (!u.next && !u.disp) u.missing = true;
        }
        if (u.next && (u.next->ready() || u.next->failed || !u.disp || !u.disp->ready())) {
            if (u.next->failed && u.disp) {   // keep the old one
                streamerReleaseDisplay(u.next);
            } else {
                if (u.disp) streamerReleaseDisplay(u.disp);
                u.disp = u.next;
            }
            u.next = nullptr;
            u.missing = !u.disp;
        }
        if (u.mountDisplay != c.mountDisplay) {   // mounting / dismounting
            if (u.mount) streamerReleaseDisplay(u.mount);
            u.mount = c.mountDisplay ? streamerAcquireDisplay(c.mountDisplay) : nullptr;
            u.mountDisplay = c.mountDisplay;
            u.mountAnim.reset();
        }
        if (!u.disp || !u.disp->ready()) continue;
        const uint8_t* blob = u.disp->model->blob;
        if (!c.isGo) { noteModel(blob, c.displayId); noteUnit(c); }
        if (!u.shownMs) u.shownMs = nowMs ? nowMs : 1;
        if (!c.isGo && u.disp->model->h) {   // 6.74: sizes, once per display - the three terms and the model's height (to see which one is off)
            static uint32_t said[80];
            static int nSaid = 0;
            bool seen = false;
            for (int k = 0; k < nSaid; ++k) seen = seen || said[k] == c.displayId;
            if (!seen && nSaid < 80) {
                said[nSaid++] = c.displayId;
                const W3dCreatureHeader* hh = u.disp->model->h;
                const float ds = u.disp->d.scale > 0.01f ? u.disp->d.scale : 1.0f, s = w3d_unit_draw_scale(c.scale, &u.disp->d);
                perf::event("size: display %u: unit scale %.2f, display+model %.2f (model %.3f) -> drawn at %.2f; model %.2f x %.2f x %.2f yd -> height %.2f yd",
                            (unsigned)c.displayId, c.scale, ds, u.disp->d.modelScaleMilli / 1000.0f, s, hh->bmax[0] - hh->bmin[0],
                            hh->bmax[1] - hh->bmin[1], hh->bmax[2] - hh->bmin[2], (hh->bmax[2] - hh->bmin[2]) * s);
            }
        }
        CreatureInstance ci;
        ci.disp = u.disp;
        {   // stage 6.12: appearing (kFadeMs from the first frame drawn), and fading out at the far edge
            const uint32_t age = nowMs - u.shownMs;
            float f = fadeIn && age < kFadeMs ? (float)age / (float)kFadeMs : 1.0f;
            if (fadeIn) f = std::min(f, c.farFade);
            ci.fade = creatureFinalOpacity(f >= 0.97f ? 1.0f : f, c.ghost);
            if (c.ghost) ci.tint = 0x00FFC890u;   // 6.62: R 0x90, G 0xC8, B 0xFF
        }
        ci.guid = c.guid;
        ci.pos[0] = c.pos[0]; ci.pos[1] = c.pos[1]; ci.pos[2] = c.pos[2];
        ci.yaw = c.yaw;
        ci.scale = c.scale;
        ci.tilted = c.tilted;
        if (c.tilted) for (int k = 0; k < 9; ++k) ci.rot[k] = c.rot[k];
        // riding: the mount moves (its own walk / run / jump), the unit sits in its seat
        bool riding = false;
        if (u.mount && u.mount->ready() && !c.dead) {
            const uint8_t* mb = u.mount->model->blob;
            CreatureSeen mc = c;
            mc.inCombat = false;
            mc.casting = 0;
            mc.standState = 0;
            mc.loopAnim = 0;
            mc.swingMs = mc.hitMs = mc.castGoMs = mc.emoteMs = 0;
            AnimChoice ma = u.mountAnim.update(mb, mc, false, nowMs);
            CreatureInstance mi = ci;
            mi.disp = u.mount;
            mi.guid = 0;
            mi.seq = ma.seq;
            mi.timeMs = u.mountAnim.timeMs();
            mi.loop = ma.loop;
            const float ms = w3d_unit_draw_scale(c.scale, &u.mount->d);
            float seat[3];
            if (seatPosition(mb, ma.seq, mi.timeMs, ma.loop, c.pos, c.yaw, ms, seat)) {
                ci.pos[0] = seat[0]; ci.pos[1] = seat[1]; ci.pos[2] = seat[2];
                riding = true;
            }
            out.push_back(mi);
        }
        AnimChoice a = u.anim.update(blob, c, riding, nowMs);
        notePlay(c, blob, a, riding);
        u.last = a;
        u.lastBlob = blob;
        ci.seq = a.seq;
        ci.timeMs = u.anim.timeMs();
        ci.loop = a.loop;
        ci.wornCount = 0;
        // item models: helmet, shoulders, weapons
        const bool shooting = c.equip[W3D_EQ_RANGED] && (c.rangedStance != CastLook::Spell ||
                                                         (c.castGoMs && nowMs - c.castGoMs < 1500 && c.castGoLook != CastLook::Spell));
        for (int k = 0; k < CreatureView::kWornSlots; ++k) {
            const int slot = kWornEq[k];
            UnitWorn& w = u.worn[k];
            updateWorn(w, c, slot);
            if (!w.resolved) continue;
            for (int side = 0; side < (slot == W3D_EQ_SHOULDERS ? 2 : 1); ++side) {
                if (!w.model[side] || w.model[side]->state != AssetState::Ready || !w.model[side]->h ||
                    ci.wornCount >= CreatureInstance::kMaxWorn) continue;
                int cand[4];
                int n = wornAttach(c, slot, side, shooting, u.anim.weaponsDrawn(), cand);
                CreatureInstance::Worn wi{};
                wi.model = w.model[side];
                if (n && findAttach(blob, cand, n, &wi)) {
                    if (slot == W3D_EQ_OFFHAND) wi.backFix = 0;   // a shield on the back keeps the bone's orientation (as WoWee)
                    ci.worn[ci.wornCount++] = wi;
                }
            }
        }
        out.push_back(ci);
        u.drawn = true;
        ++ready_;
    }
    for (auto it = units_.begin(); it != units_.end();) {
        if (it->second.frame != frame_) {
            if (it->second.disp) streamerReleaseDisplay(it->second.disp);
            if (it->second.next) streamerReleaseDisplay(it->second.next);
            if (it->second.mount) streamerReleaseDisplay(it->second.mount);
            for (UnitWorn& w : it->second.worn) releaseWorn(w);
            it = units_.erase(it);
        } else {
            ++it;
        }
    }
}

bool CreatureView::drawn(uint64_t guid) const {
    auto it = units_.find(guid);
    return it != units_.end() && it->second.drawn;
}

bool CreatureView::missing(uint64_t guid) const {
    auto it = units_.find(guid);
    return it != units_.end() && it->second.missing;
}

bool CreatureView::bounds(uint64_t guid, float bmin[3], float bmax[3]) const {
    auto it = units_.find(guid);
    if (it == units_.end() || !it->second.drawn || !it->second.disp || !it->second.disp->model || !it->second.disp->model->h) return false;
    const W3dCreatureHeader* h = it->second.disp->model->h;
    const float k = it->second.disp->d.scale > 0.01f ? it->second.disp->d.scale : 1.0f;
    for (int i = 0; i < 3; ++i) { bmin[i] = h->bmin[i] * k; bmax[i] = h->bmax[i] * k; }
    return true;
}

void CreatureView::clear() {
    for (auto& [g, u] : units_) {
        if (u.disp) streamerReleaseDisplay(u.disp);
        if (u.next) streamerReleaseDisplay(u.next);
        if (u.mount) streamerReleaseDisplay(u.mount);
        for (UnitWorn& w : u.worn) releaseWorn(w);
    }
    units_.clear();
    ready_ = 0;
}
