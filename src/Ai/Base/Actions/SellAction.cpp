/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "SellAction.h"

#include <algorithm>
#include <cmath>

#include "ChatHelper.h"
#include "DBCStores.h"
#include "Event.h"
#include "ItemPackets.h"
#include "ItemUsageValue.h"
#include "ItemVisitors.h"
#include "ObjectMgr.h"
#include "Playerbots.h"
#include "QuestDef.h"
#include "ScriptMgr.h"
#include "SpellMgr.h"

namespace
{
// Local: true if an active quest in player's log references proto (as a required item, a quest
// source/start item given on accept, a quest drop, or an item whose use-spell creates a required
// quest item). Prevents s vendor's dead-item cleanup from ever destroying an active quest item.
bool IsItemNeededForActiveQuest(Player* player, ItemTemplate const* proto)
{
    if (!player || !proto)
        return false;

    uint32 const itemId = proto->ItemId;
    for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        uint32 const questId = player->GetQuestSlotQuestId(slot);
        if (!questId)
            continue;

        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest)
            continue;

        if (quest->GetSrcItemId() == itemId)
            return true;

        for (uint8 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
            if (quest->RequiredItemId[i] == itemId)
                return true;

        for (uint8 i = 0; i < QUEST_SOURCE_ITEM_IDS_COUNT; ++i)
            if (quest->ItemDrop[i] == itemId)
                return true;

        for (uint8 i = 0; i < MAX_ITEM_PROTO_SPELLS; ++i)
        {
            uint32 const spellId = proto->Spells[i].SpellId;
            if (!spellId)
                continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo)
                continue;

            for (uint8 e = 0; e < MAX_SPELL_EFFECTS; ++e)
            {
                if (spellInfo->Effects[e].Effect != SPELL_EFFECT_CREATE_ITEM)
                    continue;

                uint32 const createdId = spellInfo->Effects[e].ItemType;
                for (uint8 j = 0; j < QUEST_ITEM_OBJECTIVES_COUNT; ++j)
                    if (quest->RequiredItemId[j] == createdId)
                        return true;
            }
        }
    }

    return false;
}

// Local: unsellable (SellPrice == 0) quest or junk item with no remaining use for a bot in a real
// player's group. Destroyed during s vendor so dead quest items from completed quests don't fill
// the bot's bags forever.
bool IsDeadUnsellableItem(Player* bot, Player* master, Item* item, ItemUsage usage)
{
    if (!bot || !item || usage != ITEM_USAGE_NONE)
        return false;

    ItemTemplate const* proto = item->GetTemplate();
    if (!proto || proto->SellPrice > 0 || proto->TotemCategory != 0 || proto->ItemId == 6948)
        return false;

    if (item->IsNotEmptyBag() || bot->GetLootGUID() == item->GetGUID())
        return false;

    if (proto->BagFamily & BAG_FAMILY_MASK_KEYS)
        return false;

    bool const cleanableClass =
        proto->Class == ITEM_CLASS_QUEST || proto->Class == ITEM_CLASS_CONSUMABLE ||
        (proto->Class == ITEM_CLASS_MISC && proto->SubClass == ITEM_SUBCLASS_JUNK);
    if (!cleanableClass)
        return false;

    if (proto->StartQuest)
    {
        Quest const* startQuest = sObjectMgr->GetQuestTemplate(proto->StartQuest);
        if (startQuest && bot->CanTakeQuest(startQuest, false))
            return false;
    }

    if (IsItemNeededForActiveQuest(bot, proto))
        return false;

    if (master && sPlayerbotAIConfig.SyncQuestWithPlayer && IsItemNeededForActiveQuest(master, proto))
        return false;

    return true;
}

// Local: a sale to the vendor the master stands at, from beyond the core's 5.5-yard interaction
// range, which WorldSession::HandleSellItemOpcode refuses. The same checks and bookkeeping as that
// handler: durability refund, split stack, buyback slot, quest item count.
bool SellOutOfReach(Player* bot, Item* item, Creature* vendor, uint32 count)
{
    if (vendor->HasFlagsExtra(CREATURE_FLAG_EXTRA_NO_SELL_VENDOR) ||
        !sScriptMgr->OnPlayerCanSellItem(bot, item, vendor))
        return false;

    if (item->GetOwnerGUID() != bot->GetGUID() || item->IsNotEmptyBag() || bot->GetLootGUID() == item->GetGUID() ||
        item->IsRefundable() || !count || count > item->GetCount())
        return false;

    ItemTemplate const* proto = item->GetTemplate();
    if (!proto || !proto->SellPrice)
        return false;

    uint32 money = proto->SellPrice * count;
    if (bot->GetMoney() >= MAX_MONEY_AMOUNT - money)
        return false;

    uint32 const maxDurability = item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY);
    uint32 const lostDurability = maxDurability ? maxDurability - item->GetUInt32Value(ITEM_FIELD_DURABILITY) : 0;
    if (lostDurability)
    {
        DurabilityCostsEntry const* cost = sDurabilityCostsStore.LookupEntry(proto->ItemLevel);
        DurabilityQualityEntry const* qualityMod = sDurabilityQualityStore.LookupEntry((proto->Quality + 1) * 2);
        if (!cost || !qualityMod)
            return false;

        uint32 const multiplier = cost->multiplier[ItemSubClassToDurabilityMultiplierId(proto->Class, proto->SubClass)];
        uint32 refund = uint32(std::ceil(lostDurability * multiplier * double(qualityMod->quality_mod)));
        if (!refund)
            refund = 1;

        money = refund > money ? 1 : money - refund;
    }

    if (count < item->GetCount())
    {
        Item* soldPart = item->CloneItem(count, bot);
        if (!soldPart)
            return false;

        soldPart->SetUInt32Value(ITEM_FIELD_DURABILITY, item->GetUInt32Value(ITEM_FIELD_DURABILITY));
        item->SetCount(item->GetCount() - count);
        bot->ItemRemovedQuestCheck(item->GetEntry(), count);
        item->SetState(ITEM_CHANGED, bot);
        bot->AddItemToBuyBackSlot(soldPart, money);
    }
    else
    {
        bot->ItemRemovedQuestCheck(item->GetEntry(), item->GetCount());
        bot->RemoveItem(item->GetBagSlot(), item->GetSlot(), true);
        item->RemoveFromUpdateQueueOf(bot);
        bot->AddItemToBuyBackSlot(item, money);
        bot->UpdateTitansGrip();
    }

    bot->ModifyMoney(money);
    bot->UpdateAchievementCriteria(ACHIEVEMENT_CRITERIA_TYPE_MONEY_FROM_VENDORS, money);
    return true;
}
}  // namespace

class SellItemsVisitor : public IterateItemsVisitor
{
public:
    SellItemsVisitor(SellAction* action) : IterateItemsVisitor(), action(action) {}

    bool Visit(Item* item) override
    {
        action->Sell(item);
        return true;
    }

private:
    SellAction* action;
};

class SellQualityItemsVisitor : public SellItemsVisitor
{
public:
    SellQualityItemsVisitor(SellAction* action, uint32 maxQuality, bool allClasses)
        : SellItemsVisitor(action), maxQuality(maxQuality), allClasses(allClasses)
    {
    }

    bool Visit(Item* item) override
    {
        ItemTemplate const* proto = item->GetTemplate();
        if (proto->Quality > maxQuality)
            return true;

        if (IsProfessionTool(proto))
            return true;

        if (!allClasses && proto->Quality > ITEM_QUALITY_POOR && !IsEquipment(proto))
            return true;

        return SellItemsVisitor::Visit(item);
    }

private:
    static bool IsEquipment(ItemTemplate const* proto)
    {
        return proto->Class == ITEM_CLASS_ARMOR || proto->Class == ITEM_CLASS_WEAPON;
    }

    static bool IsProfessionTool(ItemTemplate const* proto)
    {
        if (proto->Class != ITEM_CLASS_WEAPON)
            return false;

        if (proto->SubClass == ITEM_SUBCLASS_WEAPON_MISC || proto->SubClass == ITEM_SUBCLASS_WEAPON_FISHING_POLE)
            return true;

        return proto->TotemCategory != 0;
    }

    uint32 maxQuality;
    bool allClasses;
};

class SellVendorItemsVisitor : public SellItemsVisitor
{
public:
    SellVendorItemsVisitor(SellAction* action, AiObjectContext* con, Player* bot, Player* master, bool sellMaterials)
        : SellItemsVisitor(action), context(con), bot(bot), master(master), sellMaterials(sellMaterials)
    {
    }

    AiObjectContext* context;

    bool Visit(Item* item) override
    {
        ItemUsage usage = context->GetValue<ItemUsage>("item usage", ItemUsageValue::Qualifier(item))->Get();
        if (sellMaterials && IsDeadUnsellableItem(bot, master, item, usage))
        {
            toDestroy.emplace_back(item->GetBagSlot(), item->GetSlot());
            return true;
        }

        if (usage != ITEM_USAGE_VENDOR && usage != ITEM_USAGE_AH && !(sellMaterials && IsSpareMaterial(item, usage)))
            return true;

        return SellItemsVisitor::Visit(item);
    }

    std::vector<std::pair<uint8, uint8>> const& GetItemsToDestroy() const { return toDestroy; }

private:
    // Local: a bot in a real player's group never crafts, so the materials and recipes it keeps for
    // its own professions (ore, herbs, cloth for First Aid, Cooking recipes, junk reagents) only
    // fill its bags. Tools carry a totem category (runed rods, Flint and Tinder) and stay.
    static bool IsSpareMaterial(Item* item, ItemUsage usage)
    {
        ItemTemplate const* proto = item->GetTemplate();
        if (usage != ITEM_USAGE_SKILL || proto->TotemCategory || !proto->SellPrice)
            return false;

        if (proto->Class == ITEM_CLASS_TRADE_GOODS || proto->Class == ITEM_CLASS_GEM ||
            proto->Class == ITEM_CLASS_RECIPE)
            return true;

        return proto->Class == ITEM_CLASS_MISC &&
               (proto->SubClass == ITEM_SUBCLASS_JUNK || proto->SubClass == ITEM_SUBCLASS_JUNK_REAGENT);
    }

    Player* bot;
    Player* master;
    bool sellMaterials;
    std::vector<std::pair<uint8, uint8>> toDestroy;
};

bool SellAction::Execute(Event event)
{
    std::string const text = event.getParam();
    if (text == "gray" || text == "*")
    {
        SellQualityItemsVisitor visitor(this, ITEM_QUALITY_POOR, false);
        IterateItems(&visitor);
        botAI->ConsolidateItems();  // re-stack what the partial sells fragmented
        return true;
    }

    if (text == "vendor")
    {
        Player* master = botAI->GetMaster();
        bool const realMaster = IsRealPlayer(master);
        SellVendorItemsVisitor visitor(this, context, bot, master, realMaster);
        IterateItems(&visitor);
        for (auto const& [bag, slot] : visitor.GetItemsToDestroy())
        {
            if (Item* item = bot->GetItemByPos(bag, slot))
            {
                std::ostringstream out;
                out << "Destroying " << chat->FormatItem(item->GetTemplate());
                botAI->TellMaster(out);
                bot->DestroyItem(bag, slot, true);
            }
        }
        botAI->ConsolidateItems();  // re-stack what the partial sells fragmented
        return true;
    }

    std::string quality = text;
    bool allClasses = false;

    size_t const split = quality.rfind(' ');
    if (split != std::string::npos && quality.substr(split + 1) == "all")
    {
        quality.erase(split);
        allClasses = true;
    }

    uint32 const maxQuality = ChatHelper::parseItemQuality(quality);
    if (maxQuality != MAX_ITEM_QUALITY)
    {
        SellQualityItemsVisitor visitor(this, maxQuality, allClasses);
        IterateItems(&visitor);
        botAI->ConsolidateItems();  // re-stack what the partial sells fragmented
        return true;
    }

    if (text != "")
    {
        std::vector<Item*> items = parseItems(text, ITERATE_ITEMS_IN_BAGS);
        for (Item* item : items)
            Sell(item, true);

        return true;
    }

    botAI->TellError("Usage: s gray/*/vendor/<quality> [all]/[item link]");
    return false;
}

void SellAction::Sell(FindItemVisitor* visitor)
{
    IterateItems(visitor);
    std::vector<Item*> items = visitor->GetResult();
    for (Item* item : items)
    {
        Sell(item);
    }
}

uint32 SellAction::GetQuestItemRequirement(uint32 itemId)
{
    uint32 maxRequirement = 0;

    for (auto const& questPair : botAI->GetCurrentQuestsRequiringItemId(itemId))
    {
        Quest const* quest = questPair.first;
        if (!quest)
            continue;

        for (uint8 i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; i++)
        {
            if (quest->RequiredItemId[i] == itemId)
                maxRequirement = std::max(maxRequirement, quest->RequiredItemCount[i]);
        }
    }

    return maxRequirement;
}

void SellAction::Sell(Item* item, bool force)
{
    if (!item)
        return;

    std::ostringstream out;
    uint32 itemId = item->GetEntry();
    ItemTemplate const* proto = item->GetTemplate();

    uint32 keepRequirement = force ? 0 : GetQuestItemRequirement(itemId);

    if (!force && (proto->Class == ITEM_CLASS_TRADE_GOODS || proto->Class == ITEM_CLASS_MISC ||
        proto->Class == ITEM_CLASS_REAGENT))
    {
        // Needed class reagents (spells in the bot's book consume them): keep exactly 2 full
        // stacks, so the sell stop point is consistent regardless of bag stack order.
        // In a real player's group the bot never crafts, so only class-spell reagents stay.
        ItemUsageValue usageVal(botAI);
        bool const keepReagent = IsRealPlayer(botAI->GetMaster())
                                     ? usageVal.IsItemNeededForClassSpell(proto)
                                     : usageVal.IsItemNeededForUsefullSpell(
                                           proto, context->GetValue<uint8>("bag space")->Get() > 50);
        if (keepReagent)
            keepRequirement = std::max(keepRequirement, 2u * proto->GetMaxStackSize());
    }

    uint32 countToSell = item->GetCount();

    if (keepRequirement > 0)
    {
        QueryItemCountVisitor countVisitor(itemId);
        IterateItems(&countVisitor, ITERATE_ITEMS_IN_BAGS);
        uint32 totalCount = countVisitor.GetCount();

        if (totalCount <= keepRequirement)
            return;

        // Sell only the excess, keeping the required amount in the stack.
        uint32 excessCount = totalCount - keepRequirement;
        if (item->GetCount() > excessCount)
            countToSell = excessCount;
    }

    GuidVector vendors = botAI->GetAiObjectContext()->GetValue<GuidVector>("nearest npcs")->Get();

    for (ObjectGuid const vendorguid : vendors)
    {
        Creature* pCreature = botAI->GetNpcInReach(vendorguid, UNIT_NPC_FLAG_VENDOR);
        if (!pCreature)
            continue;

        ObjectGuid itemguid = item->GetGUID();

        uint32 botMoney = bot->GetMoney();

        if (pCreature->IsWithinDistInMap(bot, INTERACTION_DISTANCE))
        {
            WorldPacket p(CMSG_SELL_ITEM);
            p << vendorguid << itemguid << countToSell;

            WorldPackets::Item::SellItem nicePacket(std::move(p));
            nicePacket.Read();
            bot->GetSession()->HandleSellItemOpcode(nicePacket);
        }
        else if (!SellOutOfReach(bot, item, pCreature, countToSell))
            break;

        if (botAI->HasCheat(BotCheatMask::gold))
        {
            bot->SetMoney(botMoney);
        }

        out << "Selling " << chat->FormatItem(proto);
        if (keepRequirement > 0)
            out << " (keeping " << keepRequirement << ")";
        botAI->TellMaster(out);

        bot->PlayDistanceSound(120);
        break;
    }
}
