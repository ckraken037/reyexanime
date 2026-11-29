// game.hpp — stage 5 in-world session on top of WorldClient: object table,
// own movement (Mover), server-forced movement (teleport, speed, root) with the
// acknowledgements vanilla servers expect, name/creature/gameobject queries.
//
// Usage: once WorldClient is InWorld, call attach(); then every frame
// mover.update(...) with the local player's state and session.update(nowMs).
#pragma once
#include <array>
#include <cstdio>
#include <deque>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "client.hpp"
#include "battleground_wire.hpp"
#include "factions.hpp"
#include "objects.hpp"
#include "quest_poi.hpp"
#include "tables.hpp"

namespace w3n {

// ---------------------------------------------------------------- chat, target, melee, loot (stage 5.6/5.7)
// ChatMsg values from TrinityCore/AzerothCore 3.3.5a.
namespace Chat {
enum : uint8_t {
    System = 0x00, Say = 0x01, Party = 0x02, Raid = 0x03, Guild = 0x04, Officer = 0x05, Yell = 0x06,
    Whisper = 0x07, WhisperForeign = 0x08, WhisperInform = 0x09, Emote = 0x0A, TextEmote = 0x0B,
    MonsterSay = 0x0C, MonsterParty = 0x0D, MonsterYell = 0x0E, MonsterWhisper = 0x0F, MonsterEmote = 0x10,
    Channel = 0x11, ChannelJoin = 0x12, ChannelLeave = 0x13,
    ChannelNotice = 0x15, Afk = 0x17, Dnd = 0x18, Ignored = 0x19, Skill = 0x1A, Loot = 0x1B,
    RaidLeader = 0x27, RaidWarning = 0x28, Battleground = 0x2C, BattlegroundLeader = 0x2D,
    Achievement = 0x30, GuildAchievement = 0x31,
    // not from the server: lines the session writes itself (combat, XP, loot, errors)
    Local = 0xFE,
};
const char* typeName(uint8_t type);
}

struct ChatLine {
    uint32_t ms = 0;
    uint8_t type = 0;
    uint32_t lang = 0;
    uint64_t sender = 0;
    std::string name;      // sender (player names arrive later through the name cache: see GameSession::lineText)
    std::string channel;   // Channel: its name; Whisper/WhisperInform: the other side's name when known
    std::string text;
};

// One blow: a melee swing (SMSG_ATTACKERSTATEUPDATE), spell damage (SMSG_SPELLNONMELEEDAMAGELOG), a damage-over-time
// tick (SMSG_PERIODICAURALOG) or a damage shield (SMSG_SPELLDAMAGESHIELD). The HUD draws the floating number from it.
struct MeleeHit {
    uint32_t ms = 0;
    uint64_t attacker = 0, victim = 0;
    int32_t damage = 0;
    uint32_t hitInfo = 0, victimState = 0;
    uint32_t spell = 0;      // 7.21: the spell that dealt it (0 for a swing)
    bool miss() const { return (hitInfo & 0x10) != 0; }
    bool crit() const { return (hitInfo & 0x80) != 0; }
};

enum : uint8_t { kLootSlotAllow = 0, kLootSlotOwner = 4 };
struct LootSlot {
    uint8_t slot = 0;
    uint32_t itemId = 0, count = 0;
    uint8_t lootSlotType = kLootSlotAllow;
    bool lootable() const { return lootSlotType == kLootSlotAllow || lootSlotType == kLootSlotOwner; }
};

// ---------------------------------------------------------------- spells (stage 5.8)
// Spell names: optional text file written by w3dconv (one "id<TAB>name<TAB>rank" line per spell);
// without it a few level-1 spells are known by name and the rest show as "Spell <id>".
class SpellNames {
public:
    bool load(const char* path);                  // false if the file is missing
    std::string name(uint32_t id) const;          // "Heroic Strike" or "Spell 78"
    std::string rank(uint32_t id) const;          // "Rank 1" or ""
    bool known(uint32_t id) const;
    size_t size() const { return names_.size(); }
    void add(uint32_t id, const std::string& name, const std::string& rank);
    // UI stage 10: spells cast at a point on the ground (spells.txt "@ground id range radius"): nullptr for the others
    struct Ground { float range = 30, radius = 5; };
    const Ground* ground(uint32_t id) const { auto it = ground_.find(id); return it == ground_.end() ? nullptr : &it->second; }
    void addGround(uint32_t id, float range, float radius) { ground_[id] = Ground{range, radius}; }
    // 5.48: spells that need no unit target (Battle Shout, self buffs, around-the-caster areas; spells.txt "@self id"): the
    // client sends them without a target, as the original does - a selected enemy made the server refuse them.
    bool selfCast(uint32_t id) const { return selfCast_.count(id) != 0; }
    void addSelfCast(uint32_t id) { selfCast_.insert(id); }
    size_t selfCastCount() const { return selfCast_.size(); }
    // 7.11: helpful spells that take a friendly unit (Holy Light, Flash Heal ...; spells.txt "@friend id"): at an enemy, a dead
    // unit or nothing selected they go at ourselves, as the console versions of the game do (no clearing the target first)
    bool friendly(uint32_t id) const { return friend_.count(id) != 0; }
    void addFriendly(uint32_t id) { friend_.insert(id); }
    size_t friendlyCount() const { return friend_.size(); }   // 0 = spells.txt not loaded: we cannot tell what needs a target
    // 7.16: spells cast on another item (a lure on the fishing pole, a weapon oil, a sharpening stone, a poison;
    // spells.txt "@item id class subclassMask inventoryTypeMask mainHand"). The masks are Spell.dbc's EquippedItem*.
    struct ItemTarget {
        int32_t itemClass = -1;   // -1 = any item class
        uint32_t subMask = 0, invMask = 0;
        bool mainHand = false;    // SPELL_ATTR_HELD_ITEM_ONLY: only the item in the main hand (the original client picks it)
        bool fits(uint32_t cls, uint32_t subclass, uint32_t inventoryType) const {
            if (itemClass < 0) return true;
            if (cls != (uint32_t)itemClass) return false;
            if (subMask && (subclass >= 32 || !(subMask & (1u << subclass)))) return false;
            if (invMask && (inventoryType >= 32 || !(invMask & (1u << inventoryType)))) return false;
            return true;
        }
    };
    const ItemTarget* itemTarget(uint32_t id) const { auto it = itemTarget_.find(id); return it == itemTarget_.end() ? nullptr : &it->second; }
    void addItemTarget(uint32_t id, const ItemTarget& t) { itemTarget_[id] = t; }
    size_t itemTargetCount() const { return itemTarget_.size(); }
    // 7.16: the display name of an applied item enchantment (spells.txt "@enchant id name", SpellItemEnchantment.dbc:
    // "Fishing Lure +25", "Sharpened +3" ...); empty when the converter did not know it.
    std::string enchantName(uint32_t id) const { auto it = enchant_.find(id); return it == enchant_.end() ? std::string() : it->second; }
    void addEnchant(uint32_t id, const std::string& name) { enchant_[id] = name; }
    size_t enchantCount() const { return enchant_.size(); }
    // UI stage 12: the cooldowns of Spell.dbc (spells.txt "@cd id recovery category categoryRecovery onEvent", ms). The
    // 1.12 server does not send them for ordinary casts: the client starts them itself when its cast goes off.
    struct Cooldown { uint32_t rec = 0, category = 0, catRec = 0; bool onEvent = false; };
    const Cooldown* cooldown(uint32_t id) const { auto it = cd_.find(id); return it == cd_.end() ? nullptr : &it->second; }
    void addCooldown(uint32_t id, const Cooldown& c) { cd_[id] = c; }
    size_t cooldownCount() const { return cd_.size(); }
    size_t groundCount() const { return ground_.size(); }
    // 6.40: school of magic of a spell (1 holy, 2 fire, 3 nature, 4 frost, 5 shadow, 6 arcane; 0 physical / unknown; spells.txt "@school id n")
    uint8_t school(uint32_t id) const { auto it = school_.find(id); return it == school_.end() ? 0 : it->second; }
    void addSchool(uint32_t id, uint8_t s) { school_[id] = s; }
    // 6.64: cast time of a spell in ms (spells.txt "@cast id ms"; 0 = instant / unknown): our cast bar and animation start on send
    uint32_t castMs(uint32_t id) const { auto it = castMs_.find(id); return it == castMs_.end() ? 0 : it->second; }
    void addCastMs(uint32_t id, uint32_t ms) { castMs_[id] = ms; }
    size_t castMsCount() const { return castMs_.size(); }
    // 6.87: how a spell takes part in auto-attack (spells.txt "@combat id kind", Spell.dbc DmgClass / Attributes):
    // kCombatMelee - a melee ability at an enemy: the original client starts auto-attack with it (Sinister Strike,
    // Heroic Strike, Hamstring ...); kCombatRanged - fired with the ranged weapon (Auto Shot, Shoot, Arcane Shot ...: the
    // shooting animation); kCombatStops - SPELL_ATTR_STOP_ATTACK_TARGET (Gouge, Sap ...): auto-attack ends.
    enum : uint8_t { kCombatMelee = 1, kCombatRanged = 2, kCombatStops = 4 };
    uint8_t combat(uint32_t id) const { auto it = combat_.find(id); return it == combat_.end() ? 0 : it->second; }
    void addCombat(uint32_t id, uint8_t k) { combat_[id] = k; }
    size_t combatCount() const { return combat_.size(); }
    // 6.87: range of a spell at a unit (spells.txt "@range id min max", yards): nullptr = not known / self / melee reach
    struct Range { float min = 0, max = 0; };
    const Range* range(uint32_t id) const { auto it = range_.find(id); return it == range_.end() ? nullptr : &it->second; }
    void addRange(uint32_t id, float mn, float mx) { range_[id] = Range{mn, mx}; }
    // 6.95: passive spells (spells.txt "@passive id"): shown in the book, never bound to a button
    bool passive(uint32_t id) const { return passive_.count(id) != 0; }
    void addPassive(uint32_t id) { passive_.insert(id); }
    // 6.99: spells the game's book never lists (spells.txt "@hidden id": do-not-display, proficiencies, languages)
    bool hidden(uint32_t id) const { return hidden_.count(id) != 0; }
    void addHidden(uint32_t id) { hidden_.insert(id); }
    size_t passiveCount() const { return passive_.size(); }
    bool mount(uint32_t id) const { return mounts_.count(id) != 0; }
    void addMount(uint32_t id) { if (id) mounts_.insert(id); }
    SpellNames();
private:
    std::unordered_set<uint32_t> mounts_;
    std::unordered_set<uint32_t> passive_;
    std::unordered_set<uint32_t> hidden_;
    std::unordered_map<uint32_t, Range> range_;
    std::unordered_map<uint32_t, uint8_t> combat_;
    std::unordered_map<uint32_t, uint8_t> school_;
    std::unordered_map<uint32_t, uint32_t> castMs_;
    std::unordered_map<uint32_t, std::pair<std::string, std::string>> names_;
    std::unordered_map<uint32_t, Ground> ground_;
    std::unordered_set<uint32_t> selfCast_;
    std::unordered_set<uint32_t> friend_;
    std::unordered_map<uint32_t, ItemTarget> itemTarget_;
    std::unordered_map<uint32_t, std::string> enchant_;
    std::unordered_map<uint32_t, Cooldown> cd_;
};

struct ActionButton { uint32_t action = 0; uint8_t type = 0; };   // type 0 = spell (1.12: 0x40 macro, 0x80 item)

// A buff or debuff decoded from WotLK's SMSG_AURA_UPDATE payload.
struct AuraView {
    uint8_t slot = 0;
    uint32_t spell = 0;
    bool debuff = false, cancelable = false;
    uint8_t stacks = 1;
    uint32_t leftMs = 0;                // 0 = unknown / permanent
};
constexpr int kAuraSlots = 48, kBuffSlots = 32;

struct CastState {
    bool active = false;
    uint32_t spell = 0, startMs = 0, durMs = 0;   // durMs 0 = instant / unknown
    uint64_t target = 0;                           // SpellCastTargets unit / object (0 = itself / the ground)
    bool predicted = false;                        // 6.64: started by us on send (cast time from spells.txt), not yet confirmed by SMSG_SPELL_START
    bool channel = false;                          // SPELL_CHANNEL_START: movement does not cancel a normal channel
    bool restoration = false;                      // food/drink or another restoration cast: movement cancels it
};

// ---------------------------------------------------------------- items (stage 5.10)
// Static item data from SMSG_ITEM_QUERY_SINGLE_RESPONSE (vMaNGOS WorldSession::HandleItemQuerySingleOpcode).
struct ItemInfo {
    uint32_t entry = 0, cls = 0, subclass = 0, displayId = 0, quality = 0, flags = 0, buyPrice = 0, sellPrice = 0;
    uint32_t inventoryType = 0, itemLevel = 0, requiredLevel = 0, maxStack = 1, containerSlots = 0;
    uint32_t armor = 0, delayMs = 0, bonding = 0, maxDurability = 0;
    float dmgMin = 0, dmgMax = 0;
    uint32_t spellId[5] = {0, 0, 0, 0, 0}, spellTrigger[5] = {0, 0, 0, 0, 0};   // triggers 0 and 5 are usable
    int32_t spellCharges[5] = {0, 0, 0, 0, 0};   // -1 means unlimited; the server decrements charges on use
    // UI stage 12: the item's own cooldowns of its spells (ms, -1 = the spell's), category (potions share one)
    int32_t spellCooldown[5] = {-1, -1, -1, -1, -1}, spellCatCooldown[5] = {-1, -1, -1, -1, -1};
    uint32_t spellCategory[5] = {0, 0, 0, 0, 0};
    std::string name, description;
    int32_t statType[10] = {0}, statValue[10] = {0};   // ItemModType (3 agility, 4 strength, 5 intellect, 6 spirit, 7 stamina)
    int32_t resist[6] = {0};            // holy, fire, nature, frost, shadow, arcane
    uint32_t requiredSkill = 0, requiredSkillRank = 0, maxCount = 0, startQuest = 0, lockId = 0;
    bool openable() const { return (flags & 0x4) != 0 || lockId != 0; }   // ITEM_FLAG_LOOTABLE / locked: "Right click to open"
    bool missing = false;               // the server does not know the entry
    bool usable() const;                // has an on-use spell (food, potions, hearthstone ...)
    bool equippable() const { return inventoryType >= 1 && inventoryType <= 28; }   // bags (18) go into the bag slots
    bool needsUseAction() const { return cls == 0 || usable() || (!equippable() && !openable()); }
};
inline bool itemNeedsUseAction(const ItemInfo* info) { return !info || info->needsUseAction(); }
const char* itemQualityName(uint32_t q);
const char* itemSubclassName(uint32_t cls, uint32_t subclass);   // "Sword", "Leather", "" ...
// The original's tooltip as text lines (stage 5.15): binding, slot / type, damage and speed, armor, stats,
// resistances, durability ('it' for the current value, may be nullptr), level, Use: / Equip: spells, description,
// sell price. Spell names come from 'spells'.
struct InvItem;
std::vector<std::string> itemTooltip(const ItemInfo& i, const InvItem* it, const class SpellNames& spells,
                                     const class SpellDescTable* desc = nullptr);   // 6.20: with desc the Use: / Equip: lines tell what the spell does
const char* inventoryTypeName(uint32_t t);   // "Head", "Main Hand", "Bag" ...

// Where an item is, in the addressing the item packets use: bag 255 = the character itself (slots 0..18
// equipped, 19..22 bag slots, 23..38 backpack), bag 19..22 = the bag in that slot (slot = index in the bag).
constexpr uint8_t kBagSelf = 255;
constexpr uint8_t kSlotBagFirst = 19, kSlotBackpackFirst = 23, kSlotBackpackEnd = 39;
// 7.16: an applied item enchantment (ITEM_FIELD_ENCHANTMENT, 12 slots of id / left duration / charges).
struct ItemEnchantView {
    uint32_t id = 0;
    int32_t leftMs = 0;     // 0 = permanent or no timer known
    uint32_t charges = 0;
};
struct InvItem {
    uint8_t bag = kBagSelf, slot = 0;
    uint64_t guid = 0;
    uint32_t entry = 0, count = 1, durability = 0, maxDurability = 0;
    ItemEnchantView enchant[UF::ITEM_FIELD_ENCHANTMENT_COUNT];
    bool equipped() const { return bag == kBagSelf && slot < kSlotBagFirst; }
    bool isBagSlot() const { return bag == kBagSelf && slot >= kSlotBagFirst && slot < kSlotBackpackFirst; }
    // 7.17: the item carries a permanent or temporary enchantment (a lure on the pole, an oil on a weapon)
    bool enchanted() const {
        for (const ItemEnchantView& e : enchant) if (e.id) return true;
        return false;
    }
};
const char* equipSlotName(uint8_t slot);     // "Head" .. "Tabard" for slots 0..18

struct LootWindow {
    bool open = false;
    uint64_t guid = 0;
    uint32_t money = 0;
    std::vector<LootSlot> items;        // what is still there (removed slots disappear)
};

// ---------------------------------------------------------------- group loot rolls (6.88)
// SMSG_LOOT_START_ROLL (vMaNGOS Group::SendLootStartRoll): an item of a group's loot over the threshold is rolled for; each
// member answers CMSG_LOOT_ROLL (pass / need / greed) before the countdown ends (the server passes for the silent ones).
struct LootRoll {
    uint64_t looted = 0;          // the corpse / chest
    uint32_t slot = 0, itemId = 0, randomProp = 0;
    uint32_t startMs = 0, countdownMs = 60000;
    uint8_t voteMask = 0x7;       // 1 pass, 2 need, 4 greed (1.12 sends none: all three)
    uint32_t leftMs(uint32_t nowMs) const { const uint32_t e = nowMs - startMs; return e >= countdownMs ? 0 : countdownMs - e; }
};
enum : uint8_t { kRollPass = 0, kRollNeed = 1, kRollGreed = 2 };

// ---------------------------------------------------------------- gossip (stage 5.10)
struct GossipOption {
    uint32_t index = 0, boxMoney = 0;
    uint8_t icon = 0;
    bool coded = false;
    std::string text, boxMessage;
};
struct GossipQuest {
    uint32_t id = 0, icon = 0, flags = 0;
    int32_t level = 0;
    bool repeatable = false, autoComplete = false;
    std::string title;
};
struct GossipMenu {
    bool open = false;
    uint64_t npc = 0;
    uint32_t menuId = 0, textId = 0;
    std::string text;                   // from SMSG_NPC_TEXT_UPDATE (asked for automatically)
    std::vector<GossipOption> options;
    std::vector<GossipQuest> quests;    // icon = QuestMark (8 available, 5 incomplete, 6 completable ...)
};

// ---------------------------------------------------------------- vendors (stage 5.13)
// SMSG_LIST_INVENTORY (vMaNGOS WorldSession::SendListInventory): slot numbers count only the visible rows, from 1.
struct VendorItem {
    uint32_t slot = 0, entry = 0, displayId = 0, stock = 0, price = 0, maxDurability = 0, buyCount = 1, extendedCost = 0;
    bool unlimited() const { return stock == 0xFFFFFFFFu; }
};
struct VendorWindow {
    bool open = false;
    uint64_t npc = 0;
    std::vector<VendorItem> items;
    bool noInventory = false;           // the server said "this vendor has nothing" (count 0)
    bool canRepair = false;             // UNIT_NPC_FLAG_REPAIR
};
// A class / profession trainer (SMSG_TRAINER_LIST, vMaNGOS WorldSession::SendTrainerList + SendTrainerSpellHelper).
struct TrainerSpell {
    uint32_t spell = 0;                 // the teaching spell (its name in spells.txt is the spell it teaches)
    uint8_t state = 0;                  // 0 can learn (green), 1 not yet (red), 2 known (grey)
    uint32_t cost = 0, reqLevel = 0, reqSkill = 0, reqSkillValue = 0, reqSpell = 0, reqSpell2 = 0;
};
struct TrainerWindow {
    bool open = false;
    uint64_t npc = 0;
    uint32_t type = 0;                  // 0 class, 2 profession (TrainerType)
    std::vector<TrainerSpell> spells;
    std::string greeting;
};

// One of the 12 buyback slots (PLAYER_FIELD_VENDORBUYBACK_SLOT_1, PLAYER_FIELD_BUYBACK_PRICE_1).
struct BuybackItem { uint32_t slot = 0; uint64_t guid = 0; uint32_t entry = 0, count = 1, price = 0, timestamp = 0; };

// ---------------------------------------------------------------- quests (stage 5.14)
// Quest giver marks (SMSG_QUESTGIVER_STATUS, WotLK DialogStatus).
namespace QuestMark {
enum : uint8_t { None = 0, Unavailable = 1, LowLevelAvailable = 2, LowLevelRewardRep = 3, LowLevelAvailableRep = 4,
                 Incomplete = 5, RewardRep = 6, AvailableRep = 7, Available = 8, Reward2 = 9, Reward = 10 };
}
const char* questMarkGlyph(uint32_t status);     // "!" "?" or ""
bool questMarkGrey(uint32_t status);
struct QuestItemLine { uint32_t item = 0, count = 0, displayId = 0; };
// The quest giver's window: a list of quests, the details of one (accept), what it wants (continue) or the reward.
struct QuestDialog {
    enum class Kind : uint8_t { None, List, Details, RequestItems, OfferReward };
    Kind kind = Kind::None;
    uint64_t npc = 0, portraitGuid = 0;
    uint32_t quest = 0, questFlags = 0, suggestedPlayers = 0, rewardXpDifficulty = 0, rewardHonor = 0;
    uint32_t rewardDisplaySpell = 0, rewardTitleId = 0, rewardTalents = 0, bonusArenaPoints = 0, rewardFactionFlags = 0;
    float rewardKillHonor = 0;
    bool autoLaunched = false, startCheat = false;
    uint32_t rewardFactionId[5] = {};
    int32_t rewardFactionValue[5] = {}, rewardFactionOverride[5] = {};
    std::string title, text, objectives;          // List: text = greeting
    std::vector<GossipQuest> list;
    std::vector<QuestItemLine> choices, rewards, required;
    uint32_t money = 0, requiredMoney = 0, rewardSpell = 0;
    bool completable = false;                     // RequestItems: the server enabled "Continue"
    bool open() const { return kind != Kind::None; }
};
// What SMSG_QUEST_QUERY_RESPONSE says about a quest (for the log).
struct QuestInfo {
    uint32_t id = 0, method = 0, level = 0, zoneOrSort = 0, type = 0, flags = 0, nextInChain = 0, money = 0;
    uint32_t sourceItem = 0, rewardSpell = 0, rewardXpDifficulty = 0;
    std::string title, objectives, details, areaDescription, endText;
    struct Objective { uint32_t creatureOrGo = 0, count = 0, item = 0, itemCount = 0; std::string text; };
    Objective obj[4];
    struct ItemObjective { uint32_t item = 0, count = 0; };
    ItemObjective requiredItem[6];
    uint32_t rewardItem[4] = {0, 0, 0, 0}, rewardCount[4] = {0, 0, 0, 0};
    uint32_t choiceItem[6] = {0, 0, 0, 0, 0, 0}, choiceCount[6] = {0, 0, 0, 0, 0, 0};
};
// A quest log slot (PLAYER_QUEST_LOG_1_1 + 5 * slot: id, state, two packed counter pairs, timer).
struct QuestLogEntry {
    uint8_t slot = 0;
    uint32_t id = 0;
    uint16_t kills[4] = {0, 0, 0, 0};
    bool complete = false, failed = false;
    uint32_t timer = 0;
};
constexpr int kQuestLogSize = 25;

// ---------------------------------------------------------------- party (stage 5.17)
// SMSG_GROUP_LIST (vMaNGOS WorldPackets::Group::GroupList) lists the others; SMSG_PARTY_MEMBER_STATS(_FULL)
// (WorldSession::BuildPartyMemberStatsPacket) keeps their health / power / level / zone when they are out of range.
struct PartyMember {
    uint64_t guid = 0;
    std::string name;
    uint8_t status = 0;                 // 1 online, 2 PvP, 4 dead, 8 ghost (MEMBER_STATUS_*)
    uint8_t subgroup = 0;
    bool assistant = false;
    bool statsKnown = false;
    uint32_t hp = 0, maxHp = 0, power = 0, maxPower = 0, level = 0, zone = 0;
    uint8_t powerType = 0;
    int16_t x = 0, y = 0;
    bool online() const { return status & 1; }
};
struct Party {
    bool inGroup = false, raid = false;
    uint64_t leader = 0;
    std::vector<PartyMember> members;   // without us
};

// ---------------------------------------------------------------- pets (UI stage 13: hunter and warlock pets)
// SMSG_PET_SPELLS (vMaNGOS Player::PetSpellInitialize): u64 guid (0 = no pet any more), u32 duration, u8 react state,
// u8 command state, u8 0, u8 flags (0x8 = the bar is disabled), 10 x u32 bar entries (action | type << 24), u8 n,
// n x u32 spells (the pet's book), u16 m, m x {u32 spell, u16 category, u32 cooldown, u32 category cooldown}.
// Bar: 0..2 attack / follow / stay (type 7), 3..6 spells, 7..9 aggressive / defensive / passive (type 6).
// Spell types: 0x01 passive, 0x81 castable, 0xC1 castable + auto-cast on.
namespace PetAct {
enum : uint8_t { Passive = 0x01, Reaction = 0x06, Command = 0x07, Disabled = 0x81, Enabled = 0xC1 };
}
enum : uint8_t { kPetStay = 0, kPetFollow = 1, kPetAttack = 2 };                    // CommandStates
enum : uint8_t { kPetPassive = 0, kPetDefensive = 1, kPetAggressive = 2 };          // ReactStates
constexpr int kPetBarSlots = 10;
struct PetState {
    bool active = false;                 // we have a pet (or a charmed unit) with an action bar
    uint64_t guid = 0;
    uint8_t react = kPetDefensive, command = kPetFollow;
    bool enabled = true;                 // false: the bar is disabled (the pet is dead or away)
    uint32_t bar[kPetBarSlots] = {0};
    std::vector<uint32_t> spells;        // the book: spell | type << 24
    std::string name;                    // SMSG_PET_NAME_QUERY_RESPONSE (else the creature's name)
    uint32_t number = 0, nameAskedMs = 0;
    uint32_t bars = 0;                   // SMSG_PET_SPELLS received (statistics)
    static uint32_t spellOf(uint32_t packed) { return packed & 0xFFFFFF; }
    static uint8_t typeOf(uint32_t packed) { return (uint8_t)(packed >> 24); }
};
// Stable master (MSG_LIST_STABLED_PETS, SMSG_STABLE_RESULT; vMaNGOS WorldSession::SendStablePet): the current pet and the
// stabled ones. Slot 1 = the current pet, 2.. = stable slots.
struct StabledPet {
    uint32_t number = 0, entry = 0, level = 0, loyalty = 0;
    std::string name;
    uint8_t slot = 0;
};
struct StableWindow {
    bool open = false;
    uint64_t npc = 0;
    uint8_t slots = 0;                   // stable slots bought (0..2)
    std::vector<StabledPet> pets;
    uint8_t result = 0xFF;               // the last SMSG_STABLE_RESULT
};

// ---------------------------------------------------------------- friends, ignore, guild (UI stage 6)
// SMSG_FRIEND_LIST / SMSG_IGNORE_LIST at login and on request, SMSG_FRIEND_STATUS for every change
// (vMaNGOS PlayerSocial / SocialMgr); the guild roster from SMSG_GUILD_ROSTER (WorldPackets::Guild::GuildRoster).
struct FriendEntry {
    uint64_t guid = 0;
    uint8_t status = 0;                 // 0 offline, 1 online, 2 AFK, 4 DND
    uint32_t area = 0, level = 0, cls = 0;
    bool online() const { return status != 0; }
};
struct GuildMember {
    uint64_t guid = 0;
    uint8_t online = 0;                 // presence flags: 0 offline
    std::string name, note;
    uint32_t rank = 0, zone = 0;
    uint8_t level = 0, cls = 0;
    float offlineDays = 0;
};
struct GuildState {
    uint32_t id = 0;                    // PLAYER_GUILDID (0 = none)
    std::string name, motd, info;
    std::vector<std::string> ranks;
    std::vector<GuildMember> members;   // online first, then by name
    bool rosterSeen = false;
    uint32_t rosterMs = 0;
};

// ---------------------------------------------------------------- bank, flights, mail, auctions, trade (UI stage 6)
// Bank slots of the character (bag 255): 39..62 items, 63..68 bank bags (their contents use the slot as bag).
constexpr uint8_t kSlotBankFirst = 39, kSlotBankEnd = 63, kSlotBankBagFirst = 63, kSlotBankBagEnd = 69;
struct BankWindow { bool open = false; uint64_t npc = 0; };
constexpr uint8_t kGuildBankTabCount = 8, kGuildBankSlotCount = 98;
struct GuildBankItem {
    uint8_t slot = 0;
    uint32_t entry = 0, count = 0, flags = 0, enchant = 0, randomProperty = 0, randomSeed = 0;
    uint8_t charges = 0;
    std::vector<uint32_t> socketEnchants;
};
struct GuildBankTab { std::string name, icon; };
struct GuildBankState {
    bool open = false, pending = false, tabsKnown = false;
    uint64_t npc = 0, money = 0;
    uint8_t tab = 0;
    int32_t withdrawLimit = -1;
    std::vector<GuildBankTab> tabs;
    std::array<GuildBankItem, kGuildBankSlotCount> slots{};
};
struct TaxiWindow {
    bool open = false;
    uint64_t npc = 0;
    uint32_t current = 0;               // the node we are at
    uint32_t mask[8] = {0, 0, 0, 0, 0, 0, 0, 0};   // known nodes (bit = node id)
    // TaxiNodes.dbc id n is bit n-1 of the mask (vMaNGOS PlayerTaxi::IsTaximaskNodeKnown: (nodeidx - 1) / 32, 1 << ((nodeidx - 1) % 32)).
    // Reading bit n showed the NEXT node's state: a level 1 orc, who knows only Orgrimmar (23), was offered the Crossroads (24)... and
    // the flight to Crossroads (25) only when 24 was known.
    bool known(uint32_t node) const { return node >= 1 && node <= 256 && ((mask[(node - 1) / 32] >> ((node - 1) % 32)) & 1); }
};
// SMSG_MAIL_LIST_RESULT (vMaNGOS WorldSession::HandleGetMailList, 1.12: one item per letter).
struct MailEntry {
    uint32_t id = 0;
    uint8_t type = 0;                   // 0 player, 2 auction house, 3 creature, 4 game object
    uint64_t sender = 0;                // type 0
    uint32_t senderEntry = 0;           // other types: creature / object entry or auction house id
    std::string subject;
    uint32_t textId = 0, stationery = 0;
    uint32_t item = 0, itemCount = 0, money = 0, cod = 0, flags = 0;
    float expireDays = 0;
    bool read() const { return (flags & 1) != 0; }
};
struct MailWindow {
    bool open = false;
    uint64_t box = 0;                   // the mailbox object
    bool listed = false;
    std::vector<MailEntry> mails;
};
// SMSG_AUCTION_LIST_RESULT / OWNER_LIST_RESULT entries (AuctionEntry::BuildAuctionInfo).
struct AuctionItem {
    uint32_t id = 0, item = 0, enchant = 0, randomProp = 0, suffix = 0, count = 1, charges = 0;
    uint64_t owner = 0, bidder = 0;
    uint32_t startBid = 0, minOutbid = 0, buyout = 0, timeLeftMs = 0, bid = 0;
    uint32_t nextBid() const { return bid ? bid + minOutbid : startBid; }
};
struct AuctionWindow {
    bool open = false;
    uint64_t npc = 0;
    uint32_t house = 0;
    std::vector<AuctionItem> results, owned;
    uint32_t total = 0, ownedTotal = 0, page = 0;
    std::string query;
    bool waiting = false;               // a list request is out
    uint32_t lastAction = 0, lastError = 0xFFFFFFFFu;   // SMSG_AUCTION_COMMAND_RESULT
};
// Trade with a player (SMSG_TRADE_STATUS / _EXTENDED, vMaNGOS TradeHandler).
struct TradeSlotView { uint32_t entry = 0, display = 0, count = 0; };
struct TradeOffer { uint32_t gold = 0; TradeSlotView slots[7]; };
struct TradeState {
    enum class Phase : uint8_t { None, Asked, Proposed, Open };   // Asked: they want to trade with us
    Phase phase = Phase::None;
    uint64_t with = 0;
    TradeOffer mine, theirs;
    bool weAccepted = false, theyAccepted = false;
    InvItem myItems[7];                 // what we put into each slot (guid 0 = empty)
    bool open() const { return phase == Phase::Open; }
};

// ---------------------------------------------------------------- liquids (stage 5.26)
// The bars at the top of the screen (SMSG_START_MIRROR_TIMER, vMaNGOS Player::SendMirrorTimerStart): u32 type, u32 value
// (ms left), u32 max, i32 scale (-1: running down a ms per ms; 10: filling back up ten times faster), u8 paused, u32 spell.
// Types 0 fatigue (deep water), 1 breath (under water), 2 feign death. Drowning, exhaustion, lava and slime damage come
// as SMSG_ENVIRONMENTALDAMAGELOG (u64 victim, u8 type, u32 damage, absorb, resist; type 0 exhausted, 1 drowning,
// 2 fall, 3 lava, 4 slime, 5 fire).
struct MirrorTimer {
    bool active = false, paused = false;
    uint32_t maxMs = 0, value = 0, baseMs = 0, spell = 0;
    int32_t scale = -1;
    uint32_t valueAt(uint32_t nowMs) const;   // ms left now
};
enum : uint8_t { kMirrorFatigue = 0, kMirrorBreath = 1, kMirrorFeign = 2, kMirrorTimers = 3 };
const char* mirrorTimerName(uint32_t type);   // "Fatigue", "Breath", "Feign Death"
// PvP rank title (1.12 honor ranks 5..18 -> Private / Scout ... Grand Marshal / High Warlord), "" below rank 5.
const char* pvpRankName(uint32_t rank, bool horde);

// ---------------------------------------------------------------- death (stage 5.10)
enum class Life : uint8_t { Alive, Dead, Ghost };
struct CorpseInfo {
    bool known = false;
    uint32_t map = 0;
    float x = 0, y = 0, z = 0;
    uint64_t guid = 0;                  // the corpse object when it is in range
};
struct ResurrectOffer { bool active = false; uint64_t from = 0; std::string name; bool sickness = false; };

constexpr uint32_t kSpellAttack = 6603;           // "Attack": toggles auto-attack, never sent as a cast
constexpr uint32_t kGlobalCooldownMs = 1500;

// 7.13: a spell that is a swing with the weapon in hand (Attack, Auto Shot / Shoot / Throw): its action-bar icon is the
// weapon's, not the generic picture of the spell. which: 0 = main hand, 1 = the ranged slot.
bool weaponSwingSpell(const SpellNames& names, uint32_t spell, int* which = nullptr);

// Client texts of SpellCastResult / InventoryResult codes (result_text.cpp, generated from vMaNGOS).
std::string castResultText(uint32_t code);
std::string inventoryResultText(uint32_t code);
std::string moneyText(uint32_t copper);      // "1g 2s 3c"

// ---------------------------------------------------------------- the character's voice (UI stage 8)
// What the character says when something cannot be done, like the original's vocal error messages
// (Sound\Character\<Race>\...\<Race><Gender>_err_<token>NN.wav): the session only says WHICH line; the client
// plays it in the voice of our race and gender (sounds.txt "V race gender token sound").
enum class Vocal : uint8_t {
    None = 0, NoMana, NoRage, NoEnergy, OutOfRange, NoTarget, InvalidTarget, SpellCooldown, AbilityCooldown, ItemCooldown,
    NoAmmo, ChestInUse, InventoryFull, BagFull, ItemMaxCount, NotABag, CantUseItem, ItemLocked, NotEquippable,
    CantEquipLevel, CantEquipSkill, CantEquipEver, CantDropSoulbound, NotEnoughMoney, CantLearnSpell, LootTooFar,
    LootDidntKill, CantLoot, Count
};
const char* vocalToken(Vocal v);             // the file name token: "nomana", "outofrange" ... ("" for None)
Vocal vocalFromToken(const std::string& t);  // the reverse (None when unknown)
// SpellCastResult -> the line (powerType: ours, 0 mana / 1 rage / 3 energy; cls: our class, warriors and rogues say
// "ability" instead of "spell").
Vocal vocalForCastResult(uint32_t code, uint8_t powerType, uint32_t cls);
Vocal vocalForInventoryResult(uint32_t code);
Vocal vocalForLootError(uint8_t error);
// A red line at the top of the screen (the original's UIErrorsFrame): errors of casts, items, attacks, loot.
struct UiError { std::string text; uint32_t ms = 0; bool info = false; };   // info: a yellow line (quest progress ...), else red
// Experience gained (SMSG_LOG_XPGAIN): shown at the top of the screen as it comes.
struct XpGain { uint32_t xp = 0, ms = 0; bool kill = false; };

class GameSession {
public:
    // Hooks WorldClient::onPacket. Position/orientation from SMSG_LOGIN_VERIFY_WORLD.
    void attach(WorldClient& wc, uint32_t nowMs);
    void detach();
    bool attached() const { return wc_ != nullptr; }
    // Sends queued movement packets and object queries.
    void update(uint32_t nowMs);

    // The server moved us (teleport ACK or new world): take the new position once.
    bool takeTeleport(float pos[3], float* orient);
    // 7.24: SMSG_NEW_WORLD after a transport transfer (a zeppelin crossing a continent) carries the position ON the
    // transport, not in the world. True once when that happens; the world position is known only after the transport
    // object has arrived (main.cpp applies the offset). A normal new world goes through takeTeleport() instead.
    struct TransportSpawn { uint32_t entry = 0; float lx = 0, ly = 0, lz = 0, lo = 0; };
    bool takeTransportSpawn(TransportSpawn* out);
    // SMSG_TRANSFER_PENDING: the server is about to move us to another map (portal, dungeon door, ship to another
    // continent). True once per notice; the new position follows with SMSG_NEW_WORLD (takeTeleport, or
    // takeTransportSpawn when the transfer is on a transport).
    bool takeTransferPending(uint32_t* map);
    // Re-assert CMSG_SET_ACTIVE_MOVER (the server ignores movement while no mover is confirmed; a far
    // teleport or a transport transfer may leave its side without one).
    void confirmMover(uint32_t nowMs) { sendActiveMover(nowMs); }
    // 7.13: the server moves us itself (a taxi flight, Charge): our own object carries a running SMSG_MONSTER_MOVE spline.
    // True while it runs; pos/yaw are the point on it, taxi says whether the mount camera is wanted. We send no movement
    // packets meanwhile; main.cpp follows the spline with the camera.
    bool selfServerMove(uint32_t nowMs, float pos[3], float* yaw, bool* taxi) const;
    // The spline ended: put the mover and the object at its final point and forget the spline, so the next frame walks normally.
    void endSelfServerMove(const float pos[3], float yaw, uint32_t nowMs);
    uint32_t mapId() const { return map_; }
    // 6.60: the server's game clock (SMSG_LOGIN_SETTIMESPEED / GAMETIME_*): the realm's time of day, which the sky follows.
    struct GameClock {
        bool set = false;
        float baseMinutes = 0;          // minutes since midnight at the packet
        uint32_t atMs = 0;              // when it came
        float minutesPerSec = 1.0f / 60.0f;
        uint32_t updates = 0;
    } clock;
    // Hour of the server's day now (0..24), -1 until the server has said.
    float gameHour(uint32_t nowMs) const;
    uint64_t selfGuid() const { return self_; }
    std::string selfName;               // from the character list (NPC texts say $N)
    // Our own player object: by GUID once attached, else the object the server flagged as SELF (replays).
    const WorldObject* selfObject() const;

    ObjectTable objects;
    Mover mover;

    struct Stats {
        uint32_t teleports = 0, newWorlds = 0, speedChanges = 0, roots = 0, queries = 0, packetsOut = 0, flagAcks = 0, areaTriggers = 0;
        uint32_t addonMessages = 0;   // 6.99: SMSG_MESSAGECHAT in LANG_ADDON (not shown)
        uint32_t questStatusScans = 0, questLogSnapshots = 0;
    } stats;

    // Packet tap (both directions) for recording sessions: dir 0 = server->client, 1 = client->server.
    std::function<void(uint32_t ms, int dir, uint16_t opcode, const Bytes& data)> tap;

    // Feed a server packet directly (replay / tests); attach() routes live packets here.
    bool handle(uint16_t opcode, const Bytes& data, uint32_t nowMs);

    // ---- chat (stage 5.6)
    std::deque<ChatLine> chat;          // newest last, at most kChatKeep
    uint32_t chatCount = 0;             // lines ever added (UI: "new lines since")
    static constexpr size_t kChatKeep = 64;
    // Sends CMSG_MESSAGECHAT in the player's racial language. type Whisper needs 'to', Channel the channel name.
    void sendChat(uint8_t type, const std::string& text, const std::string& to, uint32_t nowMs);
    void requestUnstuck(uint32_t nowMs);  // server-compatible .start chat fallback
    // A typed line: "/s text", "/y", "/p", "/g", "/w Name text", "/e text", "/1 text" (channel 1 = first joined),
    // anything else = say. Returns false (and adds a local line) if it cannot be sent.
    bool sendTyped(const std::string& line, uint32_t nowMs);
    std::string lineText(const ChatLine& l) const;   // "[Name] says: text" etc.
    void addLocal(const std::string& text, uint32_t nowMs);
    // System text of the server added as a System line (SMSG_SERVER_MESSAGE, MOTD-like notices)
    void addSystem(const std::string& text, uint32_t nowMs);

    // ---- channels and chat commands (stage 5.46)
    // Slot i = channel number i+1 as in the original client ("" = free; the first free slot takes the next channel).
    const std::vector<std::string>& channelSlots() const { return channels_; }
    int channelNumber(const std::string& name) const;            // 1-based, 0 = not joined
    void joinChannel(const std::string& name, const std::string& password, uint32_t nowMs);   // CMSG_JOIN_CHANNEL
    void leaveChannel(const std::string& name, uint32_t nowMs);                               // CMSG_LEAVE_CHANNEL
    // The original client's default channels, joined by the client itself (the server only answers): "General - <zone>",
    // "Trade - <city>" in the six capitals, "LocalDefense - <zone>" (all three follow the zone: left and joined again when it
    // changes) and the global "LookingForGroup". Called with the zone the player is in (0 = not known yet: nothing happens).
    void updateDefaultChannels(uint32_t zoneId, const std::string& zoneName, uint32_t nowMs);
    bool autoChannels = true;
    void listChannel(const std::string& name, uint32_t nowMs);                                // CMSG_CHANNEL_LIST
    // CMSG_CHANNEL_* with (channel, player) or (channel) payload: moderator, kick, ban, invite, announcements ...
    void channelCommand(uint16_t opcode, const std::string& channel, const std::string* arg, uint32_t nowMs);
    void roll(uint32_t lo, uint32_t hi, uint32_t nowMs);          // MSG_RANDOM_ROLL
    void who(const std::string& query, uint32_t nowMs);          // CMSG_WHO
    static std::string channelNoticeText(uint8_t kind, const std::string& channel, const std::string& a, const std::string& b);
    static std::vector<std::string> commandHelp();               // lines of /help
    static std::vector<std::string> emoteNames();                // the /emotes list
    uint64_t lastWhisperGuid = 0;                                // /r answers the player who whispered last
    std::string lastWhisperTo;                                   // and the one we whispered last

    // ---- target and melee (stage 5.7)
    uint64_t target() const { return target_; }
    void setTarget(uint64_t guid, uint32_t nowMs);     // CMSG_SET_SELECTION
    // Next unit to target from (x, y, z) looking along yaw, within 'range': creatures without NPC flags first, then
    // NPCs, players, the dead; ahead before behind, then by angle and distance; after 'current' when cycling.
    uint64_t pickTarget(const float pos[3], float yaw, float range, uint64_t current, uint32_t nowMs) const;
    // Soft targets for the controller scheme (stage 5.11, like WoW: Forever): an unknown NPC with service flags is
    // treated as hostile until its faction template is known. softEnemy: the best one inside the cone 'halfAngle' either side
    // of yaw (mostly ahead, then near). softInteract: what the interact button would use right now - a lootable
    // corpse (5 yd) or an NPC with functions (5.5 yd; a ghost only sees spirit healers); verb "Loot" / "Talk".
    bool enemyLike(const WorldObject& o) const;
    uint64_t softEnemy(const float pos[3], float yaw, float range, float halfAngle, uint32_t nowMs) const;
    uint64_t softInteract(const float pos[3], float yaw, uint32_t nowMs, const char** verb = nullptr) const;
    bool inCombat() const;                             // UNIT_FLAG_IN_COMBAT on us, or auto-attack on
    uint64_t targetOf(uint64_t guid) const;            // UNIT_TARGET of a unit (assist)
    void startAttack(uint32_t nowMs);                  // CMSG_ATTACKSWING at the target
    void stopAttack(uint32_t nowMs);                   // CMSG_ATTACKSTOP
    void retryAttack(uint32_t nowMs);                  // 7.19: the wish to attack, once the target is in reach
    void combatAfterCast(uint32_t spell, uint32_t nowMs);   // 6.87: a melee ability starts auto-attack (spells.txt @combat)
    bool targetInMelee() const;                        // 7.19: the target is inside vMaNGOS ATTACK_DISTANCE (5 yd)
    bool attackWanted() const { return attackWanted_; }   // we asked to auto-attack
    bool attacking() const { return attackOn_; }          // the server confirmed (SMSG_ATTACKSTART)
    uint16_t lastAttackError() const { return attackError_; }   // SMSG_ATTACKSWING_* opcode, 0 = none
    uint32_t lastAttackErrorMs() const { return attackErrorMs_; }
    // The server said we are not facing the target: the yaw to turn to (once per complaint).
    bool takeFacingRequest(float* yaw);
    std::deque<MeleeHit> hits;          // newest last, at most 32
    uint32_t xpGained = 0, kills = 0;

    // ---- other players (UI stage 9): duels, following, inspecting - the original's unit menu of a player
    struct DuelState {
        uint64_t arbiter = 0;           // the duel flag object of SMSG_DUEL_REQUESTED (0: no duel)
        uint64_t opponent = 0;
        std::string opponentName;
        bool challenged = false;        // they challenged us: Accept / Decline
        bool asked = false;             // we challenged them: waiting (Cancel)
        bool fighting = false;          // accepted: the countdown, then the fight (the opponent is attackable)
        uint32_t startMs = 0;           // when the fight starts (the countdown's end)
        bool outOfBounds = false;       // we left the duel area (SMSG_DUEL_OUTOFBOUNDS): back within 10 s or lose
        uint32_t outMs = 0;
        std::string result;             // "X has defeated Y in a duel" (shown for a while)
        uint32_t resultMs = 0;
        bool active() const { return challenged || asked || fighting; }
    } duel;
    static constexpr uint32_t kSpellDuel = 7266;
    // The Duel spell at the target player; false + a line when it cannot be (no player targeted, a duel already on).
    bool challengeDuel(uint32_t nowMs);
    // Accept (CMSG_DUEL_ACCEPTED) or decline / cancel our challenge / give up (CMSG_DUEL_CANCELLED).
    void answerDuel(bool accept, uint32_t nowMs);
    // Following (the original's /follow): the client runs after a unit; any move of our own stops it.
    uint64_t following = 0;
    std::string followingName;
    static constexpr float kFollowStartRange = 28.0f, kFollowLoseRange = 40.0f;
    bool startFollow(uint64_t guid, const float pos[3], uint32_t nowMs);   // false + a line: too far / nobody
    void stopFollow(uint32_t nowMs, bool tell = true);
    // Every frame while following: true = run forward facing *yaw; stops (with a line) when the unit is gone or too far.
    bool followStep(const float pos[3], float* yaw, uint32_t nowMs);
    // Inspecting a player: CMSG_INSPECT and MSG_INSPECT_HONOR_STATS; the gear is the player's visible items (public
    // fields, item queries as needed). False + a line when too far (28 yd) / not a player.
    bool inspect(uint64_t guid, const float pos[3], uint32_t nowMs);
    uint32_t visibleItem(const WorldObject& player, int slot) const;   // item entry worn in equipment slot 0..18 (0: none)
    struct HonorView { uint64_t guid = 0; bool known = false; uint8_t highestRank = 0; uint32_t todayKills = 0, lifetimeHK = 0,
                       lifetimeDHK = 0, lastWeekHonor = 0, lastWeekRank = 0; };
    HonorView honor;                                     // of the last inspected player
    uint64_t inspected = 0;

    // ---- loot (stage 5.7, window stage 5.10). Auto-loot is for the command-line client; the 3DS UI keeps
    // lootWindow open until closeLoot is called.
    void loot(uint64_t corpse, uint32_t nowMs);        // CMSG_LOOT
    uint64_t lootOpen() const { return lootGuid_; }
    bool autoLoot = false;
    LootWindow lootWindow;
    // 6.88: group loot rolls waiting for our answer (oldest first); answered / won / all passed / timed out ones leave
    std::vector<LootRoll> lootRolls;
    void rollLoot(size_t index, uint8_t vote, uint32_t nowMs);   // CMSG_LOOT_ROLL: kRollPass / kRollNeed / kRollGreed
    void takeLoot(size_t index, uint32_t nowMs);       // index into lootWindow.items (CMSG_AUTOSTORE_LOOT_ITEM)
    void takeLootMoney(uint32_t nowMs);                // CMSG_LOOT_MONEY
    void takeAllLoot(uint32_t nowMs);                  // money + every item; closeLoot releases the window
    void closeLoot(uint32_t nowMs);                    // CMSG_LOOT_RELEASE
    uint32_t lootedCopper = 0, lootedItems = 0;
    std::vector<LootSlot> lastLoot;

    // ---- items (stage 5.10)
    // Static data of an item entry; nullptr until the answer arrives (the query is sent on the next update()).
    const ItemInfo* itemInfo(uint32_t entry);
    const ItemInfo* itemInfoIfKnown(uint32_t entry) const;
    void testSetItemInfo(const ItemInfo& i) { items_[i.entry] = i; }   // tests: an item's query answer without the packet
    std::string itemName(uint32_t entry);              // "Worn Shortsword", or "Item 25" while unknown
    // Everything the character carries: equipped (bag 255, slots 0..18), bags (19..22), backpack (23..38) and the
    // contents of each bag, in that order. From PLAYER_FIELD_INV_SLOT_HEAD and the item/container objects.
    std::vector<InvItem> inventory() const;
    uint32_t money() const;                            // PLAYER_FIELD_COINAGE (copper)
    uint32_t freeBagSlots() const;
    void useItem(const InvItem& it, uint32_t nowMs, const WorldObject* forced = nullptr);   // forced: the object a quest item goes on (6.75)   // CMSG_USE_ITEM on self, or on the selected unit / object when its spell needs a target
    bool useHearthstone(uint32_t nowMs);
    uint32_t itemTargetSpell(uint32_t entry) const;    // the on-use spell when it needs a target (quest items used on a creature), else 0
    // 7.16: an item used on another item (Shiny Bauble on the fishing pole, a weapon oil, a sharpening stone, a poison):
    // the on-use spell, the items it fits in the bags / equipment (worn first) and CMSG_USE_ITEM with TARGET_FLAG_ITEM.
    uint32_t itemOnItemSpell(uint32_t entry) const;
    std::vector<InvItem> itemOnItemTargets(const InvItem& source) const;
    bool itemOnItemTarget(const InvItem& source, InvItem* out) const;   // main hand for a held-item spell, else the first fit
    void useItemOnItem(const InvItem& it, uint64_t itemGuid, uint32_t nowMs);
    // 7.16: re-read one carried item for its card (durability and the time left on its enchantments)
    bool refreshItem(InvItem& it) const;
    const WorldObject* objectForItem() const;          // 6.59b: the nearest usable object within 10 yd (an item's target when none is selected)
    // UI stage 10: an item whose spell is placed on the ground (grenades, bombs, target dummies): its on-use spell, or 0
    uint32_t itemGroundSpell(uint32_t entry) const;
    void useItemAt(const InvItem& it, const float pos[3], uint32_t nowMs);
    void openItem(const InvItem& it, uint32_t nowMs);  // CMSG_OPEN_ITEM (clams, lockboxes, satchels: a loot window)
    void equipItem(const InvItem& it, uint32_t nowMs); // CMSG_AUTOEQUIP_ITEM
    void unequipItem(const InvItem& it, uint32_t nowMs);   // CMSG_AUTOSTORE_BAG_ITEM into the bags
    void destroyItem(const InvItem& it, uint32_t nowMs);   // CMSG_DESTROYITEM (whole stack)
    uint32_t itemQueries = 0, itemAnswers = 0;
    uint32_t lastInventoryError = 0;                   // InventoryResult of the last SMSG_INVENTORY_CHANGE_FAILURE

    // ---- interaction (stage 5.10): what the A key does with the target. Loots a lootable corpse, talks to an
    // NPC (gossip; the spirit healer when we are a ghost), or reclaims our corpse when it is near.
    // Returns a short reason when nothing could be done ("Too far away" ...), empty on success.
    std::string interact(uint64_t guid, const float pos[3], uint32_t nowMs);
    // What the interact button does with an object, for the prompt ("Loot", "Talk", "Quest", "Buy", "Train", "Open",
    // "Use"), or nullptr when nothing (stage 5.18: game objects - quest chests and quest givers, chests, goobers).
    const char* useVerb(const WorldObject& o) const;
    void useGameObject(uint64_t guid, uint32_t nowMs);   // CMSG_GAMEOBJ_USE
    // How a game object is used (chests, herbs and ore are opened by casting the OPEN_LOCK spell that matches their
    // lock, locks.txt): the prompt verb, the spell (0 = CMSG_GAMEOBJ_USE) and, when we cannot, why not.
    struct ObjectAction { const char* verb = nullptr; uint32_t spell = 0; std::string why; bool weak = false; };   // weak: not flagged usable for our quest
    ObjectAction objectAction(const WorldObject& o) const;
    LockTable locks;                                     // locks.txt
    // Stage 5.28: areatriggers.txt. Call every frame with our feet position while in the world (not during a load, not on a
    // taxi): each newly entered trigger goes to the server as CMSG_AREATRIGGER (its answer: the transfer / new world, or
    // SMSG_AREA_TRIGGER_MESSAGE as a chat line). Returns the number of packets sent.
    AreaTriggerTable areaTriggers;
    AreaTriggerWatch triggerWatch;
    int checkAreaTriggers(const float pos[3], uint32_t nowMs);
    EmoteTable emotes;                                   // emotes.txt (Emotes.dbc: emote -> animation)
    // Emotes and sitting (the animation stage): /dance /wave ... and /sit /stand /sleep
    static uint32_t textEmoteId(const std::string& cmd);
    void textEmote(uint32_t textEmoteId, uint32_t nowMs);
    void setStandState(uint8_t state, uint32_t nowMs);
    void beginConsumableAnimation(bool drink, uint32_t nowMs);
    void cancelConsumableAnimation(uint32_t nowMs);
    bool consumableAnimationActive() const { return consumableAnimationActive_; }
    // Sound events for the client (audio.cpp names: "coin", "questaccept", "questcomplete", "whisper", "invite",
    // "mail"); the touch-screen UI drains them every frame.
    std::vector<const char*> sounds;
    // An area explored for the first time (SMSG_EXPLORATION_EXPERIENCE, stage 5.45): sound("discover"), the chat line
    // "Discovered <name>: N experience gained" (names from areaName, set by the client from glue.txt), and this record.
    struct Discovery { uint32_t area = 0, xp = 0, seq = 0; } discovery;
    std::function<std::string(uint32_t)> areaName;
    void sound(const char* e) { if (sounds.size() < 16) sounds.push_back(e); }
    // Sounds in the world (proto3ds/source/sound_world.cpp turns them into positioned sounds): melee swings,
    // casts starting / going off (with up to 4 hit targets) / failing.
    struct WorldSound {
        // 6.95: SpellDamage - a spell / periodic tick hurt dst (victimState = the school mask, hitInfo 1 = periodic);
        // Environment - dst took environmental damage (victimState = SMSG_ENVIRONMENTALDAMAGELOG type: fall, lava, drowning ...)
        enum Kind : uint8_t { Melee, SpellStart, SpellGo, SpellFail, SpellDamage, Environment, SpellChannelStart, SpellChannelUpdate };
        Kind kind = Melee;
        uint64_t src = 0, dst = 0;
        uint32_t spell = 0, hitInfo = 0, victimState = 0, castMs = 0;
        uint64_t targets[4] = {0, 0, 0, 0};
        uint8_t nTargets = 0;
        bool hasTargetPosition = false;
        float targetPosition[3] = {0, 0, 0};
    };
    std::vector<WorldSound> worldSounds;
    void worldSound(const WorldSound& w) { if (worldSounds.size() < 48) worldSounds.push_back(w); }
    // UI stage 8: what the character says (the client drains it every frame) and the red error lines of the top screen
    // (newest last, at most 3, the HUD fades them after a few seconds). error() = a chat line + both.
    std::vector<Vocal> vocals;
    void vocal(Vocal v) { if (v != Vocal::None && vocals.size() < 8) vocals.push_back(v); }
    std::deque<UiError> uiErrors;
    void error(const std::string& text, Vocal v, uint32_t nowMs, const std::string& chatLine = std::string());
    // The original's UIErrorsFrame at the top of the screen, and the chat line as well: red for what could not be done
    // (fail), yellow for what happened (notice: quest accepted / progress, a spell learned, a flight path found).
    void fail(const std::string& text, uint32_t nowMs) { error(text, Vocal::None, nowMs); }
    void notice(const std::string& text, uint32_t nowMs);
    void uiLine(const std::string& text, uint32_t nowMs, bool info);   // the top line only (no chat line)
    std::deque<XpGain> xpGains;                        // newest last, at most 4
    // Text emotes heard (SMSG_TEXT_EMOTE: ours echoed back and the players' around): the client plays the emote's voice
    // for the race and gender of who did it (EmotesTextSound.dbc, sounds.txt "T").
    struct HeardEmote { uint64_t guid = 0; uint32_t textEmote = 0; };
    std::vector<HeardEmote> heardEmotes;
    // The NPC whose window (gossip, vendor, trainer, quests, bank, flight master, auctioneer, innkeeper) is open now, 0 none:
    // the client greets with its voice when one opens and says goodbye when it closes.
    uint64_t npcWindow() const;

    // ---- gossip (stage 5.10)
    GossipMenu gossip;
    void talkTo(uint64_t npc, uint32_t nowMs);         // CMSG_GOSSIP_HELLO
    void selectGossip(size_t optionIndex, uint32_t nowMs);   // CMSG_GOSSIP_SELECT_OPTION
    void selectGossipQuest(size_t questIndex, uint32_t nowMs);   // a quest of the menu (stage 5.14)
    void closeGossip() { gossip = GossipMenu(); }      // 1.12 has no close packet: the window is client-side
    uint32_t gossipMenus = 0;

    // ---- death and resurrection (stage 5.10)
    Life life() const;                                  // from our health and PLAYER_FLAGS_GHOST
    void releaseSpirit(uint32_t nowMs);                // CMSG_REPOP_REQUEST
    CorpseInfo corpse;                                  // where our body lies (MSG_CORPSE_QUERY / the corpse object)
    // 6.82: the nearest spirit healer seen while a ghost (kept when it leaves the range, so we can run back to it)
    struct HealerSpot { bool known = false; uint32_t map = 0; float x = 0, y = 0, z = 0; uint64_t guid = 0; };
    HealerSpot healer;
    float healerDistance(const float pos[3]) const;    // yards (2D), -1 when none seen or on another map
    std::string talkToHealer(const float pos[3], uint32_t nowMs);   // the spirit healer's menu (the server answers SPIRIT_HEALER_CONFIRM); "" or why not
    void queryCorpse(uint32_t nowMs);                  // MSG_CORPSE_QUERY
    uint32_t reclaimDelayLeftMs(uint32_t nowMs) const { return nowMs < reclaimAt_ ? reclaimAt_ - nowMs : 0; }
    float corpseDistance(const float pos[3]) const;    // yards (2D), -1 when unknown or on another map
    bool canReclaim(const float pos[3], uint32_t nowMs) const;   // ghost, within 39 yd, delay over
    void reclaimCorpse(uint32_t nowMs);                // CMSG_RECLAIM_CORPSE
    ResurrectOffer resurrectOffer;                     // SMSG_RESURRECT_REQUEST (a player's spell)
    void answerResurrect(bool accept, uint32_t nowMs); // CMSG_RESURRECT_RESPONSE
    uint64_t spiritHealerConfirm = 0;                  // SMSG_SPIRIT_HEALER_CONFIRM: the healer waiting for a yes
    void acceptSpiritHealer(uint32_t nowMs);           // CMSG_SPIRIT_HEALER_ACTIVATE
    uint32_t deaths = 0, resurrections = 0;

    // ---- spells and the action bar (stage 5.8)
    SpellNames spellNames;
    AchievementTable achievements;
    LfgDungeonTable lfgDungeons;
    BattlegroundTable battlegrounds;
    std::vector<uint32_t> spells;                     // spell book, server order (passives included)
    std::unordered_set<uint32_t> completedAchievements;
    std::unordered_map<uint32_t, uint32_t> achievementCriteria;
    struct LfgState {
        bool queued = false, proposal = false, active = false, queueStatusKnown = false;
        uint32_t dungeonId = 0, proposalId = 0, secondsQueued = 0, queueStatusMs = 0;
        int32_t averageWaitSeconds = -1, roleWaitSeconds = -1;
        int32_t tankWaitSeconds = -1, healerWaitSeconds = -1, dpsWaitSeconds = -1;
        uint8_t tanksNeeded = 0, healersNeeded = 0, dpsNeeded = 0;
        std::vector<LfgProposalMember> proposalMembers;
    } lfg;
    struct BattlegroundState {
        bool queued = false, ready = false, hidden = false;
        uint8_t slot = 0;
        uint8_t arenaType = 0;
        uint32_t battlegroundId = 0, minLevel = 0, maxLevel = 0;
        uint32_t mapId = 0, instanceId = 0, status = 0, averageWaitMs = 0, timeInQueueMs = 0, inviteTimeoutMs = 0;
        uint64_t queueId = 0;
    } battleground;
    BattlefieldList battlefieldList;
    const LfgDungeon* lfgDungeon() const;
    void lfgJoin(uint32_t dungeonId, uint32_t roles, uint32_t nowMs);
    void lfgLeave(uint32_t nowMs);
    void lfgProposalResult(bool accept, uint32_t nowMs);
    void lfgTeleport(bool out, uint32_t nowMs);
    void joinBattleground(uint32_t battlegroundId, uint32_t nowMs, uint32_t instanceId = 0);
    void requestBattlefieldList(uint32_t battlegroundId, uint32_t nowMs);
    void battlefieldPort(bool enter, uint32_t nowMs);
    std::array<ActionButton, 120> actionBar{};        // SMSG_ACTION_BUTTONS (bar 1 = slots 0..11)
    bool actionBarSeen = false;
    CastState cast;                                   // our own cast in progress
    CastState castOf(uint64_t guid, uint32_t nowMs) const;   // anyone's cast with a cast time (UI stage 2: the target's bar)
    uint32_t spellCount = 0;                          // casts that went off (SPELL_GO of ours)
    uint32_t lastCastFail = 0xFFFFFFFFu;              // SpellCastResult of the last SMSG_CAST_FAILED / SPELL_FAILURE
    uint32_t lastCastFailMs = 0;
    bool knowsSpell(uint32_t id) const;
    // Spells to show on the touch bar: the server's bar slots that hold a spell, in slot order (duplicates
    // dropped); without any server bar, the spells of the book that have a real name.
    std::vector<uint32_t> barSpells() const;
    uint32_t cooldownLeftMs(uint32_t spell, uint32_t nowMs) const;   // own cooldown (spell or its category, 0 = ready)
    uint32_t cooldownTotalMs(uint32_t spell) const;                  // how long that cooldown was when it started (the sweep)
    // UI stage 12: an item's cooldown (its on-use spells, its category: all potions share one), 0 = ready / unknown
    uint32_t itemCooldownLeftMs(uint32_t entry, uint32_t nowMs) const;
    uint32_t itemCooldownTotalMs(uint32_t entry) const;
    // Starts our cooldown of a spell that went off (from the item 'itemEntry' when non-zero): the item's own numbers, else
    // Spell.dbc's; "on event" spells wait for SMSG_COOLDOWN_EVENT (force).
    void startCooldown(uint32_t spell, uint32_t itemEntry, uint32_t nowMs, bool force = false);
    uint32_t gcdLeftMs(uint32_t nowMs) const { return nowMs < gcdEnd_ ? gcdEnd_ - nowMs : 0; }
    // Casts at the current target (or self when there is none). "Attack" toggles auto-attack instead.
    // Returns false and adds a local line when it cannot be sent (unknown spell, cooldown, busy casting).
    bool castSpell(uint32_t spell, uint32_t nowMs);
    // 7.11: true when a helpful spell must go at ourselves now (the target is an enemy / dead / not set)
    bool castsOnSelf(uint32_t spell) const;
    // 7.13: a spell that works on a corpse (Cannibalize): its target must not be replaced by the soft-target enemy, and
    // the cast goes without an explicit unit target - the server picks the corpse itself (vMaNGOS Spell::EffectDummy 20577).
    bool corpseSpell(uint32_t spell) const;
    uint32_t lastCastSpell_ = 0, lastCastRetry_ = 0;
    uint64_t lastCastTarget_ = 0;
    // 6.64: our own cast starts on send, not when the server answers (rolled back by SMSG_CAST_FAILED / SPELL_FAILURE)
    void predictCast(uint32_t spell, uint64_t target, uint32_t nowMs);
    void cancelCast(uint32_t nowMs);                  // CMSG_CANCEL_CAST
    // UI stage 10: a spell at a point on the ground (TARGET_FLAG_DEST_LOCATION 0x40 + x, y, z); same checks as castSpell.
    bool castSpellAt(uint32_t spell, const float pos[3], uint32_t nowMs);
    // Own power from UNIT_BYTES_0: WotLK types 0-6; runes (5) use their own six-slot HUD, runic power is 6.
    // Rage (1) is x10 on the wire.
    struct Power { uint8_t type; uint32_t cur, max; };
    Power selfPower() const;
    struct RuneState { uint8_t type = 0, progress = 255; bool seen = false; };
    std::array<RuneState, 6> runes{};
    uint32_t runePowerMask = 0, runePowerMs = 0;
    uint64_t comboTarget = 0;
    uint8_t comboPoints = 0;
    // ---- auras (stage 5.16)
    std::vector<AuraView> auras(const WorldObject& o, uint32_t nowMs) const;   // buffs first, then debuffs
    bool cancelAura(uint32_t spell, uint32_t nowMs);   // CMSG_CANCEL_AURA (our own buffs that can be cancelled)
    uint64_t targetOfTarget() const { return targetOf(target_); }

    // ---- vendors (stage 5.13)
    VendorWindow vendor;
    void openVendor(uint64_t npc, uint32_t nowMs);     // CMSG_LIST_INVENTORY
    // Buys 'count' times the vendor's bundle (buyCount items each). False (and a line why) when it is known
    // to fail: not enough money, sold out.
    bool buyItem(size_t index, uint32_t count, uint32_t nowMs);   // CMSG_BUY_ITEM
    bool sellItem(const InvItem& it, uint32_t nowMs);            // CMSG_SELL_ITEM (the whole stack)
    std::vector<BuybackItem> buybackItems() const;
    bool buybackItem(const BuybackItem& b, uint32_t nowMs);      // CMSG_BUYBACK_ITEM
    void repairAll(uint32_t nowMs);                               // CMSG_REPAIR_ITEM with item 0
    void closeVendor() { vendor = VendorWindow(); }
    uint32_t sellValue(const InvItem& it) const;       // what the vendor pays (0 = cannot be sold / unknown)
    uint32_t bought = 0, sold = 0, buybacks = 0, repairs = 0;
    uint8_t lastBuyError = 0xFF, lastSellError = 0xFF;
    // trainers (stage 5.13b)
    TrainerWindow trainer;
    void openTrainer(uint64_t npc, uint32_t nowMs);    // CMSG_TRAINER_LIST
    bool trainSpell(size_t index, uint32_t nowMs);     // CMSG_TRAINER_BUY_SPELL (false + a line when it cannot be learned)
    void closeTrainer() { trainer = TrainerWindow(); }
    uint32_t trained = 0;
    // innkeepers: "Make this inn your home" -> SMSG_BINDER_CONFIRM -> CMSG_BINDER_ACTIVATE
    uint64_t binderConfirm = 0;
    void acceptBinder(uint32_t nowMs);

    // ---- quests (stage 5.14)
    QuestDialog questDialog;
    uint32_t questGiverStatus(uint64_t guid) const;    // QuestMark (0 = none / not asked yet)
    const QuestPoiQuest* questPoiQuest(uint32_t questId) const;
    void questHello(uint64_t npc, uint32_t nowMs);      // CMSG_QUESTGIVER_HELLO (quest givers without gossip)
    // A quest from a list (gossip or quest giver): active ones (in the log) ask for completion, others for details.
    void chooseQuest(uint64_t npc, const GossipQuest& q, uint32_t nowMs);
    void acceptQuest(uint32_t nowMs);                   // CMSG_QUESTGIVER_ACCEPT_QUEST (Details)
    void continueQuest(uint32_t nowMs);                 // CMSG_QUESTGIVER_REQUEST_REWARD (RequestItems)
    void completeQuest(size_t choice, uint32_t nowMs);  // CMSG_QUESTGIVER_CHOOSE_REWARD (OfferReward)
    void closeQuestDialog(uint32_t nowMs);              // CMSG_QUESTGIVER_CANCEL
    std::vector<QuestLogEntry> questLog() const;
    const QuestInfo* questInfo(uint32_t id);            // nullptr until SMSG_QUEST_QUERY_RESPONSE (asked on update())
    const QuestInfo* questInfoIfKnown(uint32_t id) const;
    std::string questTitle(uint32_t id);                // "A Threat Within" or "Quest 783"
    // One line per objective: "Kobold Vermin slain: 3/10", "Linen Cloth: 2/6"; "(complete)" when done.
    std::vector<std::string> questProgress(const QuestLogEntry& e);
    std::vector<std::string> questProgressKnown(const QuestLogEntry& e) const;   // without asking (the HUD tracker)
    std::string questTitleKnown(uint32_t id) const;
    void abandonQuest(uint8_t slot, uint32_t nowMs);    // CMSG_QUESTLOG_REMOVE_QUEST
    uint32_t questsAccepted = 0, questsCompleted = 0, questQueries = 0, questUpdates = 0;
    uint32_t lastQuestInvalid = 0xFFFFFFFFu;

    // ---- liquids and fishing (stage 5.26)
    MirrorTimer mirror[kMirrorTimers];
    uint32_t envDamageTaken = 0, lastEnvDamageMs = 0;
    uint8_t lastEnvDamageType = 0;
    // Our fishing bobber (GAMEOBJECT_TYPE_FISHINGNODE 17 created by us) in range, 0 = none. When a fish bites the server
    // plays the splash animation (SMSG_GAMEOBJECT_CUSTOM_ANIM u64 guid, u32 anim) and the bobber must be used within
    // a few seconds (CMSG_GAMEOBJ_USE -> the loot window); too early or too late: SMSG_FISH_NOT_HOOKED / _ESCAPED.
    uint64_t fishingBobber() const;
    bool fishBiting(uint32_t nowMs) const;             // a bite on our bobber in the last kFishBiteMs
    static constexpr uint32_t kFishBiteMs = 5000, kFishingRange = 45;
    uint32_t fishBiteMs = 0, fishBites = 0, fishCaughtTries = 0, fishEscaped = 0, fishNotHooked = 0;
    uint64_t fishBiteGuid = 0;

    // ---- party (stage 5.17)
    Party party;
    std::string groupInviteFrom;                       // SMSG_GROUP_INVITE: who invites us (empty = no invitation)
    void inviteToGroup(const std::string& name, uint32_t nowMs);   // CMSG_GROUP_INVITE
    void answerGroupInvite(bool accept, uint32_t nowMs);           // CMSG_GROUP_ACCEPT / _DECLINE
    void leaveGroup(uint32_t nowMs);                   // CMSG_GROUP_DISBAND
    void uninvite(const std::string& name, uint32_t nowMs);        // CMSG_GROUP_UNINVITE
    void promoteLeader(uint64_t guid, uint32_t nowMs); // CMSG_GROUP_SET_LEADER
    bool isLeader() const { return party.inGroup && party.leader == self_; }
    bool inParty(uint64_t guid) const;
    // A member's health etc.: from its object when it is in range, else from the party stats.
    PartyMember memberView(const PartyMember& m) const;
    uint32_t partyLists = 0, partyStats = 0;

    // ---- factions and reputation (stage 5.12)
    FactionTable factions;                            // factions.txt (unknown NPC service templates fail closed)
    ReputationState rep;                              // our reputation list from the server
    Rank reactionTo(const WorldObject& o) const;      // how we see the unit (WorldObject::GetReactionTo, us -> it)
    Rank reactionOf(const WorldObject& o) const;      // how it sees us (GetFactionReactionTo, it -> us)
    bool hostileToPlayer(const WorldObject& o) const; // hostility, distinct from reputation rank
    Rank shownReaction(const WorldObject& o) const;   // name colour: the worse of the two
    bool canAttack(const WorldObject& o) const;       // IsValidAttackTarget for us (players: PvP flag needed)
    Rank standing(const FactionInfo& f, int32_t* value = nullptr) const;   // our rank (and standing) with a faction
    bool atWarWith(const FactionInfo& f) const;
    struct RepLine { uint32_t faction = 0; std::string name; Rank rank = Rank::Neutral; int32_t value = 0; bool atWar = false; };
    std::vector<RepLine> reputations() const;         // the visible part of the reputation list, by name
    uint32_t repChanges = 0;

    // ---- friends, ignore, guild (UI stage 6)
    std::vector<FriendEntry> friends;
    std::vector<uint64_t> ignored;
    bool friendsSeen = false;
    void requestFriendList(uint32_t nowMs);              // CMSG_FRIEND_LIST
    void addFriend(const std::string& name, uint32_t nowMs);
    void removeFriend(uint64_t guid, uint32_t nowMs);
    void addIgnore(const std::string& name, uint32_t nowMs);
    void removeIgnore(uint64_t guid, uint32_t nowMs);
    GuildState guild;
    uint32_t guildId() const;                            // PLAYER_GUILDID
    void requestGuildRoster(uint32_t nowMs);             // CMSG_GUILD_ROSTER (+ CMSG_GUILD_QUERY for the name)
    void guildInvite(const std::string& name, uint32_t nowMs);
    std::string guildInviteFrom, guildInviteName;        // SMSG_GUILD_INVITE (empty = none)
    void answerGuildInvite(bool accept, uint32_t nowMs); // CMSG_GUILD_ACCEPT / _DECLINE
    void leaveGuild(uint32_t nowMs);                     // CMSG_GUILD_LEAVE
    // Player name from the cache, asking the server when unknown (friends, mail senders, guild invites).
    std::string playerName(uint64_t guid, uint32_t nowMs);

    // Second line under a unit's name (stage 5.42): "<Guild>" for a player (PLAYER_GUILDID -> CMSG_GUILD_QUERY cache),
    // "<Subname>" for a creature (CreatureCache subname: "Armorer", "Flight Master", ...); empty when there is none.
    std::string guildNameOf(uint32_t id) const;           // cached name, empty while unknown
    std::string unitSubtitle(const WorldObject& o) const;
    void updateGuildNames(uint32_t nowMs);               // asks the server for the guilds of players in view

    // ---- bank (UI stage 6)
    BankWindow bank;
    void openBank(uint64_t npc, uint32_t nowMs);         // CMSG_BANKER_ACTIVATE -> SMSG_SHOW_BANK
    std::vector<InvItem> bankItems() const;              // bank slots and the contents of bank bags
    int bankBagSlots() const;                            // bank bag slots bought (PLAYER_BYTES_2 byte 2)
    void depositItem(const InvItem& it, uint32_t nowMs); // CMSG_AUTOBANK_ITEM: from the bags into the bank
    void withdrawItem(const InvItem& it, uint32_t nowMs);   // CMSG_AUTOSTORE_BANK_ITEM: from the bank into the bags
    void buyBankSlot(uint32_t nowMs);                    // CMSG_BUY_BANK_SLOT
    void closeBank() { bank = BankWindow(); }
    GuildBankState guildBank;
    void openGuildBank(uint64_t npc, uint32_t nowMs);
    void queryGuildBankTab(uint8_t tab, uint32_t nowMs);
    void depositGuildBankItem(const InvItem& item, uint8_t slot, uint32_t nowMs);
    void withdrawGuildBankItem(uint8_t slot, uint32_t nowMs);
    bool depositGuildBankMoney(uint32_t amount, uint32_t nowMs);
    bool withdrawGuildBankMoney(uint32_t amount, uint32_t nowMs);
    void closeGuildBank() { guildBank = GuildBankState(); }
    // ---- flight masters (UI stage 6)
    TaxiWindow taxi;
    TaxiTable taxiTable;                                 // taxi.txt (names, positions, paths)
    void openTaxi(uint64_t npc, uint32_t nowMs);         // CMSG_TAXIQUERYAVAILABLENODES -> SMSG_SHOWTAXINODES
    // Flies to 'node': a direct path with CMSG_ACTIVATETAXI, longer routes with CMSG_ACTIVATETAXIEXPRESS.
    // False (and a line) when no route over known nodes / not enough money.
    bool flyTo(uint32_t node, uint32_t nowMs);
    uint32_t taxiCost(uint32_t node) const;              // route cost from the current node (0 = unknown)
    void closeTaxi() { taxi = TaxiWindow(); }
    uint32_t flights = 0;
    // ---- talents (UI stage 4)
    TalentTable talents;                                 // talents.txt
    CurrencyTable currencies;                            // currencies.txt (CurrencyTypes.dbc)
    uint32_t talentPoints() const;                       // PLAYER_CHARACTER_POINTS1
    int talentRank(const Talent& t) const;               // ranks learned (from the spell book)
    uint32_t glyphId(uint8_t slot) const;                 // active spec's glyph property id, falling back to player update fields
    uint8_t activeTalentGroup() const { return activeTalentGroup_; }
    uint8_t talentGroupCount() const { return talentGroupCount_; }
    bool setActiveTalentGroup(uint8_t group, uint32_t nowMs);
    // CMSG_LEARN_TALENT for the next rank; false + a line when it cannot be learned (points, tier, prerequisite).
    bool learnTalent(uint32_t talentId, uint32_t nowMs);
    uint32_t classId() const;                            // UNIT_BYTES_0 byte 1
    // ---- skills (stage 6.19): the skill page - weapon skills, professions, languages ... with their progress
    SkillTable skills;                                   // skills.txt
    RecipeTable recipes;                                 // recipes.txt (6.38): the profession window
    // 6.38: the recipes of a skill that the spell book knows (several ranks of one recipe do not exist in the professions)
    std::vector<const Recipe*> knownRecipes(uint32_t skill) const;
    uint32_t itemCount(uint32_t entry) const;            // how many of an item the bags hold (the backpack and the bags, not worn)
    // An enchant: CMSG_CAST_SPELL with TARGET_FLAG_ITEM and the item's guid; same checks as castSpell.
    bool castSpellOnItem(uint32_t spell, uint64_t itemGuid, uint32_t nowMs);
    SpellDescTable spellDesc;                            // spelldesc.bin (6.20): descriptions of spells, numbers filled in
    struct SkillState { uint32_t id = 0; uint16_t value = 0, max = 0; int16_t tempBonus = 0, permBonus = 0; };
    std::vector<SkillState> playerSkills() const;        // the 128 skill slots of the player's fields, empty ones left out
    void unlearnSkill(uint32_t skill, uint32_t nowMs);   // CMSG_UNLEARN_SKILL (the server only allows the professions)
    // ---- mail (UI stage 6)
    MailWindow mail;
    void openMailbox(uint64_t box, uint32_t nowMs);      // CMSG_GET_MAIL_LIST
    const std::string* mailText(uint32_t textId, uint32_t mailId, uint32_t nowMs);   // CMSG_ITEM_TEXT_QUERY (cached)
    void takeMailMoney(uint32_t mailId, uint32_t nowMs);
    void takeMailItem(uint32_t mailId, uint32_t nowMs);
    void deleteMail(uint32_t mailId, uint32_t nowMs);
    void markMailRead(uint32_t mailId, uint32_t nowMs);
    // CMSG_SEND_MAIL (postage 30 copper); itemGuid 0 = none. False + a line when it cannot be sent.
    bool sendMail(const std::string& to, const std::string& subject, const std::string& body, uint64_t itemGuid,
                  uint32_t money, uint32_t nowMs);
    void closeMail() { mail = MailWindow(); }
    bool newMail = false;                                // SMSG_RECEIVED_MAIL since the last list
    uint32_t mailsSent = 0;
    // ---- auction house (UI stage 6)
    AuctionWindow auction;
    void openAuction(uint64_t npc, uint32_t nowMs);      // MSG_AUCTION_HELLO
    void searchAuctions(const std::string& name, uint32_t page, uint32_t nowMs);   // CMSG_AUCTION_LIST_ITEMS (50 a page)
    void listOwnAuctions(uint32_t nowMs);                // CMSG_AUCTION_LIST_OWNER_ITEMS
    bool bidAuction(const AuctionItem& a, uint32_t price, uint32_t nowMs);   // CMSG_AUCTION_PLACE_BID (buyout = price)
    bool sellAuction(const InvItem& it, uint32_t bid, uint32_t buyout, uint32_t minutes, uint32_t nowMs);
    void cancelAuction(uint32_t auctionId, uint32_t nowMs);   // CMSG_AUCTION_REMOVE_ITEM
    void closeAuction() { auction = AuctionWindow(); }
    // ---- trade (UI stage 6)
    TradeState trade;
    void proposeTrade(uint64_t player, uint32_t nowMs);  // CMSG_INITIATE_TRADE
    void answerTrade(bool accept, uint32_t nowMs);       // CMSG_BEGIN_TRADE / CMSG_CANCEL_TRADE
    bool offerTradeItem(int tradeSlot, const InvItem& it, uint32_t nowMs);   // CMSG_SET_TRADE_ITEM
    void clearTradeItem(int tradeSlot, uint32_t nowMs);  // CMSG_CLEAR_TRADE_ITEM
    void offerTradeGold(uint32_t copper, uint32_t nowMs);   // CMSG_SET_TRADE_GOLD
    void acceptTrade(uint32_t nowMs);                    // CMSG_ACCEPT_TRADE
    void cancelTrade(uint32_t nowMs);                    // CMSG_CANCEL_TRADE
    uint32_t tradesDone = 0;

    // ---- pets (UI stage 13)
    PetState pet;
    uint64_t petGuid() const;                           // our pet (UNIT_FIELD_SUMMON) or the charmed unit of the bar, 0 = none
    const WorldObject* petObject() const;
    // The pet's commands and the bar (CMSG_PET_ACTION). Attack uses our target. False + a line when nothing was sent.
    bool petCommand(uint8_t command, uint32_t nowMs);               // kPetStay / kPetFollow / kPetAttack
    bool petReaction(uint8_t react, uint32_t nowMs);                // kPetPassive / kPetDefensive / kPetAggressive
    bool petCastSpell(uint32_t spell, uint32_t nowMs);              // a spell of the pet's book at our target
    void petStopAttack(uint32_t nowMs);                             // CMSG_PET_STOP_ATTACK
    bool petKnowsSpell(uint32_t spell) const;
    bool petAutocast(uint32_t spell) const;                         // auto-cast on (type 0xC1)
    bool petCanAutocast(uint32_t spell) const;                      // castable, not passive
    void petSetAutocast(uint32_t spell, bool on, uint32_t nowMs);   // CMSG_PET_SPELL_AUTOCAST
    uint32_t petCooldownLeftMs(uint32_t spell, uint32_t nowMs) const;
    uint32_t petCooldownTotalMs(uint32_t spell) const;
    void petDismiss(uint32_t nowMs);                    // CMSG_PET_ABANDON: a warlock's demon goes away; a hunter's pet is gone for good
    // 7.07: a hunter's pet sent away the way the original does it - the Dismiss Pet spell (2641); Call Pet brings it back.
    // False + a line when the spell is not known (the pet window then offers only Abandon).
    bool petDismissHunter(uint32_t nowMs);
    bool petCanDismissHunter() const;                   // a hunter's pet and Dismiss Pet in the book
    static constexpr uint32_t kSpellDismissPet = 2641;
    bool petCanRename() const;                          // UNIT_FLAG_PET_RENAME on the pet (hunter pets, once)
    bool petCanAbandon() const;                         // a hunter's pet
    bool petRename(const std::string& name, uint32_t nowMs);   // CMSG_PET_RENAME
    std::string petName() const;                        // the pet's own name (query), else the creature's
    // 0 unknown, 1 unhappy, 2 content, 3 happy (UNIT_FIELD_POWER5 of the pet, 333000 per step); loyalty level 1..6 (BYTES_1 byte 1)
    int petHappiness() const;
    int petLoyalty() const;
    // Feed Pet (spell 6991) with an item of the bags (TARGET_FLAG_ITEM); false + a line when the spell is not known.
    bool feedPet(const InvItem& food, uint32_t nowMs);
    std::vector<InvItem> petFoodCandidates();           // food and meat of the bags (the server decides the diet)
    static constexpr uint32_t kSpellFeedPet = 6991;
    uint32_t petFeedback = 0;                           // SMSG_PET_ACTION_FEEDBACK count
    std::string lastPetNameInvalid;
    // stable master
    StableWindow stable;
    void openStable(uint64_t npc, uint32_t nowMs);      // MSG_LIST_STABLED_PETS (the gossip option opens it by itself)
    void stableCurrentPet(uint32_t nowMs);              // CMSG_STABLE_PET: the current pet into a free slot
    void unstablePet(const StabledPet& p, uint32_t nowMs);   // CMSG_UNSTABLE_PET, or STABLE_SWAP_PET when we have a pet
    void buyStableSlot(uint32_t nowMs);                 // CMSG_BUY_STABLE_SLOT
    void closeStable() { stable = StableWindow(); }

private:
    uint8_t castCount_ = 0;
    bool handlePet(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    bool talentInfoSeen_ = false;
    uint32_t talentPointsFromInfo_ = 0;
    uint8_t activeTalentGroup_ = 0, talentGroupCount_ = 0;
    std::unordered_map<uint32_t, uint8_t> talentRanks_;
    std::array<uint16_t, 6> glyphs_{};
    bool glyphInfoSeen_ = false;
    void updatePet(uint32_t nowMs);
    std::unordered_map<uint32_t, uint32_t> petCdEnd_, petCdLen_;   // spell -> local time / length (ms)
    uint32_t petGoneMs_ = 0;
    int petMoodSeen_ = 0;          // 7.07: the happiness last seen (0 unknown): a warning when it drops to unhappy
    uint32_t petMoodWarnMs_ = 0;   // the last unhappy warning (repeated every 90 s while it lasts)
    std::unordered_map<uint32_t, std::string> guildNames_;   // guild id -> name (SMSG_GUILD_QUERY_RESPONSE)
    std::unordered_map<uint32_t, uint32_t> guildAskMs_;      // guild id -> when we last asked
    uint32_t guildScanMs_ = 0;
    bool handleFriends(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    bool handleServices(uint16_t opcode, const Bytes& data, uint32_t nowMs);   // bank, taxi
    bool handleMail(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    bool handleAuction(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    bool handleTrade(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    bool handleWater(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    std::unordered_map<uint32_t, std::string> mailTexts_;
    std::unordered_set<uint32_t> mailTextAsked_;
    void updateServices(uint32_t nowMs);                 // windows of NPCs / objects we walked away from close
    bool handleFactions(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    bool handleVendor(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    bool handleGroup(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    bool handleQuests(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    void updateQuests(uint32_t nowMs);                // status queries, quest queries, closing windows far away
    void invalidateQuestStatuses();
    std::unordered_map<uint64_t, uint32_t> questStatus_;
    std::unordered_map<uint64_t, uint32_t> statusAskedMs_;
    std::unordered_map<uint32_t, QuestInfo> quests_;
    std::unordered_map<uint32_t, QuestPoiQuest> questPoiQuests_;
    std::vector<uint32_t> questPoiQueryIds_;
    std::unordered_map<uint32_t, std::string> questTitles_;   // from the quest givers' windows
    std::unordered_set<uint32_t> questAsked_;
    std::unordered_set<uint32_t> questWanted_, questLogIds_;
    bool questLogSeen_ = false;
    uint32_t questLogHash_ = 0, questLevel_ = 0, statusRefreshMs_ = 0;
    bool statusRefreshPending_ = false, statusRefreshIssued_ = false;
    uint32_t statusRefreshIssuedMs_ = 0;
    bool statusScanPending_ = true, statusScanPositionValid_ = false;
    float statusScanX_ = 0, statusScanY_ = 0;
    // SMSG_QUESTUPDATE_ADD_ITEM comes before the item itself: the "x/y" line waits until the bags show it
    struct PendingItemLine { uint32_t item = 0, ms = 0, before = 0, need = 0; };
    std::vector<PendingItemLine> pendingItemLines_;
    void updateVendor(uint32_t nowMs);
    struct PendingSell { uint64_t guid = 0; uint32_t entry = 0, count = 0, value = 0, ms = 0; };
    std::vector<PendingSell> pendingSells_;
    struct PendingRepair { uint32_t moneyBefore = 0, ms = 0; } pendingRepair_;
    bool bindPending_ = false;
    bool handleSpells(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    bool handleItems(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    void usePendingItems(uint32_t entry, uint32_t nowMs);
    void dropRoll(uint64_t looted, uint32_t slot);           // 6.88
    void expireRolls(uint32_t nowMs);
    void lootLine(const std::string& text, uint32_t entry, uint32_t nowMs);
    bool handleLife(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    void updateLife(uint32_t nowMs);                   // life-state transitions (died, released, alive again)
    void sendItemQueries(uint32_t nowMs);
    void ackFlagChange(uint16_t ackOp, uint32_t counter, uint32_t flag, bool on, uint32_t nowMs);
    std::unordered_map<uint32_t, ItemInfo> items_;
    std::unordered_set<uint32_t> itemAsked_, itemWanted_;
    bool consumableAnimationActive_ = false;
    uint32_t consumableAnimationStartMs_ = 0;
    struct PendingItemUse { InvItem item; uint64_t forcedTarget = 0; };
    std::vector<PendingItemUse> pendingItemUses_;
    // 7.16: SMSG_ITEM_ENCHANT_TIME_UPDATE: when a temporary item enchant ends (the item field holds the value at apply time)
    struct ItemEnchantTimer { uint64_t item = 0; uint8_t slot = 0; uint32_t id = 0, endMs = 0; };
    std::vector<ItemEnchantTimer> itemEnchantTimers_;
    int32_t enchantLeftMs(uint64_t item, uint8_t slot, uint32_t id, uint32_t fieldMs) const;
    uint32_t reclaimAt_ = 0, corpseAskedMs_ = 0;
    Life lastLife_ = Life::Alive;
    bool lifeSeen_ = false;
    uint32_t invScanMs_ = 0;
    std::unordered_map<uint32_t, uint32_t> cooldownEnd_;   // spell -> local time
    std::unordered_map<uint32_t, uint32_t> cooldownLen_;   // spell -> its length (ms) when it started
    std::unordered_map<uint32_t, uint32_t> categoryEnd_, categoryLen_;   // cooldown category -> local time / length
    std::unordered_map<uint32_t, uint32_t> spellCategory_;               // spell -> category (Spell.dbc, items, the server)
    std::unordered_map<uint64_t, CastState> unitCasts_;    // other units' casts (SMSG_SPELL_START with a cast time)
    uint32_t gcdEnd_ = 0;
    void send(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    void sendActiveMover(uint32_t nowMs);   // CMSG_SET_ACTIVE_MOVER (self)
    void ackForced(uint16_t ackOp, uint64_t guid, uint32_t counter, uint32_t nowMs, const float* speed);
    void sendQueries(uint32_t nowMs);
    bool handleSocial(uint16_t opcode, const Bytes& data, uint32_t nowMs);
    void addLine(ChatLine l);
    uint32_t chatLanguage() const;

    uint64_t target_ = 0;
    bool attackWanted_ = false, attackOn_ = false, faceRequest_ = false;
    // 7.19: a spell that carries us to the target (Charge, 8-25 yd) must not start auto-attack together with the cast:
    // from 20 yd the server refuses the attack (SMSG_ATTACKSWING_NOTINRANGE) and, since no swing ever begins, the wish
    // to attack stayed on. inCombat() counts that wish, so the client then sat in the combat stance, with the combat
    // controls and the Combat tab, until a relog. The spell id waits here until the target is in reach (game.cpp update).
    uint32_t attackAfterCast_ = 0;
    uint32_t attackAfterCastMs_ = 0;   // when that deferral was made (it expires: the target may run away)
    bool followMoving_ = false;
    uint16_t attackError_ = 0;
    uint32_t attackErrorMs_ = 0;
    uint32_t attackRetryMs_ = 0;   // 7.19: the last attempt to start the deferred swing (once a second at most)
    uint64_t lootGuid_ = 0;
    std::vector<std::string> channels_;   // joined channels (SMSG_CHANNEL_NOTIFY "you joined")
    uint32_t autoZone_ = 0;               // the zone the default channels were joined for
    std::vector<std::string> autoJoined_; // the zone channels we asked for (left when the zone changes)
    bool autoLfg_ = false;

    WorldClient* wc_ = nullptr;
    uint64_t self_ = 0;
    uint32_t map_ = 0;
    uint32_t now_ = 0;
    bool teleported_ = false;
    bool transferPending_ = false;
    uint32_t transferMap_ = 0;
    uint32_t transferTransportEntry_ = 0;   // 7.24: the pending transfer is on a transport (a zeppelin to another continent)
    bool transportSpawnPending_ = false;
    TransportSpawn transportSpawn_;
    std::unordered_set<uint64_t> askedNames_;
    std::unordered_set<uint32_t> askedCreatures_, askedGos_;
};

// Packet log: "W3DL" then records {u32 ms, u8 dir, u16 opcode, u32 len, data}.
class PacketLog {
public:
    bool open(const char* path);
    void write(uint32_t ms, int dir, uint16_t op, const Bytes& data);
    void close();
    ~PacketLog() { close(); }
private:
    FILE* f_ = nullptr;
};
struct LoggedPacket {
    uint32_t ms;
    int dir;
    uint16_t opcode;
    Bytes data;
};
bool readPacketLog(const char* path, std::vector<LoggedPacket>& out);

}  // namespace w3n
