// useitem_test — an item whose spell needs a target (quest items "use on ...": Foreman's Blackjack on a Lazy Peon) names the
// selected creature / object in CMSG_USE_ITEM; food and potions keep mask 0, ground spells carry a destination. 7.16: an item used on another
// item (Shiny Bauble on the fishing pole) names its GUID with TARGET_FLAG_ITEM, taking the main hand for a held-item spell.
#include <algorithm>
#include <cstdio>
#include <utility>
#include <vector>

#include "../game.hpp"

using namespace w3n;

static int g_fail = 0, g_ok = 0;
#define CHECK(c, ...) do { if (c) ++g_ok; else { ++g_fail; std::printf("FAIL line %d: ", __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

static void queryGameObjectInfo(GameSession& game, uint32_t entry, uint32_t type) {
    Writer w;
    w.u32(entry);
    w.u32(type);
    w.u32(0);
    w.cstr("Test game object");
    w.cstr("");
    w.cstr("");
    w.cstr("");
    game.handle(0x05F, w.b, 1);
}

static bool useItemPacketMatches(const Bytes& data, uint8_t bag, uint8_t slot, uint32_t spell,
                                 uint64_t itemGuid, uint32_t targetMask, uint64_t targetGuid = 0,
                                 const float* destination = nullptr) {
    Reader r(data);
    if (r.u8() != bag || r.u8() != slot || r.u8() != 0 || r.u32() != spell ||
        r.u64() != itemGuid || r.u32() != 0 || r.u8() != 0 || r.u32() != targetMask)
        return false;
    if (targetMask == 0x40) {
        if (!destination || r.packedGuid() != 0) return false;
        if (r.f32() != destination[0] || r.f32() != destination[1] || r.f32() != destination[2]) return false;
    } else if (targetMask & (0x02 | 0x10 | 0x0800)) {
        if (r.packedGuid() != targetGuid) return false;
    } else if (targetGuid || destination) {
        return false;
    }
    return !r.bad && !r.left();
}

static Bytes itemQueryResponse(uint32_t entry, const char* name, uint32_t cls, uint32_t subclass,
                               uint32_t buyPrice, uint32_t sellPrice, uint32_t inventoryType,
                               uint32_t spellId, uint32_t spellTrigger, uint32_t startQuest,
                               uint32_t armor = 0,
                               const std::vector<std::pair<uint32_t, int32_t>>& stats = {},
                               uint32_t delayMs = 0, uint32_t flags = 0, bool withBuyCount = true,
                               float damageMin = 0, float damageMax = 0, uint32_t lockId = 0xAABBCCDD) {
    Writer packet;
    packet.u32(entry);
    packet.u32(cls); packet.u32(subclass); packet.u32(0);  // class, subclass, sound override
    packet.cstr(name);
    packet.cstr(""); packet.cstr(""); packet.cstr("");
    packet.u32(987); packet.u32(3); packet.u32(flags); packet.u32(0x22);
    if (withBuyCount) packet.u32(2);
    packet.u32(buyPrice); packet.u32(sellPrice); packet.u32(inventoryType);
    packet.u32(0xFFFFFFFFu); packet.u32(0xFFFFFFFFu);  // allowable class / race
    packet.u32(37); packet.u32(12); packet.u32(0); packet.u32(0);
    for (int i = 0; i < 5; ++i) packet.u32(0);  // required spell / ranks / reputation
    packet.u32(0); packet.u32(20); packet.u32(0);  // max count, stack, container slots
    packet.u32(static_cast<uint32_t>(stats.size()));
    for (const auto& stat : stats) { packet.u32(stat.first); packet.u32(static_cast<uint32_t>(stat.second)); }
    packet.u32(0); packet.u32(0);  // scaling stat distribution / value
    for (int i = 0; i < 2; ++i) {
        packet.f32(i == 0 ? damageMin : 0);
        packet.f32(i == 0 ? damageMax : 0);
        packet.u32(0);
    }
    packet.u32(armor);
    for (int i = 0; i < 6; ++i) packet.u32(0);  // resistances
    packet.u32(delayMs); packet.u32(0);           // delay, ammo
    packet.f32(0);  // ranged range modifier
    for (int i = 0; i < 5; ++i) {
        packet.u32(i == 0 ? spellId : 0);
        packet.u32(i == 0 ? spellTrigger : 0);
        packet.u32(3); packet.u32(1200); packet.u32(8); packet.u32(2400);
    }
    packet.u32(1); packet.cstr("Test item description");
    packet.u32(0); packet.u32(0); packet.u32(0);  // page text, language, material
    packet.u32(startQuest); packet.u32(lockId);  // start quest, lock id
    for (int i = 0; i < 6; ++i) packet.u32(0);  // material, sheath, random property/suffix, block, item set
    packet.u32(0x12345678);  // max durability
    return packet.b;
}

int main() {
    {   // WotLK 3.3.5a BuyCount follows FlagsExtra; spell and quest fields must remain aligned after it.
        GameSession query;
        struct Fixture {
            uint32_t entry, cls, subclass, buy, sell, inventoryType, spell, trigger, startQuest;
            const char* name;
        };
        const Fixture fixtures[] = {
            {6948, 0, 0, 1000, 250, 0, 8690, 0, 0, "Hearthstone"},
            {118, 0, 1, 150, 35, 0, 439, 0, 0, "Minor Healing Potion"},
            {117, 0, 5, 1, 0, 0, 433, 0, 0, "Tough Jerky"},
            {159, 0, 1, 50, 12, 0, 430, 0, 0, "Refreshing Spring Water"},
            {1972, 12, 0, 25, 6, 0, 0, 0, 783, "Furlbrow's Deed"},
            {16114, 12, 0, 30, 7, 0, 19938, 0, 0, "Foreman's Blackjack"},
            {900001, 0, 0, 123, 45, 0, 90001, 5, 0, "Trigger five item"},
        };
        for (const Fixture& fixture : fixtures) {
            Bytes packet = itemQueryResponse(fixture.entry, fixture.name, fixture.cls, fixture.subclass,
                                             fixture.buy, fixture.sell, fixture.inventoryType,
                                             fixture.spell, fixture.trigger, fixture.startQuest);
            query.handle(0x058, packet, 1);
            const ItemInfo* info = query.itemInfoIfKnown(fixture.entry);
            CHECK(info && info->name == fixture.name, "%s name follows SoundOverrideSubclass", fixture.name);
            CHECK(info && info->buyPrice == fixture.buy && info->sellPrice == fixture.sell &&
                  info->inventoryType == fixture.inventoryType,
                  "%s prices and inventoryType retain their WotLK offsets", fixture.name);
            CHECK(info && info->spellId[0] == fixture.spell && info->spellTrigger[0] == fixture.trigger &&
                  info->startQuest == fixture.startQuest,
                  "%s spell and startQuest remain aligned", fixture.name);
            CHECK(info && info->spellCharges[0] == 3,
                  "%s spell charges remain aligned with spellId and spellTrigger", fixture.name);
            CHECK(info && info->lockId == 0xAABBCCDD && info->maxDurability == 0x12345678,
                  "%s fields following startQuest remain aligned", fixture.name);
            CHECK(info && info->usable(), "%s usability is derived from its parsed item data", fixture.name);
            if (fixture.cls == 0)
                CHECK(info && itemNeedsUseAction(info) && !info->equippable(),
                      "%s uses the consumable Use action rather than Equip", fixture.name);
        }

        const Bytes weapon = itemQueryResponse(900002, "Lanza larga de intendente de milicia", 2, 6, 2500, 625, 17,
                                               0, 0, 0, 0, {}, 2800, 0, true, 25.0f, 38.0f);
        query.handle(0x058, weapon, 2);
        const ItemInfo* weaponInfo = query.itemInfoIfKnown(900002);
        CHECK(weaponInfo && weaponInfo->flags == 0 && weaponInfo->inventoryType == 17 &&
                  weaponInfo->delayMs == 2800 && weaponInfo->dmgMin == 25.0f && weaponInfo->dmgMax == 38.0f,
              "WotLK weapon payload retains flags, main-hand slot, damage, and 2800 ms delay");
        CHECK(weaponInfo && std::all_of(weaponInfo->resist, weaponInfo->resist + 6,
                                        [](int32_t resistance) { return resistance == 0; }),
              "weapon delay does not leak into any resistance");
        CHECK(weaponInfo && weaponInfo->equippable() && !weaponInfo->needsUseAction(),
              "parsed weapon selects Equip rather than Use");
        if (weaponInfo) {
            const std::vector<std::string> lines = itemTooltip(*weaponInfo, nullptr, query.spellNames);
            CHECK(std::find(lines.begin(), lines.end(), "Two-Hand  Polearm") != lines.end() &&
                      std::find(lines.begin(), lines.end(), "25 - 38 Damage  Speed 2.80") != lines.end() &&
                      std::find(lines.begin(), lines.end(), "+2800 Arcane Resistance") == lines.end(),
                  "weapon tooltip uses its inventory type and delay, not a resistance value");
        }

        const Bytes noBuyCountWeapon = itemQueryResponse(900003, "No-count WotLK weapon", 2, 6, 2500, 625, 17,
                                                         0, 0, 0, 0, {}, 2800, 0, false, 25.0f, 38.0f);
        query.handle(0x058, noBuyCountWeapon, 4);
        const ItemInfo* noBuyCountInfo = query.itemInfoIfKnown(900003);
        CHECK(noBuyCountInfo && noBuyCountInfo->buyPrice == 2500 && noBuyCountInfo->sellPrice == 625 &&
                  noBuyCountInfo->inventoryType == 17 && noBuyCountInfo->delayMs == 2800,
              "WotLK server variant without BuyCount is detected before caching");

        const Bytes noBuyCountPotion = itemQueryResponse(900004, "No-count Healing Potion", 0, 1, 150, 35, 0,
                                                         439, 0, 0, 0, {}, 0, 0, false);
        query.handle(0x058, noBuyCountPotion, 5);
        const ItemInfo* noBuyCountPotionInfo = query.itemInfoIfKnown(900004);
        CHECK(noBuyCountPotionInfo && noBuyCountPotionInfo->spellId[0] == 439 &&
                  noBuyCountPotionInfo->spellTrigger[0] == 0 && noBuyCountPotionInfo->usable(),
              "compact WotLK consumable response retains its on-use spell after zero stats");
        if (noBuyCountPotionInfo) {
            const std::vector<std::string> lines = itemTooltip(*noBuyCountPotionInfo, nullptr, query.spellNames);
            CHECK(std::find(lines.begin(), lines.end(), "Use: Spell 439") != lines.end(),
                  "compact consumable tooltip displays its use spell");
        }

        const Bytes hearthstone = itemQueryResponse(6948, "Hearthstone", 0, 0, 1000, 250, 0, 8690, 0, 0,
                                                    0, {}, 0, 0, true, 0, 0, 0);
        query.handle(0x058, hearthstone, 3);
        const ItemInfo* hearthInfo = query.itemInfoIfKnown(6948);
        CHECK(hearthInfo && hearthInfo->flags == 0 && hearthInfo->inventoryType == 0 &&
                  hearthInfo->spellId[0] == 8690 && hearthInfo->delayMs == 0 &&
                  std::all_of(hearthInfo->resist, hearthInfo->resist + 6,
                              [](int32_t resistance) { return resistance == 0; }),
              "Hearthstone payload retains its use spell and zero flags, slot, delay, and resistances");
        CHECK(hearthInfo && itemNeedsUseAction(hearthInfo) && !hearthInfo->equippable() &&
                  !hearthInfo->openable() && hearthInfo->maxCount != 1,
              "parsed Hearthstone selects Use without Locked or Unique");
        if (hearthInfo) {
            const std::vector<std::string> lines = itemTooltip(*hearthInfo, nullptr, query.spellNames);
            CHECK(std::find(lines.begin(), lines.end(), "Locked") == lines.end() &&
                      std::find(lines.begin(), lines.end(), "Unique") == lines.end(),
                  "Hearthstone tooltip does not gain shifted Locked or Unique lines");
        }
        const ItemInfo* potionInfo = query.itemInfoIfKnown(118);
        CHECK(potionInfo && potionInfo->spellId[0] == 439 && itemNeedsUseAction(potionInfo) &&
                  !potionInfo->equippable(),
              "parsed potion spell and consumable class select Use");

        const Bytes clothPants = itemQueryResponse(1001, "Pantalones deshilachados", 4, 1, 100, 25, 7,
                                                   0, 0, 0, 8, {{7, 11}, {5, 4}});
        query.handle(0x058, clothPants, 5);
        const ItemInfo* pants = query.itemInfoIfKnown(1001);
        CHECK(pants && pants->name == "Pantalones deshilachados" && pants->cls == 4 && pants->subclass == 1,
              "cloth pants retain their name, armor class, and Cloth subclass");
        CHECK(pants && pants->inventoryType == 7 && pants->quality == 3 && pants->armor == 8,
              "cloth pants retain Legs slot, Rare quality, and armor");
        CHECK(pants && pants->equippable() && !pants->needsUseAction(),
              "parsed armor selects Equip rather than Use");
        CHECK(pants && pants->statType[0] == 7 && pants->statValue[0] == 11 &&
              pants->statType[1] == 5 && pants->statValue[1] == 4,
              "cloth pants retain WotLK stat type/value pairs");
        if (pants) {
            const std::vector<std::string> lines = itemTooltip(*pants, nullptr, query.spellNames);
            CHECK(std::find(lines.begin(), lines.end(), "Legs  Cloth") != lines.end(),
                  "item tooltip formats the correct slot and subclass without a broken prefix");
            CHECK(std::find(lines.begin(), lines.end(), "8 Armor") != lines.end() &&
                  std::find(lines.begin(), lines.end(), "+11 Stamina") != lines.end() &&
                  std::find(lines.begin(), lines.end(), "+4 Intellect") != lines.end(),
                  "item tooltip formats the parsed armor and stats");
            CHECK(std::string(itemQualityName(pants->quality)) == "Rare",
                  "parsed item quality resolves to its rarity label");
        }
    }
    GameSession s;
    const uint64_t me = 0x77, peon = 0xF130000027AC0001ull, chest = 0xF110000001230001ull;
    auto create = [&](uint64_t guid, uint8_t type, bool self, uint32_t entry) {
        Writer w;
        w.u32(1); w.u8(2); w.packedGuid(guid); w.u8(type);
        if (type == 4 || type == 3) {
            w.u16(self ? 0x71 : 0x70); w.u32(0); w.u16(0); w.u32(0); w.f32(0); w.f32(0); w.f32(0); w.f32(0); w.f32(0);
            for (int k = 0; k < 9; ++k) w.f32(7);
            w.u32(1);
        } else {
            w.u16(0x10); w.u32(1);
        }
        w.u8(1);
        w.u32(0xF);
        w.u32((uint32_t)guid); w.u32((uint32_t)(guid >> 32)); w.u32(type == 4 ? 0x19u : type == 3 ? 0x9u : 0x21u); w.u32(entry);
        s.handle(0x0A9, w.b, 1);
    };
    create(me, 4, true, 0);
    create(peon, 3, false, 10556);
    create(chest, 5, false, 1234);
    s.objects.setSelf(me);
    s.spellNames.addSelfCast(433);   // food
    auto itemWithTrigger = [&](uint32_t entry, uint32_t spell, uint32_t trigger, uint32_t cls = 0,
                               uint32_t subclass = 0) {
        ItemInfo i;
        i.entry = entry;
        i.cls = cls;
        i.subclass = subclass;
        i.spellId[0] = spell;
        i.spellTrigger[0] = trigger;
        s.testSetItemInfo(i);
    };
    auto item = [&](uint32_t entry, uint32_t spell, uint32_t cls = 0, uint32_t subclass = 0) {
        itemWithTrigger(entry, spell, 0, cls, subclass);
    };
    item(16114, 19938, 12);   // Foreman's Blackjack: Awaken Peon, needs the peon
    item(117, 433, 0, 5);       // bread: self
    item(6948, 8690);     // Hearthstone: self
    item(118, 439, 0, 1);       // Minor Healing Potion: self
    item(159, 430, 0, 5);       // Refreshing Spring Water: self
    ItemInfo waterInfo = *s.itemInfoIfKnown(159);
    waterInfo.name = "Refreshing Spring Water";
    s.testSetItemInfo(waterInfo);
    s.spellNames.addSelfCast(8690);
    s.spellNames.addSelfCast(433);
    s.spellNames.addSelfCast(439);
    s.spellNames.addSelfCast(430);
    InvItem blackjack, bread;
    blackjack.bag = 255; blackjack.slot = 23; blackjack.entry = 16114; blackjack.guid = 0x4000000000001001ull;
    bread.bag = 255; bread.slot = 24; bread.entry = 117; bread.guid = 0x4000000000001002ull;
    std::vector<Bytes> sent;
    std::vector<std::pair<uint16_t, Bytes>> otherSent;
    s.tap = [&](uint32_t, int dir, uint16_t op, const Bytes& d) {
        if (dir != 1) return;
        if (op == 0x0AB) sent.push_back(d);
        else otherSent.emplace_back(op, d);
    };

    CHECK(s.itemTargetSpell(16114) == 19938, "blackjack needs a target");
    CHECK(s.itemTargetSpell(117) == 0, "bread does not");

    s.useItem(blackjack, 10);   // backpack uses bag 255 and its full slot number
    CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 255, 23, 19938, blackjack.guid, 0),
          "backpack item -> WotLK header and no-target mask");

    s.setTarget(peon, 20);
    sent.clear();
    s.useItem(blackjack, 30);
    CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 255, 23, 19938, blackjack.guid, 0x02, peon),
          "peon -> u32 UNIT mask and packed target");

    sent.clear();
    otherSent.clear();
    s.useItem(bread, 40);   // a self spell with a target selected: still mask 0
    CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 255, 24, 433, bread.guid, 0),
          "bread -> self target mask despite a selected unit");
    CHECK(s.consumableAnimationActive() && s.objects.find(me)->standState() == 1,
          "using food immediately predicts sitting");
    CHECK(otherSent.size() == 2 && otherSent[0].first == 0x101 && otherSent[0].second.size() == 1 &&
              otherSent[0].second[0] == 1 && otherSent[1].first == 0x104 &&
              Reader(otherSent[1].second).u32() == 37,
          "using food sends sit and the eat emote");
    s.cancelConsumableAnimation(41);
    CHECK(!s.consumableAnimationActive() && s.objects.find(me)->standState() == 0,
          "cancelling consumption immediately stands the character");

    s.setTarget(chest, 50);
    sent.clear();
    s.useItem(blackjack, 60);
    CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 255, 23, 19938, blackjack.guid, 0x0800, chest),
          "object -> u32 GAMEOBJECT mask and packed target");

    InvItem hearthstone;
    hearthstone.bag = 255; hearthstone.slot = 25; hearthstone.entry = 6948; hearthstone.guid = 0x4000000000001003ull;
    sent.clear();
    s.useItem(hearthstone, 70);
    CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 255, 25, 8690, hearthstone.guid, 0),
          "Hearthstone (6948) -> spell 8690 and self target");
    {
        Writer w;
        w.packedGuid(hearthstone.guid); w.packedGuid(me); w.u8(0); w.u32(8690);
        w.u32(0); w.u32(10000); w.u32(0);
        s.handle(0x131, w.b, 80);
        CHECK(s.cast.active && s.cast.spell == 8690 && s.cast.durMs == 10000 && s.cast.target == 0,
              "SMSG_SPELL_START confirms Hearthstone's self-targeted cast");
        Writer failed;
        failed.u8(0); failed.u32(8690); failed.u8(46);
        s.handle(0x130, failed.b, 90);
        CHECK(!s.cast.active && s.lastCastFail == 46 && s.lastCastFailMs == 90,
              "WotLK SMSG_CAST_FAILED clears and reports an aborted Hearthstone cast");
    }

    InvItem potion;
    potion.bag = 19; potion.slot = 2; potion.entry = 118; potion.guid = 0x4000000000001007ull;
    sent.clear();
    otherSent.clear();
    s.useItem(potion, 72);
    CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 19, 2, 439, potion.guid, 0),
          "potion in an additional bag -> WotLK spell ID and self target");
    CHECK(otherSent.empty() && !s.consumableAnimationActive(),
          "potions do not start a sitting food animation");

    InvItem water;
    water.bag = 255; water.slot = 27; water.entry = 159; water.guid = 0x4000000000001008ull;
    sent.clear();
    otherSent.clear();
    s.useItem(water, 73);
    CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 255, 27, 430, water.guid, 0),
          "water in the backpack -> WotLK spell ID and self target");
    CHECK(otherSent.size() == 2 && otherSent[0].first == 0x101 &&
              otherSent[1].first == 0x104 && Reader(otherSent[1].second).u32() == 35,
          "using water sends sit and the drink emote");
    MeleeHit incoming;
    incoming.ms = 74; incoming.attacker = peon; incoming.victim = me;
    s.hits.push_back(incoming);
    s.update(75);
    CHECK(!s.consumableAnimationActive() && s.objects.find(me)->standState() == 0,
          "an incoming hit cancels consumption and stands the character");

    sent.clear();
    otherSent.clear();
    s.useItem(bread, 74);
    CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 255, 24, 433, bread.guid, 0),
          "food in the backpack -> WotLK spell ID and self target");

    {   // Pressing Use before the asynchronous item query answers must defer, not send a spellId=0 packet.
        GameSession pending;
        std::vector<std::pair<uint16_t, Bytes>> packets;
        pending.tap = [&](uint32_t, int dir, uint16_t op, const Bytes& data) {
            if (dir == 1) packets.emplace_back(op, data);
        };
        InvItem bagBread;
        bagBread.bag = 255; bagBread.slot = 23; bagBread.entry = 117; bagBread.guid = 0x4000000000001010ull;

        pending.useItem(bagBread, 100);
        CHECK(std::none_of(packets.begin(), packets.end(), [](const auto& packet) { return packet.first == 0x0AB; }),
              "unknown item metadata does not send CMSG_USE_ITEM with spellId=0");
        pending.update(101);
        CHECK(std::any_of(packets.begin(), packets.end(), [](const auto& packet) { return packet.first == 0x056; }),
              "using an item with pending metadata requests its item query");

        pending.handle(0x058, itemQueryResponse(117, "Tough Jerky", 0, 5, 1, 0, 0, 433, 0, 0), 102);
        const auto use = std::find_if(packets.begin(), packets.end(), [](const auto& packet) { return packet.first == 0x0AB; });
        CHECK(use != packets.end() && useItemPacketMatches(use->second, 255, 23, 433, bagBread.guid, 0),
              "item query response resumes the queued bag use with its self target");
    }

    s.spellNames.addSelfCast(90001);
    itemWithTrigger(900001, 90001, 5);
    InvItem triggerFive;
    triggerFive.bag = 255; triggerFive.slot = 26; triggerFive.entry = 900001;
    triggerFive.guid = 0x4000000000001006ull;
    sent.clear();
    s.useItem(triggerFive, 75);
    CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 255, 26, 90001, triggerFive.guid, 0),
          "trigger 5 item -> CMSG_USE_ITEM with the selected spell");

    InvItem pouchItem;
    pouchItem.bag = 19; pouchItem.slot = 2; pouchItem.entry = 117; pouchItem.guid = 0x4000000000001004ull;
    sent.clear();
    s.useItem(pouchItem, 80);
    CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 19, 2, 433, pouchItem.guid, 0),
          "item inside bag -> bag slot address preserved");

    s.spellNames.addGround(30000, 30.0f, 5.0f);
    item(7000, 30000);
    InvItem groundItem;
    groundItem.bag = 255; groundItem.slot = 26; groundItem.entry = 7000; groundItem.guid = 0x4000000000001005ull;
    const float groundPos[3] = {4.0f, -2.0f, 7.5f};
    sent.clear();
    s.useItemAt(groundItem, groundPos, 90);
    CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 255, 26, 30000, groundItem.guid, 0x40, 0, groundPos),
          "ground item -> spell ID, destination mask and location");

    {   // without spell data (spells.txt missing), no unit target can be inferred
        GameSession bare;
        bare.objects.setSelf(me);
        ItemInfo i;
        i.entry = 16114; i.spellId[0] = 19938; i.spellTrigger[0] = 0;
        bare.testSetItemInfo(i);
        CHECK(bare.itemTargetSpell(16114) == 0, "no spell data -> no target spell");
    }
    {   // 6.59b: a quest item used with no target selected goes on the nearest usable object within 10 yd (Samuel's Remains on Marla's
        // Grave, quest 6395: the original client asks for a click on the grave); a far one, a plain item or no object nearby: mask 0
        GameSession q;
        q.objects.setSelf(me);
        q.spellNames.addSelfCast(433);
        auto goAt = [&](uint64_t guid, uint32_t entry, float x, uint32_t goType, uint32_t dyn) {
            std::vector<std::pair<uint32_t, uint32_t>> f = {{0, (uint32_t)guid}, {1, (uint32_t)(guid >> 32)}, {2, 0x21u}, {3, entry},
                                                            {UF::GAMEOBJECT_DYN_FLAGS, dyn}};
            uint32_t maxIdx = 0;
            for (auto& kv : f) maxIdx = std::max(maxIdx, kv.first);
            const uint32_t blocks = maxIdx / 32 + 1;
            std::vector<uint32_t> mask(blocks, 0);
            for (auto& kv : f) mask[kv.first / 32] |= 1u << (kv.first % 32);
            std::sort(f.begin(), f.end());
            Writer w;
            w.u32(1); w.u8(2); w.packedGuid(guid); w.u8(5);
            w.u16(0x40); w.f32(x); w.f32(0); w.f32(0); w.f32(0);   // HAS_POSITION
            w.u8((uint8_t)blocks);
            for (uint32_t m : mask) w.u32(m);
            for (auto& kv : f) w.u32(kv.second);
            q.handle(0x0A9, w.b, 1);
            queryGameObjectInfo(q, entry, goType);
        };
        goAt(0xF110000002B7A001ull, 178090, 3.0f, 10, 1);    // Marla's Grave, 3 yd away, usable for the quest
        goAt(0xF110000000000002ull, 1234, 2.0f, 5, 0);       // a plain decoration nearer: not a usable kind
        goAt(0xF110000000000003ull, 999, 40.0f, 10, 1);      // a goober far away
        ItemInfo rem;
        rem.entry = 16333; rem.cls = 12; rem.spellId[0] = 20804; rem.spellTrigger[0] = 0;
        q.testSetItemInfo(rem);
        ItemInfo tool;
        tool.entry = 5956; tool.cls = 7; tool.spellId[0] = 20805; tool.spellTrigger[0] = 0;
        q.testSetItemInfo(tool);
        std::vector<Bytes> out;
        q.tap = [&](uint32_t, int dir, uint16_t op, const Bytes& d) { if (dir == 1 && op == 0x0AB) out.push_back(d); };
        InvItem r1; r1.bag = 255; r1.slot = 25; r1.entry = 16333; r1.guid = 0x4000000000002001ull;
        q.useItem(r1, 100);
        CHECK(out.size() == 1 && useItemPacketMatches(out[0], 255, 25, 20804, r1.guid, 0x0800,
                                                       0xF110000002B7A001ull),
              "quest item -> u32 GAMEOBJECT mask and packed grave guid");
        out.clear();
        InvItem t1; t1.bag = 255; t1.slot = 26; t1.entry = 5956; t1.guid = 0x4000000000002002ull;
        q.useItem(t1, 110);   // not a quest item: as before
        CHECK(out.size() == 1 && useItemPacketMatches(out[0], 255, 26, 20805, t1.guid, 0),
              "a trade good -> full item-use header and no-target mask");
    }
    {   // 6.73: quest objects of every kind answer the use key; the ones the server flagged for us come first
        GameSession q;
        q.objects.setSelf(me);
        auto goAt = [&](uint64_t guid, uint32_t entry, float x, uint32_t goType, uint32_t dyn) {
            std::vector<std::pair<uint32_t, uint32_t>> f = {{0, (uint32_t)guid}, {1, (uint32_t)(guid >> 32)}, {2, 0x21u}, {3, entry},
                                                            {UF::GAMEOBJECT_DYN_FLAGS, dyn}};
            uint32_t maxIdx = 0;
            for (auto& kv : f) maxIdx = std::max(maxIdx, kv.first);
            const uint32_t blocks = maxIdx / 32 + 1;
            std::vector<uint32_t> mask(blocks, 0);
            for (auto& kv : f) mask[kv.first / 32] |= 1u << (kv.first % 32);
            std::sort(f.begin(), f.end());
            Writer w;
            w.u32(1); w.u8(2); w.packedGuid(guid); w.u8(5);
            w.u16(0x40); w.f32(x); w.f32(0); w.f32(0); w.f32(0);
            w.u8((uint8_t)blocks);
            for (uint32_t m : mask) w.u32(m);
            for (auto& kv : f) w.u32(kv.second);
            q.handle(0x0A9, w.b, 1);
            queryGameObjectInfo(q, entry, goType);
        };
        goAt(0xF110000000000011ull, 11, 2.0f, 10, 0);   // a goober with no flag yet
        goAt(0xF110000000000012ull, 12, 2.5f, 1, 0);    // a button
        goAt(0xF110000000000013ull, 13, 3.0f, 9, 0);    // a readable text
        goAt(0xF110000000000014ull, 14, 3.5f, 22, 0);   // a spell caster
        goAt(0xF110000000000015ull, 15, 4.0f, 0, 0);    // a door: not offered
        const char* v = nullptr;
        const float pos[3] = {0, 0, 0};
        CHECK(q.useVerb(*q.objects.find(0xF110000000000011ull)) && !std::strcmp(q.useVerb(*q.objects.find(0xF110000000000011ull)), "Use"), "unflagged goober: Use");
        CHECK(q.useVerb(*q.objects.find(0xF110000000000012ull)) != nullptr, "button: offered");
        CHECK(q.useVerb(*q.objects.find(0xF110000000000013ull)) && !std::strcmp(q.useVerb(*q.objects.find(0xF110000000000013ull)), "Read"), "text: Read");
        CHECK(q.useVerb(*q.objects.find(0xF110000000000014ull)) != nullptr, "spell caster: offered");
        CHECK(q.useVerb(*q.objects.find(0xF110000000000015ull)) == nullptr, "door: not offered");
        goAt(0xF110000000000016ull, 16, 5.0f, 10, 1);   // flagged, farther than the unflagged one
        CHECK(q.softInteract(pos, 0.0f, 100, &v) == 0xF110000000000016ull, "the flagged goober beats the nearer unflagged ones");
        std::vector<Bytes> out;
        q.tap = [&](uint32_t, int dir, uint16_t op, const Bytes& d) { if (dir == 1 && op == 0x0B1) out.push_back(d); };
        const float at[3] = {0, 0, 0};
        CHECK(q.interact(0xF110000000000012ull, at, 200).empty() && out.size() == 1, "using the button sends CMSG_GAMEOBJ_USE");
    }
    {   // 7.07: an item that begins a quest and has no spell asks the item for its quest (CMSG_QUESTGIVER_QUERY_QUEST u64 item,
        // u32 quest, u8 RespondToGiver); CMSG_USE_ITEM would get "Item not found". An item with a spell and a quest keeps CMSG_USE_ITEM.
        GameSession q;
        q.objects.setSelf(me);
        ItemInfo note;
        note.entry = 1972; note.cls = 12; note.startQuest = 783;
        q.testSetItemInfo(note);
        ItemInfo both;
        both.entry = 2000; both.startQuest = 5; both.spellId[0] = 433; both.spellTrigger[0] = 0;
        q.testSetItemInfo(both);
        std::vector<std::pair<uint16_t, Bytes>> out;
        q.tap = [&](uint32_t, int dir, uint16_t op, const Bytes& d) { if (dir == 1) out.push_back({op, d}); };
        InvItem n; n.bag = 255; n.slot = 27; n.entry = 1972; n.guid = 0x4000000000001234ull;
        q.useItem(n, 10);
        CHECK(out.size() == 1 && out[0].first == 0x186 && out[0].second.size() == 13, "quest item -> CMSG_QUESTGIVER_QUERY_QUEST");
        if (out.size() == 1 && out[0].second.size() == 13) {
            Reader r(out[0].second);
            const uint64_t g = r.u64();
            const uint32_t quest = r.u32();
            CHECK(g == n.guid && quest == 783 && r.u8() == 0 && !r.bad && !r.left(), "the item's guid, quest and RespondToGiver");
        }
        CHECK(note.usable(), "a quest item counts as usable");
        out.clear();
        InvItem b; b.bag = 255; b.slot = 28; b.entry = 2000; b.guid = 0x4000000000001235ull;
        q.useItem(b, 20);
        CHECK(out.size() == 1 && out[0].first == 0x0AB &&
              useItemPacketMatches(out[0].second, 255, 28, 433, b.guid, 0),
              "quest item with an on-use spell -> full CMSG_USE_ITEM");
    }
    {   // 7.16: the converter's @item line: the requirement masks and the main-hand flag
        const char* path = "useitem_spells_tmp.txt";
        FILE* f = fopen(path, "wb");
        if (f) {
            fputs("@item\t8087\t2\t1048576\t0\t1\n@enchant\t263\tFishing Lure +25\n8087\tShiny Bauble\t\n", f);
            fclose(f);
        }
        SpellNames names;
        CHECK(f && names.load(path), "spells.txt with @item loads");
        const SpellNames::ItemTarget* t = names.itemTarget(8087);
        CHECK(t && t->mainHand, "main-hand flag");
        CHECK(t && t->fits(2, 20, 17) && !t->fits(2, 7, 21) && !t->fits(4, 1, 5), "class / subclass masks");
        CHECK(names.enchantName(263) == "Fishing Lure +25", "enchant name");
        if (f) remove(path);
    }
    {   // 7.16: an item used on another item - Shiny Bauble on the fishing pole in the main hand. The packet names the
        // pole (TARGET_FLAG_ITEM 0x10 and its GUID); a "held item" spell always takes the main hand, as the original does.
        auto setF = [](WorldObject* o, uint16_t f, uint32_t v) { if (o->fields.size() <= f) o->fields.resize(f + 1u, 0); o->fields[f] = v; };
        auto itemObj = [&](uint64_t guid, uint32_t entry) {
            Writer w;
            w.u32(1); w.u8(2); w.packedGuid(guid); w.u8(1);
            w.u16(0x10); w.u32(1);
            w.u8(1); w.u32(0xF);
            w.u32((uint32_t)guid); w.u32((uint32_t)(guid >> 32)); w.u32(0x3u); w.u32(entry);
            s.handle(0x0A9, w.b, 1);
        };
        const uint64_t pole = 0x400000000000BEEFull, lureGuid = 0x400000000000BEE1ull;
        itemObj(pole, 6366);
        itemObj(lureGuid, 6529);
        WorldObject* p = s.objects.find(me);
        setF(p, UF::PLAYER_FIELD_INV_SLOT_HEAD + 2u * 15, (uint32_t)pole);
        setF(p, UF::PLAYER_FIELD_INV_SLOT_HEAD + 2u * 15 + 1, (uint32_t)(pole >> 32));
        setF(p, UF::PLAYER_FIELD_INV_SLOT_HEAD + 2u * 23, (uint32_t)lureGuid);
        setF(p, UF::PLAYER_FIELD_INV_SLOT_HEAD + 2u * 23 + 1, (uint32_t)(lureGuid >> 32));
        ItemInfo lure;
        lure.entry = 6529; lure.cls = 0; lure.spellId[0] = 8087; lure.spellTrigger[0] = 0;
        s.testSetItemInfo(lure);
        ItemInfo poleInfo;
        poleInfo.entry = 6366; poleInfo.cls = 2; poleInfo.subclass = 20; poleInfo.inventoryType = 17; poleInfo.name = "Fishing Pole";
        s.testSetItemInfo(poleInfo);
        ItemInfo sword;   // a weapon the bait does not fit: never chosen
        sword.entry = 1000; sword.cls = 2; sword.subclass = 7; sword.inventoryType = 21;
        s.testSetItemInfo(sword);
        s.spellNames.addItemTarget(8087, SpellNames::ItemTarget{2, 1u << 20, 0, true});
        s.spellNames.addEnchant(263, "Fishing Lure +25");
        setF(s.objects.find(pole), UF::ITEM_FIELD_ENCHANTMENT, 263);
        setF(s.objects.find(pole), UF::ITEM_FIELD_ENCHANTMENT + 1, 600000);   // 10 minutes at apply time
        CHECK(s.itemOnItemSpell(6529) == 8087, "Shiny Bauble is an item-on-item spell");
        CHECK(s.itemTargetSpell(6529) == 0, "it is not a unit / object target spell");
        InvItem bait;
        bait.bag = 255; bait.slot = 23; bait.entry = 6529; bait.guid = lureGuid;
        std::vector<InvItem> targets = s.itemOnItemTargets(bait);
        CHECK(targets.size() == 1 && targets[0].guid == pole, "only the fishing pole fits");
        CHECK(targets.size() == 1 && targets[0].enchant[0].id == 263 && targets[0].enchant[0].leftMs == 600000,
              "the pole carries enchant 263 for 10 min");
        CHECK(targets.size() == 1 && targets[0].enchanted(), "the pole reports that it is enchanted (the icon's glow)");
        std::vector<std::string> tip = itemTooltip(poleInfo, targets.empty() ? nullptr : &targets[0], s.spellNames);
        bool hasEnchant = false;
        for (const std::string& l : tip) hasEnchant = hasEnchant || l == "Enchant: Fishing Lure +25 (10m 0s left)";
        CHECK(hasEnchant, "the item card shows the enchant and its time");
        {   // SMSG_ITEM_ENCHANT_TIME_UPDATE: 120 s left; the card counts down from there
            Writer e;
            e.u64(pole); e.u8(0); e.u32(120); e.u64(me);
            s.handle(0x1EB, e.b, 1000);
            s.update(31000);
            InvItem fresh;
            fresh.guid = pole;
            CHECK(s.refreshItem(fresh), "refresh the carried item");
            CHECK(fresh.enchant[0].leftMs == 90000, "90 s left after 30 s");
            tip = itemTooltip(poleInfo, &fresh, s.spellNames);
            hasEnchant = false;
            for (const std::string& l : tip) hasEnchant = hasEnchant || l == "Enchant: Fishing Lure +25 (1m 30s left)";
            CHECK(hasEnchant, "the card counts down");
        }
        sent.clear();
        s.useItem(bait, 200);
        CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 255, 23, 8087, lureGuid, 0x10, pole),
              "use -> u32 TARGET_FLAG_ITEM and packed pole guid");
        sent.clear();
        s.useItemOnItem(bait, pole, 210);   // the picked target (the touch-screen item list)
        CHECK(sent.size() == 1 && useItemPacketMatches(sent[0], 255, 23, 8087, lureGuid, 0x10, pole),
              "useItemOnItem -> full WotLK item-use packet");
    }
    std::printf("USE ITEM ON TARGET: %d checks, %d failed -> %s\n", g_ok + g_fail, g_fail, g_fail ? "FAIL" : "PASS");
    return g_fail != 0;
}
