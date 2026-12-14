#pragma once

#include "home_native.hpp"
#include "mill_native.hpp"

#include <limits>
#include <optional>

namespace cabbird::plugins::production {
using native::Object;
using native::Runtime;
using mill::Call;
using mill::Int;
using mill::Row;
using mill::Text;
using Clock = std::chrono::steady_clock;

struct Material {
    int type{}, id{}, per{}, have{};
    std::string name;
};
struct Choice {
    int id{};  // TDProductsMaterialGroup row ID, not the consumed item's ID
    std::vector<Material> materials;
};
struct Recipe {
    int id{}, productItemId{}, limit{}, productCount{1};
    bool locked{}, overLimit{}, needPet{};
    std::string name, unlock;
    std::vector<Material> fixed;
    std::vector<std::vector<Choice>> groups;
};
struct Order {
    std::uint32_t guid{};
    int product{}, remaining{}, done{};
    std::string name;
    double seconds{};
    bool satietyPause{};
};
struct Building {
    std::uint32_t guid{};
    int id{}, category{}, capacity{};
    bool available{}, hasPet{}, needPet{}, paused{}, ready{};
    std::string name;
    std::vector<Recipe> recipes;
    std::vector<Order> orders;
};
struct ExchangeOrder {
    std::uint32_t guid{};
    int id{}, state{};
    std::string name;
    std::vector<Material> conditions, rewards;
    Material reputation;
    bool deliverable{};
};
struct OrderBoard {
    bool valid{}, needsRefresh{};
    int refreshes{}, unfinishedState{}, finishedState{}, claimedState{};
    std::uint32_t endsAt{};
    double updatedAt{};
    std::vector<ExchangeOrder> orders;
};
struct Selection {
    std::uint32_t building{};
    int recipe{}, units{1};
    std::vector<int> choices;
    bool operator==(const Selection&) const = default;
};

enum class Block { None, Locked, Limit, Pet, Paused, Queue, Selection, Material };

// Aggregate repeated item costs across fixed and selected materials before dividing stock.
// A single ore may be required by several slots; each slot cannot spend the same stock.
inline std::optional<std::vector<Material>> Costs(const Recipe& recipe, const std::vector<int>& choices) {
    if (choices.size() != recipe.groups.size()) return std::nullopt;
    auto result = recipe.fixed;
    for (std::size_t i{}; i < recipe.groups.size(); ++i) {
        const auto& group = recipe.groups[i];
        const auto found = std::find_if(group.begin(), group.end(), [&](const Choice& c) { return c.id == choices[i]; });
        if (found == group.end()) return std::nullopt;
        result.insert(result.end(), found->materials.begin(), found->materials.end());
    }
    std::vector<Material> merged;
    for (const auto& cost : result) {
        if (cost.type < 0 || cost.id <= 0 || cost.per <= 0 || cost.have < 0) return std::nullopt;
        const auto found = std::find_if(merged.begin(), merged.end(), [&](const Material& m) {
            return m.type == cost.type && m.id == cost.id;
        });
        if (found == merged.end()) merged.push_back(cost);
        else {
            if (cost.per > INT32_MAX - found->per) return std::nullopt;
            found->per += cost.per;
            found->have = std::min(found->have, cost.have);
        }
    }
    return merged;
}
inline int Maximum(const Recipe& recipe, const std::vector<int>& choices) {
    const auto costs = Costs(recipe, choices);
    if (!costs) return 0;
    int count = std::max(0, recipe.limit);
    for (const auto& material : *costs) count = std::min(count, material.have / material.per);
    return count;
}
inline bool OrderCanSubmit(bool boardValid, int state, int unfinished, bool requestPending,
                           const std::vector<Material>& conditions) {
    if (!boardValid || state != unfinished || requestPending) return false;
    Recipe requirement;
    requirement.limit = 1;
    requirement.fixed = conditions;
    return Maximum(requirement, {}) > 0;
}
inline Block Reason(const Building& building, const Recipe& recipe, const std::vector<int>& choices, int units) {
    if (recipe.locked) return Block::Locked;
    if (recipe.overLimit) return Block::Limit;
    if ((recipe.needPet || building.needPet) && !building.hasPet) return Block::Pet;
    if (building.paused) return Block::Paused;
    if (!building.available || building.orders.size() >= static_cast<std::size_t>(std::max(0, building.capacity))) return Block::Queue;
    if (!Costs(recipe, choices)) return Block::Selection;
    if (units <= 0 || units > Maximum(recipe, choices)) return Block::Material;
    return Block::None;
}
inline const Recipe* FindRecipe(const Building& building, int id) {
    const auto found = std::find_if(building.recipes.begin(), building.recipes.end(), [&](const Recipe& r) { return r.id == id; });
    return found == building.recipes.end() ? nullptr : &*found;
}
inline std::vector<int> DefaultChoices(const Recipe& recipe) {
    std::vector<int> selected;
    for (const auto& group : recipe.groups) selected.push_back(group.empty() ? 0 : group.front().id);
    for (std::size_t i{}; i < recipe.groups.size(); ++i) {
        int best = selected[i], bestCount = Maximum(recipe, selected);
        for (const auto& choice : recipe.groups[i]) {
            selected[i] = choice.id;
            const auto count = Maximum(recipe, selected);
            if (count > bestCount) { best = choice.id; bestCount = count; }
        }
        selected[i] = best;
    }
    return selected;
}
inline std::optional<Selection> CraftSelectionForOrder(const std::vector<Building>& buildings,
                                                       int productItemId, int missing) {
    if (productItemId <= 0 || missing <= 0) return std::nullopt;
    const Building* selectedBuilding{};
    const Recipe* selectedRecipe{};
    std::vector<int> selectedChoices;
    int selectedMaximum = -1;
    bool selectedReady{};
    for (const auto& building : buildings) for (const auto& recipe : building.recipes) {
        if (recipe.productItemId != productItemId || recipe.locked || recipe.overLimit) continue;
        auto choices = DefaultChoices(recipe);
        const int maximum = Maximum(recipe, choices);
        const bool ready = Reason(building, recipe, choices, 1) == Block::None;
        if (selectedRecipe && (ready < selectedReady || (ready == selectedReady && maximum <= selectedMaximum))) continue;
        selectedBuilding = &building;
        selectedRecipe = &recipe;
        selectedChoices = std::move(choices);
        selectedMaximum = maximum;
        selectedReady = ready;
    }
    if (!selectedBuilding || !selectedRecipe) return std::nullopt;
    const int yield = std::max(1, selectedRecipe->productCount);
    const int batches = 1 + (missing - 1) / yield;
    const int units = selectedMaximum > 0 ? std::min(batches, selectedMaximum) : 1;
    return Selection{selectedBuilding->guid, selectedRecipe->id, units, std::move(selectedChoices)};
}

// Plans store requested batches; only a matching new game queue entry consumes a batch.
inline std::optional<Selection> NextBatch(const std::vector<Building>& buildings, const Selection& target,
                                          int remaining, int reserve) {
    if (remaining <= 0) return std::nullopt;
    const auto building = std::find_if(buildings.begin(), buildings.end(), [&](const Building& b) { return b.guid == target.building; });
    if (building == buildings.end()) return std::nullopt;
    const auto* recipe = FindRecipe(*building, target.recipe);
    if (!recipe || Reason(*building, *recipe, target.choices, 1) != Block::None) return std::nullopt;
    auto costs = Costs(*recipe, target.choices);
    if (!costs) return std::nullopt;
    int units = std::min({remaining, Maximum(*recipe, target.choices), 100000});
    for (const auto& material : *costs)
        units = std::min(units, std::max(0, material.have - std::max(0, reserve)) / material.per);
    if (units <= 0) return std::nullopt;
    auto batch = target;
    batch.units = units;
    return batch;
}

constexpr auto RewardUtil = "Lens.Gameplay.UI.Util.RewardUtil";
constexpr auto RewardData = "Lens.Gameplay.UI.Util.RewardData";
constexpr auto SatietyModule = "Lens.Gameplay.UI.Home.HomeStoreModule_Satiety";
constexpr auto OrderModule = "Lens.Gameplay.UI.Home.HomeStoreModule_Order";
constexpr auto OrderBoardData = "Lens.Gameplay.UI.Home.HomeExchangeOrderBoardData";
constexpr auto OrderState = "Lens.Gameplay.UI.Home.HomeExchangeOrderData.OrderState";

inline Material MaterialData(Runtime& r, Object* module, Object* entry, bool includeStock) {
    if (!entry) return {};
    Material material;
    material.type = r.Read<std::int32_t>(entry, "itemType", "System.Int32");
    material.id = r.Read<std::int32_t>(entry, "itemId", "System.Int32");
    material.per = r.Read<std::int32_t>(entry, "itemNum", "System.Int32");
    if (material.id <= 0 || material.per <= 0) return {};
    if (includeStock) material.have = r.Value<std::int32_t>(Call(r, module, "GetItemNum", "System.Int32",
        {"System.Int32", "System.Int32"}, {&material.type, &material.id}));
    material.name = Text(r, r.Invoke(r.Method(RewardUtil, "GetRewardName", "System.String", {RewardData}, true),
        nullptr, {r.Payload(entry)}));
    return material;
}

inline std::vector<Material> Materials(Runtime& r, Object* module, Object* value) {
    std::vector<Material> result;
    bool itemTypeOnly = false;
    auto* parsed = r.Invoke(r.Method("Lens.Gameplay.UI.Util.DataUtil", "ParseRewardConfig",
        "System.Collections.Generic.List<Lens.Gameplay.UI.Util.RewardData>",
        {"System.String", "System.Boolean", "System.String"}, true), nullptr, {value, &itemTypeOnly, nullptr});
    for (auto* entry : r.Items(parsed, 64)) {
        auto material = MaterialData(r, module, entry, true);
        native::Require(material.id > 0 && material.per > 0, "Production material is invalid");
        result.push_back(std::move(material));
    }
    return result;
}

inline std::vector<Recipe> Recipes(Runtime& r, Object* module, int building) {
    std::int32_t page = -1;
    auto* list = Call(r, module, "GetProductDataListForPageProduct",
        "System.Collections.Generic.List<Lens.Gameplay.UI.Home.ProductConfigData>",
        {"System.Int32", "System.Int32"}, {&building, &page});
    std::vector<Recipe> result;
    for (auto* config : r.Items(list, 1024)) {
        if (!config || r.Read<bool>(config, "IsFood", "System.Boolean")) continue;
        Recipe recipe;
        recipe.id = r.Read<std::int32_t>(config, "Id", "System.Int32");
        recipe.productItemId = r.Read<std::int32_t>(config, "ProductId", "System.Int32");
        auto* row = Row(r, "TDProducts", recipe.id);
        if (!row) continue;
        recipe.name = Text(r, r.Ref(config, "ItemName", "System.String"));
        recipe.unlock = Text(r, r.Ref(config, "UnlockText", "System.String"));
        recipe.locked = r.Read<bool>(config, "IsLock", "System.Boolean");
        recipe.overLimit = r.Read<bool>(config, "OverLimit", "System.Boolean");
        recipe.needPet = r.Value<bool>(Call(r, row, "get_isNeedPet", "System.Boolean"));
        recipe.limit = r.Value<std::int32_t>(Call(r, module, "GetMaxCanProductNum", "System.Int32",
            {"System.Int32"}, {&recipe.id}));
        const auto reward = Text(r, Call(r, row, "get_rewardId", "System.String"));
        const auto first = reward.find('#');
        const auto second = first == std::string::npos ? std::string::npos : reward.find('#', first + 1);
        if (second != std::string::npos) {
            try { recipe.productCount = std::max(1, std::stoi(reward.substr(second + 1))); }
            catch (...) { recipe.productCount = 1; }
        }
        recipe.fixed = Materials(r, module, Call(r, row, "get_material", "System.String"));
        for (auto group : r.Ints(Call(r, row, "get_materialSelect", "System.Collections.Generic.List<System.Int32>"), 16)) {
            std::vector<Choice> choices;
            auto* rows = r.Invoke(r.Method("Azur.Gameplay.Table.TDProductsMaterialGroupTable", "GetMaterialGroupsByGroupID",
                "System.Collections.Generic.List<Azur.Gameplay.Table.TDProductsMaterialGroup>", {"System.Int32"}, true), nullptr, {&group});
            for (auto* option : r.Items(rows, 256)) {
                Choice choice;
                choice.id = Int(r, option, "get_id");
                choice.materials = Materials(r, module, Call(r, option, "get_material", "System.String"));
                if (choice.id > 0 && !choice.materials.empty()) choices.push_back(std::move(choice));
            }
            recipe.groups.push_back(std::move(choices));
        }
        result.push_back(std::move(recipe));
    }
    return result;
}

inline OrderBoard SnapshotOrders(Runtime& r) {
    OrderBoard result;
    if (home::IsLoading(r)) return result;
    auto* store = mill::Store(r);
    auto* module = Call(r, store, "get_OrderModule", OrderModule);
    auto* productModule = mill::Products(r, store);
    auto* board = Call(r, module, "get_OrderBoardData", OrderBoardData);
    if (!board) return result;
    result.valid = r.Read<bool>(board, "IsValid", "System.Boolean");
    result.needsRefresh = r.Value<bool>(Call(r, board, "get_NeedReqData", "System.Boolean"));
    result.refreshes = static_cast<int>(r.Read<std::uint32_t>(board, "refreshTimes", "System.UInt32"));
    result.endsAt = r.Read<std::uint32_t>(board, "endTime", "System.UInt32");
    result.updatedAt = r.Read<double>(board, "lastUpdateTime", "System.Double");
    result.unfinishedState = r.Enum(OrderState, "Unfinished");
    result.finishedState = r.Enum(OrderState, "Finished");
    result.claimedState = r.Enum(OrderState, "GetReward");
    const auto orders = r.Items(r.Ref(board, "orderList", "System.Collections.Generic.List<Lens.Gameplay.UI.Home.HomeExchangeOrderData>"), 64);
    for (auto* data : orders) {
        if (!data) continue;
        ExchangeOrder order;
        order.guid = r.Read<std::uint32_t>(data, "guid", "System.UInt32");
        order.id = r.Read<std::int32_t>(data, "orderId", "System.Int32");
        order.state = r.Value<std::int32_t>(Call(r, data, "get_orderState", OrderState), OrderState);
        auto* config = r.Ref(data, "config", "Azur.Gameplay.Table.TDHomeExchangeOrder");
        auto* name = Call(r, config, "get_orderName", "Lens.Gameplay.Modules.BigWorld.Config.LangString");
        order.name = Text(r, Call(r, name, "get_value", "System.String"));
        if (order.name.empty()) order.name = std::to_string(order.id);
        order.conditions.clear();
        for (auto* item : r.Items(Call(r, data, "GetConditionList",
            "System.Collections.Generic.List<Lens.Gameplay.UI.Util.RewardData>"), 64)) {
            auto material = MaterialData(r, productModule, item, true);
            if (material.id > 0 && material.per > 0) order.conditions.push_back(std::move(material));
        }
        bool hasMonthCard = false;
        auto* rewards = Call(r, data, "GetRewardList", "System.Collections.Generic.List<Lens.Gameplay.UI.Util.RewardData>",
            {"System.Boolean"}, {&hasMonthCard});
        for (auto* item : r.Items(rewards, 64)) {
            auto material = MaterialData(r, nullptr, item, false);
            if (material.id > 0 && material.per > 0) order.rewards.push_back(std::move(material));
        }
        auto* reputation = Call(r, data, "GetReputationInfo", RewardData);
        if (reputation) order.reputation = MaterialData(r, nullptr, reputation, false);
        order.deliverable = OrderCanSubmit(result.valid, order.state, result.unfinishedState, false, order.conditions);
        result.orders.push_back(std::move(order));
    }
    return result;
}
inline std::vector<Building> Snapshot(Runtime& r) {
    if (home::IsLoading(r)) return {};
    auto* store = mill::Store(r);
    auto* module = mill::Products(r, store);
    auto* satiety = Call(r, store, "get_satietyModule", SatietyModule);
    const auto now = mill::ServerNow(r);
    constexpr auto groupType = "Lens.Gameplay.Home.HomeBuildGroupType";
    const std::pair<int, int> groups[]{
        {r.Enum(groupType, "TABLE_WORK_BENCH"), 0}, {r.Enum(groupType, "SHOP_WORK"), 0},
        {r.Enum(groupType, "TABLE_SMELTER"), 1}, {r.Enum(groupType, "TABLE_BRICK_KILN"), 1},
        {r.Enum(groupType, "TABLE_ELEMENTAL_STONE_FURNACE"), 1}, {r.Enum(groupType, "SHOP_SMELTER"), 1},
        {r.Enum(groupType, "SHOP_BRICK"), 1}, {r.Enum(groupType, "MILL_SMELTER"), 1}};
    std::vector<Building> result;
    auto* builds = Call(r, store, "GetBuildDatas", "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>");
    for (auto* data : r.Items(builds, 4096)) {
        if (!data) continue;
        const auto id = static_cast<std::int32_t>(r.Read<std::uint32_t>(data, "buildId", "System.UInt32"));
        const auto group = Int(r, Row(r, "TDHomeBuildingProduction", id), "get_groupId");
        const auto found = std::find_if(std::begin(groups), std::end(groups), [&](const auto& g) { return g.first == group; });
        if (found == std::end(groups)) continue;
        Building building;
        building.id = id;
        building.category = found->second;
        building.guid = r.Read<std::uint32_t>(data, "guid", "System.UInt32");
        building.name = home::BuildingName(r, data, building.guid);
        building.capacity = r.Value<std::int32_t>(Call(r, module, "GetMaxproduceQueueNum", "System.Int32", {"System.Int32"}, {&building.id}));
        building.available = r.Value<bool>(Call(r, module, "CheckProduceQueueAvaliable", "System.Boolean", {"System.UInt32"}, {&building.guid}));
        building.hasPet = r.Value<bool>(Call(r, module, "IsBuildingHasPet", "System.Boolean", {"System.UInt32"}, {&building.guid}));
        building.needPet = r.Value<bool>(Call(r, module, "GetIsHomeWorkBuildingNeedPet", "System.Boolean", {"System.UInt32"}, {&building.guid}));
        building.paused = satiety && r.Value<bool>(Call(r, satiety, "IsBuildingPause", "System.Boolean", {"System.UInt32"}, {&building.guid}));
        building.ready = r.Value<bool>(Call(r, data, "CanReward", "System.Boolean"));
        building.recipes = Recipes(r, module, id);
        for (auto* product : mill::QueueItems(r, data)) {
            if (!product) continue;
            Order order;
            order.guid = r.Read<std::uint32_t>(product, "guid", "System.UInt32");
            order.product = static_cast<int>(r.Read<std::uint32_t>(product, "productId", "System.UInt32"));
            const auto total = static_cast<int>(r.Read<std::uint32_t>(product, "totalCount", "System.UInt32"));
            order.done = static_cast<int>(r.Read<std::uint32_t>(product, "finishCount", "System.UInt32"));
            order.remaining = std::max(0, total - order.done);
            auto* reward = Call(r, module, "GetProductRewardItemData", RewardData, {"System.Int32"}, {&order.product});
            order.name = Text(r, r.Invoke(r.Method(RewardUtil, "GetRewardName", "System.String", {RewardData}, true), nullptr, {r.Payload(reward)}));
            const auto finish = r.Read<std::uint32_t>(product, "totalFinishTime", "System.UInt32");
            order.seconds = finish > now ? finish - now : 0;
            order.satietyPause = satiety && r.Value<bool>(Call(r, satiety, "IsSatietyPause", "System.Boolean",
                {"System.UInt32", "System.UInt32"}, {&building.guid, &order.guid}));
            building.orders.push_back(std::move(order));
        }
        result.push_back(std::move(building));
    }
    std::sort(result.begin(), result.end(), [](const Building& a, const Building& b) {
        return a.category != b.category ? a.category < b.category : a.guid < b.guid;
    });
    return result;
}

class State {
public:
    struct Pending {
        Selection selection;
        std::set<std::uint32_t> before;
        Clock::time_point sent;
    };
    enum class Confirmation { None, Waiting, Confirmed, Unknown };
    static bool IsNewOrder(const Pending& pending, const Building& building, const Order& order) {
        return order.guid && building.guid == pending.selection.building && !pending.before.contains(order.guid) &&
            order.product == pending.selection.recipe &&
            static_cast<std::int64_t>(order.remaining) + order.done == pending.selection.units;
    }
    [[nodiscard]] const std::optional<Pending>& PendingRequest() const { return pending_; }
    static bool ConfirmationExpired(Clock::time_point sent, Clock::time_point now) {
        return now - sent >= std::chrono::seconds(10);
    }
    static bool CollectionDue(Clock::time_point until, Clock::time_point now) { return now >= until; }
    void Reset() { pending_.reset(); }
    [[nodiscard]] bool PendingOrder() const { return pending_.has_value(); }
    Confirmation Confirm(const std::vector<Building>& buildings, Clock::time_point now) {
        if (!pending_) return Confirmation::None;
        for (const auto& building : buildings)
            for (const auto& order : building.orders)
                if (IsNewOrder(*pending_, building, order)) {
                    pending_.reset();
                    return Confirmation::Confirmed;
                }
        return ConfirmationExpired(pending_->sent, now) ? Confirmation::Unknown : Confirmation::Waiting;
    }
    Block Start(Runtime& r, const Building& building, const Selection& selection) {
        if (pending_) return Block::Queue;
        const auto* recipe = FindRecipe(building, selection.recipe);
        if (!recipe) return Block::Selection;
        const auto reason = Reason(building, *recipe, selection.choices, selection.units);
        if (reason != Block::None) return reason;
        auto* module = mill::Products(r, mill::Store(r));
        std::uint32_t guid = building.guid, product = static_cast<std::uint32_t>(recipe->id), units = static_cast<std::uint32_t>(selection.units);
        auto* selected = r.Array(r.Class("System.UInt32"), selection.choices.size());
        for (std::size_t i{}; i < selection.choices.size(); ++i) r.ArraySet(selected, i, r.Box(static_cast<std::uint32_t>(selection.choices[i])));
        Pending pending{selection, {}, Clock::now()};
        for (const auto& order : building.orders) pending.before.insert(order.guid);
        // Retain the confirmation lock even if invocation reports an ambiguous failure.
        pending_ = std::move(pending);
        Call(r, module, "ReqNormalProductStart", "System.Void",
            {"System.UInt32", "System.UInt32", "System.UInt32", "System.UInt32[]", "System.Action<System.Int32>"},
            {&guid, &product, &units, selected, nullptr});
        return Block::None;
    }
    static void Collect(Runtime& r, std::uint32_t guid) {
        Call(r, mill::Products(r, mill::Store(r)), "ReqProductFinish", "System.Void",
            {"System.UInt32", "System.Action<System.Int32,Protocal.Cs.SCProductFinish>"}, {&guid, nullptr});
    }
private:
    std::optional<Pending> pending_;
};
} // namespace cabbird::plugins::production
