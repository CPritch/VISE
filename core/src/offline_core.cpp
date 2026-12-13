#include <vise/offline_core.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace vise::offline {

namespace {

void log_fault_message(Core::LogSink sink, void* log_context, std::string_view prefix,
                       const vise::core::FaultReport& report) noexcept
{
    if (!sink)
        return;

    try {
        const std::string formatted = vise::core::format_fault_report(report);
        std::string message;
        message.reserve(prefix.size() + formatted.size());
        message.append(prefix);
        message.append(formatted);
        sink(log_context, VISE_LOG_ERROR, {message.data(), message.size()});
        return;
    } catch (...) {
    }

    std::array<char, 512> fallback{};
    std::size_t pos = 0u;
    const std::size_t max_prefix =
        prefix.size() < fallback.size() ? prefix.size() : fallback.size();
    if (max_prefix > 0u) {
        std::copy_n(prefix.data(), max_prefix, fallback.data());
        pos = max_prefix;
    }
    if (pos < fallback.size()) {
        pos += vise::core::format_fault_report_into(
            report, fallback.data() + pos, fallback.size() - pos);
    }
    sink(log_context, VISE_LOG_ERROR, {fallback.data(), pos});
}

struct StartInvokeContext {
    vise_plugin_entry_fn entry;
    const vise_host_api_v1* api;
    vise_plugin_info_v1* info;
    vise_status_t status;
};

void invoke_start_thunk(void* user)
{
    auto& ctx = *static_cast<StartInvokeContext*>(user);
    ctx.status = ctx.entry(ctx.api, ctx.info);
}

struct TickInvokeContext {
    vise_tick_fn callback;
    void* user;
    double dt_seconds;
};

void invoke_tick_thunk(void* user)
{
    const auto& ctx = *static_cast<const TickInvokeContext*>(user);
    ctx.callback(ctx.user, ctx.dt_seconds);
}

struct UiInvokeContext {
    vise_ui_fn callback;
    void* user;
};

void invoke_ui_thunk(void* user)
{
    const auto& ctx = *static_cast<const UiInvokeContext*>(user);
    ctx.callback(ctx.user);
}

struct ShutdownInvokeContext {
    vise_plugin_shutdown_fn shutdown;
    const vise_host_api_v1* api;
};

void invoke_shutdown_thunk(void* user)
{
    const auto& ctx = *static_cast<const ShutdownInvokeContext*>(user);
    ctx.shutdown(ctx.api);
}

} // namespace

Core::Core(LogSink sink, void* log_context, bool enable_overlay) noexcept
    : sink_(sink), log_context_(log_context), overlay_enabled_(enable_overlay)
{
}

bool Core::overlay_enabled() const noexcept
{
    return overlay_enabled_;
}

std::size_t Core::ui_count() const noexcept
{
    return ui_count_;
}

void Core::set_native_registry(const vise::core::NativeRegistry* registry) noexcept
{
    native_registry_ = registry;
}

bool Core::natives_enabled() const noexcept
{
    return native_registry_ != nullptr;
}

void Core::set_player_input(vise::core::PlayerInputService* service) noexcept
{
    player_input_ = service;
}

void Core::set_split_view(vise::core::SplitViewService* service) noexcept
{
    split_view_ = service;
}

bool Core::player_input_enabled() const noexcept
{
    return player_input_ != nullptr;
}

void Core::set_menu_open(bool open) noexcept
{
    menu_open_.store(open, std::memory_order_release);
}

bool Core::menu_open() const noexcept
{
    return menu_open_.load(std::memory_order_acquire);
}

void Core::set_target_image(uint64_t base_address, uint64_t image_size, uint32_t coff_timestamp,
                            std::string_view build) noexcept
{
    has_target_image_.store(false, std::memory_order_release);
    target_base_address_ = base_address;
    target_image_size_ = image_size;
    target_coff_timestamp_ = coff_timestamp;
    const std::size_t copy_len =
        build.size() < target_build_.size() ? build.size() : target_build_.size();
    target_build_.fill('\0');
    if (copy_len > 0u)
        std::memcpy(target_build_.data(), build.data(), copy_len);
    target_build_len_ = copy_len;
    has_target_image_.store(base_address != 0u && image_size != 0u, std::memory_order_release);
}

void Core::clear_target_image() noexcept
{
    has_target_image_.store(false, std::memory_order_release);
    target_base_address_ = 0u;
    target_image_size_ = 0u;
    target_coff_timestamp_ = 0u;
    target_build_.fill('\0');
    target_build_len_ = 0u;
}

bool Core::has_target_image() const noexcept
{
    return has_target_image_.load(std::memory_order_acquire);
}

Core::Slot* Core::find(vise_handle_t handle) noexcept
{
    if (handle.id == 0 || handle.id > slots_.size())
        return nullptr;

    auto& slot = slots_[handle.id - 1];
    if (!slot.owner || slot.generation != handle.generation)
        return nullptr;
    return &slot;
}

void Core::erase(Slot& slot) noexcept
{
    const auto id = static_cast<uint32_t>(&slot - slots_.data() + 1);
    const auto end = order_.begin() + count_;
    const auto position = std::find_if(order_.begin(), end,
                                       [id](vise_handle_t handle) { return handle.id == id; });
    if (position != end) {
        std::move(position + 1, end, position);
        --count_;
    }
    slot = Slot{nullptr, nullptr, nullptr, slot.generation};
}

Core::UiSlot* Core::find_ui(vise_handle_t handle) noexcept
{
    constexpr auto first_ui_id = static_cast<uint32_t>(tick_capacity + 1);
    constexpr auto last_ui_id = static_cast<uint32_t>(tick_capacity + ui_capacity);
    if (handle.id < first_ui_id || handle.id > last_ui_id)
        return nullptr;

    auto& slot = ui_slots_[handle.id - first_ui_id];
    if (!slot.owner || slot.generation != handle.generation)
        return nullptr;
    return &slot;
}

void Core::erase_ui(UiSlot& slot) noexcept
{
    const auto index = static_cast<std::size_t>(&slot - ui_slots_.data());
    const auto id = static_cast<uint32_t>(tick_capacity + 1 + index);
    const auto end = ui_order_.begin() + ui_count_;
    const auto position = std::find_if(ui_order_.begin(), end,
                                       [id](vise_handle_t handle) { return handle.id == id; });
    if (position != end) {
        std::move(position + 1, end, position);
        --ui_count_;
    }
    const auto generation = slot.generation;
    slot = UiSlot{};
    slot.generation = generation;
}

void Core::clear(Plugin& owner) noexcept
{
    for (auto& slot : slots_) {
        if (slot.owner == &owner)
            erase(slot);
    }
    for (auto& slot : ui_slots_) {
        if (slot.owner == &owner)
            erase_ui(slot);
    }
    if (player_input_)
        player_input_->release(&owner);
    if (split_view_)
        split_view_->release(&owner);
}

vise_status_t Core::add(Plugin& owner, vise_tick_fn callback, void* user,
                        vise_handle_t& handle) noexcept
{
    Slot* available = nullptr;
    for (auto& slot : slots_) {
        if (slot.owner == &owner && slot.callback == callback && slot.user == user)
            return VISE_ERR_ALREADY_REGISTERED;

        // Retire an exhausted slot instead of making an old handle valid again.
        if (!available && !slot.owner && slot.generation < std::numeric_limits<uint32_t>::max())
            available = &slot;
    }

    if (!available)
        return VISE_ERR_OUT_OF_MEMORY;

    const auto id = static_cast<uint32_t>(available - slots_.data() + 1);
    const auto generation = available->generation + 1;
    *available = Slot{&owner, callback, user, generation};
    handle = {id, generation};
    order_[count_++] = handle;
    return VISE_OK;
}

vise_status_t Core::add_ui(Plugin& owner, vise_str_view_t tab_name, vise_ui_fn callback,
                           void* user, vise_handle_t& handle) noexcept
{
    UiSlot* available = nullptr;
    for (auto& slot : ui_slots_) {
        if (slot.owner == &owner && slot.callback == callback && slot.user == user)
            return VISE_ERR_ALREADY_REGISTERED;

        // Retire an exhausted slot instead of making an old handle valid again.
        if (!available && !slot.owner && slot.generation < std::numeric_limits<uint32_t>::max())
            available = &slot;
    }

    if (!available)
        return VISE_ERR_OUT_OF_MEMORY;

    const auto index = static_cast<std::size_t>(available - ui_slots_.data());
    const auto id = static_cast<uint32_t>(tick_capacity + 1 + index);
    const auto generation = available->generation + 1;
    *available = UiSlot{};
    available->owner = &owner;
    available->callback = callback;
    available->user = user;
    available->generation = generation;
    std::copy_n(tab_name.data, tab_name.len, available->tab_name.data());
    available->tab_name_len = tab_name.len;
    handle = {id, generation};
    ui_order_[ui_count_++] = handle;
    return VISE_OK;
}

vise_status_t Core::dispatch(double dt_seconds) noexcept
{
    if (lifecycle_active_ || dispatching_)
        return VISE_ERR_UNAVAILABLE;

    dispatching_ = true;
    in_script_tick_ = true;
    const auto pending = order_;
    const auto count = count_;
    for (std::size_t i = 0; i < count; ++i) {
        if (const auto* slot = find(pending[i])) {
            auto* owner = slot->owner;
            active_callback_owner_ = owner;
            TickInvokeContext invoke_ctx{slot->callback, slot->user, dt_seconds};
            const auto report = vise::core::invoke_guarded(invoke_tick_thunk, &invoke_ctx);
            active_callback_owner_ = nullptr;
            if (report.faulted) {
                owner->last_fault_ = report;
                log_fault_message(sink_, log_context_, "plugin tick faulted: ", report);
                owner->quarantine();
            } else if (owner->state_ == Plugin::State::stop_requested) {
                in_script_tick_ = false;
                owner->stop();
                in_script_tick_ = true;
            }
        }
    }
    in_script_tick_ = false;
    dispatching_ = false;
    return VISE_OK;
}

vise_status_t Core::dispatch_ui(UiTabObserver observer, void* observer_context) noexcept
{
    if (!overlay_enabled_)
        return VISE_ERR_NOT_SUPPORTED;
    if (lifecycle_active_ || dispatching_)
        return VISE_ERR_UNAVAILABLE;

    dispatching_ = true;
    const auto pending = ui_order_;
    const auto count = ui_count_;
    for (std::size_t i = 0; i < count; ++i) {
        if (const auto* slot = find_ui(pending[i])) {
            auto* owner = slot->owner;
            active_callback_owner_ = owner;
            if (observer)
                observer(observer_context, {slot->tab_name.data(), slot->tab_name_len});
            UiInvokeContext invoke_ctx{slot->callback, slot->user};
            const auto report = vise::core::invoke_guarded(invoke_ui_thunk, &invoke_ctx);
            active_callback_owner_ = nullptr;
            if (report.faulted) {
                owner->last_fault_ = report;
                log_fault_message(sink_, log_context_, "plugin ui faulted: ", report);
                owner->quarantine();
            } else if (owner->state_ == Plugin::State::stop_requested) {
                owner->stop();
            }
        }
    }
    dispatching_ = false;
    return VISE_OK;
}

void Core::log(vise_log_level_t level, std::string_view message) const noexcept
{
    if (sink_)
        sink_(log_context_, level, {message.data(), message.size()});
}

Core::Plugin::Plugin(Core& core) noexcept
    : core_(core),
      api_{sizeof(vise_host_api_v1), VISE_ABI_MAJOR, VISE_ABI_MINOR, this,
           log, register_tick, unregister_tick, query, register_ui, unregister_ui,
           invoke_native, invoke_interface, resolve_native_name,
           is_menu_open, target_image, input_assign_pad, input_route_ped,
           view_split, view_set_camera}
{
}

Core::Plugin::~Plugin()
{
    stop();
}

vise_status_t Core::Plugin::start(vise_plugin_entry_fn entry,
                                  vise_plugin_shutdown_fn shutdown) noexcept
{
    const auto record_failure = [this](StartFailure failure, vise_status_t status) noexcept {
        start_diagnostic_ = StartDiagnostic{};
        start_diagnostic_.failure = failure;
        start_diagnostic_.status = status;
        start_diagnostic_.host_abi_major = api_.abi_major;
        start_diagnostic_.host_abi_minor = api_.abi_minor;
        return status;
    };

    if (!entry)
        return record_failure(StartFailure::missing_entry, VISE_ERR_INVALID_ARG);
    if (state_ != State::stopped)
        return record_failure(StartFailure::already_started, VISE_ERR_ALREADY_REGISTERED);
    if (core_.lifecycle_active_ || core_.dispatching_)
        return record_failure(StartFailure::host_busy, VISE_ERR_UNAVAILABLE);

    state_ = State::starting;
    core_.lifecycle_active_ = true;
    info_ = {};
    last_fault_ = {};
    StartInvokeContext invoke_ctx{entry, &api_, &info_, VISE_ERR_INTERNAL};
    const auto fault_report = vise::core::invoke_guarded(invoke_start_thunk, &invoke_ctx);
    if (fault_report.faulted) {
        last_fault_ = fault_report;
        StartDiagnostic diagnostic{};
        diagnostic.failure = StartFailure::plugin_faulted;
        diagnostic.status = VISE_ERR_INTERNAL;
        diagnostic.host_abi_major = api_.abi_major;
        diagnostic.host_abi_minor = api_.abi_minor;
        diagnostic.fault = fault_report;
        start_diagnostic_ = diagnostic;
        log_fault_message(core_.sink_, core_.log_context_, "plugin init faulted: ", fault_report);
        finish(nullptr);
        core_.lifecycle_active_ = false;
        return VISE_ERR_INTERNAL;
    }
    const auto status = invoke_ctx.status;

    constexpr auto abi_header_size =
        static_cast<uint32_t>(offsetof(vise_plugin_info_v1, name));
    StartDiagnostic diagnostic{};
    diagnostic.host_abi_major = api_.abi_major;
    diagnostic.host_abi_minor = api_.abi_minor;
    diagnostic.reported_info_size = info_.size;
    if (info_.size >= abi_header_size) {
        diagnostic.has_reported_abi = true;
        diagnostic.reported_abi_major = info_.abi_major;
        diagnostic.reported_abi_minor = info_.abi_minor;
    }

    if (status != VISE_OK) {
        diagnostic.status = status;
        diagnostic.failure = status == VISE_ERR_ABI_MISMATCH
                                 ? StartFailure::plugin_rejected_host_abi
                                 : StartFailure::init_failed;
        start_diagnostic_ = diagnostic;
        finish(nullptr);
        core_.lifecycle_active_ = false;
        return status;
    }

    const auto valid_view = [](vise_str_view_t view) { return view.data || view.len == 0; };
    auto metadata_status = VISE_OK;
    if (info_.size < abi_header_size) {
        metadata_status = VISE_ERR_ABI_MISMATCH;
        diagnostic.failure = StartFailure::info_size_too_small;
    } else if (info_.abi_major != api_.abi_major) {
        metadata_status = VISE_ERR_ABI_MISMATCH;
        diagnostic.failure = StartFailure::abi_major_mismatch;
    } else if (info_.size < sizeof(info_)) {
        metadata_status = VISE_ERR_ABI_MISMATCH;
        diagnostic.failure = StartFailure::info_size_too_small;
    } else if (info_.abi_minor > api_.abi_minor) {
        metadata_status = VISE_ERR_ABI_MISMATCH;
        diagnostic.failure = StartFailure::abi_minor_too_new;
    } else if (!valid_view(info_.name) || !valid_view(info_.version) || !valid_view(info_.author)) {
        metadata_status = VISE_ERR_INVALID_ARG;
        diagnostic.failure = StartFailure::invalid_metadata_view;
    }
    if (metadata_status != VISE_OK) {
        diagnostic.status = metadata_status;
        start_diagnostic_ = diagnostic;
        finish(shutdown);
        core_.lifecycle_active_ = false;
        return metadata_status;
    }

    diagnostic.status = VISE_OK;
    diagnostic.failure = StartFailure::none;
    start_diagnostic_ = diagnostic;
    shutdown_ = shutdown;
    state_ = State::running;
    core_.lifecycle_active_ = false;
    return VISE_OK;
}

void Core::Plugin::stop() noexcept
{
    if (state_ != State::running && state_ != State::stop_requested)
        return;
    if (core_.active_callback_owner_ == this) {
        state_ = State::stop_requested;
        return;
    }

    const bool prior = std::exchange(core_.lifecycle_active_, true);
    finish(std::exchange(shutdown_, nullptr));
    core_.lifecycle_active_ = prior;
}

void Core::Plugin::finish(vise_plugin_shutdown_fn shutdown) noexcept
{
    state_ = State::stopping;
    if (shutdown) {
        ShutdownInvokeContext invoke_ctx{shutdown, &api_};
        const auto report = vise::core::invoke_guarded(invoke_shutdown_thunk, &invoke_ctx);
        if (report.faulted) {
            last_fault_ = report;
            log_fault_message(core_.sink_, core_.log_context_, "plugin shutdown faulted: ", report);
        }
    }
    core_.clear(*this);
    info_ = {};
    state_ = State::stopped;
}

void Core::Plugin::quarantine() noexcept
{
    if (state_ == State::stopped)
        return;

    shutdown_ = nullptr;
    const bool prior = std::exchange(core_.lifecycle_active_, true);
    finish(nullptr);
    core_.lifecycle_active_ = prior;
}

const vise_plugin_info_v1* Core::Plugin::info() const noexcept
{
    return state_ == State::running ? &info_ : nullptr;
}

const Core::StartDiagnostic& Core::Plugin::start_diagnostic() const noexcept
{
    return start_diagnostic_;
}

const vise::core::FaultReport& Core::Plugin::last_fault() const noexcept
{
    return last_fault_;
}

bool Core::Plugin::faulted() const noexcept
{
    return last_fault_.faulted;
}

void VISE_CALL Core::Plugin::log(void* ctx, vise_log_level_t level, vise_str_view_t message) noexcept
{
    if (!ctx)
        return;
    if (!message.data)
        message.len = 0u;
    const auto& plugin = *static_cast<Plugin*>(ctx);
    if (plugin.state_ != State::stopped && plugin.core_.sink_)
        plugin.core_.sink_(plugin.core_.log_context_, level, message);
}

vise_status_t VISE_CALL Core::Plugin::register_tick(void* ctx, vise_tick_fn callback, void* user,
                                                    vise_handle_t* out) noexcept
{
    if (!out)
        return VISE_ERR_INVALID_ARG;
    *out = {};
    if (!ctx || !callback)
        return VISE_ERR_INVALID_ARG;

    auto& plugin = *static_cast<Plugin*>(ctx);
    if (plugin.state_ != State::starting && plugin.state_ != State::running)
        return VISE_ERR_UNAVAILABLE;
    return plugin.core_.add(plugin, callback, user, *out);
}

vise_status_t VISE_CALL Core::Plugin::unregister_tick(void* ctx, vise_handle_t handle) noexcept
{
    if (!ctx)
        return VISE_ERR_INVALID_ARG;
    auto& plugin = *static_cast<Plugin*>(ctx);
    if (plugin.state_ == State::stopped)
        return VISE_ERR_NOT_FOUND;
    auto* slot = plugin.core_.find(handle);
    if (!slot || slot->owner != &plugin)
        return VISE_ERR_NOT_FOUND;

    plugin.core_.erase(*slot);
    return VISE_OK;
}

vise_status_t VISE_CALL Core::Plugin::query(void* ctx, vise_str_view_t name, int32_t* out) noexcept
{
    if (!ctx || !out || (!name.data && name.len))
        return VISE_ERR_INVALID_ARG;
    const auto& plugin = *static_cast<Plugin*>(ctx);
    const bool active = plugin.state_ == State::starting || plugin.state_ == State::running;
    const std::string_view capability =
        name.data ? std::string_view(name.data, name.len) : std::string_view{};
    *out = active && (capability == "script_tick" ||
                      (plugin.core_.overlay_enabled_ && capability == "overlay") ||
                      (plugin.core_.native_registry_ != nullptr && capability == "natives") ||
                      (plugin.core_.has_target_image() && capability == "target_image") ||
                      (plugin.core_.player_input_ != nullptr && capability == "player_input") ||
                      (plugin.core_.split_view_ != nullptr && capability == "split_view"));
    return VISE_OK;
}

vise_status_t VISE_CALL Core::Plugin::register_ui(void* ctx, vise_str_view_t tab_name,
                                                  vise_ui_fn callback, void* user,
                                                  vise_handle_t* out) noexcept
{
    if (out)
        *out = {};
    if (!ctx)
        return VISE_ERR_INVALID_ARG;

    auto& plugin = *static_cast<Plugin*>(ctx);
    if (plugin.state_ == State::stopped)
        return VISE_ERR_UNAVAILABLE;
    if (!plugin.core_.overlay_enabled_)
        return VISE_ERR_NOT_SUPPORTED;
    if (!out || !callback || !tab_name.data || tab_name.len == 0 ||
        tab_name.len > max_ui_tab_name)
        return VISE_ERR_INVALID_ARG;
    if (plugin.state_ != State::starting && plugin.state_ != State::running)
        return VISE_ERR_UNAVAILABLE;
    return plugin.core_.add_ui(plugin, tab_name, callback, user, *out);
}

vise_status_t VISE_CALL Core::Plugin::unregister_ui(void* ctx, vise_handle_t handle) noexcept
{
    if (!ctx)
        return VISE_ERR_INVALID_ARG;
    auto& plugin = *static_cast<Plugin*>(ctx);
    if (plugin.state_ == State::stopped)
        return VISE_ERR_NOT_FOUND;
    if (!plugin.core_.overlay_enabled_)
        return VISE_ERR_NOT_SUPPORTED;

    auto* slot = plugin.core_.find_ui(handle);
    if (!slot || slot->owner != &plugin)
        return VISE_ERR_NOT_FOUND;

    plugin.core_.erase_ui(*slot);
    return VISE_OK;
}

namespace {

vise_status_t validate_native_call_ctx(const vise_native_ctx_v1* call_ctx) noexcept
{
    if (!call_ctx)
        return VISE_ERR_INVALID_ARG;
    if (call_ctx->size < sizeof(vise_native_ctx_v1))
        return VISE_ERR_INVALID_ARG;
    if (call_ctx->arg_count > VISE_NATIVE_MAX_ARGS)
        return VISE_ERR_INVALID_ARG;
    if (call_ctx->flags != 0u)
        return VISE_ERR_INVALID_ARG;
    return VISE_OK;
}

} // namespace

vise_status_t VISE_CALL Core::Plugin::invoke_native(void* ctx, uint64_t native_hash,
                                                    vise_native_ctx_v1* call_ctx) noexcept
{
    if (!ctx)
        return VISE_ERR_INVALID_ARG;
    if (const auto status = validate_native_call_ctx(call_ctx); status != VISE_OK)
        return status;
    if (native_hash == 0u)
        return VISE_ERR_INVALID_ARG;

    auto& plugin = *static_cast<Plugin*>(ctx);
    if (plugin.state_ != State::running || !plugin.core_.in_script_tick_ ||
        !plugin.core_.native_registry_) {
        return VISE_ERR_UNAVAILABLE;
    }

    vise::core::NativeCallContext internal{};
    internal.arg_count = call_ctx->arg_count;
    for (uint32_t i = 0; i < call_ctx->arg_count; ++i)
        internal.args[i] = call_ctx->args[i];

    const vise_status_t status = plugin.core_.native_registry_->invoke(native_hash, internal);
    call_ctx->return_count =
        internal.return_count <= VISE_NATIVE_MAX_RETURNS ? internal.return_count : VISE_NATIVE_MAX_RETURNS;
    for (uint32_t i = 0; i < call_ctx->return_count; ++i)
        call_ctx->returns[i] = internal.returns[i];
    for (uint32_t i = call_ctx->return_count; i < VISE_NATIVE_MAX_RETURNS; ++i)
        call_ctx->returns[i] = 0u;
    return status;
}

vise_status_t VISE_CALL Core::Plugin::invoke_interface(void* ctx, uint32_t type_id,
                                                       uint32_t method_slot,
                                                       vise_native_ctx_v1* call_ctx) noexcept
{
    if (!ctx)
        return VISE_ERR_INVALID_ARG;
    if (const auto status = validate_native_call_ctx(call_ctx); status != VISE_OK)
        return status;
    if (type_id == 0u)
        return VISE_ERR_INVALID_ARG;

    auto& plugin = *static_cast<Plugin*>(ctx);
    if (plugin.state_ != State::running || !plugin.core_.in_script_tick_ ||
        !plugin.core_.native_registry_) {
        return VISE_ERR_UNAVAILABLE;
    }

    vise::core::NativeCallContext internal{};
    internal.arg_count = call_ctx->arg_count;
    for (uint32_t i = 0; i < call_ctx->arg_count; ++i)
        internal.args[i] = call_ctx->args[i];

    const vise_status_t status =
        plugin.core_.native_registry_->invoke_interface({type_id, method_slot}, internal);
    call_ctx->return_count =
        internal.return_count <= VISE_NATIVE_MAX_RETURNS ? internal.return_count : VISE_NATIVE_MAX_RETURNS;
    for (uint32_t i = 0; i < call_ctx->return_count; ++i)
        call_ctx->returns[i] = internal.returns[i];
    for (uint32_t i = call_ctx->return_count; i < VISE_NATIVE_MAX_RETURNS; ++i)
        call_ctx->returns[i] = 0u;
    return status;
}

vise_status_t VISE_CALL Core::Plugin::resolve_native_name(void* ctx, vise_str_view_t name,
                                                          uint64_t* out_hash) noexcept
{
    if (!out_hash)
        return VISE_ERR_INVALID_ARG;
    *out_hash = 0u;
    if (!ctx || !name.data || name.len == 0u)
        return VISE_ERR_INVALID_ARG;

    auto& plugin = *static_cast<Plugin*>(ctx);
    if ((plugin.state_ != State::starting && plugin.state_ != State::running) ||
        !plugin.core_.native_registry_) {
        return VISE_ERR_UNAVAILABLE;
    }

    const auto found =
        plugin.core_.native_registry_->find_hash_by_name(std::string_view(name.data, name.len));
    if (!found.has_value())
        return VISE_ERR_NOT_FOUND;

    *out_hash = *found;
    return VISE_OK;
}

vise_status_t VISE_CALL Core::Plugin::is_menu_open(void* ctx, int32_t* out_open) noexcept
{
    if (!out_open)
        return VISE_ERR_INVALID_ARG;
    *out_open = 0;
    if (!ctx)
        return VISE_ERR_INVALID_ARG;

    const auto& plugin = *static_cast<const Plugin*>(ctx);
    if (plugin.state_ != State::starting && plugin.state_ != State::running)
        return VISE_ERR_UNAVAILABLE;

    *out_open = plugin.core_.menu_open() ? 1 : 0;
    return VISE_OK;
}

vise_status_t VISE_CALL Core::Plugin::target_image(void* ctx,
                                                   vise_target_image_info_v1* out_info) noexcept
{
    if (!ctx || !out_info || out_info->size < sizeof(vise_target_image_info_v1))
        return VISE_ERR_INVALID_ARG;

    const auto& plugin = *static_cast<const Plugin*>(ctx);
    if ((plugin.state_ != State::starting && plugin.state_ != State::running) ||
        !plugin.core_.has_target_image()) {
        return VISE_ERR_UNAVAILABLE;
    }

    out_info->size = sizeof(vise_target_image_info_v1);
    out_info->coff_timestamp = plugin.core_.target_coff_timestamp_;
    out_info->base_address = plugin.core_.target_base_address_;
    out_info->image_size = plugin.core_.target_image_size_;
    out_info->build = {
        plugin.core_.target_build_len_ > 0u ? plugin.core_.target_build_.data() : nullptr,
        plugin.core_.target_build_len_,
    };
    return VISE_OK;
}

vise_status_t VISE_CALL Core::Plugin::input_assign_pad(void* ctx, uint32_t user_slot,
                                                       int32_t* out_assigned) noexcept
{
    if (!out_assigned)
        return VISE_ERR_INVALID_ARG;
    *out_assigned = 0;
    if (!ctx || user_slot == 0u ||
        user_slot >= vise::core::PlayerInputService::max_user_slots)
        return VISE_ERR_INVALID_ARG;

    auto& plugin = *static_cast<Plugin*>(ctx);
    if (plugin.state_ != State::running || !plugin.core_.in_script_tick_ ||
        !plugin.core_.player_input_)
        return VISE_ERR_UNAVAILABLE;
    return plugin.core_.player_input_->assign_pad(user_slot, *out_assigned);
}

vise_status_t VISE_CALL Core::Plugin::input_route_ped(void* ctx, const vise_entity_handle_v1* ped,
                                                      uint32_t user_slot) noexcept
{
    if (!ctx || !ped || (ped->lo == 0u && ped->hi == 0u) ||
        user_slot >= vise::core::PlayerInputService::max_user_slots)
        return VISE_ERR_INVALID_ARG;

    auto& plugin = *static_cast<Plugin*>(ctx);
    if (plugin.state_ != State::running || !plugin.core_.in_script_tick_ ||
        !plugin.core_.player_input_)
        return VISE_ERR_UNAVAILABLE;
    return plugin.core_.player_input_->route_ped(&plugin, *ped, user_slot);
}

vise_status_t VISE_CALL Core::Plugin::view_split(void* ctx, int32_t on) noexcept
{
    if (!ctx)
        return VISE_ERR_INVALID_ARG;
    auto& plugin = *static_cast<Plugin*>(ctx);
    if (plugin.state_ != State::running || !plugin.core_.in_script_tick_ || !plugin.core_.split_view_)
        return VISE_ERR_UNAVAILABLE;
    return plugin.core_.split_view_->set_split(&plugin, on != 0);
}

vise_status_t VISE_CALL Core::Plugin::view_set_camera(void* ctx, uint32_t view,
                                                      const vise_view_camera_v1* camera) noexcept
{
    if (!ctx || view != 1u || (camera && camera->size < sizeof(vise_view_camera_v1)))
        return VISE_ERR_INVALID_ARG;
    auto& plugin = *static_cast<Plugin*>(ctx);
    if (plugin.state_ != State::running || !plugin.core_.in_script_tick_ || !plugin.core_.split_view_)
        return VISE_ERR_UNAVAILABLE;
    return plugin.core_.split_view_->set_camera(&plugin, view, camera);
}

} // namespace vise::offline
