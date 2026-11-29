#include "../game.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <vector>

using namespace w3n;

namespace {

int failures = 0;

#define CHECK(condition, ...) do { \
    if (!(condition)) { \
        ++failures; \
        std::printf("FAIL line %d: ", __LINE__); \
        std::printf(__VA_ARGS__); \
        std::printf("\n"); \
    } \
} while (false)

struct SentPacket {
    uint16_t opcode;
    Bytes body;
};

static void addCreate(Writer& updates, uint64_t guid, ObjType type, const std::map<uint32_t, uint32_t>& fields) {
    updates.u8(3);  // UPD_CREATE2
    updates.packedGuid(guid);
    updates.u8(static_cast<uint8_t>(type));
    updates.u16(0);  // no movement flags
    uint32_t maxField = 0;
    for (const auto& field : fields) maxField = std::max(maxField, field.first);
    const uint8_t maskCount = fields.empty() ? 0 : static_cast<uint8_t>(maxField / 32 + 1);
    updates.u8(maskCount);
    std::vector<uint32_t> masks(maskCount, 0);
    for (const auto& field : fields) masks[field.first / 32] |= 1u << (field.first % 32);
    for (uint32_t mask : masks) updates.u32(mask);
    for (const auto& field : fields) updates.u32(field.second);
}

static Bytes playerWithItems(uint64_t playerGuid, std::vector<uint64_t>& itemGuids, bool buyback) {
    Writer packet;
    packet.u32(buyback ? 14 : 2);
    std::map<uint32_t, uint32_t> playerFields;
    const uint64_t hearthGuid = 0x4000000100000061ull;
    playerFields[UF::PLAYER_FIELD_COINAGE] = 10000;
    playerFields[UF::PLAYER_FIELD_INV_SLOT_HEAD + 2 * kSlotBackpackFirst] = static_cast<uint32_t>(hearthGuid);
    playerFields[UF::PLAYER_FIELD_INV_SLOT_HEAD + 2 * kSlotBackpackFirst + 1] = static_cast<uint32_t>(hearthGuid >> 32);

    if (buyback) {
        for (uint32_t i = 0; i < 12; ++i) {
            const uint64_t guid = 0x4000000200000100ull + i;
            itemGuids.push_back(guid);
            const uint32_t guidField = UF::PLAYER_FIELD_VENDORBUYBACK_SLOT_1 + 2 * i;
            playerFields[guidField] = static_cast<uint32_t>(guid);
            playerFields[guidField + 1] = static_cast<uint32_t>(guid >> 32);
            playerFields[UF::PLAYER_FIELD_BUYBACK_PRICE_1 + i] = 100 + i;
            playerFields[UF::PLAYER_FIELD_BUYBACK_TIMESTAMP_1 + i] = 1000 + i;
        }
    }

    addCreate(packet, playerGuid, ObjType::Player, playerFields);
    addCreate(packet, hearthGuid, ObjType::Item, {{UF::OBJECT_ENTRY, 6948}, {UF::ITEM_FIELD_STACK_COUNT, 1}});
    if (buyback) {
        for (uint32_t i = 0; i < 12; ++i)
            addCreate(packet, itemGuids[i], ObjType::Item,
                      {{UF::OBJECT_ENTRY, 2000 + i}, {UF::ITEM_FIELD_STACK_COUNT, 1}});
    }
    return packet.b;
}

static void record(GameSession& session, std::vector<SentPacket>& packets) {
    session.tap = [&](uint32_t, int direction, uint16_t opcode, const Bytes& body) {
        if (direction == 1) packets.push_back({opcode, body});
    };
}

}  // namespace

int main() {
    static_assert(UF::PLAYER_FIELD_VENDORBUYBACK_SLOT_1 == 472);
    static_assert(UF::PLAYER_FIELD_BUYBACK_PRICE_1 == 496);
    static_assert(UF::PLAYER_FIELD_BUYBACK_TIMESTAMP_1 == 508);

    CHECK(itemNeedsUseAction(nullptr), "unknown item defaults to Use while item data is queried");
    ItemInfo item;
    item.cls = 0;
    CHECK(item.needsUseAction(), "consumables choose Use");
    item = ItemInfo();
    item.cls = 4;
    item.inventoryType = 5;
    CHECK(item.equippable() && !item.needsUseAction(), "valid equipment chooses Equip");
    item.inventoryType = 99;
    CHECK(!item.equippable() && item.needsUseAction(), "invalid inventory type chooses Use");
    item = ItemInfo();
    item.cls = 2;
    item.inventoryType = 13;
    item.spellId[0] = 123;
    item.spellTrigger[0] = 5;
    CHECK(item.needsUseAction(), "on-use spell chooses Use");
    item.spellTrigger[0] = 1;
    CHECK(!item.needsUseAction(), "non-use spell trigger does not choose Use for equipment");
    item.startQuest = 42;
    CHECK(item.needsUseAction(), "quest-start item chooses Use");
    item = ItemInfo();
    item.cls = 15;
    item.flags = 4;
    CHECK(!item.needsUseAction(), "openable non-equipment preserves the Open action");

    GameSession s;
    std::vector<SentPacket> sent;
    record(s, sent);
    std::vector<uint64_t> buybackGuids;
    const uint64_t playerGuid = 0x0000000000001001ull;
    s.objects.setSelf(playerGuid);
    const Bytes update = playerWithItems(playerGuid, buybackGuids, true);
    CHECK(s.objects.parseUpdate(update.data(), update.size(), 10), "player and buyback item update fields parse");

    ItemInfo hearth;
    hearth.entry = 6948;
    hearth.spellId[0] = 8690;
    hearth.spellTrigger[0] = 0;
    hearth.spellCooldown[0] = 3600000;
    hearth.sellPrice = 50;
    s.testSetItemInfo(hearth);

    CHECK(s.useHearthstone(100), "Start Hearthstone action finds the bag item");
    CHECK(sent.size() == 1 && sent[0].opcode == 0x0AB, "Hearthstone sends CMSG_USE_ITEM");
    if (sent.size() == 1) {
        Reader r(sent[0].body);
        CHECK(r.u8() == kBagSelf && r.u8() == kSlotBackpackFirst && r.u8() == 0 && r.u32() == 8690 &&
                  r.u64() == 0x4000000100000061ull && r.u32() == 0 && r.u8() == 0 && r.u32() == 0 &&
                  !r.bad && !r.left(),
              "Hearthstone USE_ITEM has bag, slot, cast count, spell, GUID, and self target");
    }
    s.startCooldown(8690, 6948, 100, true);
    const size_t beforeCooldown = sent.size();
    CHECK(!s.useHearthstone(200), "cooldown blocks the Start Hearthstone action");
    CHECK(sent.size() == beforeCooldown && !s.uiErrors.empty(), "cooldown reports an on-screen error without sending");

    GameSession noStone;
    std::vector<SentPacket> noStoneSent;
    record(noStone, noStoneSent);
    CHECK(!noStone.useHearthstone(300) && noStoneSent.empty() && !noStone.uiErrors.empty(),
          "missing Hearthstone reports an error without sending");

    GameSession unknownItemData;
    std::vector<SentPacket> unknownDataSent;
    record(unknownItemData, unknownDataSent);
    unknownItemData.objects.setSelf(playerGuid);
    const Bytes unknownDataUpdate = playerWithItems(playerGuid, buybackGuids, false);
    CHECK(unknownItemData.objects.parseUpdate(unknownDataUpdate.data(), unknownDataUpdate.size(), 20),
          "Hearthstone inventory update parses without item metadata");
    CHECK(unknownItemData.useHearthstone(300), "Start Hearthstone works before item metadata arrives");
    CHECK(unknownDataSent.empty(),
          "unknown-item Hearthstone defers CMSG_USE_ITEM until item metadata arrives");
    Writer hearthstoneQuery;
    hearthstoneQuery.u32(6948);
    hearthstoneQuery.u32(0); hearthstoneQuery.u32(0); hearthstoneQuery.u32(0);
    hearthstoneQuery.cstr("Hearthstone");
    hearthstoneQuery.cstr(""); hearthstoneQuery.cstr(""); hearthstoneQuery.cstr("");
    hearthstoneQuery.u32(987); hearthstoneQuery.u32(3); hearthstoneQuery.u32(0); hearthstoneQuery.u32(0x22);
    hearthstoneQuery.u32(2);
    hearthstoneQuery.u32(1000); hearthstoneQuery.u32(250); hearthstoneQuery.u32(0);
    hearthstoneQuery.u32(0xFFFFFFFFu); hearthstoneQuery.u32(0xFFFFFFFFu);
    hearthstoneQuery.u32(37); hearthstoneQuery.u32(12); hearthstoneQuery.u32(0); hearthstoneQuery.u32(0);
    for (int i = 0; i < 5; ++i) hearthstoneQuery.u32(0);
    hearthstoneQuery.u32(0); hearthstoneQuery.u32(20); hearthstoneQuery.u32(0);
    hearthstoneQuery.u32(0);
    for (int i = 0; i < 10; ++i) { hearthstoneQuery.u32(0); hearthstoneQuery.u32(0); }
    hearthstoneQuery.u32(0); hearthstoneQuery.u32(0);
    for (int i = 0; i < 2; ++i) { hearthstoneQuery.f32(0); hearthstoneQuery.f32(0); hearthstoneQuery.u32(0); }
    hearthstoneQuery.u32(0);
    for (int i = 0; i < 6; ++i) hearthstoneQuery.u32(0);
    hearthstoneQuery.u32(0); hearthstoneQuery.u32(0); hearthstoneQuery.f32(0);
    for (int i = 0; i < 5; ++i) {
        hearthstoneQuery.u32(i == 0 ? 8690 : 0);
        hearthstoneQuery.u32(0);
        hearthstoneQuery.u32(3); hearthstoneQuery.u32(1200); hearthstoneQuery.u32(8); hearthstoneQuery.u32(2400);
    }
    hearthstoneQuery.u32(1); hearthstoneQuery.cstr("Test item description");
    hearthstoneQuery.u32(0); hearthstoneQuery.u32(0); hearthstoneQuery.u32(0);
    hearthstoneQuery.u32(0); hearthstoneQuery.u32(0);
    hearthstoneQuery.u32(0); hearthstoneQuery.u32(0); hearthstoneQuery.u32(0); hearthstoneQuery.u32(0);
    hearthstoneQuery.u32(0); hearthstoneQuery.u32(0); hearthstoneQuery.u32(0);
    unknownItemData.handle(0x058, hearthstoneQuery.b, 301);
    CHECK(unknownDataSent.size() == 1 && unknownDataSent[0].opcode == 0x0AB,
          "known-item response resumes queued Hearthstone use");
    if (!unknownDataSent.empty()) {
        Reader r(unknownDataSent.back().body);
        r.u8(); r.u8(); r.u8();
        CHECK(r.u32() == 8690, "unknown-item Hearthstone uses the known spell ID 8690");
    }

    InvItem equip;
    equip.bag = kBagSelf;
    equip.slot = 23;
    sent.clear();
    s.equipItem(equip, 400);
    CHECK(sent.size() == 1 && sent[0].opcode == 0x10A && sent[0].body.size() == 2 &&
              sent[0].body[0] == kBagSelf && sent[0].body[1] == 23,
          "equipment sends CMSG_AUTOEQUIP_ITEM with bag and slot");

    sent.clear();
    s.requestUnstuck(500);
    CHECK(sent.size() == 1 && sent[0].opcode == 0x095, "Unstuck sends a chat command");
    if (sent.size() == 1) {
        Reader r(sent[0].body);
        CHECK(r.u32() == Chat::Say, "Unstuck command is sent in Say");
        r.u32();
        CHECK(r.cstr() == ".start" && !r.bad && !r.left(), "Unstuck uses the supported .start fallback");
    }

    s.vendor.open = true;
    s.vendor.npc = 0xF130000012340001ull;
    const std::vector<BuybackItem> items = s.buybackItems();
    CHECK(items.size() == 12, "all twelve update-field buyback slots are listed");
    if (items.size() == 12) {
        CHECK(items.front().slot == 85 && items.front().guid == buybackGuids[11] && items.front().entry == 2011 &&
                  items.front().price == 111 && items.front().timestamp == 1011,
              "buyback entries include their GUID, entry, price, timestamp, and newest-first ordering");
        CHECK(items.back().slot == 74 && items.back().entry == 2000 && items.back().price == 100 &&
                  items.back().timestamp == 1000,
              "oldest buyback slot remains addressable");

        InvItem sold;
        sold.bag = kBagSelf;
        sold.slot = kSlotBackpackFirst;
        sold.guid = 0x4000000100000061ull;
        sold.entry = 6948;
        sent.clear();
        CHECK(s.sellItem(sold, 590), "selling an inventory item is accepted");
        CHECK(sent.size() == 1 && sent[0].opcode == 0x1A0, "selling sends CMSG_SELL_ITEM");
        if (sent.size() == 1) {
            Reader r(sent[0].body);
            CHECK(r.u64() == s.vendor.npc && r.u64() == sold.guid && r.u32() == 0 && !r.bad && !r.left(),
                  "sell request includes merchant, item GUID, and whole-stack count");
        }

        WorldObject* player = s.objects.find(playerGuid);
        CHECK(player != nullptr, "self object remains available for buyback update fields");
        if (player) {
            const uint32_t guidField = UF::PLAYER_FIELD_VENDORBUYBACK_SLOT_1 + 2 * 11;
            player->fields[guidField] = static_cast<uint32_t>(sold.guid);
            player->fields[guidField + 1] = static_cast<uint32_t>(sold.guid >> 32);
            player->fields[UF::PLAYER_FIELD_BUYBACK_PRICE_1 + 11] = 50;
            player->fields[UF::PLAYER_FIELD_BUYBACK_TIMESTAMP_1 + 11] = 2000;
        }
        const std::vector<BuybackItem> afterSell = s.buybackItems();
        CHECK(afterSell.size() == 12 && afterSell.front().guid == sold.guid &&
                  afterSell.front().slot == 85 && afterSell.front().entry == 6948,
              "server buyback update fields expose the sold item as the newest buyback entry");

        if (afterSell.size() == 12) {
            sent.clear();
            CHECK(s.buybackItem(afterSell.front(), 600), "buyback action is accepted");
            CHECK(sent.size() == 1 && sent[0].opcode == 0x290, "buyback sends CMSG_BUYBACK_ITEM");
            if (sent.size() == 1) {
                Reader r(sent[0].body);
                CHECK(r.u64() == s.vendor.npc && r.u32() == 85 && !r.bad && !r.left(),
                      "buyback sends the WotLK server slot, not the visible row index");
            }
        }
    }

    sent.clear();
    CHECK(s.itemInfo(2011) == nullptr, "missing buyback item metadata is marked for query");
    s.update(700);
    const auto itemQuery = std::find_if(sent.begin(), sent.end(), [](const SentPacket& p) { return p.opcode == 0x056; });
    CHECK(itemQuery != sent.end(), "missing buyback name/icon requests CMSG_ITEM_QUERY_SINGLE");
    if (itemQuery != sent.end()) {
        Reader r(itemQuery->body);
        CHECK(r.u32() == 2011 && r.u64() == 0 && !r.bad && !r.left(),
              "item query requests the buyback entry using the correct body");
    }

    std::printf("ITEM MENU + VENDOR WIRE: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
