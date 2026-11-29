#include "game.hpp"

#include <cmath>
#include <cstring>

namespace w3n {

namespace {
enum : uint16_t {
    SMSG_NEW_WORLD = 0x03E, SMSG_TRANSFER_PENDING = 0x03F,
    SMSG_LOGIN_SETTIMESPEED = 0x042, SMSG_GAMETIME_UPDATE = 0x043, SMSG_GAMETIME_SET = 0x045, SMSG_GAMESPEED_SET = 0x047,
    SMSG_ACCOUNT_DATA_TIMES = 0x209, SMSG_LOGIN_VERIFY_WORLD = 0x236, SMSG_FEATURE_SYSTEM_STATUS = 0x3C9,
    SMSG_TIME_SYNC_REQ = 0x390, CMSG_TIME_SYNC_RESP = 0x391,
    SMSG_TUTORIAL_FLAGS = 0x0FD, CMSG_READY_FOR_ACCOUNT_DATA_TIMES = 0x4FF,
    SMSG_CONVERT_RUNE = 0x486, SMSG_RESYNC_RUNES = 0x487, SMSG_ADD_RUNE_POWER = 0x488,
    SMSG_UPDATE_COMBO_POINTS = 0x39D,
    SMSG_ACHIEVEMENT_EARNED = 0x468, SMSG_CRITERIA_UPDATE = 0x46A, SMSG_ALL_ACHIEVEMENT_DATA = 0x47D,
    SMSG_UPDATE_LFG_LIST = 0x360,
    SMSG_LFG_PROPOSAL_UPDATE = 0x361, CMSG_LFG_PROPOSAL_RESULT = 0x362,
    CMSG_LFG_JOIN = 0x35C, CMSG_LFG_LEAVE = 0x35D, SMSG_LFG_QUEUE_STATUS = 0x365, SMSG_LFG_UPDATE_PLAYER = 0x367,
    CMSG_LFG_TELEPORT = 0x370,
    SMSG_BATTLEFIELD_STATUS = 0x2D4, CMSG_BATTLEFIELD_PORT = 0x2D5, CMSG_BATTLEMASTER_JOIN = 0x2EE,
    SMSG_FORCE_RUN_SPEED_CHANGE = 0x0E2, CMSG_FORCE_RUN_SPEED_CHANGE_ACK = 0x0E3,
    SMSG_FORCE_RUN_BACK_SPEED_CHANGE = 0x0E4, CMSG_FORCE_RUN_BACK_SPEED_CHANGE_ACK = 0x0E5,
    SMSG_FORCE_SWIM_SPEED_CHANGE = 0x0E6, CMSG_FORCE_SWIM_SPEED_CHANGE_ACK = 0x0E7,
    SMSG_FORCE_MOVE_ROOT = 0x0E8, CMSG_FORCE_MOVE_ROOT_ACK = 0x0E9,
    SMSG_FORCE_MOVE_UNROOT = 0x0EA, CMSG_FORCE_MOVE_UNROOT_ACK = 0x0EB,
    SMSG_FORCE_WALK_SPEED_CHANGE = 0x2DA, CMSG_FORCE_WALK_SPEED_CHANGE_ACK = 0x2DB,
    SMSG_FORCE_SWIM_BACK_SPEED_CHANGE = 0x2DC, CMSG_FORCE_SWIM_BACK_SPEED_CHANGE_ACK = 0x2DD,
    SMSG_FORCE_FLIGHT_SPEED_CHANGE = 0x381, CMSG_FORCE_FLIGHT_SPEED_CHANGE_ACK = 0x382,
    SMSG_FORCE_FLIGHT_BACK_SPEED_CHANGE = 0x383, CMSG_FORCE_FLIGHT_BACK_SPEED_CHANGE_ACK = 0x384,
    // The client names the unit it moves. vMaNGOS-family cores ignore every movement packet until it
    // arrives (Player::GetConfirmedMover: "no mover client side, is this a fake client?"); the real
    // client sends it on entering the world and after every map change (WoWee does the same).
    CMSG_SET_ACTIVE_MOVER = 0x26A,
    // The server waits for this ack after a spline it started on us (Charge, knockback). Until it arrives
    // vMaNGOS ignores every movement packet (Unit::HasPendingSplineDone), so the player stays where the spline began
    // server-side: no attack lands (out of range), no new objects come in, and a relog puts us back at that spot.
    CMSG_MOVE_SPLINE_DONE = 0x2C9,
};

}  // namespace

const LfgDungeon* GameSession::lfgDungeon() const {
    for (const LfgDungeon& dungeon : lfgDungeons.all())
        if (dungeon.id == lfg.dungeonId) return &dungeon;
    return nullptr;
}

void GameSession::lfgJoin(uint32_t dungeonId, uint32_t roles, uint32_t nowMs) {
    const LfgDungeon* dungeon = nullptr;
    for (const LfgDungeon& d : lfgDungeons.all())
        if (d.id == dungeonId) { dungeon = &d; break; }
    const WorldObject* me = selfObject();
    if (!dungeon || dungeon->typeId == 4 || !roles || !me || me->level() < 15 ||
        me->level() < dungeon->minLevel || me->level() > dungeon->maxLevel) return;
    Writer w;
    w.u32(roles);
    w.u8(0);                       // NoPartialClear
    w.u8(0);                       // Achievements
    w.u8(1);
    w.u32(dungeon->id | (dungeon->typeId << 24));
    w.u8(3); w.u8(0); w.u8(0); w.u8(0); // role needs
    w.cstr("");
    send(CMSG_LFG_JOIN, w.b, nowMs);
    lfg.queued = true;
    lfg.active = false;
    lfg.dungeonId = dungeonId;
}

void GameSession::lfgLeave(uint32_t nowMs) {
    send(CMSG_LFG_LEAVE, {}, nowMs);
    lfg = LfgState();
}

void GameSession::lfgProposalResult(bool accept, uint32_t nowMs) {
    if (!lfg.proposal) return;
    Writer w;
    w.u32(lfg.proposalId);
    w.u8(accept ? 1 : 0);
    send(CMSG_LFG_PROPOSAL_RESULT, w.b, nowMs);
    lfg.proposal = false;
    if (!accept) lfg.queued = false;
}

void GameSession::lfgTeleport(bool out, uint32_t nowMs) {
    if (!lfg.active || !lfg.dungeonId) return;
    Writer w;
    w.u8(out ? 1 : 0);
    send(CMSG_LFG_TELEPORT, w.b, nowMs);
}

void GameSession::joinBattleground(uint32_t battlegroundId, uint32_t nowMs, uint32_t instanceId) {
    const WorldObject* me = selfObject();
    if (!me || me->level() < 10) return;
    const Battleground* selected = nullptr;
    for (const Battleground& bg : battlegrounds.all())
        if (bg.id == battlegroundId) { selected = &bg; break; }
    if (!selected || me->level() < selected->minLevel) return;
    Writer w;
    w.u64(0);                       // no battlemaster when joining from the client list
    w.u32(battlegroundId);
    w.u32(instanceId);
    w.u8(0);                        // solo queue
    send(CMSG_BATTLEMASTER_JOIN, w.b, nowMs);
    battleground.queued = true;
    battleground.battlegroundId = battlegroundId;
    battleground.instanceId = instanceId;
}

void GameSession::requestBattlefieldList(uint32_t battlegroundId, uint32_t nowMs) {
    if (battlegroundId == 0) return;
    const WorldObject* me = selfObject();
    if (!me || me->level() < 10) return;
    bool found = false;
    for (const Battleground& bg : battlegrounds.all())
        if (bg.id == battlegroundId && me->level() >= bg.minLevel) { found = true; break; }
    if (!found) return;
    Writer w;
    w.u32(battlegroundId);
    w.u8(0); // requested from the battleground list
    w.u8(1); // can gain XP
    send(BattlegroundWire::CMSG_BATTLEFIELD_LIST, w.b, nowMs);
    battlefieldList = BattlefieldList();
    battlefieldList.battlegroundId = battlegroundId;
}

void GameSession::battlefieldPort(bool enter, uint32_t nowMs) {
    if (!battleground.queued || (enter && !battleground.ready)) return;
    Writer w;
    w.u8(battleground.arenaType);
    w.u8(0);
    w.u32(battleground.battlegroundId);
    w.u16(0);
    w.u8(enter ? 1 : 0);
    send(BattlegroundWire::CMSG_BATTLEFIELD_PORT, w.b, nowMs);
    if (enter) {
        battleground.ready = false;
        battleground.hidden = false;
    } else {
        battleground = BattlegroundState();
    }
}

void GameSession::attach(WorldClient& wc, uint32_t nowMs) {
    wc_ = &wc;
    self_ = wc.playerGuid();
    selfName.clear();
    for (const auto& c : wc.characters())
        if (c.guid == self_) selfName = c.name;
    map_ = wc.mapId();
    teleported_ = false;
    transferPending_ = false;
    transferMap_ = 0;
    transferTransportEntry_ = 0;   // 7.24
    transportSpawnPending_ = false;
    now_ = nowMs;
    objects.clear();
    objects.setSelf(self_);
    askedNames_.clear();
    askedCreatures_.clear();
    askedGos_.clear();
    chat.clear();
    hits.clear();
    target_ = 0;
    attackWanted_ = attackOn_ = faceRequest_ = false;
    attackError_ = 0;
    lootGuid_ = 0;
    lootWindow = LootWindow();
    lastLoot.clear();
    pet = PetState();     // 7.07: another character (or the same one again) - its pet comes with SMSG_PET_SPELLS
    stable = StableWindow();
    petCdEnd_.clear();
    petCdLen_.clear();
    petGoneMs_ = 0;
    petMoodSeen_ = 0;
    petMoodWarnMs_ = 0;
    gossip = GossipMenu();
    corpse = CorpseInfo();
    resurrectOffer = ResurrectOffer();
    spiritHealerConfirm = 0;
    reclaimAt_ = corpseAskedMs_ = invScanMs_ = 0;
    lastLife_ = Life::Alive;
    lifeSeen_ = false;
    uiErrors.clear();
    xpGains.clear();
    channels_.clear();    // the server dropped us from every channel at logout
    autoZone_ = 0;
    autoJoined_.clear();
    autoLfg_ = false;
    itemAsked_.clear();   // the item cache (items_) survives: static data
    itemWanted_.clear();
    pendingItemUses_.clear();
    itemEnchantTimers_.clear();   // 7.16: enchant countdowns belong to the old session
    spells.clear();
    completedAchievements.clear();
    achievementCriteria.clear();
    lfg = LfgState();
    battleground = BattlegroundState();
    battlefieldList = BattlefieldList();
    talentInfoSeen_ = false;
    talentPointsFromInfo_ = 0;
    talentRanks_.clear();
    glyphs_.fill(0);
    glyphInfoSeen_ = false;
    actionBar = {};
    actionBarSeen = false;
    cast = CastState();
    cooldownEnd_.clear();
    unitCasts_.clear();
    gcdEnd_ = 0;
    lastCastFail = 0xFFFFFFFFu;
    rep = ReputationState();   // the faction table (factions.txt) stays: static data
    vendor = VendorWindow();
    questDialog = QuestDialog();
    questStatus_.clear();
    statusAskedMs_.clear();
    questAsked_.clear();      // the quest cache (quests_) survives: static data
    questWanted_.clear();
    questPoiQuests_.clear();
    questPoiQueryIds_.clear();
    questLogIds_.clear();
    questLogSeen_ = false;
    questLogHash_ = questLevel_ = statusRefreshMs_ = 0;
    statusRefreshPending_ = statusRefreshIssued_ = false;
    statusRefreshIssuedMs_ = 0;
    statusScanPending_ = true;
    statusScanPositionValid_ = false;
    statusScanX_ = statusScanY_ = 0;
    pendingItemLines_.clear();
    pendingSells_.clear();
    pendingRepair_ = PendingRepair();
    trainer = TrainerWindow();
    binderConfirm = 0;
    party = Party();
    groupInviteFrom.clear();
    bindPending_ = false;
    friends.clear();
    ignored.clear();
    friendsSeen = false;
    guild = GuildState();
    guildInviteFrom.clear();
    guildInviteName.clear();
    bank = BankWindow();
    guildBank = GuildBankState();
    taxi = TaxiWindow();
    mail = MailWindow();
    newMail = false;
    auction = AuctionWindow();
    trade = TradeState();
    mailTextAsked_.clear();
    for (MirrorTimer& m : mirror) m = MirrorTimer();
    envDamageTaken = lastEnvDamageMs = 0;
    fishBiteMs = 0;
    fishBiteGuid = 0;
    runes = {};
    runePowerMask = runePowerMs = 0;
    const float* p = wc.position();
    mover = Mover();   // a new session: default speeds, no water walking / walk mode from the last one
    mover.setGuid(self_);
    mover.reset(p[0], p[1], p[2], wc.orientation(), nowMs);
    wc.onPacket = [this](const Packet& pk) { handle(pk.opcode, pk.data, now_); };
    sendActiveMover(nowMs);
    send(CMSG_READY_FOR_ACCOUNT_DATA_TIMES, {}, nowMs);
}

const WorldObject* GameSession::selfObject() const {
    if (self_) return objects.find(self_);
    for (auto& [g, o] : objects.all())
        if (o.self) return &o;
    return nullptr;
}

void GameSession::detach() {
    if (wc_) wc_->onPacket = nullptr;
    wc_ = nullptr;
}

void GameSession::sendActiveMover(uint32_t nowMs) {
    Writer w;
    w.u64(self_);
    send(CMSG_SET_ACTIVE_MOVER, w.b, nowMs);
}

void GameSession::send(uint16_t op, const Bytes& data, uint32_t nowMs) {
    if (tap) tap(nowMs, 1, op, data);
    ++stats.packetsOut;
    if (wc_) wc_->send(op, data);
}

void GameSession::update(uint32_t nowMs) {
    now_ = nowMs;
    const uint32_t positionalFlags = (uint32_t)MoveFlag::MaskMoving |
                                      (uint32_t)MoveFlag::Jumping |
                                      (uint32_t)MoveFlag::FallingFar;
    if (consumableAnimationActive_) {
        const bool attacked = std::any_of(hits.begin(), hits.end(), [&](const MeleeHit& hit) {
            return hit.attacker != self_ && hit.victim == self_ &&
                   static_cast<int32_t>(hit.ms - consumableAnimationStartMs_) >= 0;
        });
        if ((mover.info().flags & positionalFlags) || attacked) cancelConsumableAnimation(nowMs);
    }
    if (mover.info().flags & positionalFlags) {
        if (cast.active && cast.durMs != 0) {
            bool channel = cast.channel;
            if (const WorldObject* me = selfObject())
                channel = channel || me->field(UF::UNIT_CHANNEL_SPELL) != 0;
            if (!channel || cast.restoration) cancelCast(nowMs);
        }
        if (lootWindow.open) closeLoot(nowMs);
    }
    for (OutPacket& p : mover.queue()) send(p.opcode, p.data, nowMs);
    mover.queue().clear();
    sendQueries(nowMs);
    updateLife(nowMs);
    if (nowMs - invScanMs_ >= 1000 || !invScanMs_) {   // names for everything we carry (the bag page)
        invScanMs_ = nowMs ? nowMs : 1;
        for (const InvItem& it : inventory())
            if (it.entry) itemInfo(it.entry);
    }
    updateQuests(nowMs);
    updateVendor(nowMs);
    updateServices(nowMs);
    updatePet(nowMs);
    updateGuildNames(nowMs);
    sendItemQueries(nowMs);
    // 6.87: the fight is over when what we were hitting is dead or gone. vMaNGOS sends SMSG_ATTACKSTOP when the victim dies,
    // before the update that says it is dead: the check at ATTACKSTOP saw it alive and the wish to attack stayed on, which
    // kept the player in combat mode (ready stance, strafing camera) after every kill.
    if (attackWanted_ || attackOn_) {
        const WorldObject* t = target_ ? objects.find(target_) : nullptr;
        if (!t || (t->isUnitLike() && t->dead())) attackWanted_ = attackOn_ = false;
    }
    // 7.19: a charge landed (or we walked into reach): start the auto-attack it deferred, now the server will take it.
    // A target that died or is gone drops it; so does a cast whose answer never came (below).
    if (attackAfterCast_ && !cast.active) {
        const WorldObject* t = target_ ? objects.find(target_) : nullptr;
        const WorldObject* me = selfObject();
        if (!t || !me || me->dead() || (t->isUnitLike() && t->dead()) ||
            nowMs - attackAfterCastMs_ > 8000)   // it ran: a charge that never got us there starts nothing later
            attackAfterCast_ = 0;
        else if (!attackWanted_ && targetInMelee()) { attackAfterCast_ = 0; startAttack(nowMs); }
    }
    retryAttack(nowMs);   // 7.19: an attack the server refused from out of reach starts when we get there
    expireRolls(nowMs);   // 6.88
    // A cast whose SPELL_GO / failure never arrived must not block the bar for ever.
    if (cast.active && nowMs - cast.startMs > cast.durMs + 2000) { cast = CastState(); attackAfterCast_ = 0; }
}

bool GameSession::takeTransferPending(uint32_t* map) {
    if (!transferPending_) return false;
    transferPending_ = false;
    if (map) *map = transferMap_;
    return true;
}

bool GameSession::selfServerMove(uint32_t nowMs, float pos[3], float* yaw, bool* taxi) const {
    const WorldObject* me = selfObject();
    if (!me || !me->pathRunning(nowMs)) return false;
    me->positionAt(nowMs, pos, yaw);
    if (taxi) *taxi = me->taxiFlight();
    return true;
}

void GameSession::endSelfServerMove(const float pos[3], float yaw, uint32_t nowMs) {
    WorldObject* me = objects.find(self_);
    if (!me) me = objects.find(objects.self());
    const bool taxi = me && me->taxiFlight();
    const uint32_t splineId = me ? me->pathSplineId : 0;
    float end[3] = {pos[0], pos[1], pos[2]};
    float endYaw = yaw;
    if (me && me->pathActive) me->positionAt(nowMs, end, &endYaw);   // the exact end of the spline, not the last frame
    else if (me && me->hasPos) {                                    // a stop packet: the server's place
        end[0] = me->mv.x; end[1] = me->mv.y; end[2] = me->mv.z; endYaw = me->mv.o;
    }
    if (me) {
        me->mv.x = end[0]; me->mv.y = end[1]; me->mv.z = end[2];
        me->mv.o = normalizeAngle(endYaw);
        me->mv.flags &= ~(uint32_t)MoveFlag::MaskMoving;
        me->hasPos = true;
        me->posMs = nowMs;
        me->pathActive = false;
        me->pathSmooth = false;
        me->pathDurMs = 0;
        me->path.clear();
    }
    mover.reset(end[0], end[1], end[2], endYaw, nowMs);
    // 7.20: the server started the spline on us and waits for CMSG_MOVE_SPLINE_DONE. Until it arrives vMaNGOS drops
    // every movement packet (Unit::HasPendingSplineDone), so the player stays at the spline's start server-side: blows
    // cannot land there (out of range), the grid does not load, and a relog puts us back. Not for a taxi: that one the
    // server ends itself and the client had never confirmed it.
    if (me) me->pathSplineId = 0;
    if (!taxi && splineId) {
        Writer w;
        w.packedGuid(self_);
        writeMovementInfo(w, mover.snapshot(nowMs));
        w.u32(splineId);
        send(CMSG_MOVE_SPLINE_DONE, w.b, nowMs);
    }
}

bool GameSession::takeTeleport(float pos[3], float* orient) {
    if (!teleported_) return false;
    teleported_ = false;
    const MovementInfo& m = mover.info();
    pos[0] = m.x; pos[1] = m.y; pos[2] = m.z;
    if (orient) *orient = m.o;
    return true;
}

bool GameSession::takeTransportSpawn(TransportSpawn* out) {
    if (!transportSpawnPending_) return false;
    transportSpawnPending_ = false;
    if (out) *out = transportSpawn_;
    return true;
}

void GameSession::ackForced(uint16_t ackOp, uint64_t guid, uint32_t counter, uint32_t nowMs, const float* speed) {
    Writer w;
    w.packedGuid(guid);
    w.u32(counter);
    writeMovementInfo(w, mover.snapshot(nowMs));
    if (speed) w.f32(*speed);
    send(ackOp, w.b, nowMs);
}

void GameSession::sendQueries(uint32_t nowMs) {
    for (uint64_t g : objects.takeCreated()) {
        const WorldObject* o = objects.find(g);
        if (!o || o->self) continue;
        Writer w;
        if (o->type == ObjType::Player) {
            if (objects.hasPlayerName(g) || !askedNames_.insert(g).second) continue;
            w.u64(g);
            send(ObjOp::CMSG_NAME_QUERY, w.b, nowMs);
        } else if (o->type == ObjType::Unit && o->entry()) {
            if (objects.hasCreatureInfo(o->entry()) || !askedCreatures_.insert(o->entry()).second) continue;
            w.u32(o->entry());
            w.u64(g);
            send(ObjOp::CMSG_CREATURE_QUERY, w.b, nowMs);
        } else if (o->type == ObjType::GameObject && o->entry()) {
            if (objects.hasGameObjectInfo(o->entry()) || !askedGos_.insert(o->entry()).second) continue;
            w.u32(o->entry());
            w.u64(g);
            send(ObjOp::CMSG_GAMEOBJECT_QUERY, w.b, nowMs);
        } else {
            continue;
        }
        ++stats.queries;
    }
}

float GameSession::gameHour(uint32_t nowMs) const {
    if (!clock.set) return -1.0f;
    double m = (double)clock.baseMinutes + (double)(uint32_t)(nowMs - clock.atMs) / 1000.0 * (double)clock.minutesPerSec;
    m = std::fmod(m, 1440.0);
    if (m < 0) m += 1440.0;
    return (float)(m / 60.0);
}

bool GameSession::handle(uint16_t op, const Bytes& data, uint32_t nowMs) {
    if (tap) tap(nowMs, 0, op, data);
    if (objects.handle(op, data, nowMs)) {
        if (op == ObjOp::SMSG_UPDATE_OBJECT || op == ObjOp::SMSG_COMPRESSED_UPDATE_OBJECT ||
            op == ObjOp::SMSG_DESTROY_OBJECT || op == ObjOp::SMSG_MONSTER_MOVE ||
            op == ObjOp::SMSG_MONSTER_MOVE_TRANSPORT || op == ObjOp::SMSG_COMPRESSED_MOVES)
            statusScanPending_ = true;
        if (!self_ && !wc_)   // replays: take our GUID from the object the server flagged as SELF
            if (const WorldObject* me = selfObject()) { self_ = me->guid; objects.setSelf(self_); }
        return true;
    }
    Reader r(data);
    switch (op) {
        case SMSG_ALL_ACHIEVEMENT_DATA: {
            std::unordered_set<uint32_t> earned;
            std::unordered_map<uint32_t, uint32_t> criteria;
            while (r.left() >= 4) {
                const uint32_t id = r.u32();
                if (id == 0xFFFFFFFFu) break;
                r.u32();                  // date
                if (r.bad || !id) return true;
                earned.insert(id);
            }
            while (r.left() >= 4) {
                const uint32_t id = r.u32();
                if (id == 0xFFFFFFFFu) break;
                const uint64_t quantity = r.u64();
                r.packedGuid();            // player GUID
                r.u32();                   // flags
                r.u32();                   // date
                r.u32();                   // time from start
                r.u32();                   // time from creation
                if (r.bad || !id) return true;
                criteria[id] = (uint32_t)quantity;
            }
            if (!r.bad) {
                completedAchievements = std::move(earned);
                achievementCriteria = std::move(criteria);
            }
            return true;
        }
        case SMSG_CRITERIA_UPDATE: {
            const uint32_t id = r.u32();
            const uint64_t quantity = r.u64();
            r.packedGuid();               // player GUID
            r.u32();                       // flags
            r.u32();                       // current time
            r.u32();                       // elapsed time
            r.u32();                       // creation time
            if (!r.bad && id) achievementCriteria[id] = (uint32_t)quantity;
            return true;
        }
        case SMSG_ACHIEVEMENT_EARNED: {
            const uint64_t earner = r.packedGuid();
            const uint32_t id = r.u32();
            r.u32();                       // timestamp
            r.u32();                       // initial achievement count
            if (!r.bad && id && earner == self_) completedAchievements.insert(id);
            return true;
        }
        case SMSG_UPDATE_LFG_LIST:
            return true;
        case SMSG_LFG_QUEUE_STATUS: {
            LfgQueueStatus update;
            if (!parseLfgQueueStatus(data, &update)) return true;
            lfg.dungeonId = update.dungeonEntry & 0x00FFFFFFu;
            lfg.averageWaitSeconds = update.averageWaitSeconds;
            lfg.roleWaitSeconds = update.roleWaitSeconds;
            lfg.tankWaitSeconds = update.tankWaitSeconds;
            lfg.healerWaitSeconds = update.healerWaitSeconds;
            lfg.dpsWaitSeconds = update.dpsWaitSeconds;
            lfg.tanksNeeded = update.tanksNeeded;
            lfg.healersNeeded = update.healersNeeded;
            lfg.dpsNeeded = update.dpsNeeded;
            lfg.secondsQueued = update.secondsQueued;
            lfg.queueStatusMs = nowMs;
            lfg.queueStatusKnown = true;
            lfg.queued = true;
            lfg.proposal = false;
            lfg.active = false;
            return true;
        }
        case SMSG_LFG_UPDATE_PLAYER: {
            r.u8();                         // update type
            const bool joined = r.u8() != 0;
            if (r.bad) return true;
            if (!joined) {
                lfg = LfgState();
            } else {
                const bool queued = r.u8() != 0;
                r.u8(); r.u8();             // no-partial-clear, achievements
                const uint8_t count = r.u8();
                if (r.bad || count > 50 || (size_t)count * 4 > r.left()) return true;
                uint32_t selected = 0;
                for (uint8_t i = 0; i < count; ++i) {
                    uint32_t entry = r.u32() & 0x00FFFFFFu;
                    if (!selected) selected = entry;
                }
                r.cstr();
                if (r.bad) return true;
                lfg.queued = queued;
                lfg.active = !queued;
                if (selected) lfg.dungeonId = selected;
                if (!queued) lfg.queueStatusKnown = false;
            }
            return true;
        }
        case SMSG_LFG_PROPOSAL_UPDATE: {
            LfgProposalUpdate update;
            if (!parseLfgProposalUpdate(data, &update)) return true;
            lfg.dungeonId = update.dungeonEntry & 0x00FFFFFFu;
            lfg.proposalMembers = std::move(update.members);
            lfg.proposalId = update.proposalId;
            if (update.state == 0) {
                lfg.proposal = !update.silent;
                lfg.queued = true;
                lfg.active = false;
            } else if (update.state == 1) {
                lfg.proposal = false;
                lfg.proposalId = 0;
                lfg.queued = true;
                lfg.active = false;
            } else {
                lfg.proposal = false;
                lfg.proposalId = 0;
                lfg.queued = false;
                lfg.active = true;
                lfg.queueStatusKnown = false;
            }
            return true;
        }
        case BattlegroundWire::SMSG_BATTLEFIELD_LIST: {
            BattlefieldList update;
            if (!parseBattlefieldList(data, &update)) return true;
            if (update.battlegroundId == battlefieldList.battlegroundId) battlefieldList = std::move(update);
            return true;
        }
        case BattlegroundWire::SMSG_BATTLEFIELD_STATUS: {
            BattlefieldStatus update;
            if (!parseBattlefieldStatus(data, &update)) return true;
            if (update.status == 0) {
                battleground = BattlegroundState();
                return true;
            }
            battleground.slot = (uint8_t)std::min<uint32_t>(update.queueSlot, 255);
            battleground.arenaType = update.arenaType;
            battleground.battlegroundId = update.battlegroundId;
            battleground.minLevel = update.minLevel;
            battleground.maxLevel = update.maxLevel;
            battleground.instanceId = update.instanceId;
            battleground.status = update.status;
            battleground.averageWaitMs = update.averageWaitMs;
            battleground.timeInQueueMs = update.timeInQueueMs;
            battleground.inviteTimeoutMs = update.inviteTimeoutMs;
            battleground.mapId = update.mapId;
            battleground.queued = update.status == 1 || update.status == 2;
            battleground.ready = update.status == 2;
            battleground.hidden = false;
            return true;
        }
        case SMSG_CONVERT_RUNE: {
            const uint8_t slot = r.u8(), type = r.u8();
            if (!r.bad && slot < runes.size() && type <= 3) {
                runes[slot].type = type;
                runes[slot].seen = true;
            }
            return true;
        }
        case SMSG_RESYNC_RUNES: {
            const uint32_t count = r.u32();
            if (r.bad || count > runes.size() || r.left() < count * 2u) return true;
            std::array<RuneState, 6> updated{};
            for (uint32_t i = 0; i < count; ++i) {
                updated[i].type = r.u8();
                updated[i].progress = r.u8();
                updated[i].seen = updated[i].type <= 3;
            }
            if (!r.bad) runes = updated;
            return true;
        }
        case SMSG_ADD_RUNE_POWER:
            runePowerMask = r.u32();
            runePowerMs = r.bad ? 0 : nowMs;
            return true;
        case SMSG_UPDATE_COMBO_POINTS: {
            const uint64_t target = r.left() == 9 ? r.u64() : r.packedGuid();
            const uint8_t points = r.u8();
            if (!r.bad && points <= 5) {
                comboTarget = target;
                comboPoints = points;
            }
            return true;
        }
        case SMSG_ACCOUNT_DATA_TIMES: {
            r.u32();
            r.u8();
            const uint32_t mask = r.u32();
            if (r.bad || (mask & ~0xFFu)) return true;
            uint32_t count = 0;
            for (uint32_t bits = mask; bits; bits &= bits - 1) ++count;
            if (count > r.left() / 4) return true;
            for (uint32_t i = 0; i < 8; ++i)
                if (mask & (1u << i)) r.u32();
            return true;
        }
        case SMSG_TUTORIAL_FLAGS:
            for (int i = 0; i < 8; ++i) r.u32();
            return true;
        case SMSG_FEATURE_SYSTEM_STATUS:
        case SMSG_LOGIN_VERIFY_WORLD:
            return true;
        case SMSG_TIME_SYNC_REQ: {
            const uint32_t counter = r.u32();
            if (r.bad || r.left() != 4) return true;
            r.u32();
            if (r.bad) return true;
            Writer w;
            w.u32(counter);
            w.u32(nowMs);
            send(CMSG_TIME_SYNC_RESP, w.b, nowMs);
            return true;
        }
        case MoveOp::TeleportAck: {   // server-initiated teleport within the map
            uint64_t g = r.packedGuid();
            uint32_t counter = r.u32();
            MovementInfo m;
            if (!readMovementInfo(r, m)) return true;
            if (g != self_) {
                if (WorldObject* o = objects.find(g)) { o->mv = m; o->posMs = nowMs; o->pathActive = false; }
                return true;
            }
            mover.reset(m.x, m.y, m.z, m.o, nowMs);
            Writer w;
            w.packedGuid(self_);
            w.u32(counter);
            w.u32(nowMs);
            send(MoveOp::TeleportAck, w.b, nowMs);
            // The server set our position itself and ignores movement until this ACK;
            // anything still queued was measured from the old spot.
            mover.queue().clear();
            teleported_ = true;
            transferTransportEntry_ = 0;   // 7.24: a plain teleport is no transport transfer
            transportSpawnPending_ = false;
            triggerWatch.rearm();   // we stand where the server put us: no trigger fires until we walk into one
            ++stats.teleports;
            return true;
        }
        case SMSG_NEW_WORLD: {
            map_ = r.u32();
            float x = r.f32(), y = r.f32(), z = r.f32(), o = r.f32();
            if (r.bad) return true;
            questStatus_.clear();
            statusAskedMs_.clear();
            statusScanPending_ = true;
            statusScanPositionValid_ = false;
            const bool byTransport = transferTransportEntry_ != 0;
            // The server has confirmed a passenger transfer. Keep that already-known ship even if the destination
            // map does not immediately re-announce it; discard the rest of the old world's objects as usual.
            ObjectTable::TransportMemory carriedShip;
            if (byTransport) {
                for (const auto& m : objects.transportMemory(nowMs)) {
                    if (m.entry == transferTransportEntry_ && m.guid == mover.info().transportGuid) { carriedShip = m; break; }
                }
            }
            objects.clear();
            objects.setSelf(self_);
            if (carriedShip.guid) objects.restoreTransport(carriedShip, nowMs);
            triggerWatch.rearm();
            mover.queue().clear();   // anything still queued was measured in the old world / on the old transport
            if (byTransport) {
                // 7.24: on a transport the server sends the offset on it, not a world position (vMaNGOS
                // Player::SendNewWorld: m_movementInfo.GetTransportPos()). main.cpp waits for the transport object in the
                // new map, puts the offset on it and only then has a world position to load the ground around.
                transportSpawn_ = TransportSpawn{transferTransportEntry_, x, y, z, o};
                transportSpawnPending_ = true;
                teleported_ = false;
            } else {
                mover.reset(x, y, z, o, nowMs);
                transportSpawnPending_ = false;
                teleported_ = true;
            }
            transferTransportEntry_ = 0;
            send(MoveOp::WorldportAck, {}, nowMs);
            sendActiveMover(nowMs);
            ++stats.newWorlds;
            return true;
        }
        // 6.60: the server's clock (the sky's time of day): a packed time (minute 0-5, hour 6-10, weekday 11-13, day 14-19, month 20-23,
        // year 24-28 - the realm's real time of day, vMaNGOS sends the wall clock) and, in two of them, the speed in game minutes per
        // second (1/60: the clock keeps realm time)
        case SMSG_LOGIN_SETTIMESPEED:
        case SMSG_GAMESPEED_SET:
        case SMSG_GAMETIME_UPDATE:
        case SMSG_GAMETIME_SET: {
            const uint32_t packed = r.u32();
            const bool hasSpeed = op == SMSG_LOGIN_SETTIMESPEED || op == SMSG_GAMESPEED_SET;
            const float speed = hasSpeed ? r.f32() : clock.minutesPerSec;
            if (r.bad) return true;
            const uint32_t minute = packed & 0x3F, hour = (packed >> 6) & 0x1F;
            if (minute > 59 || hour > 23) return true;
            clock.set = true;
            clock.baseMinutes = (float)(hour * 60 + minute);
            clock.atMs = nowMs;
            if (hasSpeed && speed > 0.0f && speed < 100.0f) clock.minutesPerSec = speed;
            ++clock.updates;
            return true;
        }
        case SMSG_TRANSFER_PENDING: {   // u32 map [, u32 transport entry, u32 old map id]: a new map is being loaded
            uint32_t m = r.u32();
            if (r.bad) return true;
            transferMap_ = m;
            transferPending_ = true;
            transportSpawnPending_ = false;
            transferTransportEntry_ = 0;
            if (r.left() >= 4) {
                transferTransportEntry_ = r.u32();   // 7.24: a ship / zeppelin carries us to the other continent
                if (r.left() >= 4) r.u32();          // the old map id (the new world's local position is enough)
            }
            return true;
        }
        case SMSG_FORCE_RUN_SPEED_CHANGE:
        case SMSG_FORCE_RUN_BACK_SPEED_CHANGE:
        case SMSG_FORCE_SWIM_SPEED_CHANGE:
        case SMSG_FORCE_WALK_SPEED_CHANGE:
        case SMSG_FORCE_SWIM_BACK_SPEED_CHANGE:
        case SMSG_FORCE_FLIGHT_SPEED_CHANGE:
        case SMSG_FORCE_FLIGHT_BACK_SPEED_CHANGE: {
            uint64_t g = r.packedGuid();
            uint32_t counter = r.u32();
            float speed = r.f32();
            if (r.bad || !(speed > 0.1f && speed < 100.0f)) return true;
            if (g != self_) return true;
            MoveSpeeds& s = mover.speeds;
            uint16_t ack = 0;
            switch (op) {
                case SMSG_FORCE_RUN_SPEED_CHANGE: s.run = speed; ack = CMSG_FORCE_RUN_SPEED_CHANGE_ACK; break;
                case SMSG_FORCE_RUN_BACK_SPEED_CHANGE: s.runBack = speed; ack = CMSG_FORCE_RUN_BACK_SPEED_CHANGE_ACK; break;
                case SMSG_FORCE_SWIM_SPEED_CHANGE: s.swim = speed; ack = CMSG_FORCE_SWIM_SPEED_CHANGE_ACK; break;
                case SMSG_FORCE_WALK_SPEED_CHANGE: s.walk = speed; ack = CMSG_FORCE_WALK_SPEED_CHANGE_ACK; break;
                case SMSG_FORCE_SWIM_BACK_SPEED_CHANGE: s.swimBack = speed; ack = CMSG_FORCE_SWIM_BACK_SPEED_CHANGE_ACK; break;
                case SMSG_FORCE_FLIGHT_SPEED_CHANGE: s.flight = speed; ack = CMSG_FORCE_FLIGHT_SPEED_CHANGE_ACK; break;
                default: s.flightBack = speed; ack = CMSG_FORCE_FLIGHT_BACK_SPEED_CHANGE_ACK; break;
            }
            ackForced(ack, self_, counter, nowMs, &speed);
            ++stats.speedChanges;
            return true;
        }
        case SMSG_FORCE_MOVE_ROOT:
        case SMSG_FORCE_MOVE_UNROOT: {
            uint64_t g = r.packedGuid();
            uint32_t counter = r.u32();
            if (r.bad || g != self_) return true;
            bool root = op == SMSG_FORCE_MOVE_ROOT;
            mover.setRooted(root);
            ackForced(root ? CMSG_FORCE_MOVE_ROOT_ACK : CMSG_FORCE_MOVE_UNROOT_ACK, self_, counter, nowMs, nullptr);
            ++stats.roots;
            return true;
        }
        default:
            return handleSocial(op, data, nowMs) || handleSpells(op, data, nowMs) || handleItems(op, data, nowMs) ||
                   handleLife(op, data, nowMs) || handleFactions(op, data, nowMs) || handleVendor(op, data, nowMs) ||
                   handleQuests(op, data, nowMs) || handleGroup(op, data, nowMs) || handleFriends(op, data, nowMs) ||
                   handleServices(op, data, nowMs) || handleMail(op, data, nowMs) || handleAuction(op, data, nowMs) ||
                   handleTrade(op, data, nowMs) || handleWater(op, data, nowMs) || handlePet(op, data, nowMs);
    }
}

// ------------------------------------------------------------------ packet log
bool PacketLog::open(const char* path) {
    close();
    f_ = fopen(path, "wb");
    if (!f_) return false;
    setvbuf(f_, nullptr, _IOFBF, 64 * 1024);   // SD card: write in big chunks
    fwrite("W3DL", 1, 4, f_);
    return true;
}

void PacketLog::write(uint32_t ms, int dir, uint16_t op, const Bytes& data) {
    if (!f_) return;
    uint8_t h[11];
    uint32_t len = (uint32_t)data.size();
    memcpy(h, &ms, 4);
    h[4] = (uint8_t)dir;
    memcpy(h + 5, &op, 2);
    memcpy(h + 7, &len, 4);
    fwrite(h, 1, sizeof h, f_);
    if (len) fwrite(data.data(), 1, len, f_);
}

void PacketLog::close() {
    if (f_) fclose(f_);
    f_ = nullptr;
}

bool readPacketLog(const char* path, std::vector<LoggedPacket>& out) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    char magic[4];
    bool ok = fread(magic, 1, 4, f) == 4 && memcmp(magic, "W3DL", 4) == 0;
    uint8_t h[11];
    while (ok && fread(h, 1, sizeof h, f) == sizeof h) {
        LoggedPacket p;
        uint32_t len;
        memcpy(&p.ms, h, 4);
        p.dir = h[4];
        memcpy(&p.opcode, h + 5, 2);
        memcpy(&len, h + 7, 4);
        if (len > (16u << 20)) { ok = false; break; }
        p.data.resize(len);
        if (len && fread(p.data.data(), 1, len, f) != len) { ok = false; break; }
        out.push_back(std::move(p));
    }
    fclose(f);
    return ok;
}

}  // namespace w3n
