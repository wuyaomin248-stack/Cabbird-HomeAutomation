#pragma once

// Native home requests and snapshots from CarolBcsi/Kibo world.cpp
// BindHomeMetadata, Farm, Ranch, Collect and Snapshot, AGPL-3.0-only
#include "cabbird/plugin_support/native_runtime.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace cabbird::plugins::home {
using native::Object;
using native::Runtime;

struct Settings {
    bool water{}, harvest{}, replant{}, ranch{}, collect{};
    int seedMode{}; // 0 previous crop, 1 selected inventory item, 2 most abundant
    std::uint32_t seedItem{};
    bool Active() const { return water || harvest || replant || ranch || collect; }
};
struct Seed {
    std::uint32_t item{}, config{};
    int count{};
    std::string name;
};
inline const Seed* ChooseSeed(const std::vector<Seed>& seeds, const Settings& settings,
                              std::uint32_t previous, std::uint32_t selectedItem) {
    const auto find = [&](auto predicate) -> const Seed* {
        const auto entry = std::find_if(seeds.begin(), seeds.end(), [&](const Seed& seed) {
            return seed.count > 0 && seed.config && predicate(seed);
        });
        return entry == seeds.end() ? nullptr : &*entry;
    };
    if (settings.seedMode == 1) return find([&](const Seed& seed) { return seed.item == settings.seedItem; });
    if (settings.seedMode == 0) {
        if (previous) return find([&](const Seed& entry) { return entry.config == previous; });
        if (const auto* seed = find([&](const Seed& entry) { return entry.item == selectedItem; })) return seed;
    }
    const Seed* best{};
    for (const auto& seed : seeds) if (seed.count > 0 && seed.config &&
        (!best || seed.count > best->count || (seed.count == best->count && seed.item < best->item))) best = &seed;
    return best;
}
struct Reading {
    struct Production {
        std::string name;
        std::uint64_t amount{}, total{}, finish{};
        bool claimable{};
    };
    bool valid{}, failed{};
    std::array<std::uint64_t, 4> crops{};
    std::uint64_t nextCrop{}, ranchDrops{}, eggs{};
    std::vector<Production> production;
    std::vector<Seed> seeds;
};

constexpr auto World = "Lens.Gameplay.Modules.Azur.AzurWorld";
constexpr auto HomeStore = "Lens.Gameplay.UI.Home.HomeStore";
constexpr auto Build = "Lens.Gameplay.UI.Home.HomeBuildData";
constexpr auto Crop = "Lens.Gameplay.UI.Home.HomeBuildCropData";
constexpr auto Ranch = "Lens.Gameplay.UI.Home.HomeRanchData";

// Some game images omit GameFlow from the runtime type registry; HomeStore still gates unavailable scenes.
inline bool IsLoading(Runtime& r) {
    try { return r.Value<bool>(r.Invoke(r.Method("Azur.Gameplay.Flows.GameFlow", "get_inLoading", "System.Boolean", {}, true))); }
    catch (const std::exception& error) {
        const std::string_view reason(error.what());
        if (reason == "Managed type unavailable: Azur.Gameplay.Flows.GameFlow" ||
            reason == "Managed method shape unavailable: get_inLoading") return false;
        throw;
    }
}

// Only native deadlines and the account identity survive a Game callback
struct State {
    std::uint32_t owner{};
    std::map<std::uint32_t, std::uint64_t> water, harvest, plant, ranch;
    std::map<std::tuple<std::uint32_t, std::uint32_t, bool>, std::uint64_t> drops;
    std::uint64_t buildings{}, collect{}, inventory{};
    std::vector<Seed> seeds;

    void Clear() { *this = {}; }
};

inline Object* Static(Runtime& r, const char* owner, const char* method, const char* result) {
    return r.Invoke(r.Method(owner, method, result, {}, true));
}
inline Object* Call(Runtime& r, Object* object, const char* method, const char* result,
                    std::initializer_list<std::string_view> parameters = {},
                    std::initializer_list<void*> args = {}) {
    native::Require(object != nullptr, std::string(method) + " receiver is unavailable");
    return r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(object), method, result, parameters), object, args);
}
inline bool Predicate(Runtime& r, Object* object, const char* method) {
    return r.Value<bool>(Call(r, object, method, "System.Boolean"));
}
template<class K> bool Due(const std::map<K, std::uint64_t>& timers, const K& key, std::uint64_t now) {
    const auto it = timers.find(key);
    return it == timers.end() || now >= it->second;
}
inline std::uint32_t Owner(Runtime& r) {
    auto* player = Static(r, World, "get_playerMgr", "Azur.Gameplay.PlayerModule.PlayerManager");
    return player ? r.Value<std::uint32_t>(Call(r, player, "get_myPlayerId", "System.UInt32")) : 0;
}
inline std::uint32_t SeedConfig(Runtime& r, std::int32_t item) {
    if (item <= 0) return 0;
    auto* config = r.Invoke(r.Method("Azur.Gameplay.Table.TDHomeSeedsTable", "GetConfigByItemId",
        "Azur.Gameplay.Table.TDHomeSeeds", {"System.Int32"}, true), nullptr, {&item});
    const auto id = r.Value<std::int32_t>(Call(r, config, "get_id", "System.Int32"));
    return id > 0 ? static_cast<std::uint32_t>(id) : 0;
}
inline std::vector<Seed> InventorySeeds(Runtime& r, bool names) {
    auto* bag = Static(r, World, "get_BagMgr", "Azur.Gameplay.PlayerModule.BagManager");
    native::Require(bag != nullptr, "Inventory is not active");
    auto* dictionary = Call(r, bag, "getAllItem",
        "System.Collections.Generic.Dictionary<System.Int32,Azur.Gameplay.PlayerModule.BagManager.BagItemData>");
    const auto* isSeed = r.Method("Azur.Gameplay.Table.TDHomeSeedsTable", "IsSeed", "System.Boolean", {"System.Int32"}, true);
    std::vector<Seed> result;
    for (auto* key : r.Keys(dictionary, 4096)) {
        auto id = r.Value<std::int32_t>(key);
        if (id <= 0 || !r.Value<bool>(r.Invoke(isSeed, nullptr, {&id}))) continue;
        const auto count = r.Value<std::int32_t>(Call(r, bag, "getItemNumByItemId", "System.Int32", {"System.Int32"}, {&id}));
        if (count <= 0) continue;
        Seed seed{static_cast<std::uint32_t>(id), SeedConfig(r, id), count, {}};
        if (names) {
            auto* config = r.Invoke(r.Method("Azur.Gameplay.Table.TDHomeSeedsTable", "GetConfigByItemId",
                "Azur.Gameplay.Table.TDHomeSeeds", {"System.Int32"}, true), nullptr, {&id});
            auto* name = Call(r, config, "get_cropName", "Lens.Gameplay.Modules.BigWorld.Config.LangString");
            seed.name = r.View().ReadString(Call(r, name, "get_value", "System.String")).value_or(std::string{});
        }
        result.push_back(std::move(seed));
    }
    std::sort(result.begin(), result.end(), [](const Seed& a, const Seed& b) { return a.item < b.item; });
    return result;
}
inline Object* Manager(Runtime& r) {
    return Static(r, World, "get_HomeMgr", "Lens.Gameplay.Home.HomeManager");
}
inline std::uint32_t SelectedSeedItem(Runtime& r) {
    if (auto* manager = Manager(r)) {
        auto* interact = Call(r, manager, "get_InteractModule", "Lens.Gameplay.Home.HomeModule_Interact");
        if (interact) return r.Value<std::uint32_t>(Call(r, interact, "get_selectSeedItemId", "System.UInt32"));
    }
    return 0;
}
inline std::string BuildingName(Runtime& r, Object* build, std::uint32_t id) {
    try {
        auto* config = Call(r, build, "GetBuildConfig", "Azur.Gameplay.Table.TDHomeBuilding");
        auto* name = Call(r, config, "get_name", "Lens.Gameplay.Modules.BigWorld.Config.LangString");
        const auto value = r.View().ReadString(Call(r, name, "get_value", "System.String"));
        if (value && !value->empty()) return *value;
    } catch (const std::exception&) {}
    return std::to_string(id);
}

inline Reading Tick(Runtime& r, State& state, Settings settings, std::uint64_t now,
                    bool farm, bool force, bool inventory, bool inspect) {
    if (IsLoading(r)) return {};
    const auto owner = Owner(r);
    if (!owner) return {};
    auto* store = Static(r, HomeStore, "GetStore", HomeStore);
    if (!store) return {};
    if (state.owner != owner) { state.Clear(); state.owner = owner; }
    if (inventory) {
        settings = {};
        settings.replant = true;
        settings.seedMode = 2;
    }
    if (farm) settings.water = settings.harvest = settings.replant = true;
    if (force) settings.ranch = true;
    auto* buildsObject = Call(r, store, "GetBuildDatas", "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>");
    const auto builds = r.Items(buildsObject, 4096);
    Reading result;
    result.valid = true;
    const bool listSeeds = inspect && settings.seedMode == 1;
    if ((listSeeds || settings.replant || inventory) && (inventory || now >= state.inventory)) {
        state.seeds = InventorySeeds(r, listSeeds);
        state.inventory = now + 2500;
    }
    auto& seeds = state.seeds;
    if (listSeeds) result.seeds = seeds;
    const auto selectedItem = settings.seedMode == 0 && settings.replant ? SelectedSeedItem(r) : 0;
    if (inventory) { settings.replant = true; settings.seedMode = 2; }
    unsigned sent{};
    for (auto* build : builds) {
        if (!build) continue;
        auto* crop = r.Ref(build, "crop", Crop);
        if (!crop) continue;
        const auto current = r.Value<std::int32_t>(Call(r, crop, "GetStateInt", "System.Int32"));
        native::Require(current >= 0 && current <= 4, "Crop state is unavailable");
        const bool thirsty = current >= 1 && current <= 3 && Predicate(r, crop, "GetIsNeedWater");
        if (!current) ++result.crops[3];
        else if (current == 4) ++result.crops[2];
        else {
            ++result.crops[0];
            if (thirsty) ++result.crops[1];
            const auto finish = r.Read<std::uint32_t>(crop, "finishTime", "System.UInt32");
            if (finish && (!result.nextCrop || finish < result.nextCrop)) result.nextCrop = finish;
        }
        if (sent >= (inventory ? 1u : farm ? 24u : 2u)) continue;
        const auto id = r.Read<std::uint32_t>(build, "guid", "System.UInt32");
        bool quiet = false;
        if (settings.harvest && current == 4 && Due(state.harvest, id, now)) {
            state.harvest[id] = now + 5000;
            Call(r, crop, "Req_Harvest", "System.Void", {"Azur.Gameplay.Core.Net.OnNetMsgCallback", "System.Boolean"}, {nullptr, &quiet}); ++sent;
        } else if (settings.water && thirsty && Due(state.water, id, now)) {
            state.water[id] = now + 5000;
            Call(r, crop, "Req_Water", "System.Void", {"System.Boolean"}, {&quiet}); ++sent;
        } else if (settings.replant && current == 0 && Due(state.plant, id, now)) {
            auto previous = r.Read<std::uint32_t>(crop, "oldSeedId", "System.UInt32");
            if (!previous) previous = r.Read<std::uint32_t>(crop, "seedId", "System.UInt32");
            if (const auto* chosen = ChooseSeed(seeds, settings, previous, selectedItem)) {
                auto seed = chosen->config;
                for (auto& stock : seeds) if (stock.item == chosen->item) { --stock.count; break; }
                state.plant[id] = now + 6000;
                Call(r, crop, "Req_Plant", "System.Void", {"System.UInt32", "System.Boolean", "System.Collections.Generic.List<System.UInt32>"}, {&seed, &quiet, nullptr}); ++sent;
            }
        }
    }
    if (settings.ranch || inspect) {
        const auto ranches = r.Items(Call(r, store, "get_HomeRanchDataDic", "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeRanchData>"), 4096);
        unsigned ranchSent{};
        const auto limit = force ? 16u : 3u;
        for (auto* ranch : ranches) {
            if (!ranch) continue;
            auto id = r.Read<std::uint32_t>(ranch, "blockId", "System.UInt32");
            if (settings.ranch && ranchSent < limit && Due(state.ranch, id, now) && Predicate(r, ranch, "CanReward")) {
                state.ranch[id] = now + 6000;
                Call(r, store, "ReqRanchStoredRewards", "System.Void", {"System.UInt32", "Azur.Gameplay.Core.Net.OnNetMsgCallback"}, {&id, nullptr}); ++ranchSent;
            }
            for (bool egg : {false, true}) {
                auto* dict = r.Ref(ranch, egg ? "eggs" : "drops", egg
                    ? "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.PetEggData>"
                    : "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeRanchDropReward>");
                if (!dict) continue;
                const auto drops = r.Items(dict, 4096);
                (egg ? result.eggs : result.ranchDrops) += drops.size();
                for (auto* drop : drops) {
                    if (!settings.ranch || ranchSent >= limit || !drop) continue;
                    auto guid = r.Read<std::uint32_t>(drop, "guid", "System.UInt32");
                    const auto key = std::make_tuple(id, guid, egg);
                    if (!Due(state.drops, key, now)) continue;
                    state.drops[key] = now + 5000;
                    Call(r, store, "Req_PickRanchDrop", "System.Void", {"System.UInt32", "System.UInt32", "System.Boolean", "System.Action"}, {&id, &guid, &egg, nullptr}); ++ranchSent;
                }
            }
        }
    }
    if (settings.collect || force) {
        if ((force || now >= state.buildings) && Predicate(r, store, "QueryCanReceiveAnyRewardInHomeCenter")) {
            state.buildings = now + 8000;
            Call(r, store, "ReqReceiveAllBuildingDataInHomeCenter", "System.Void", {"System.Action"}, {nullptr});
        }
        auto* module = Call(r, store, "get_HomeCollectModule", "Lens.Gameplay.UI.Home.HomeStoreModule_HomeCollect");
        if (module && (force || now >= state.collect) && Predicate(r, module, "OnHadCanReceiveReward")) {
            state.collect = now + 8000;
            Call(r, module, "ReqCollectAll", "System.Void");
        }
    }
    if (inspect) for (auto* build : builds) {
        if (!build) continue;
        const auto claim = Predicate(r, build, "CanReward");
        const auto products = r.Items(r.Ref(build, "products", "System.Collections.Generic.List<Lens.Gameplay.UI.Home.HomeBuildProductData>"), 256);
        if (products.empty() && !claim) continue;
        const auto name = BuildingName(r, build, r.Read<std::uint32_t>(build, "guid", "System.UInt32"));
        const auto before = result.production.size();
        for (auto* product : products) {
            if (!product) continue;
            const auto id = r.Read<std::uint32_t>(product, "productId", "System.UInt32");
            const auto total = r.Read<std::uint32_t>(product, "totalCount", "System.UInt32");
            if (!id && !total && !claim) continue;
            const auto amount = r.Read<std::uint32_t>(product, "finishCount", "System.UInt32");
            auto finish = r.Read<std::uint32_t>(product, "totalFinishTime", "System.UInt32");
            if (!finish) finish = r.Read<std::uint32_t>(product, "finishTime", "System.UInt32");
            result.production.push_back({name, amount, total, finish, claim || (total && amount >= total)});
        }
        if (claim && result.production.size() == before) result.production.push_back({name, 0, 0, 0, true});
    }
    std::stable_sort(result.production.begin(), result.production.end(), [](const auto& a, const auto& b) {
        return a.claimable != b.claimable ? a.claimable > b.claimable : a.finish < b.finish;
    });
    return result;
}
} // namespace cabbird::plugins::home
