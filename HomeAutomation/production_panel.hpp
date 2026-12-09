#pragma once

#include "production_native.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/localization.hpp"

#include <array>
#include <mutex>

namespace cabbird::plugins::production {
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Selection, building, recipe, units, choices)
struct Settings {
    Selection selected;
    bool autoCollect{};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, selected, autoCollect)

class Panel final {
    enum class Kind { Refresh, RefreshOrders, Start, Collect, FinishOrder, EndWait };
    struct Command { Kind kind{}; Settings settings; std::uint32_t owner{}, orderGuid{}; bool force{}; };
    struct Shared {
        std::vector<Building> buildings;
        OrderBoard orderBoard;
        std::uint32_t owner{}, pendingSaleGuid{};
        bool pending{}, unknown{}, saleUnknown{};
        std::string message, saleMessage, error;
        std::uint64_t version{};
    };
public:
    bool ConsumeProductionSelectionRequest() {
        const bool requested = selectProductionTab_;
        selectProductionTab_ = false;
        return requested;
    }
    CabbirdStatusV1 Bind(const CabbirdHostApiV1* host, const sdk::Localizer& text, const CabbirdCoreServiceV1* core) {
        text_ = &text;
        core_ = core;
        const auto integer = [](int low, int high) { return Json{{"type", "integer"}, {"minimum", low}, {"maximum", high}}; };
        const auto selected = ObjectSchema({{"building", integer(0, INT32_MAX)}, {"recipe", integer(0, INT32_MAX)},
            {"units", integer(1, 100000)}, {"choices", {{"type", "array"}, {"maxItems", 16}, {"items", integer(1, INT32_MAX)}}}});
        const auto status = config_.Bind(host, "home-automation-production", ObjectSchema({
            {"selected", selected}, {"autoCollect", {{"type", "boolean"}}}}));
        if (!Succeeded(status)) return status;
        try { if (const auto json = config_.Read()) { auto saved = json->get<Settings>(); if (Valid(saved)) settings_ = std::move(saved); } }
        catch (...) { Log("Invalid production settings; using defaults"); }
        run_ = settings_;
        return sdk::Ok();
    }
    // Game domain. The inbox, not Render, owns all game calls.
    void Update(const CabbirdIl2CppServiceV2* il2cpp) {
        {
            std::scoped_lock lock(mutex_);
            work_.insert(work_.end(), inbox_.begin(), inbox_.end());
            inbox_.clear();
        }
        const auto now = Clock::now();
        if (work_.empty() && !(native_.PendingOrder() || pendingSaleGuid_ || run_.autoCollect || orderRefreshPending_)) return;
        if (work_.empty() && now < next_) return;
        static_cast<void>(il2cpp->with_runtime_v2(il2cpp->user, Work, this));
        std::scoped_lock lock(mutex_);
        status_ = local_;
    }
    void Cleanup() {
        native_.Reset();
        work_.clear();
        owner_ = 0;
        pendingSaleGuid_ = 0;
        orderRefreshPending_ = false;
        collected_.clear();
        run_ = {};
        local_ = {};
        ++local_.version;
        std::scoped_lock lock(mutex_);
        inbox_.clear();
        status_ = local_;
    }
    bool Stop() { return config_.Stop(); }
    void Draw(const CabbirdUiServiceV1* ui) { DrawPage(ui, false); }
    void DrawOrders(const CabbirdUiServiceV1* ui) { DrawPage(ui, true); }
    void DrawPage(const CabbirdUiServiceV1* ui, bool orders) {
        if (!ui || !ui->button_enabled || !ui->text_wrapped || !ui->input_text ||
            !ui->input_uint32 || !ui->same_line || !ui->set_next_item_width || !ui->separator ||
            !ui->begin_child || !ui->end_child || !ui->begin_table || !ui->table_next_row ||
            !ui->table_next_column || !ui->end_table || !ui->checkbox) return;
        ui_ = ui;
        {
            std::unique_lock lock(mutex_, std::try_to_lock);
            if (lock) {
                if (status_.version != shown_.version) shown_ = status_;
                inbox_.insert(inbox_.end(), outbox_.begin(), outbox_.end());
                outbox_.clear();
            }
        }
        const auto before = settings_;
        if (orders) DrawOrdersContent(); else DrawContent();
        if (settings_ != before && Valid(settings_)) config_.Queue(Json(settings_));
    }
private:
    static bool Valid(const Settings& s) {
        return s.selected.building <= INT32_MAX && s.selected.recipe >= 0 && s.selected.units >= 1 &&
            s.selected.units <= 100000 && s.selected.choices.size() <= 16 &&
            std::all_of(s.selected.choices.begin(), s.selected.choices.end(), [](int id) { return id > 0; });
    }
    std::string T(std::string_view key, std::string_view english) const { return text_->Text(key, english); }
    std::string F(std::string_view key, std::string_view english, std::initializer_list<std::string_view> args) const {
        return text_->Format(key, english, std::span<const std::string_view>(args.begin(), args.size()));
    }
    void Log(std::string_view error) const {
        if (core_ && core_->log) core_->log(core_->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, sdk::StringView("HomeAutomation: " + std::string(error)));
    }
    std::string BlockText(Block reason, const Recipe* recipe = nullptr) const {
        switch (reason) {
        case Block::Locked: return recipe && !recipe->unlock.empty() ? recipe->unlock : T("craft.locked", "Recipe locked");
        case Block::Limit: return T("craft.limit", "Production limit reached");
        case Block::Pet: return T("craft.pet", "Station a Kibo first");
        case Block::Paused: return T("craft.paused", "Work paused: check Kibo satiety");
        case Block::Queue: return T("craft.full", "No available queue slot");
        case Block::Selection: return T("craft.selection", "Choose a material for every slot");
        case Block::Material: return T("craft.short", "Not enough materials for this quantity");
        default: return {};
        }
    }
    static Building* FindBuilding(std::vector<Building>& list, std::uint32_t guid) {
        const auto found = std::find_if(list.begin(), list.end(), [&](const Building& b) { return b.guid == guid; });
        return found == list.end() ? nullptr : &*found;
    }
    void Send(Kind kind, std::uint32_t orderGuid = 0, bool force = false) {
        if (outbox_.size() >= 8) return;
        outbox_.push_back({kind, settings_, shown_.owner, orderGuid, force});
        if (kind == Kind::Start || kind == Kind::Collect || kind == Kind::FinishOrder ||
            kind == Kind::EndWait)
            awaiting_ = shown_.version;
    }
    void Read(Runtime& r) { local_.buildings = Snapshot(r); }
    static ExchangeOrder* FindExchangeOrder(std::vector<ExchangeOrder>& orders, std::uint32_t guid) {
        const auto found = std::find_if(orders.begin(), orders.end(), [&](const auto& order) { return order.guid == guid; });
        return found == orders.end() ? nullptr : &*found;
    }
    void RequestOrderBoard(Runtime& r, bool force) {
        const auto now = Clock::now();
        if (now < nextOrderRequest_) {
            local_.saleMessage = T("orders.refresh_wait", "Wait a moment before refreshing again");
            return;
        }
        if (local_.saleUnknown && !force) {
            local_.saleMessage = T("orders.refresh_required", "Refresh orders to verify the previous delivery before retrying");
            return;
        }
        auto* store = mill::Store(r);
        auto* module = Call(r, store, "get_OrderModule", OrderModule);
        const bool needs = Call(r, module, "get_OrderBoardData", OrderBoardData) && local_.orderBoard.needsRefresh;
        if (!force && !needs) return;
        if (r.Value<bool>(Call(r, module, "ShouldSkipReqExchangeOrderBoard", "System.Boolean"))) {
            local_.saleMessage = T("orders.refresh_blocked", "Orders cannot refresh right now");
            return;
        }
        Call(r, module, "ReqExchangeOrderBoard", "System.Void", {"System.Action"}, {nullptr});
        nextOrderRequest_ = now + std::chrono::seconds(5);
        orderRefreshPending_ = true;
        orderRefreshStarted_ = now;
        refreshBoardBaseline_ = local_.orderBoard.updatedAt;
        local_.saleMessage = T("orders.refreshing", "Refreshing orders");
    }
    void DeliverOrder(Runtime& r, std::uint32_t guid) {
        if (pendingSaleGuid_) return;
        auto* order = FindExchangeOrder(local_.orderBoard.orders, guid);
        if (!order) { local_.saleMessage = T("orders.missing", "Order is no longer available"); return; }
        if (!OrderCanSubmit(local_.orderBoard.valid, order->state, local_.orderBoard.unfinishedState, false, order->conditions)) {
            local_.saleMessage = order->state == local_.orderBoard.unfinishedState
                ? T("orders.need_items", "Collect the missing materials before delivery")
                : T("orders.not_open", "This order is already complete");
            return;
        }
        pendingSaleGuid_ = guid;
        saleStarted_ = Clock::now();
        local_.saleUnknown = false;
        local_.saleMessage = T("orders.submitting", "Delivering order; checking the order board");
        auto* module = Call(r, mill::Store(r), "get_OrderModule", OrderModule);
        Call(r, module, "ReqFinishOrder", "System.Void", {"System.UInt32", "System.Action", "System.Action"},
            {&guid, nullptr, nullptr});
    }
    void ConfirmSale() {
        if (!pendingSaleGuid_) return;
        if (local_.orderBoard.valid) {
            auto* order = FindExchangeOrder(local_.orderBoard.orders, pendingSaleGuid_);
            if (!order || order->state != local_.orderBoard.unfinishedState) {
                pendingSaleGuid_ = 0;
                local_.saleUnknown = false;
                local_.saleMessage = T("orders.delivered", "Order delivered");
                return;
            }
        }
        if (!local_.saleUnknown && Clock::now() - saleStarted_ >= std::chrono::seconds(10)) {
            local_.saleUnknown = true;
            local_.saleMessage = T("orders.unknown", "Delivery is not confirmed; refresh the order board before retrying");
        }
    }
    void Execute(Runtime& r, const Command& command) {
        if (!command.owner || command.owner != owner_) return;
        if (command.kind == Kind::EndWait) {
            native_.Reset();
            local_.unknown = false;
            local_.message.clear();
            return;
        }
        run_ = command.settings;
        if (command.kind == Kind::Refresh) return;
        if (command.kind == Kind::RefreshOrders) { RequestOrderBoard(r, command.force); return; }
        if (command.kind == Kind::FinishOrder) { DeliverOrder(r, command.orderGuid); return; }
        auto* building = FindBuilding(local_.buildings, command.settings.selected.building);
        if (!building) { local_.message = T("craft.missing", "Selected building is no longer available"); return; }
        if (command.kind == Kind::Start) {
            const auto reason = native_.Start(r, *building, command.settings.selected);
            local_.unknown = false;
            local_.message = reason == Block::None ? T("craft.sent", "Order sent; checking the production queue") : BlockText(reason);
        } else if (command.kind == Kind::Collect && building->ready && !native_.PendingOrder() &&
                   State::CollectionDue(collected_[building->guid], Clock::now())) {
            State::Collect(r, building->guid);
            collected_[building->guid] = Clock::now() + std::chrono::seconds(8);
            local_.message = T("craft.collect_sent", "Collection requested");
        }
    }
    static CabbirdStatusV1 CABBIRD_CALL Work(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
        auto& p = *static_cast<Panel*>(raw);
        try {
            Runtime runtime(*api, &p.metadata_);
            const auto owner = home::Owner(runtime);
            if (!owner) {
                p.work_.clear();
                p.local_.buildings.clear();
                p.local_.orderBoard = {};
                p.local_.owner = 0;
                p.pendingSaleGuid_ = 0;
                p.local_.pendingSaleGuid = 0;
                p.orderRefreshPending_ = false;
                p.local_.pending = p.native_.PendingOrder();
                p.local_.error.clear();
                ++p.local_.version;
                return sdk::Ok();
            }
            if (p.owner_ != owner) {
                // A command from the previous account cannot spend this account's items.
                if (p.owner_) p.work_.clear();
                p.native_.Reset(); p.collected_.clear(); p.pendingSaleGuid_ = 0; p.owner_ = owner;
                p.orderRefreshPending_ = false;
                const auto version = p.local_.version;
                p.local_ = {}; p.local_.owner = owner; p.local_.version = version;
                std::scoped_lock lock(p.mutex_);
                p.inbox_.clear();
            }
            native::Require(owner != 0, "Home account is not active");
            p.Read(runtime);
            const bool orderWork = p.pendingSaleGuid_ || std::any_of(p.work_.begin(), p.work_.end(), [](const Command& c) {
                return c.kind == Kind::RefreshOrders || c.kind == Kind::FinishOrder;
            });
            if (orderWork || p.orderRefreshPending_) {
                p.local_.orderBoard = SnapshotOrders(runtime);
                p.ConfirmSale();
                if (p.orderRefreshPending_ && p.local_.orderBoard.updatedAt > p.refreshBoardBaseline_) {
                    p.orderRefreshPending_ = false;
                    if (p.pendingSaleGuid_ && p.local_.saleUnknown) {
                        p.pendingSaleGuid_ = 0;
                        p.local_.saleUnknown = false;
                        p.local_.saleMessage = p.T("orders.not_delivered", "Order remains open; review materials before submitting again");
                    }
                } else if (p.orderRefreshPending_ && Clock::now() - p.orderRefreshStarted_ >= std::chrono::seconds(10)) {
                    p.orderRefreshPending_ = false;
                    p.local_.saleMessage = p.T("orders.refresh_unconfirmed", "Order board refresh is not confirmed yet");
                }
            }
            p.local_.pendingSaleGuid = p.pendingSaleGuid_;
            const auto confirmation = p.native_.Confirm(p.local_.buildings, Clock::now());
            if (confirmation == State::Confirmation::Confirmed) {
                p.local_.message = p.T("craft.confirmed", "Order confirmed in the production queue");
                p.local_.unknown = false;
            } else if (confirmation == State::Confirmation::Unknown) {
                p.local_.message = p.T("craft.unknown", "Order not confirmed: check the game queue before ending the wait");
                p.local_.unknown = true;
            }
            // Commands remain sequential; a start cannot be sent twice before its queue appears.
            for (const auto& command : p.work_) p.Execute(runtime, command);
            const auto now = Clock::now();
            if (p.run_.autoCollect && !p.native_.PendingOrder())
                for (const auto& building : p.local_.buildings)
                    if (building.ready && State::CollectionDue(p.collected_[building.guid], now)) {
                        State::Collect(runtime, building.guid);
                        p.collected_[building.guid] = now + std::chrono::seconds(8);
                    }
            p.local_.error.clear();
        } catch (const std::exception& error) {
            if (p.local_.error != error.what()) p.Log(error.what());
            p.local_.error = error.what();
        } catch (...) { p.local_.error = "Production action failed"; }
        p.work_.clear();
        p.local_.pendingSaleGuid = p.pendingSaleGuid_;
        p.local_.pending = p.native_.PendingOrder();
        p.next_ = Clock::now() + std::chrono::seconds(2);
        ++p.local_.version;
        return sdk::Ok();
    }
    void Text(const std::string& text) { ui_->text_wrapped(ui_->user, sdk::StringView(text)); }
    void Heading(const std::string& text) { Text("▰  " + text); }
    bool Button(const std::string& label, bool enabled = true) {
        return ui_->button_enabled(ui_->user, sdk::StringView(label), 0, 0, enabled) != 0;
    }
    void SameLine() { ui_->same_line(ui_->user, 0, -1); }
    bool BeginSection(std::string_view id) {
        const bool visible = ui_->begin_child(ui_->user, sdk::StringView(id), 0, 0,
            CABBIRD_UI_CHILD_V1_AUTO_RESIZE_Y) != 0;
        if (!visible) ui_->end_child(ui_->user);
        return visible;
    }
    void EndSection() { ui_->end_child(ui_->user); }
    bool Column() { return ui_->table_next_column(ui_->user) != 0; }
    bool Select(const std::string& label, bool selected) {
        return ui_->button_selected ? ui_->button_selected(ui_->user, sdk::StringView(label), 0, 0, selected, 1) != 0 : Button((selected ? "> " : "") + label);
    }
    std::string MaterialText(const std::vector<Material>& materials, int units) const {
        std::string result;
        for (const auto& m : materials) {
            if (!result.empty()) result += " / ";
            result += F("craft.material", "{0}: {1}/{2}", {m.name.empty() ? std::to_string(m.id) : m.name,
                std::to_string(m.have), std::to_string(static_cast<std::int64_t>(m.per) * units)});
        }
        return result;
    }
    void DrawContent() {
        const auto now = Clock::now();
        if (!shown_.owner) {
            if (now >= refresh_) { refresh_ = now + std::chrono::seconds(3); Send(Kind::Refresh); }
            Text(T("craft.home_unavailable", "Home account is not active"));
            return;
        }
        Heading(T("craft.section.building", "Choose a station"));
        if (Button(T("craft.refresh", "Refresh"))) { refresh_ = now + std::chrono::seconds(3); Send(Kind::Refresh); }
        SameLine();
        int automatic = settings_.autoCollect;
        if (ui_->checkbox(ui_->user, sdk::StringView(T("craft.auto_collect", "Auto collect")), &automatic)) {
            settings_.autoCollect = automatic != 0;
            Send(Kind::Refresh);
        }
        if (awaiting_ && *awaiting_ != shown_.version) awaiting_.reset();
        const bool busy = awaiting_.has_value() || shown_.pending;
        if (!shown_.error.empty()) Text(F("craft.error", "Error: {0}", {shown_.error}));
        if (!shown_.message.empty()) Text(shown_.message);
        if (shown_.unknown && Button(T("craft.end_wait", "End confirmation wait"), !awaiting_)) Send(Kind::EndWait);
        if (shown_.buildings.empty()) { Text(T("craft.no_building", "Build a furnace or workbench first")); return; }
        auto& selected = settings_.selected;
        auto* building = FindBuilding(shown_.buildings, selected.building);
        if (!building) { selected = {shown_.buildings.front().guid, 0, 1, {}}; building = &shown_.buildings.front(); }
        int buildingIndex{};
        for (const auto& entry : shown_.buildings) {
            const auto caption = F("craft.building_choice", "{0} · queue {1}/{2}",
                {entry.name, std::to_string(entry.orders.size()), std::to_string(entry.capacity)});
            const auto label = caption + "###craft-building-" + std::to_string(entry.guid);
            if (Select(label, entry.guid == selected.building)) {
                selected = {entry.guid, 0, 1, {}};
                building = FindBuilding(shown_.buildings, entry.guid);
            }
            if (++buildingIndex % 2 == 1 && buildingIndex < static_cast<int>(shown_.buildings.size())) SameLine();
        }
        ui_->separator(ui_->user);
        if (!BeginSection("craft-recipe-picker")) return;
        Heading(T("craft.section.recipe", "Choose a recipe"));
        ui_->set_next_item_width(ui_->user, -1);
        ui_->input_text(ui_->user, sdk::StringView(T("craft.search", "Search recipes")), filter_.data(), filter_.size(), 0);
        const Recipe* recipe = FindRecipe(*building, selected.recipe);
        if (!recipe && !building->recipes.empty()) {
            selected.recipe = building->recipes.front().id;
            selected.choices = DefaultChoices(building->recipes.front());
            recipe = &building->recipes.front();
        }
        if (ui_->begin_child(ui_->user, sdk::StringView("craft-recipes"), 0, 126, 0)) {
            for (const auto& item : building->recipes) {
                const auto name = item.name.empty() ? std::to_string(item.id) : item.name;
                if (filter_[0] && name.find(filter_.data()) == std::string::npos) continue;
                if (Select(name + "###craft-recipe-" + std::to_string(item.id), selected.recipe == item.id)) {
                    selected.recipe = item.id; selected.units = 1; selected.choices = DefaultChoices(item); recipe = &item;
                }
                const auto choices = item.id == selected.recipe ? selected.choices : DefaultChoices(item);
                const auto block = Reason(*building, item, choices, 1);
                SameLine();
                Text(block == Block::None
                    ? F("craft.recipe_ready", "Can make {0}", {std::to_string(Maximum(item, choices))})
                    : T("craft.recipe_blocked", "Unavailable"));
            }
        }
        EndSection();
        EndSection();
        if (!recipe) { Text(T("craft.recipe_unavailable", "No recipes available at this station")); return; }
        if (!BeginSection("craft-recipe-detail")) return;
        Heading(T("craft.section.detail", "Recipe details"));
        Text(recipe->name.empty() ? std::to_string(recipe->id) : recipe->name);
        for (std::size_t i{}; i < recipe->groups.size(); ++i) {
            Text(F("craft.slot", "Material slot {0}", {std::to_string(i + 1)}));
            if (recipe->groups[i].empty()) Text(T("craft.material_missing", "No available materials in this slot"));
            for (const auto& choice : recipe->groups[i]) {
                const auto caption = MaterialText(choice.materials, 1);
                const auto label = caption + "###craft-choice-" + std::to_string(i) + "-" + std::to_string(choice.id);
                if (Select(label, i < selected.choices.size() && selected.choices[i] == choice.id)) {
                    if (selected.choices.size() != recipe->groups.size()) selected.choices = DefaultChoices(*recipe);
                    selected.choices[i] = choice.id;
                }
            }
        }
        const auto maximum = Maximum(*recipe, selected.choices);
        std::uint32_t count = static_cast<std::uint32_t>(selected.units);
        ui_->set_next_item_width(ui_->user, 120);
        if (ui_->input_uint32(ui_->user, sdk::StringView(T("craft.quantity", "Quantity")), &count, 1, 10))
            selected.units = static_cast<int>(std::clamp<std::uint32_t>(count, 1, 100000));
        SameLine();
        if (Button(T("craft.max", "MAX"), maximum > 0)) selected.units = std::min(maximum, 100000);
        SameLine();
        Text(F("craft.maximum", "Can make {0}", {std::to_string(maximum)}));
        Heading(T("craft.section.materials", "Materials for this batch"));
        if (const auto costs = Costs(*recipe, selected.choices)) {
            if (ui_->begin_table(ui_->user, sdk::StringView("craft-material-table"), 4, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
                ui_->table_next_row(ui_->user);
                if (Column()) Text(T("craft.col.material", "Material"));
                if (Column()) Text(T("craft.col.stock", "In stock"));
                if (Column()) Text(T("craft.col.required", "Required"));
                if (Column()) Text(T("craft.col.left", "After production"));
                for (const auto& item : *costs) {
                    ui_->table_next_row(ui_->user);
                    if (Column()) Text(item.name.empty() ? std::to_string(item.id) : item.name);
                    if (Column()) Text(std::to_string(item.have));
                    const auto need = static_cast<std::int64_t>(item.per) * selected.units;
                    if (Column()) Text(std::to_string(need));
                    if (Column()) Text(std::to_string(static_cast<std::int64_t>(item.have) - need));
                }
                ui_->end_table(ui_->user);
            }
        }
        const auto reason = Reason(*building, *recipe, selected.choices, selected.units);
        if (reason != Block::None) Text(BlockText(reason, recipe));
        if (Button(T("craft.start", "Start production"), !busy && reason == Block::None)) Send(Kind::Start);
        EndSection();
        if (!BeginSection("craft-production-queue")) return;
        Heading(T("craft.section.queue", "Production queue"));
        Text(F("craft.queue", "Queue {0}/{1}", {std::to_string(building->orders.size()), std::to_string(building->capacity)}));
        if (Button(T("craft.collect", "Collect products"), building->ready && !busy)) Send(Kind::Collect);
        if (building->orders.empty()) Text(T("craft.queue_empty", "No orders in production"));
        else if (ui_->begin_table(ui_->user, sdk::StringView("craft-queue-table"), 4, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(T("craft.col.recipe", "Product"));
            if (Column()) Text(T("craft.col.remaining", "Left"));
            if (Column()) Text(T("craft.col.done", "Ready"));
            if (Column()) Text(T("craft.col.state", "Status"));
            for (const auto& order : building->orders) {
                const auto state = order.satietyPause ? T("craft.satiety", "Paused: low satiety") : order.remaining == 0
                    ? T("craft.ready", "Ready to collect") : order.seconds > 0
                    ? F("craft.time", "{0}s remaining", {std::to_string(static_cast<int>(std::ceil(order.seconds)))})
                    : T("craft.queued", "Queued");
                ui_->table_next_row(ui_->user);
                if (Column()) Text(order.name);
                if (Column()) Text(std::to_string(order.remaining));
                if (Column()) Text(std::to_string(order.done));
                if (Column()) Text(state);
            }
            ui_->end_table(ui_->user);
        }
        EndSection();
    }
    void DrawOrdersContent() {
        if (!shown_.owner) { orderFetchQueued_ = false; orderFetchOwner_ = 0; Text(T("craft.home_unavailable", "Home account is not active")); return; }
        if (orderFetchOwner_ != shown_.owner) { orderFetchOwner_ = shown_.owner; orderFetchQueued_ = false; }
        if (shown_.orderBoard.valid) orderFetchQueued_ = false;
        if (!orderFetchQueued_ && !shown_.orderBoard.valid && outbox_.size() < 8) {
            Send(Kind::RefreshOrders, 0, true);
            orderFetchQueued_ = true;
        }
        Heading(T("orders.title", "Home orders"));
        if (Button(T("orders.refresh", "Refresh orders"))) {
            Send(Kind::RefreshOrders, 0, true);
            orderFetchQueued_ = true;
        }
        SameLine();
        if (shown_.orderBoard.refreshes > 0)
            Text(F("orders.refreshes", "Refreshes {0}", {std::to_string(shown_.orderBoard.refreshes)}));
        if (!shown_.saleMessage.empty()) Text(shown_.saleMessage);
        if (!shown_.error.empty()) Text(F("craft.error", "Error: {0}", {shown_.error}));
        if (!shown_.orderBoard.valid) {
            Text(T("orders.loading", "Order board is not ready"));
            return;
        }
        int unfinished{}, finished{}, claimed{};
        for (const auto& order : shown_.orderBoard.orders) {
            if (order.state == shown_.orderBoard.unfinishedState) ++unfinished;
            else if (order.state == shown_.orderBoard.finishedState) ++finished;
            else if (order.state == shown_.orderBoard.claimedState) ++claimed;
        }
        Text(F("orders.summary", "Open {0}  ·  Complete {1}  ·  Claimed {2}",
            {std::to_string(unfinished), std::to_string(finished), std::to_string(claimed)}));
        if (shown_.orderBoard.orders.empty()) { Text(T("orders.empty", "No home orders")); return; }
        for (const auto& order : shown_.orderBoard.orders) {
            if (!BeginSection("home-order-" + std::to_string(order.guid))) continue;
            Heading(order.name);
            std::string state;
            if (order.state == shown_.orderBoard.unfinishedState)
                state = order.deliverable ? T("orders.ready", "Ready to deliver") : T("orders.need_items", "Missing required materials");
            else if (order.state == shown_.orderBoard.finishedState) state = T("orders.complete", "Delivered");
            else if (order.state == shown_.orderBoard.claimedState) state = T("orders.claimed", "Reward claimed");
            else state = T("orders.closed", "Unavailable");
            Text(state);
            if (order.reputation.id > 0)
                Text(F("orders.reputation", "Reputation: {0} × {1}",
                    {order.reputation.name.empty() ? std::to_string(order.reputation.id) : order.reputation.name,
                     std::to_string(order.reputation.per)}));
            Heading(T("orders.conditions", "Required products"));
            for (const auto& item : order.conditions) {
                const auto missing = item.have < item.per;
                const auto name = item.name.empty() ? std::to_string(item.id) : item.name;
                const auto stock = std::to_string(item.have), required = std::to_string(item.per);
                if (missing) Text(F("orders.item_short", "{0}  {1}/{2}", {name, stock, required}));
                else Text(F("orders.item_ready", "Ready {0}  {1}/{2}", {name, stock, required}));
                if (missing) {
                    const auto selection = CraftSelectionForOrder(shown_.buildings, item.id, item.per - item.have);
                    if (selection && Button(F("orders.craft_item", "Make {0}", {name}))) {
                        settings_.selected = *selection;
                        filter_.fill('\0');
                        selectProductionTab_ = true;
                    }
                }
            }
            Heading(T("orders.rewards", "Order rewards"));
            for (const auto& item : order.rewards)
                Text(F("orders.reward", "{0} × {1}",
                    {item.name.empty() ? std::to_string(item.id) : item.name, std::to_string(item.per)}));
            const bool busy = shown_.pendingSaleGuid != 0 || (awaiting_ && *awaiting_ == shown_.version);
            if (Button(T("orders.deliver", "Deliver order"), order.deliverable && !busy && !shown_.saleUnknown))
                Send(Kind::FinishOrder, order.guid);
            EndSection();
        }
    }
    const sdk::Localizer* text_{};
    const CabbirdCoreServiceV1* core_{};
    const CabbirdUiServiceV1* ui_{};
    ConfigStore config_;
    Settings settings_;
    Shared shown_, status_, local_;
    std::mutex mutex_;
    std::vector<Command> inbox_, outbox_, work_;
    std::array<char, 96> filter_{};
    std::optional<std::uint64_t> awaiting_;
    bool orderFetchQueued_{}, orderRefreshPending_{}, selectProductionTab_{};
    std::uint32_t orderFetchOwner_{}, pendingSaleGuid_{};
    double refreshBoardBaseline_{};
    Clock::time_point refresh_{}, next_{}, nextOrderRequest_{}, saleStarted_{}, orderRefreshStarted_{};
    native::Cache metadata_;
    State native_;
    Settings run_;
    std::uint32_t owner_{};
    std::map<std::uint32_t, Clock::time_point> collected_;
};
} // namespace cabbird::plugins::production
