// Home actions ported from CabbirdAP/Kibo and the CarolBcsi maintenance branch
// The host owns scheduling, configuration, windows and the game-thread runtime
#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "home_native.hpp"
#include "mill_panel.hpp"
#include "production_panel.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"

#include <atomic>
#include <charconv>
#include <chrono>
#include <mutex>

namespace cabbird::plugins::home {
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, water, harvest, replant, ranch, collect, seedMode, seedItem)
}

namespace {
using namespace cabbird::plugins;
using namespace cabbird::plugins::automation;
using cabbird::sdk::Host;
using cabbird::sdk::Localizer;
using cabbird::sdk::Ok;

using Settings = cabbird::plugins::home::Settings;
using Reading = cabbird::plugins::home::Reading;
struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    ConfigStore config;
    FeatureHotkeys hotkeys;
    cabbird::plugins::native::Cache metadata;
    cabbird::plugins::home::State native;
    cabbird::plugins::mill::Panel mill;
    cabbird::plugins::production::Panel production;
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    std::atomic_bool running{}, visible{}, collectRequested{}, farmRequested{}, inventoryRequested{};
    std::mutex mutex;
    Settings settings, effective;
    Reading reading;
    std::chrono::steady_clock::time_point next;
    bool initialized{};
    std::string lastError;
};

void SetToggle(Context& c, bool Settings::* member, bool value, bool transient) {
    std::scoped_lock lock(c.mutex);
    c.effective.*member = value;
    if (!transient) {
        c.settings.*member = value;
        c.config.Queue(Json(c.settings));
    }
}

CabbirdStatusV1 BindHotkeys(Context& c, const CabbirdHostApiV1* host) {
    std::vector<FeatureHotkeys::Entry> entries;
    const auto toggle = [&](const char* id, const char* label, const char* english, bool Settings::* member) {
        entries.push_back({id, label, english,
            [&c, member] { std::scoped_lock lock(c.mutex); return c.settings.*member; },
            [&c, member](bool value, bool transient) { SetToggle(c, member, value, transient); }});
    };
    toggle("water", "settings.water", "Auto water", &Settings::water);
    toggle("harvest", "settings.harvest", "Auto harvest", &Settings::harvest);
    toggle("replant", "settings.replant", "Auto replant", &Settings::replant);
    toggle("ranch", "settings.ranch", "Auto collect ranch", &Settings::ranch);
    toggle("collect", "settings.collect", "Auto collect home rewards", &Settings::collect);
    entries.push_back({"farm-now", "action.farm", "Water, harvest and replant", {}, {},
        [&c] { c.farmRequested.store(true); }});
    entries.push_back({"collect-now", "action.collect", "Collect home rewards", {}, {},
        [&c] { c.collectRequested.store(true); }});
    entries.push_back({"plant-inventory", "action.inventory", "Plant the most abundant inventory seed", {}, {},
        [&c] { c.inventoryRequested.store(true); }});
    return c.hotkeys.Bind(host, c.text, std::move(entries));
}

void Failure(Context& c, std::string_view detail) noexcept {
    try {
        {
            std::scoped_lock lock(c.mutex);
            c.reading = {};
            c.reading.failed = true;
        }
        if (detail != c.lastError) {
            c.lastError = detail;
            const auto message = std::string("HomeAutomation: ") + c.lastError;
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
        }
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL GameWork(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        Require(api != nullptr, "The IL2CPP invocation API is unavailable");
        cabbird::plugins::native::Runtime runtime(*api, &c.metadata);
        Settings settings;
        { std::scoped_lock lock(c.mutex); settings = c.effective; }
        const bool collect = c.collectRequested.exchange(false);
        const bool farm = c.farmRequested.exchange(false);
        const bool inventory = c.inventoryRequested.exchange(false);
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const auto reading = cabbird::plugins::home::Tick(runtime, c.native, settings,
            static_cast<std::uint64_t>(now), farm, collect, inventory, c.visible.load());
        c.initialized = c.native.owner != 0;
        c.lastError.clear();
        { std::scoped_lock lock(c.mutex); c.reading = reading; }
        return Ok();
    } catch (const std::exception& e) {
        Failure(c, e.what());
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        Failure(c, "Home action failed");
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!c.running.load()) return;
        c.mill.Update(c.il2cpp);
        c.production.Update(c.il2cpp);
        CabbirdWindowStateV1 state{sizeof(state)};
        if (c.windows->state && Succeeded(c.windows->state(c.windows->user, c.window, &state)) && !state.open) {
            c.visible.store(false);
            c.hotkeys.CancelCapture();
        }
        { std::scoped_lock lock(c.mutex); c.effective = c.settings; }
        c.hotkeys.Update();
        bool active;
        { std::scoped_lock lock(c.mutex); active = c.effective.Active(); }
        if (!active && !c.visible.load() && !c.collectRequested.load() && !c.farmRequested.load() && !c.inventoryRequested.load()) return;
        const auto now = std::chrono::steady_clock::now();
        if (now < c.next) return;
        c.next = now + std::chrono::milliseconds(400);
        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, GameWork, &c));
    } catch (...) { Failure(c, "Home update failed"); }
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
        if (!c.hotkeys.ReleaseHolds()) return Status(CABBIRD_STATUS_V1_FAILED);
        c.collectRequested.store(false); c.farmRequested.store(false); c.inventoryRequested.store(false);
        c.native.Clear();
        c.mill.Cleanup();
        c.production.Cleanup();
        c.initialized = false;
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!ui || ui->struct_size < sizeof(*ui) || !ui->checkbox || !ui->button_enabled || !ui->text) return;
        const WindowFrame frame(c.windows, c.window);
        c.visible.store(static_cast<bool>(frame));
        if (!frame) { c.hotkeys.CancelCapture(); return; }
        c.hotkeys.DrawTabbed(ui, c.text.Text("tab.features", "Features"), [&] {
            Settings settings;
            Reading reading;
            { std::scoped_lock lock(c.mutex); settings = c.settings; reading = c.reading; }
            const auto toggle = [&](const char* key, const char* fallback, bool Settings::* member) {
                std::int32_t selected = settings.*member;
                if (ui->checkbox(ui->user, StringView(c.text.Text(key, fallback)), &selected)) {
                    SetToggle(c, member, selected != 0, false);
                }
            };
            toggle("settings.water", "Auto water", &Settings::water);
            toggle("settings.harvest", "Auto harvest", &Settings::harvest);
            toggle("settings.replant", "Auto replant", &Settings::replant);
            toggle("settings.ranch", "Auto collect ranch", &Settings::ranch);
            toggle("settings.collect", "Auto collect home rewards", &Settings::collect);
            const auto saveSeeds = [&] {
                std::scoped_lock lock(c.mutex);
                c.settings.seedMode = settings.seedMode;
                c.settings.seedItem = settings.seedItem;
                c.config.Queue(Json(c.settings));
            };
            const char* modeKeys[]{"farm.seed.previous", "farm.seed.selected", "farm.seed.stock"};
            const char* modeLabels[]{"Previous crop", "Choose seed", "Most abundant seed"};
            for (int mode{}; mode < 3; ++mode) {
                const auto label = c.text.Text(modeKeys[mode], modeLabels[mode]);
                bool clicked{};
                if (ui->button_selected) clicked = ui->button_selected(ui->user, StringView(label), 0, 0, settings.seedMode == mode, 1) != 0;
                else clicked = ui->button_enabled(ui->user, StringView((settings.seedMode == mode ? "> " : "") + label), 0, 0, 1) != 0;
                if (clicked) { settings.seedMode = mode; saveSeeds(); }
            }
            if (settings.seedMode == 1) {
                bool selectedFound{};
                for (const auto& seed : reading.seeds) {
                    const auto count = std::to_string(seed.count);
                    const auto name = seed.name.empty() ? std::to_string(seed.item) : seed.name;
                    const std::string_view args[]{name, count};
                    const auto label = c.text.Format("farm.seed.choice", "{0} / stock {1}", args) + "##seed-" + std::to_string(seed.item);
                    selectedFound = selectedFound || settings.seedItem == seed.item;
                    if (ui->button_enabled(ui->user, StringView((settings.seedItem == seed.item ? "> " : "") + label), 0, 0, 1)) {
                        settings.seedItem = seed.item; saveSeeds();
                    }
                }
                if (!selectedFound) ui->text(ui->user, StringView(c.text.Text("farm.seed.missing", "Choose an in-stock seed before planting")));
            }
            if (ui->button_enabled(ui->user, StringView(c.text.Text("action.farm", "Water, harvest and replant")), 0, 0, reading.valid))
                c.farmRequested.store(true);
            if (ui->button_enabled(ui->user, StringView(c.text.Text("action.collect", "Collect home rewards")), 0, 0, reading.valid))
                c.collectRequested.store(true);
            if (ui->button_enabled(ui->user, StringView(c.text.Text("action.inventory", "Plant the most abundant inventory seed")), 0, 0, reading.valid))
                c.inventoryRequested.store(true);
            if (reading.valid) {
                std::array<std::string, 4> counts;
                std::array<std::string_view, 4> countArguments;
                for (std::size_t i{}; i < counts.size(); ++i) {
                    counts[i] = std::to_string(reading.crops[i]);
                    countArguments[i] = counts[i];
                }
                ui->text(ui->user, StringView(c.text.Format("farm.counts",
                    "Growing {0} / Dry {1} / Ready {2} / Empty {3}", countArguments)));
                const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                const auto countdown = [&](std::uint64_t finish) {
                    const auto remaining = finish > static_cast<std::uint64_t>(now) ? finish - now : 0;
                    char display[48]{};
                    std::snprintf(display, sizeof(display), "%llu:%02llu:%02llu", remaining / 3600,
                        (remaining / 60) % 60, remaining % 60);
                    return std::string(display);
                };
                if (reading.nextCrop) {
                    const auto time = countdown(reading.nextCrop);
                    const std::string_view argument[]{time};
                    ui->text(ui->user, StringView(c.text.Format("farm.next", "Next crop: {0}", argument)));
                }
                if (reading.ranchDrops || reading.eggs) {
                    const auto drops = std::to_string(reading.ranchDrops), eggs = std::to_string(reading.eggs);
                    const std::string_view arguments[]{drops, eggs};
                    ui->text(ui->user, StringView(c.text.Format("ranch.counts", "Ranch drops {0} / Eggs {1}", arguments)));
                }
                for (const auto& product : reading.production) {
                    const auto amount = std::to_string(product.amount), total = std::to_string(product.total);
                    const auto status = product.claimable || (product.finish && product.finish <= static_cast<std::uint64_t>(now))
                        ? c.text.Text("production.claimable", "Ready to collect") : product.finish
                        ? countdown(product.finish) : c.text.Text("production.active", "Producing");
                    const std::string_view arguments[]{product.name, amount, total, status};
                    ui->text(ui->user, StringView(c.text.Format("production.row", "{0} / {1} of {2} / {3}", arguments)));
                }
            }
            if (reading.failed) ui->text(ui->user,
                StringView(c.text.Text("action.failed", "Cannot run home actions; check the log")));
        }, c.text.Text("craft.title", "Production"), [&] {
            if (!ui->begin_tab_bar(ui->user, StringView("home-production"), 0)) return;
            const auto productionFlags = c.production.ConsumeProductionSelectionRequest()
                ? static_cast<std::uint32_t>(CABBIRD_UI_TAB_ITEM_V1_SET_SELECTED)
                : static_cast<std::uint32_t>(CABBIRD_UI_TAB_ITEM_V1_NONE);
            if (ui->begin_tab_item(ui->user, StringView(c.text.Text("craft.buildings", "Production")), nullptr, productionFlags, 1)) {
                c.production.Draw(ui);
                ui->end_tab_item(ui->user);
            }
            if (ui->begin_tab_item(ui->user, StringView(c.text.Text("orders.title", "Home orders")), nullptr, 0, 1)) {
                c.production.DrawOrders(ui);
                ui->end_tab_item(ui->user);
            }
            if (ui->begin_tab_item(ui->user, StringView(c.text.Text("mill.title", "Stone mill")), nullptr, 0, 1)) {
                c.mill.Draw(ui);
                ui->end_tab_item(ui->user);
            }
            ui->end_tab_bar(ui->user);
        });
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        const auto invocation = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        c->il2cpp = invocation && invocation.get()->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? invocation.get() : nullptr;
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->core || !c->core->log || !c->il2cpp || !c->il2cpp->with_runtime_v2 ||
            !c->windows || !c->windows->register_window || !c->windows->release_window ||
            !c->windows->begin || !c->windows->end || !c->lifecycle ||
            !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto boolean = Json{{"type", "boolean"}};
        auto schema = ObjectSchema({
            {"water", boolean}, {"harvest", boolean}, {"replant", boolean},
            {"ranch", boolean}, {"collect", boolean},
            {"seedMode", {{"type", "integer"}, {"minimum", 0}, {"maximum", 2}}},
            {"seedItem", {{"type", "integer"}, {"minimum", 0}, {"maximum", INT32_MAX}}}});
        schema["required"] = Json::array({"water", "harvest", "replant", "ranch", "collect"});
        auto configured = c->config.Bind(host, "home-automation-settings", schema);
        if (!Succeeded(configured)) return configured;
        try { if (const auto saved = c->config.Read()) c->settings = saved->get<Settings>(); }
        catch (...) { c->core->log(c->core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            StringView("HomeAutomation: invalid saved settings; using defaults")); }
        c->effective = c->settings;
        configured = c->mill.Bind(host, c->text, c->core);
        if (!Succeeded(configured)) return configured;
        configured = c->production.Bind(host, c->text, c->core);
        if (!Succeeded(configured)) return configured;
        configured = BindHotkeys(*c, host);
        if (!Succeeded(configured)) return configured;
        configured = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(configured)) return configured;
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "Home Automation");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("home-automation");
        spec.title = StringView(title);
        spec.initial_width = 480; spec.initial_height = 520;
        spec.minimum_width = 100; spec.minimum_height = 100;
        spec.maximum_width = 8192; spec.maximum_height = 8192; spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (Succeeded(status)) c.running.store(true);
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
        const bool hotkeysSaved = c.hotkeys.Stop();
        const bool saved = c.config.Stop();
        const bool millSaved = c.mill.Stop();
        const bool productionSaved = c.production.Stop();
        if (c.initialized || !hotkeysSaved || !saved || !millSaved || !productionSaved) return Status(CABBIRD_STATUS_V1_FAILED);
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
            c.cleanup = {};
        }
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
            c.window = {};
        }
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* raw) noexcept { try { delete static_cast<Context*>(raw); } catch (...) {} }
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor) ||
        descriptor->api_major != CABBIRD_PLUGIN_API_V1_MAJOR) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("cabbird.home-automation"), StringView("Home Automation"),
        StringView("Cabbird / Sakuya"), StringView("1.3.0+local.plans.1"), Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
