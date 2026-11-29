// game_items.cpp — items of GameSession (stage 5.10): item queries, the character's inventory from its
// update fields, the loot window, use / equip / unequip / destroy, item push results and inventory errors.
//
// Layouts from TrinityCore 3.3.5a: WorldSession::HandleItemQuerySingleOpcode (static item data, 10 stats,
// 2 damages, 5 spells), WorldPackets::Item (AutoEquipItem, AutoStoreBagItem, DestroyItem,
// InventoryChangeFailure, ItemPushResult), WorldPackets::Spell::UseItem, WorldPackets::Loot (LootResponse,
// LootRemoved, LootMoneyNotify). Field indices from UpdateFields.h (see objects.hpp).
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <limits>

#include "game.hpp"

namespace w3n {

namespace {
enum : uint16_t {
    CMSG_ITEM_QUERY_SINGLE = 0x056, SMSG_ITEM_QUERY_SINGLE_RESPONSE = 0x058, CMSG_USE_ITEM = 0x0AB, CMSG_OPEN_ITEM = 0x0AC,
    SMSG_ITEM_ENCHANT_TIME_UPDATE = 0x1EB,
    CMSG_AUTOSTORE_LOOT_ITEM = 0x108, CMSG_AUTOEQUIP_ITEM = 0x10A, CMSG_AUTOSTORE_BAG_ITEM = 0x10B,
    CMSG_DESTROYITEM = 0x111, SMSG_INVENTORY_CHANGE_FAILURE = 0x112,
    CMSG_LOOT = 0x15D, CMSG_LOOT_MONEY = 0x15E, CMSG_LOOT_RELEASE = 0x15F, SMSG_LOOT_RESPONSE = 0x160,
    SMSG_LOOT_RELEASE_RESPONSE = 0x161, SMSG_LOOT_REMOVED = 0x162, SMSG_LOOT_MONEY_NOTIFY = 0x163,
    SMSG_LOOT_CLEAR_MONEY = 0x165, SMSG_ITEM_PUSH_RESULT = 0x166,
    CMSG_GUILD_BANKER_ACTIVATE = 0x3E6, CMSG_GUILD_BANK_QUERY_TAB = 0x3E7, SMSG_GUILD_BANK_LIST = 0x3E8,
    CMSG_GUILD_BANK_SWAP_ITEMS = 0x3E9, CMSG_GUILD_BANK_DEPOSIT_MONEY = 0x3EC, CMSG_GUILD_BANK_WITHDRAW_MONEY = 0x3ED,
    // 6.88: group loot rolls
    SMSG_LOOT_ALL_PASSED = 0x29E, SMSG_LOOT_ROLL_WON = 0x29F, CMSG_LOOT_ROLL = 0x2A0, SMSG_LOOT_START_ROLL = 0x2A1, SMSG_LOOT_ROLL = 0x2A2,
};
constexpr uint16_t kCmsgQuestgiverQueryQuest = 0x186;   // 7.07: a quest-starting item (game_quests.cpp has the rest of the quest opcodes)
constexpr uint32_t TARGET_FLAG_UNIT_ = 0x0002, TARGET_FLAG_ITEM_ = 0x0010,
                   TARGET_FLAG_DEST_LOCATION_ = 0x0040, TARGET_FLAG_OBJECT_ = 0x0800;
constexpr uint32_t kQueryBatch = 8;   // item queries per update(): the answers are ~250 bytes each
bool parseGuildBankList(const Bytes& data, GuildBankState& state) {
    Reader r(data);
    if (!r.need(14)) return false;

    GuildBankState next = state;
    next.money = r.u64();
    next.tab = r.u8();
    const uint32_t withdrawLimit = r.u32();
    if (withdrawLimit != UINT32_MAX && withdrawLimit > (uint32_t)std::numeric_limits<int32_t>::max()) return false;
    next.withdrawLimit = withdrawLimit == UINT32_MAX ? -1 : static_cast<int32_t>(withdrawLimit);
    const bool fullUpdate = r.u8() != 0;
    if (r.bad || next.tab >= kGuildBankTabCount) return false;

    if (fullUpdate) {
        const uint8_t count = r.u8();
        if (r.bad || count > kGuildBankTabCount) return false;
        std::vector<GuildBankTab> tabs;
        tabs.reserve(count);
        for (uint8_t i = 0; i < count; ++i) {
            GuildBankTab tab;
            tab.name = r.cstr();
            tab.icon = r.cstr();
            if (r.bad || tab.name.size() > 255 || tab.icon.size() > 255) return false;
            tabs.push_back(std::move(tab));
        }
        if (next.tab >= count) return false;
        next.tabs = std::move(tabs);
        next.tabsKnown = true;
    } else if (next.tabsKnown && next.tab >= next.tabs.size()) {
        return false;
    }

    const uint8_t slotCount = r.u8();
    if (r.bad || slotCount > kGuildBankSlotCount) return false;
    std::array<GuildBankItem, kGuildBankSlotCount> slots{};
    std::array<bool, kGuildBankSlotCount> seen{};
    for (uint8_t i = 0; i < slotCount; ++i) {
        GuildBankItem item;
        item.slot = r.u8();
        item.entry = r.u32();
        if (r.bad || item.slot >= kGuildBankSlotCount || seen[item.slot]) return false;
        seen[item.slot] = true;
        if (item.entry) {
            item.flags = r.u32();
            item.randomProperty = r.u32();
            if (item.randomProperty) item.randomSeed = r.u32();
            item.count = r.u32();
            item.enchant = r.u32();
            item.charges = r.u8();
            const uint8_t socketCount = r.u8();
            if (r.bad || !item.count || socketCount > 3) return false;
            item.socketEnchants.reserve(socketCount);
            for (uint8_t socket = 0; socket < socketCount; ++socket) {
                r.u8();  // socket index
                item.socketEnchants.push_back(r.u32());
            }
        }
        if (r.bad) return false;
        slots[item.slot] = std::move(item);
    }
    if (r.bad || r.left()) return false;

    next.slots = std::move(slots);
    next.open = true;
    next.pending = false;
    state = std::move(next);
    return true;
}

void writeUseItemHeader(Writer& w, const InvItem& item, uint32_t spellId) {
    w.u8(item.bag);
    w.u8(item.slot);
    w.u8(0);   // cast count
    w.u32(spellId);
    w.u64(item.guid);
    w.u32(0);  // glyph index
    w.u8(0);   // cast flags
}

void writeUseItemTarget(Writer& w, uint32_t mask, uint64_t targetGuid = 0) {
    w.u32(mask);
    if (mask & (TARGET_FLAG_UNIT_ | TARGET_FLAG_ITEM_ | TARGET_FLAG_OBJECT_))
        w.packedGuid(targetGuid);
}

bool isUseItemSpellTrigger(uint32_t trigger) {
    return trigger == 0 || trigger == 5;
}

const char* lootErrorText(uint8_t e) {
    switch (e) {
        case 0: return "You don't have permission to loot that corpse.";
        case 4: return "You are too far away to loot that corpse.";
        case 5: return "You must be facing the corpse to loot it.";
        case 6: return "Someone is already looting that corpse.";
        case 8: return "You need to be standing up to loot something!";
        case 9: return "You can't loot anything while stunned!";
        case 15: return "Your target has already had its pockets picked.";
        case 16: return "You can't do that while shapeshifted.";
        default: return "You cannot loot that.";
    }
}
}  // namespace

void GameSession::openGuildBank(uint64_t npc, uint32_t nowMs) {
    if (!npc) return;
    if (!guildId()) {
        addLocal("You are not in a guild.", nowMs);
        return;
    }
    guildBank = GuildBankState();
    guildBank.npc = npc;
    guildBank.pending = true;
    Writer w;
    w.u64(npc);
    w.u8(1);
    send(CMSG_GUILD_BANKER_ACTIVATE, w.b, nowMs);
    queryGuildBankTab(0, nowMs);
}

void GameSession::queryGuildBankTab(uint8_t tab, uint32_t nowMs) {
    if (!guildBank.npc || tab >= kGuildBankTabCount || (guildBank.tabsKnown && tab >= guildBank.tabs.size())) return;
    Writer w;
    w.u64(guildBank.npc);
    w.u8(tab);
    w.u8(1);
    send(CMSG_GUILD_BANK_QUERY_TAB, w.b, nowMs);
    guildBank.pending = true;
}

void GameSession::depositGuildBankItem(const InvItem& item, uint8_t slot, uint32_t nowMs) {
    if (!guildBank.open || guildBank.pending || slot >= kGuildBankSlotCount || !item.guid || !item.entry ||
        guildBank.slots[slot].entry) return;
    Writer w;
    w.u64(guildBank.npc);
    w.u8(0);                         // inventory <-> guild bank
    w.u8(guildBank.tab);
    w.u8(slot);
    w.u32(0);                        // item entry is ignored by the server
    w.u8(0);                         // explicit inventory slot
    w.u8(item.bag);
    w.u8(item.slot);
    w.u8(0);                         // character -> bank
    w.u32(0);                        // whole stack
    send(CMSG_GUILD_BANK_SWAP_ITEMS, w.b, nowMs);
}

void GameSession::withdrawGuildBankItem(uint8_t slot, uint32_t nowMs) {
    if (!guildBank.open || guildBank.pending || slot >= kGuildBankSlotCount || !guildBank.slots[slot].entry) return;
    Writer w;
    w.u64(guildBank.npc);
    w.u8(0);                         // inventory <-> guild bank
    w.u8(guildBank.tab);
    w.u8(slot);
    w.u32(0);                        // item entry is ignored by the server
    w.u8(1);                         // auto-store into the first free bag slot
    w.u32(0);                        // whole stack
    w.u8(1);                         // bank -> character
    w.u32(0);
    send(CMSG_GUILD_BANK_SWAP_ITEMS, w.b, nowMs);
}

bool GameSession::depositGuildBankMoney(uint32_t amount, uint32_t nowMs) {
    if (!guildBank.open || guildBank.pending || !amount || amount > money()) return false;
    Writer w;
    w.u64(guildBank.npc);
    w.u32(amount);
    send(CMSG_GUILD_BANK_DEPOSIT_MONEY, w.b, nowMs);
    return true;
}

bool GameSession::withdrawGuildBankMoney(uint32_t amount, uint32_t nowMs) {
    if (!guildBank.open || guildBank.pending || !amount || amount > guildBank.money ||
        (guildBank.withdrawLimit != -1 &&
         (guildBank.withdrawLimit <= 0 || amount > static_cast<uint32_t>(guildBank.withdrawLimit)))) return false;
    Writer w;
    w.u64(guildBank.npc);
    w.u32(amount);
    send(CMSG_GUILD_BANK_WITHDRAW_MONEY, w.b, nowMs);
    return true;
}

static std::string enchantTimeText(int32_t ms) {   // 7.16: "9m 59s", "1h 2m", "45s"
    if (ms < 0) ms = 0;
    const int32_t s = (ms + 999) / 1000;
    if (s >= 3600) return std::to_string(s / 3600) + "h " + std::to_string(s / 60 % 60) + "m";
    if (s >= 60) return std::to_string(s / 60) + "m " + std::to_string(s % 60) + "s";
    return std::to_string(s) + "s";
}

std::string moneyText(uint32_t copper) {
    char b[48];
    const unsigned c = (unsigned)copper;   // uint32_t is unsigned long on devkitARM
    if (c >= 10000) snprintf(b, sizeof b, "%ug %us %uc", c / 10000, c / 100 % 100, c % 100);
    else if (c >= 100) snprintf(b, sizeof b, "%us %uc", c / 100, c % 100);
    else snprintf(b, sizeof b, "%uc", c);
    return b;
}

const char* itemQualityName(uint32_t q) {
    static const char* n[] = {"Poor", "Common", "Uncommon", "Rare", "Epic", "Legendary", "Artifact"};
    return q < 7 ? n[q] : "?";
}

const char* inventoryTypeName(uint32_t t) {
    static const char* n[] = {"", "Head", "Neck", "Shoulder", "Shirt", "Chest", "Waist", "Legs", "Feet", "Wrist",
                              "Hands", "Finger", "Trinket", "One-Hand", "Off Hand", "Ranged", "Back", "Two-Hand",
                              "Bag", "Tabard", "Chest", "Main Hand", "Off Hand", "Held In Off-hand", "Ammo",
                              "Thrown", "Ranged", "Quiver", "Relic"};
    return t < sizeof n / sizeof *n ? n[t] : "?";
}

const char* equipSlotName(uint8_t s) {
    static const char* n[] = {"Head", "Neck", "Shoulder", "Shirt", "Chest", "Waist", "Legs", "Feet", "Wrist", "Hands",
                              "Finger", "Finger", "Trinket", "Trinket", "Back", "Main Hand", "Off Hand", "Ranged",
                              "Tabard"};
    return s < 19 ? n[s] : s < kSlotBackpackFirst ? "Bag" : "Backpack";
}

const char* itemSubclassName(uint32_t cls, uint32_t sub) {
    if (cls == 2) {   // weapons
        static const char* n[] = {"Axe", "Axe", "Bow", "Gun", "Mace", "Mace", "Polearm", "Sword", "Sword", "", "Staff", "",
                                  "", "Fist Weapon", "", "Dagger", "Thrown", "Spear", "Crossbow", "Wand", "Fishing Pole"};
        return sub < sizeof n / sizeof *n ? n[sub] : "";
    }
    if (cls == 4) {   // armor
        static const char* n[] = {"", "Cloth", "Leather", "Mail", "Plate", "Buckler", "Shield", "Libram", "Idol", "Totem"};
        return sub < sizeof n / sizeof *n ? n[sub] : "";
    }
    return "";
}

std::vector<std::string> itemTooltip(const ItemInfo& i, const InvItem* it, const SpellNames& spells, const SpellDescTable* desc) {
    std::vector<std::string> out;
    char b[96];
    out.push_back(i.name.empty() ? "Item " + std::to_string(i.entry) : i.name);
    if (i.missing) { out.push_back("(the server does not know this item)"); return out; }
    static const char* bind[] = {"", "Binds when picked up", "Binds when equipped", "Binds when used", "Quest Item"};
    if (i.bonding >= 1 && i.bonding <= 4) out.push_back(bind[i.bonding]);
    if (i.maxCount == 1) out.push_back("Unique");
    if (i.startQuest) out.push_back("This Item Begins a Quest");
    if (i.openable()) out.push_back(i.lockId ? "Locked" : "Right Click to Open");
    std::string slot = i.inventoryType ? inventoryTypeName(i.inventoryType) : "";
    std::string type = itemSubclassName(i.cls, i.subclass);
    if (i.containerSlots && i.inventoryType == 18) { slot = std::to_string(i.containerSlots) + " Slot Bag"; type.clear(); }
    if (!slot.empty() || !type.empty()) out.push_back(slot + (slot.empty() || type.empty() ? "" : "  ") + type);
    if (i.dmgMax > 0) {
        snprintf(b, sizeof b, "%d - %d Damage  Speed %.2f", (int)i.dmgMin, (int)i.dmgMax, i.delayMs / 1000.0);
        out.push_back(b);
        if (i.delayMs) {
            snprintf(b, sizeof b, "(%.1f damage per second)", (i.dmgMin + i.dmgMax) / 2.0 / (i.delayMs / 1000.0));
            out.push_back(b);
        }
    }
    if (i.armor) out.push_back(std::to_string(i.armor) + " Armor");
    static const char* stat[] = {"Mana", "Health", "", "Agility", "Strength", "Intellect", "Spirit", "Stamina"};
    for (int k = 0; k < 10; ++k) {
        if (!i.statValue[k] || i.statType[k] < 0 || i.statType[k] > 7 || !stat[i.statType[k]][0]) continue;
        snprintf(b, sizeof b, "%+d %s", (int)i.statValue[k], stat[i.statType[k]]);
        out.push_back(b);
    }
    static const char* res[] = {"Holy", "Fire", "Nature", "Frost", "Shadow", "Arcane"};
    for (int k = 0; k < 6; ++k)
        if (i.resist[k]) {
            snprintf(b, sizeof b, "%+d %s Resistance", (int)i.resist[k], res[k]);
            out.push_back(b);
        }
    if (i.maxDurability) {
        unsigned cur = it && it->maxDurability ? (unsigned)it->durability : (unsigned)i.maxDurability;
        snprintf(b, sizeof b, "Durability %u / %u", cur, (unsigned)i.maxDurability);
        out.push_back(b);
    }
    // 7.16: applied enchantments and their time left (a lure on the fishing pole, an oil on a weapon)
    if (it)
        for (int k = 0; k < (int)UF::ITEM_FIELD_ENCHANTMENT_COUNT; ++k) {
            const ItemEnchantView& e = it->enchant[k];
            if (!e.id) continue;
            std::string nm = spells.enchantName(e.id);
            if (nm.empty()) nm = "Enchant " + std::to_string(e.id);
            std::string line = "Enchant: " + nm;
            std::string extra;
            if (e.charges) extra = std::to_string(e.charges) + (e.charges == 1 ? " charge" : " charges");
            if (e.leftMs > 0) extra += (extra.empty() ? "" : ", ") + enchantTimeText(e.leftMs) + " left";
            if (!extra.empty()) line += " (" + extra + ")";
            out.push_back(line);
        }
    if (i.requiredLevel > 1) out.push_back("Requires Level " + std::to_string(i.requiredLevel));
    for (int k = 0; k < 5; ++k) {
        if (!i.spellId[k]) continue;
        const char* how = isUseItemSpellTrigger(i.spellTrigger[k]) ? "Use: " :
                          i.spellTrigger[k] == 1 ? "Equip: " : i.spellTrigger[k] == 2 ? "Chance on hit: " : "";
        if (!how[0]) continue;
        std::string what = desc ? desc->text(i.spellId[k]) : std::string();
        out.push_back(how + (what.empty() ? spells.name(i.spellId[k]) : what));
    }
    if (!i.description.empty()) out.push_back("\"" + i.description + "\"");
    if (i.sellPrice) out.push_back("Sell price: " + moneyText(i.sellPrice * (it && it->count > 1 ? it->count : 1)));
    else out.push_back("No sell price");
    return out;
}

bool ItemInfo::usable() const {
    if (startQuest) return true;           // "This item begins a quest": using it shows the quest (stage 5.15)
    for (int i = 0; i < 5; ++i)
        if (spellId[i] && isUseItemSpellTrigger(spellTrigger[i])) return true;
    return false;
}

// ------------------------------------------------------------------ item cache
const ItemInfo* GameSession::itemInfoIfKnown(uint32_t entry) const {
    auto it = items_.find(entry);
    return it == items_.end() ? nullptr : &it->second;
}

const ItemInfo* GameSession::itemInfo(uint32_t entry) {
    if (!entry) return nullptr;
    if (const ItemInfo* i = itemInfoIfKnown(entry)) return i;
    if (!itemAsked_.count(entry)) itemWanted_.insert(entry);
    return nullptr;
}

std::string GameSession::itemName(uint32_t entry) {
    const ItemInfo* i = itemInfo(entry);
    if (i && !i->name.empty()) return i->name;
    return "Item " + std::to_string(entry);
}

void GameSession::sendItemQueries(uint32_t nowMs) {
    // Items that appeared in the object table (our bags) are asked for too, so the bag page has names at once.
    uint32_t sent = 0;
    for (auto it = itemWanted_.begin(); it != itemWanted_.end() && sent < kQueryBatch;) {
        uint32_t e = *it;
        it = itemWanted_.erase(it);
        if (items_.count(e) || !itemAsked_.insert(e).second) continue;
        Writer w;
        w.u32(e);
        w.u64(0);
        send(CMSG_ITEM_QUERY_SINGLE, w.b, nowMs);
        ++itemQueries;
        ++sent;
    }
}

// ------------------------------------------------------------------ inventory
uint32_t GameSession::money() const {
    const WorldObject* me = selfObject();
    return me ? me->field(UF::PLAYER_FIELD_COINAGE) : 0;
}

std::vector<InvItem> GameSession::inventory() const {
    std::vector<InvItem> out;
    const WorldObject* me = selfObject();
    if (!me) return out;
    auto guidAt = [](const WorldObject& o, uint32_t field) {
        return (uint64_t)o.field((uint16_t)field) | ((uint64_t)o.field((uint16_t)(field + 1)) << 32);
    };
    auto add = [&](uint8_t bag, uint8_t slot, uint64_t g) {
        if (!g) return;
        InvItem it;
        it.bag = bag;
        it.slot = slot;
        it.guid = g;
        if (const WorldObject* o = objects.find(g)) {
            it.entry = o->entry();
            it.count = o->field(UF::ITEM_FIELD_STACK_COUNT);
            if (!it.count) it.count = 1;
            it.durability = o->field(UF::ITEM_FIELD_DURABILITY);
            it.maxDurability = o->field(UF::ITEM_FIELD_MAXDURABILITY);
            // 7.16: item enchantments (a lure on the pole, an oil on a weapon): id, time left, charges
            for (int k = 0; k < (int)UF::ITEM_FIELD_ENCHANTMENT_COUNT; ++k) {
                const uint16_t base = (uint16_t)(UF::ITEM_FIELD_ENCHANTMENT + UF::ITEM_FIELD_ENCHANTMENT_STRIDE * k);
                const uint32_t id = o->field(base);
                if (!id) continue;
                const uint32_t fieldMs = o->field((uint16_t)(base + 1));
                const int32_t left = enchantLeftMs(o->guid, (uint8_t)k, id, fieldMs);
                if (fieldMs && left <= 0) continue;   // the timer has run out (the server clears it soon)
                it.enchant[k].id = id;
                it.enchant[k].leftMs = left;
                it.enchant[k].charges = o->field((uint16_t)(base + 2));
            }
        }
        out.push_back(it);
    };
    for (uint8_t s = 0; s < kSlotBackpackEnd; ++s) add(kBagSelf, s, guidAt(*me, UF::PLAYER_FIELD_INV_SLOT_HEAD + 2u * s));
    for (uint8_t b = kSlotBagFirst; b < kSlotBackpackFirst; ++b) {
        const WorldObject* bag = objects.find(guidAt(*me, UF::PLAYER_FIELD_INV_SLOT_HEAD + 2u * b));
        if (!bag || bag->type != ObjType::Container) continue;
        uint32_t n = std::min<uint32_t>(bag->field(UF::CONTAINER_FIELD_NUM_SLOTS), 36);
        for (uint32_t i = 0; i < n; ++i) add(b, (uint8_t)i, guidAt(*bag, UF::CONTAINER_FIELD_SLOT_1 + 2u * i));
    }
    return out;
}

// 7.16: time left on an enchantment. The item field is the value at apply / login time; SMSG_ITEM_ENCHANT_TIME_UPDATE
// carries what the server has left, and from then on the card counts down by itself.
int32_t GameSession::enchantLeftMs(uint64_t item, uint8_t slot, uint32_t id, uint32_t fieldMs) const {
    for (const ItemEnchantTimer& t : itemEnchantTimers_)
        if (t.item == item && t.slot == slot && (!t.id || t.id == id))
            return t.endMs > now_ ? (int32_t)(t.endMs - now_) : 0;
    return fieldMs <= 0x7FFFFFFFu ? (int32_t)fieldMs : 0;
}

bool GameSession::refreshItem(InvItem& it) const {
    if (!it.guid) return false;
    for (const InvItem& cur : inventory())
        if (cur.guid == it.guid) { it = cur; return true; }
    return false;
}

uint32_t GameSession::freeBagSlots() const {
    const WorldObject* me = selfObject();
    if (!me) return 0;
    uint32_t used = 0, total = kSlotBackpackEnd - kSlotBackpackFirst;
    for (const InvItem& it : inventory()) {
        if (it.bag == kBagSelf && it.slot >= kSlotBackpackFirst) ++used;
        else if (it.bag != kBagSelf) ++used;
        else if (it.isBagSlot())
            if (const WorldObject* b = objects.find(it.guid)) total += std::min<uint32_t>(b->field(UF::CONTAINER_FIELD_NUM_SLOTS), 36);
    }
    return total > used ? total - used : 0;
}

// The item's first on-use spell (trigger 0); 0 when unknown.
static uint32_t itemUseSpell(const ItemInfo* i) {
    if (!i) return 0;
    for (int k = 0; k < 5; ++k)
        if (i->spellId[k] && isUseItemSpellTrigger(i->spellTrigger[k])) return i->spellId[k];
    return 0;
}

// An item whose on-use spell wants a target (quest items used on a creature or an object: Foreman's Blackjack on a peon,
// a vial at a corpse ...): the spell, else 0 (food, potions, the hearthstone, ground spells use no explicit target).
uint32_t GameSession::itemTargetSpell(uint32_t entry) const {
    const ItemInfo* info = itemInfoIfKnown(entry);
    const uint32_t sp = itemUseSpell(info);
    if (info && info->cls == 0) return 0;
    // 7.16: an item-on-item spell (a lure, a weapon oil) names an item, not a unit / object
    if (!sp || spellNames.itemTarget(sp) || !spellNames.selfCastCount() || spellNames.selfCast(sp) || spellNames.ground(sp)) return 0;
    return sp;
}

// 7.16: the first on-use spell of an item that the game casts on another item (Spell.dbc Targets 0x10; spells.txt "@item").
uint32_t GameSession::itemOnItemSpell(uint32_t entry) const {
    const ItemInfo* i = itemInfoIfKnown(entry);
    if (!i) return 0;
    for (int k = 0; k < 5; ++k)
        if (i->spellId[k] && isUseItemSpellTrigger(i->spellTrigger[k]) && spellNames.itemTarget(i->spellId[k]))
            return i->spellId[k];
    return 0;
}

// Which inventory items an item-on-item spell may go on. Unknown item data is not a reason to hide a worn item: the
// server checks the requirements itself (and answers with its own message). Bag items need their data - without it there
// is no class / subclass / slot to test. Bags and ammunition are never targets (they are not what a lure / oil goes on).
static bool fitsOnItem(const SpellNames::ItemTarget& fit, const ItemInfo* info, const InvItem& it) {
    if (fit.mainHand && !(it.equipped() && it.slot == 15)) return false;   // the server takes only the main hand
    if (!info) return it.equipped();
    if (!info->equippable() || info->inventoryType == 18 || info->inventoryType == 24) return false;
    return fit.fits(info->cls, info->subclass, info->inventoryType);
}

std::vector<InvItem> GameSession::itemOnItemTargets(const InvItem& source) const {
    std::vector<InvItem> out;
    const uint32_t sp = itemOnItemSpell(source.entry);
    const SpellNames::ItemTarget* fit = sp ? spellNames.itemTarget(sp) : nullptr;
    if (!fit) return out;
    for (const InvItem& it : inventory()) {
        if (!it.guid || it.guid == source.guid) continue;
        if (fitsOnItem(*fit, itemInfoIfKnown(it.entry), it)) out.push_back(it);
    }
    return out;
}

bool GameSession::itemOnItemTarget(const InvItem& source, InvItem* out) const {
    const uint32_t sp = itemOnItemSpell(source.entry);
    const SpellNames::ItemTarget* fit = sp ? spellNames.itemTarget(sp) : nullptr;
    if (!fit || !out) return false;
    const std::vector<InvItem> inv = inventory();
    if (fit->mainHand) {   // SPELL_ATTR_HELD_ITEM_ONLY: the original client picks the item from the main hand
        for (const InvItem& it : inv)
            if (it.equipped() && it.slot == 15 && it.guid && it.guid != source.guid) { *out = it; return true; }
        return false;   // no main-hand item: a bag item would be refused by the server's held-item check
    }
    // The main hand is the usual place for a lure / oil; prefer it when its data is known to fit, and also when its data
    // has not arrived yet (otherwise the first unknown worn item, a shirt, could be picked).
    const InvItem* mainHand = nullptr;
    for (const InvItem& it : inv)
        if (it.equipped() && it.slot == 15 && it.guid && it.guid != source.guid) { mainHand = &it; break; }
    auto knownFits = [&](const InvItem& it) {
        const ItemInfo* info = itemInfoIfKnown(it.entry);
        return info && fitsOnItem(*fit, info, it);
    };
    if (mainHand && knownFits(*mainHand)) { *out = *mainHand; return true; }
    for (const InvItem& it : inv)   // another worn item whose data fits
        if (it.equipped() && it.guid && it.guid != source.guid && knownFits(it)) { *out = it; return true; }
    if (mainHand && !itemInfoIfKnown(mainHand->entry)) { *out = *mainHand; return true; }   // data still on its way
    for (const InvItem& it : inv)
        if (it.equipped() && it.guid && it.guid != source.guid && !itemInfoIfKnown(it.entry)) { *out = it; return true; }
    for (const InvItem& it : inv)   // then a bag item, when nothing worn fits
        if (it.guid && it.guid != source.guid && !it.equipped() && knownFits(it)) { *out = it; return true; }
    return false;
}

void GameSession::useItem(const InvItem& it, uint32_t nowMs, const WorldObject* forced) {
    if (!itemInfoIfKnown(it.entry)) {
        itemInfo(it.entry);
        const auto sameUse = [&](const PendingItemUse& pending) {
            if (it.guid) return pending.item.guid == it.guid;
            return pending.item.entry == it.entry && pending.item.bag == it.bag && pending.item.slot == it.slot;
        };
        if (std::none_of(pendingItemUses_.begin(), pendingItemUses_.end(), sameUse))
            pendingItemUses_.push_back({it, forced ? forced->guid : 0});
        return;
    }
    const uint32_t knownUseSpell = itemUseSpell(itemInfoIfKnown(it.entry));
    const uint32_t useSpell = knownUseSpell ? knownUseSpell : (it.entry == 6948 ? 8690 : 0);
    // 7.07: "This Item Begins a Quest" without a spell of its own (A Mysterious Message, Kodo Hide Bag ...): the original client asks
    // the item itself for its quest - CMSG_QUESTGIVER_QUERY_QUEST u64 item, u32 quest, u8 RespondToGiver
    // takes an item guid; Item::HasQuest = StartQuest) and the server answers with the quest's details. CMSG_USE_ITEM on such an
    // item has no on-use spell to cast, and the server answers EQUIP_ERR_ITEM_NOT_FOUND ("Item not found").
    if (const ItemInfo* qi = itemInfoIfKnown(it.entry); qi && qi->startQuest && !useSpell && it.guid) {
        Writer q;
        q.u64(it.guid);
        q.u32(qi->startQuest);
        q.u8(0);
        send(kCmsgQuestgiverQueryQuest, q.b, nowMs);
        return;
    }
    // 7.16: the spell goes on another item (a lure on the fishing pole, a weapon oil / sharpening stone on a weapon):
    // name that item as the target. A "held item" spell always takes the main hand, as the original client does.
    if (itemOnItemSpell(it.entry)) {
        InvItem tgt;
        if (itemOnItemTarget(it, &tgt)) { useItemOnItem(it, tgt.guid, nowMs); return; }
    }
    Writer w;
    writeUseItemHeader(w, it, useSpell);
    // Targets (SpellCastTargets): food, drink, potions, the hearthstone act on the caster (mask 0). An item whose spell
    // needs a target (quest items "use on ...") must name it - the selected creature / player (UNIT 0x2) or object
    // (GAMEOBJECT 0x800); without it the server casts at the caster and nothing happens (Lazy Peons).
    const bool needsTarget = itemTargetSpell(it.entry) != 0;
    const WorldObject* t = target_ && needsTarget ? objects.find(target_) : nullptr;
    // 6.59b: no target selected - the nearest object that can be used within 10 yd (the original client asks for a click on it:
    // Samuel's Remains on Marla's Grave, quest 6395; using the grave itself only plays its animation)
    const ItemInfo* info = itemInfoIfKnown(it.entry);
    if (forced && needsTarget) t = forced;   // 6.75: a click on the object itself (interact)
    else if (needsTarget && (!t || t->self) && info && (info->cls == 12 || info->cls == 15)) t = objectForItem();   // (quest / misc items only)
    if (t && !t->self && (t->type == ObjType::Unit || t->type == ObjType::Player)) {
        writeUseItemTarget(w, TARGET_FLAG_UNIT_, t->guid);
    } else if (t && t->type == ObjType::GameObject) {
        writeUseItemTarget(w, TARGET_FLAG_OBJECT_, t->guid);
    } else {
        writeUseItemTarget(w, 0);
    }
    send(CMSG_USE_ITEM, w.b, nowMs);
    if (info && info->cls == 0 && info->subclass == 5 && !needsTarget && !forced) {
        std::string name = info->name;
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        const bool drink = name.find("water") != std::string::npos ||
                           name.find("drink") != std::string::npos ||
                           name.find("milk") != std::string::npos ||
                           name.find("juice") != std::string::npos ||
                           name.find("tea") != std::string::npos ||
                           name.find("ale") != std::string::npos ||
                           name.find("beer") != std::string::npos ||
                           name.find("wine") != std::string::npos ||
                           name.find("nectar") != std::string::npos ||
                           name.find("dew") != std::string::npos ||
                           name.find("agua") != std::string::npos ||
                           name.find("leche") != std::string::npos ||
                           name.find("jugo") != std::string::npos ||
                           name.find("cerveza") != std::string::npos ||
                           name.find("vino") != std::string::npos;
        beginConsumableAnimation(drink, nowMs);
    }
}

void GameSession::usePendingItems(uint32_t entry, uint32_t nowMs) {
    for (size_t i = 0; i < pendingItemUses_.size();) {
        if (pendingItemUses_[i].item.entry != entry) {
            ++i;
            continue;
        }
        const PendingItemUse pending = pendingItemUses_[i];
        pendingItemUses_.erase(pendingItemUses_.begin() + static_cast<std::ptrdiff_t>(i));
        useItem(pending.item, nowMs, pending.forcedTarget ? objects.find(pending.forcedTarget) : nullptr);
    }
}

bool GameSession::useHearthstone(uint32_t nowMs) {
    const uint32_t cooldown = std::max(itemCooldownLeftMs(6948, nowMs), cooldownLeftMs(8690, nowMs));
    if (cooldown) {
        fail("Hearthstone is on cooldown for " + std::to_string((cooldown + 999) / 1000) + " s.", nowMs);
        return false;
    }
    for (const InvItem& item : inventory()) {
        if (item.entry == 6948 && !item.equipped()) {
            useItem(item, nowMs);
            return true;
        }
    }
    fail("No Hearthstone in your bags.", nowMs);
    return false;
}

// 7.16: use an item on another one (TARGET_FLAG_ITEM 0x10).
void GameSession::useItemOnItem(const InvItem& it, uint64_t itemGuid, uint32_t nowMs) {
    const ItemInfo* info = itemInfoIfKnown(it.entry);
    uint32_t spell = 0;
    if (info)
        for (int k = 0; k < 5; ++k)
            if (info->spellId[k] && isUseItemSpellTrigger(info->spellTrigger[k]) && spellNames.itemTarget(info->spellId[k])) {
                spell = info->spellId[k];
                break;
            }
    if (!spell || !itemGuid) { useItem(it, nowMs); return; }   // not a use-on-item spell / nothing to put it on
    Writer w;
    writeUseItemHeader(w, it, spell);
    writeUseItemTarget(w, TARGET_FLAG_ITEM_, itemGuid);
    send(CMSG_USE_ITEM, w.b, nowMs);
}

const WorldObject* GameSession::objectForItem() const {
    const MovementInfo& me = mover.info();
    const WorldObject* best = nullptr;
    float bestD2 = 10.0f * 10.0f;
    int bestRank = 0;
    for (const auto& [guid, o] : objects.all()) {
        if (o.type != ObjType::GameObject || !o.hasPos) continue;
        const uint32_t type = o.goType();
        // goobers (quest objects), chests, quest givers, spell focuses (an altar, a brazier); the server's "usable for your quest"
        // flag first
        if (type != 10 && type != 3 && type != 2 && type != 8 && type != 1 && type != 22) continue;
        float p[3];
        o.positionAt(now_, p);
        const float dx = p[0] - me.x, dy = p[1] - me.y, dz = p[2] - me.z, d2 = dx * dx + dy * dy + dz * dz;
        const int rank = (o.field(UF::GAMEOBJECT_DYN_FLAGS) & 1) ? 2 : 1;
        if (d2 > 10.0f * 10.0f || rank < bestRank || (rank == bestRank && d2 >= bestD2)) continue;
        best = &o;
        bestD2 = d2;
        bestRank = rank;
    }
    return best;
}

uint32_t GameSession::itemGroundSpell(uint32_t entry) const {
    const ItemInfo* i = itemInfoIfKnown(entry);
    if (!i) return 0;
    for (int k = 0; k < 5; ++k)
        if (i->spellId[k] && isUseItemSpellTrigger(i->spellTrigger[k]) && spellNames.ground(i->spellId[k]))
            return i->spellId[k];
    return 0;
}

void GameSession::useItemAt(const InvItem& it, const float pos[3], uint32_t nowMs) {
    const uint32_t spell = itemGroundSpell(it.entry);
    Writer w;
    writeUseItemHeader(w, it, spell);
    w.u32(TARGET_FLAG_DEST_LOCATION_);
    w.packedGuid(0);  // no transport
    w.f32(pos[0]); w.f32(pos[1]); w.f32(pos[2]);
    send(CMSG_USE_ITEM, w.b, nowMs);
}

void GameSession::openItem(const InvItem& it, uint32_t nowMs) {   // u8 bag, u8 slot (WorldPackets::Spell::OpenItem)
    Writer w;
    w.u8(it.bag);
    w.u8(it.slot);
    send(CMSG_OPEN_ITEM, w.b, nowMs);
}

void GameSession::equipItem(const InvItem& it, uint32_t nowMs) {
    Writer w;
    w.u8(it.bag);
    w.u8(it.slot);
    send(CMSG_AUTOEQUIP_ITEM, w.b, nowMs);
    sound("equip");
}

void GameSession::unequipItem(const InvItem& it, uint32_t nowMs) {
    if (freeBagSlots() == 0) { fail(inventoryResultText(50 /* INVENTORY_FULL */), nowMs); return; }
    Writer w;
    w.u8(it.bag);
    w.u8(it.slot);
    w.u8(kBagSelf);   // destination: any free slot of the backpack or the bags
    send(CMSG_AUTOSTORE_BAG_ITEM, w.b, nowMs);
}

void GameSession::destroyItem(const InvItem& it, uint32_t nowMs) {
    Writer w;
    w.u8(it.bag);
    w.u8(it.slot);
    w.u32(0);   // zero destroys the whole stack
    send(CMSG_DESTROYITEM, w.b, nowMs);
}

// ------------------------------------------------------------------ loot window
void GameSession::loot(uint64_t corpse, uint32_t nowMs) {
    if (!corpse) return;
    Writer w;
    w.u64(corpse);
    send(CMSG_LOOT, w.b, nowMs);
}

void GameSession::takeLootMoney(uint32_t nowMs) {
    if (!lootWindow.open || !lootWindow.money) return;
    send(CMSG_LOOT_MONEY, {}, nowMs);
}

void GameSession::takeLoot(size_t index, uint32_t nowMs) {
    if (!lootWindow.open || index >= lootWindow.items.size()) return;
    if (!lootWindow.items[index].lootable()) return;
    Writer w;
    w.u8(lootWindow.items[index].slot);
    send(CMSG_AUTOSTORE_LOOT_ITEM, w.b, nowMs);
}

void GameSession::closeLoot(uint32_t nowMs) {
    if (!lootGuid_) { lootWindow = LootWindow(); return; }
    Writer w;
    const uint64_t guid = lootGuid_;
    w.u64(guid);
    send(CMSG_LOOT_RELEASE, w.b, nowMs);
    lootGuid_ = 0;
    lootWindow.open = false;
}

void GameSession::takeAllLoot(uint32_t nowMs) {
    if (!lootWindow.open) return;
    takeLootMoney(nowMs);
    for (size_t i = 0; i < lootWindow.items.size(); ++i)
        if (lootWindow.items[i].lootable()) takeLoot(i, nowMs);
}

// ------------------------------------------------------------------ server packets
// ------------------------------------------------------------------ group loot rolls (6.88)
void GameSession::rollLoot(size_t index, uint8_t vote, uint32_t nowMs) {
    if (index >= lootRolls.size()) return;
    const LootRoll lr = lootRolls[index];
    lootRolls.erase(lootRolls.begin() + (long)index);
    if (vote > kRollGreed) vote = kRollPass;
    Writer w;
    w.u64(lr.looted);
    w.u32(lr.slot);
    w.u8(vote);
    send(CMSG_LOOT_ROLL, w.b, nowMs);
}

void GameSession::dropRoll(uint64_t looted, uint32_t slot) {
    for (size_t i = 0; i < lootRolls.size(); ++i)
        if (lootRolls[i].looted == looted && lootRolls[i].slot == slot) { lootRolls.erase(lootRolls.begin() + (long)i); return; }
}

void GameSession::expireRolls(uint32_t nowMs) {   // the server has passed for us: the window goes
    for (size_t i = 0; i < lootRolls.size();)
        if (!lootRolls[i].leftMs(nowMs)) lootRolls.erase(lootRolls.begin() + (long)i); else ++i;
}

void GameSession::lootLine(const std::string& text, uint32_t entry, uint32_t nowMs) {
    ChatLine l;
    l.ms = nowMs;
    l.type = Chat::Loot;
    l.text = text;
    l.channel = std::to_string(entry);   // the item's name is put in once its query answers ("[Item N]" until then)
    addLine(std::move(l));
}

bool GameSession::handleItems(uint16_t op, const Bytes& data, uint32_t nowMs) {
    Reader r(data);
    switch (op) {
        case SMSG_GUILD_BANK_LIST:
            if (guildBank.npc && !parseGuildBankList(data, guildBank))
                addLocal("Guild bank data was malformed; the current state was kept.", nowMs);
            return true;
        case SMSG_ITEM_QUERY_SINGLE_RESPONSE: {
            uint32_t entry = r.u32();
            if (r.bad) return true;
            ++itemAnswers;
            if (entry & 0x80000000u) {   // unknown to the server
                ItemInfo& i = items_[entry & 0x7FFFFFFFu];
                i.entry = entry & 0x7FFFFFFFu;
                i.missing = true;
                usePendingItems(i.entry, nowMs);
                return true;
            }
            ItemInfo i;
            i.entry = entry;
            i.cls = r.u32();
            i.subclass = r.u32();
            r.u32();                            // sound override subclass
            i.name = r.cstr();
            r.cstr(); r.cstr(); r.cstr();   // names 2..4: always empty
            i.displayId = r.u32();
            i.quality = r.u32();

            const size_t postQualityPos = r.pos;
            struct PriceLayout {
                uint32_t flags = 0, buyPrice = 0, sellPrice = 0, inventoryType = 0;
                int score = -1;
            };
            const auto scorePriceLayout = [&](bool hasBuyCount) {
                PriceLayout out;
                const size_t required = hasBuyCount ? 40u : 36u;
                if (r.left() < required) return out;

                Reader probe(data, postQualityPos);
                out.flags = probe.u32();                         // Flags
                probe.u32();                                    // FlagsExtra
                const uint32_t buyCount = hasBuyCount ? probe.u32() : 1;
                const uint32_t buyPrice = probe.u32();
                out.sellPrice = probe.u32();
                out.inventoryType = probe.u32();
                const uint32_t allowableClass = probe.u32();
                const uint32_t allowableRace = probe.u32();
                const uint32_t itemLevel = probe.u32();
                const uint32_t requiredLevel = probe.u32();
                out.buyPrice = buyPrice;

                out.score = 0;
                if (out.inventoryType <= 28) ++out.score;
                if (allowableClass == UINT32_MAX || (allowableClass & ~0x7FFu) == 0) ++out.score;
                if (allowableRace == UINT32_MAX || (allowableRace & ~0x7FFu) == 0) ++out.score;
                if (itemLevel <= 1000) ++out.score;
                if (requiredLevel <= 255) ++out.score;
                if (out.sellPrice <= buyPrice) ++out.score;
                if (hasBuyCount && buyCount > 100) out.score -= 2;
                return out;
            };
            const PriceLayout withBuyCount = scorePriceLayout(true);
            const PriceLayout withoutBuyCount = scorePriceLayout(false);
            const bool hasBuyCount = withBuyCount.score >= withoutBuyCount.score;
            const PriceLayout& price = hasBuyCount ? withBuyCount : withoutBuyCount;
            if (price.score < 0) return true;

            i.flags = r.u32();
            r.u32();                                    // flagsExtra
            if (hasBuyCount) r.u32();                   // buyCount
            i.buyPrice = r.u32();
            i.sellPrice = r.u32();
            i.inventoryType = r.u32();
            r.u32(); r.u32();               // allowable class / race masks
            i.itemLevel = r.u32();
            i.requiredLevel = r.u32();
            i.requiredSkill = r.u32();
            i.requiredSkillRank = r.u32();
            for (int k = 0; k < 5; ++k) r.u32();   // spell, honor rank, city rank, rep faction, rep rank
            i.maxCount = r.u32();
            i.maxStack = r.u32();
            i.containerSlots = r.u32();
            if (r.bad) return true;         // the name and the basics are what the UI needs: keep going only if complete
            const uint32_t statsCount = r.u32();
            if (statsCount > 10) return true;
            if (!r.need(statsCount * 8u)) return true;
            for (uint32_t k = 0; k < statsCount; ++k) {
                const int32_t statType = (int32_t)r.u32();
                const int32_t statValue = (int32_t)r.u32();
                i.statType[k] = statType;
                i.statValue[k] = statValue;
            }
            r.u32(); r.u32();               // scaling stat distribution / value
            for (int k = 0; k < 2; ++k) {
                float mn = r.f32(), mx = r.f32();
                r.u32();                    // damage school
                if (k == 0) { i.dmgMin = mn; i.dmgMax = mx; }
            }
            i.armor = r.u32();
            for (int k = 0; k < 6; ++k) i.resist[k] = (int32_t)r.u32();
            i.delayMs = r.u32();
            r.u32();                        // ammo type
            r.f32();                        // ranged range modifier
            for (int k = 0; k < 5; ++k) {
                i.spellId[k] = r.u32();
                i.spellTrigger[k] = r.u32();
                i.spellCharges[k] = (int32_t)r.u32();
                i.spellCooldown[k] = (int32_t)r.u32();
                i.spellCategory[k] = r.u32();
                i.spellCatCooldown[k] = (int32_t)r.u32();
            }
            i.bonding = r.u32();
            i.description = r.cstr();
            r.u32(); r.u32(); r.u32();      // page text, language, page material
            i.startQuest = r.u32();
            i.lockId = r.u32();
            for (int k = 0; k < 6; ++k) r.u32();    // material, sheath, random property/suffix, block, item set
            i.maxDurability = r.u32();
            if (r.bad) {   // shorter than vMaNGOS writes it: keep the head, drop what came after the stats
                ItemInfo head;
                head.entry = i.entry; head.cls = i.cls; head.subclass = i.subclass; head.name = i.name;
                head.displayId = i.displayId; head.quality = i.quality; head.flags = i.flags; head.buyPrice = i.buyPrice;
                head.sellPrice = i.sellPrice; head.inventoryType = i.inventoryType; head.itemLevel = i.itemLevel;
                head.requiredLevel = i.requiredLevel; head.maxStack = i.maxStack; head.containerSlots = i.containerSlots;
                i = head;
            }
            if (i.maxStack == 0) i.maxStack = 1;
            items_[entry] = std::move(i);
            usePendingItems(entry, nowMs);
            return true;
        }
        case SMSG_INVENTORY_CHANGE_FAILURE: {
            uint8_t res = r.u8();
            if (r.bad || res == 0) return true;
            lastInventoryError = res;
            std::string t = inventoryResultText(res);
            if (res == 1) {   // CANT_EQUIP_LEVEL_I: u32 required level first
                uint32_t lvl = r.u32();
                if (!r.bad) t = "You must reach level " + std::to_string(lvl) + " to use that item.";
            }
            error(t, vocalForInventoryResult(res), nowMs);
            return true;
        }
        case SMSG_ITEM_ENCHANT_TIME_UPDATE: {   // 7.16: u64 item, u8 slot, u32 seconds left, u64 player (1.12)
            const uint64_t item = r.u64();
            const uint8_t slot = r.u8();
            const uint32_t secs = r.u32();
            if (r.bad || !item || slot >= UF::ITEM_FIELD_ENCHANTMENT_COUNT) return true;
            if (r.left() >= 8) r.u64();
            uint32_t id = 0;
            if (const WorldObject* o = objects.find(item))
                id = o->field((uint16_t)(UF::ITEM_FIELD_ENCHANTMENT + UF::ITEM_FIELD_ENCHANTMENT_STRIDE * slot));
            const uint32_t endMs = secs ? nowMs + secs * 1000u : nowMs;
            for (ItemEnchantTimer& t : itemEnchantTimers_)
                if (t.item == item && t.slot == slot) { t.id = id; t.endMs = endMs; return true; }
            itemEnchantTimers_.push_back(ItemEnchantTimer{item, slot, id, endMs});
            return true;
        }
        case SMSG_ITEM_PUSH_RESULT: {
            uint64_t who = r.u64();
            uint32_t received = r.u32(), created = r.u32();
            r.u32();   // show in chat
            r.u8();    // bag
            r.u32();   // slot (0xFFFFFFFF: added to a stack)
            uint32_t entry = r.u32();
            r.u32(); r.u32();   // suffix factor, random property
            uint32_t count = r.u32();
            if (r.bad || who != self_) return true;
            sound("lootitem");   // 6.39: the item lands in the bags
            std::string nm = itemName(entry);
            std::string t = std::string(created ? "You create: " : received ? "You receive item: " : "You receive loot: ") +
                            "[" + nm + "]" + (count > 1 ? "x" + std::to_string(count) : std::string()) + ".";
            ChatLine l;
            l.ms = nowMs;
            l.type = Chat::Loot;
            l.text = t;
            l.channel = std::to_string(entry);   // the entry, so the name can be filled in once the query answers
            addLine(std::move(l));
            return true;
        }
        case SMSG_LOOT_RESPONSE: {
            uint64_t g = r.u64();
            uint8_t lootType = r.u8();
            if (r.bad) return true;
            if (lootType == 0) {
                uint8_t err = r.u8();
                error(lootErrorText(r.bad ? 255 : err), vocalForLootError(r.bad ? 255 : err), nowMs);
                return true;
            }
            uint32_t gold = r.u32();
            uint8_t n = r.u8();
            constexpr size_t kLootItemWireSize = 22;
            lastLoot.clear();
            auto readLootItemList = [&](uint8_t count) {
                for (uint8_t i = 0; i < count && !r.bad; ++i) {
                    LootSlot s;
                    s.slot = r.u8();
                    s.itemId = r.u32();
                    s.count = r.u32();
                    r.u32();   // display id
                    r.u32();   // random suffix
                    (void)r.u32();   // random property id (signed on the wire)
                    s.lootSlotType = r.u8();
                    if (!r.bad) lastLoot.push_back(s);
                }
            };
            readLootItemList(n);
            if (r.bad) return true;
            if (r.left() > 0) {
                const uint8_t questItemCount = r.u8();
                if (!r.bad && questItemCount <= r.left() / kLootItemWireSize) {
                    readLootItemList(questItemCount);
                }
            }
            if (r.bad) return true;
            lootGuid_ = g;
            lootWindow.open = true;
            lootWindow.guid = g;
            lootWindow.money = gold;
            lootWindow.items = lastLoot;
            for (const LootSlot& s : lastLoot) itemInfo(s.itemId);   // names for the window
            if (autoLoot) {
                std::string t = "Loot:";
                if (gold) t += " " + moneyText(gold);
                for (const LootSlot& s : lastLoot) t += " item " + std::to_string(s.itemId) + " x" + std::to_string(s.count);
                if (!gold && lastLoot.empty()) t += " nothing";
                addLocal(t, nowMs);
                takeAllLoot(nowMs);
                closeLoot(nowMs);
            } else if (!gold && lastLoot.empty()) {
                addLocal("Loot: nothing", nowMs);
            }
            return true;
        }
        case SMSG_LOOT_REMOVED: {
            uint8_t slot = r.u8();
            if (r.bad) return true;
            ++lootedItems;
            for (size_t i = 0; i < lootWindow.items.size(); ++i)
                if (lootWindow.items[i].slot == slot) { lootWindow.items.erase(lootWindow.items.begin() + (long)i); break; }
            return true;
        }
        case SMSG_LOOT_MONEY_NOTIFY: {   // our share of the money when in a group
            uint32_t c = r.u32();
            if (!r.bad) addLocal("Your share of the loot is " + moneyText(c) + ".", nowMs);
            return true;
        }
        case SMSG_LOOT_CLEAR_MONEY:
            if (lootWindow.money) {
                lootedCopper += lootWindow.money;
                addLocal("You loot " + moneyText(lootWindow.money) + ".", nowMs);
                sound("coin");
            }
            lootWindow.money = 0;
            return true;
        // ---- 6.88: WotLK group loot rolls (map, slot, item, random data, optional item count, countdown, vote mask)
        case SMSG_LOOT_START_ROLL: {
            const size_t size = r.left();
            constexpr size_t kWotlkRollWithoutItemCount = 33;
            constexpr size_t kWotlkRollWithItemCount = 37;
            if (size != kWotlkRollWithoutItemCount && size < kWotlkRollWithItemCount) return true;
            LootRoll lr;
            lr.looted = r.u64();
            r.u32();   // map id
            lr.slot = r.u32(); lr.itemId = r.u32();
            r.u32();   // random suffix
            lr.randomProp = r.u32();
            if (size >= kWotlkRollWithItemCount) r.u32();   // item count
            const uint32_t cd = r.u32();
            const uint8_t m = r.u8();
            if (r.bad) return true;
            if (m & 0x6) lr.voteMask = m | 1;
            lr.startMs = nowMs;
            lr.countdownMs = cd >= 5000 && cd <= 600000 ? cd : 60000;
            for (const LootRoll& o : lootRolls) if (o.looted == lr.looted && o.slot == lr.slot) return true;   // sent again (relog)
            lootRolls.push_back(lr);
            itemInfo(lr.itemId);   // its name / icon / quality for the window
            sound("lootroll");
            return true;
        }
        case SMSG_LOOT_ROLL: {   // someone's choice (roll number 0) or, when all have chosen, their throw (1-100); 128 = passed
            const uint64_t looted = r.u64();
            const uint32_t slot = r.u32();
            const uint64_t who = r.u64();
            const uint32_t entry = r.u32();
            r.u32(); r.u32();
            const uint8_t number = r.u8(), type = r.u8();
            if (r.bad) return true;
            (void)looted; (void)slot;
            std::string nm = who == self_ ? std::string("You") : playerName(who, nowMs);
            if (nm.empty()) nm = "Someone";
            const std::string item = "[" + itemName(entry) + "]";
            std::string t;
            if (type == kRollPass || number >= 128 || type >= 128) t = who == self_ ? "You passed on: " + item : nm + " passed on: " + item;
            else if (number == 0) t = (who == self_ ? std::string("You have selected ") : nm + " has selected ") + (type == kRollNeed ? "Need" : "Greed") + " for: " + item;
            else t = std::string(type == kRollNeed ? "Need" : "Greed") + " Roll - " + std::to_string(number) + " for " + item + " by " + nm;
            lootLine(t, entry, nowMs);
            return true;
        }
        case SMSG_LOOT_ROLL_WON: {
            const uint64_t looted = r.u64();
            const uint32_t slot = r.u32(), entry = r.u32();
            r.u32(); r.u32();
            const uint64_t who = r.u64();
            const uint8_t number = r.u8(), type = r.u8();
            if (r.bad) return true;
            std::string nm = who == self_ ? std::string("You") : playerName(who, nowMs);
            if (nm.empty()) nm = "Someone";
            lootLine((who == self_ ? std::string("You won: ") : nm + " won: ") + "[" + itemName(entry) + "]" +
                         (number && number <= 100 ? std::string(" (") + (type == kRollNeed ? "Need" : "Greed") + " " + std::to_string(number) + ")" : std::string()),
                     entry, nowMs);
            dropRoll(looted, slot);
            return true;
        }
        case SMSG_LOOT_ALL_PASSED: {
            const uint64_t looted = r.u64();
            const uint32_t slot = r.u32(), entry = r.u32();
            if (r.bad) return true;
            lootLine("Everyone passed on: [" + itemName(entry) + "]", entry, nowMs);
            dropRoll(looted, slot);
            return true;
        }
        case SMSG_LOOT_RELEASE_RESPONSE:
            lootGuid_ = 0;
            lootWindow = LootWindow();
            return true;
        default:
            return false;
    }
}

}  // namespace w3n
