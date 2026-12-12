#include <vise/offline_core.hpp>
#include <vise.hpp>

#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace {

using vise::offline::Core;

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #__VA_ARGS__); \
        return false; \
    } \
} while (false)

const vise_host_api_v1* first_api;
const vise_host_api_v1* second_api;

vise_status_t VISE_CALL init_first(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    first_api = host;
    return vise::fill_info(info, "first", "1", "test");
}

vise_status_t VISE_CALL init_second(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    second_api = host;
    return vise::fill_info(info, "second", "1", "test");
}

void VISE_CALL count_tick(void* user, double)
{
    if (user)
        ++*static_cast<int*>(user);
}

bool registration()
{
    Core core;
    Core::Plugin first(core);
    Core::Plugin second(core);
    CHECK(first.start(init_first) == VISE_OK);
    CHECK(second.start(init_second) == VISE_OK);
    const vise::Host api(first_api);
    const vise::Host other(second_api);

    CHECK(api.has_capability("script_tick"));
    CHECK(!api.has_capability("overlay"));
    CHECK(api.query_capability("script_tick", nullptr) == VISE_ERR_INVALID_ARG);
    CHECK(api.register_tick(count_tick, nullptr, nullptr) == VISE_ERR_INVALID_ARG);
    vise_handle_t rejected{1, 1};
    CHECK(api.register_tick(nullptr, nullptr, &rejected) == VISE_ERR_INVALID_ARG);
    CHECK(rejected.id == 0 && rejected.generation == 0);
    CHECK(api.unregister_tick({}) == VISE_ERR_NOT_FOUND);

    std::array<int, Core::tick_capacity> calls{};
    std::array<vise_handle_t, Core::tick_capacity> handles{};
    for (std::size_t i = 0; i < handles.size(); ++i)
        CHECK(api.register_tick(count_tick, &calls[i], &handles[i]) == VISE_OK);
    rejected = handles.front();
    CHECK(api.register_tick(count_tick, &calls.front(), &rejected) == VISE_ERR_ALREADY_REGISTERED);
    CHECK(rejected.id == 0 && rejected.generation == 0);
    rejected = handles.front();
    CHECK(api.register_tick(count_tick, nullptr, &rejected) == VISE_ERR_OUT_OF_MEMORY);
    CHECK(rejected.id == 0 && rejected.generation == 0);
    CHECK(other.unregister_tick(handles.front()) == VISE_ERR_NOT_FOUND);
    CHECK(core.dispatch(0.25) == VISE_OK);
    for (int count : calls)
        CHECK(count == 1);

    const auto old = handles.front();
    CHECK(api.unregister_tick(old) == VISE_OK);
    CHECK(api.unregister_tick(old) == VISE_ERR_NOT_FOUND);
    vise_handle_t reused{};
    CHECK(other.register_tick(count_tick, &calls[1], &reused) == VISE_OK);
    CHECK(reused.id == old.id && reused.generation != old.generation);
    CHECK(other.unregister_tick(old) == VISE_ERR_NOT_FOUND);
    CHECK(api.unregister_tick(reused) == VISE_ERR_NOT_FOUND);
    first.stop();
    CHECK(core.dispatch(0.25) == VISE_OK);
    CHECK(calls.front() == 1 && calls[1] == 2);
    CHECK(other.unregister_tick(reused) == VISE_OK);
    return true;
}

struct DispatchTrace {
    Core& core;
    vise::Host api;
    vise_handle_t remove{};
    vise_handle_t added{};
    vise_status_t nested = VISE_ERR_INTERNAL;
    vise_status_t removal = VISE_ERR_INTERNAL;
    vise_status_t addition = VISE_ERR_INTERNAL;
    std::array<char, 8> events{};
    std::size_t count = 0;
    double delta = 0;

    void record(char event, double dt) noexcept
    {
        if (count < events.size())
            events[count] = event;
        ++count;
        delta = dt;
    }
};

void VISE_CALL tick_c(void* user, double dt)
{
    static_cast<DispatchTrace*>(user)->record('C', dt);
}

void VISE_CALL tick_d(void* user, double dt)
{
    static_cast<DispatchTrace*>(user)->record('D', dt);
}

void VISE_CALL tick_b(void* user, double dt)
{
    static_cast<DispatchTrace*>(user)->record('B', dt);
}

void VISE_CALL tick_a(void* user, double dt)
{
    auto& trace = *static_cast<DispatchTrace*>(user);
    trace.record('A', dt);
    if (trace.count == 1) {
        trace.nested = trace.core.dispatch(dt);
        trace.removal = trace.api.unregister_tick(trace.remove);
        trace.addition = trace.api.register_tick(tick_d, user, &trace.added);
    }
}

bool dispatch()
{
    Core core;
    Core::Plugin first(core);
    Core::Plugin second(core);
    CHECK(first.start(init_first) == VISE_OK);
    CHECK(second.start(init_second) == VISE_OK);
    const vise::Host api(first_api);
    const vise::Host other(second_api);
    DispatchTrace trace{core, api};
    vise_handle_t a{}, c{};
    CHECK(api.register_tick(tick_a, &trace, &a) == VISE_OK);
    CHECK(api.register_tick(tick_b, &trace, &trace.remove) == VISE_OK);
    CHECK(other.register_tick(tick_c, &trace, &c) == VISE_OK);
    CHECK(core.dispatch(0.25) == VISE_OK);
    CHECK(trace.nested == VISE_ERR_UNAVAILABLE);
    CHECK(trace.removal == VISE_OK && trace.addition == VISE_OK);
    CHECK(trace.added.id == trace.remove.id && trace.added.generation != trace.remove.generation);
    CHECK(trace.count == 2 && std::string_view(trace.events.data(), 2) == "AC");
    CHECK(trace.delta == 0.25);
    CHECK(core.dispatch(0.5) == VISE_OK);
    CHECK(trace.count == 5 && std::string_view(trace.events.data(), 5) == "ACACD");
    CHECK(trace.delta == 0.5);
    return true;
}

int rejected_calls;
vise_handle_t rejected_handle;

vise_status_t VISE_CALL init_rejected(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const auto filled = init_first(host, info);
    if (filled != VISE_OK)
        return filled;

    const vise::Host api(host);
    const auto status = api.register_tick(count_tick, &rejected_calls, &rejected_handle);
    return status == VISE_OK ? VISE_ERR_INTERNAL : status;
}

vise_status_t VISE_CALL init_bad_metadata(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const auto status = init_rejected(host, info);
    if (status != VISE_ERR_INTERNAL)
        return status;

    ++info->abi_major;
    return VISE_OK;
}

bool lifecycle()
{
    Core core;
    Core::Plugin survivor(core);
    CHECK(survivor.start(init_second) == VISE_OK);
    const vise::Host other(second_api);
    vise_handle_t survivor_handle{};
    int survivor_calls = 0;
    CHECK(other.register_tick(count_tick, &survivor_calls, &survivor_handle) == VISE_OK);
    {
        Core::Plugin plugin(core);
        CHECK(plugin.start(nullptr) == VISE_ERR_INVALID_ARG);
        CHECK(plugin.start(init_rejected) == VISE_ERR_INTERNAL);
        const vise::Host api(first_api);
        CHECK(plugin.info() == nullptr);
        CHECK(api.unregister_tick(rejected_handle) == VISE_ERR_NOT_FOUND);
        CHECK(core.dispatch(1) == VISE_OK && rejected_calls == 0 && survivor_calls == 1);

        CHECK(plugin.start(init_bad_metadata) == VISE_ERR_ABI_MISMATCH);
        CHECK(plugin.info() == nullptr);
        CHECK(api.unregister_tick(rejected_handle) == VISE_ERR_NOT_FOUND);

        CHECK(plugin.start(init_first) == VISE_OK);
        CHECK(plugin.start(init_second) == VISE_ERR_ALREADY_REGISTERED);
        CHECK(plugin.info() && vise::view(plugin.info()->name) == "first");
        vise_handle_t current{};
        CHECK(api.register_tick(count_tick, &rejected_calls, &current) == VISE_OK);
        CHECK(current.id == rejected_handle.id && current.generation != rejected_handle.generation);
        CHECK(api.unregister_tick(rejected_handle) == VISE_ERR_NOT_FOUND);
        CHECK(core.dispatch(1) == VISE_OK && rejected_calls == 1 && survivor_calls == 2);

        plugin.stop();
        plugin.stop();
        CHECK(plugin.info() == nullptr);
        CHECK(!api.has_capability("script_tick"));
        CHECK(api.unregister_tick(current) == VISE_ERR_NOT_FOUND);
        vise_handle_t denied = current;
        CHECK(api.register_tick(count_tick, &rejected_calls, &denied) == VISE_ERR_UNAVAILABLE);
        CHECK(denied.id == 0 && denied.generation == 0);
        CHECK(core.dispatch(1) == VISE_OK && rejected_calls == 1 && survivor_calls == 3);

        CHECK(plugin.start(init_first) == VISE_OK);
        vise_handle_t restarted{};
        CHECK(api.register_tick(count_tick, &rejected_calls, &restarted) == VISE_OK);
        CHECK(restarted.id == current.id && restarted.generation != current.generation);
        CHECK(api.unregister_tick(current) == VISE_ERR_NOT_FOUND);
    }
    CHECK(core.dispatch(1) == VISE_OK && rejected_calls == 1 && survivor_calls == 4);
    return true;
}

vise_status_t VISE_CALL init_bad_name(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const auto status = init_rejected(host, info);
    if (status != VISE_ERR_INTERNAL)
        return status;

    info->name = {nullptr, 1};
    return VISE_OK;
}

struct ShutdownTrace {
    Core* core = nullptr;
    unsigned calls = 0;
    bool same_api = false;
    vise_status_t removal = VISE_ERR_INTERNAL;
    vise_status_t registration = VISE_ERR_INTERNAL;
    vise_status_t dispatch = VISE_ERR_INTERNAL;
};

ShutdownTrace shutdown_trace;

void VISE_CALL shutdown_probe(const vise_host_api_v1* host)
{
    const vise::Host api(host);
    ++shutdown_trace.calls;
    shutdown_trace.same_api = host == first_api;
    shutdown_trace.removal = api.unregister_tick(rejected_handle);
    vise_handle_t handle{};
    shutdown_trace.registration = api.register_tick(count_tick, nullptr, &handle);
    shutdown_trace.dispatch = shutdown_trace.core->dispatch(1);
}

bool shutdown()
{
    Core core;
    shutdown_trace.core = &core;
    {
        Core::Plugin plugin(core);
        CHECK(plugin.start(init_rejected, shutdown_probe) == VISE_ERR_INTERNAL);
        CHECK(shutdown_trace.calls == 0);
        CHECK(plugin.start(init_bad_metadata, shutdown_probe) == VISE_ERR_ABI_MISMATCH);
        CHECK(shutdown_trace.calls == 1 && shutdown_trace.same_api);
        CHECK(shutdown_trace.removal == VISE_OK);
        CHECK(shutdown_trace.registration == VISE_ERR_UNAVAILABLE);
        CHECK(shutdown_trace.dispatch == VISE_ERR_UNAVAILABLE);
        CHECK(plugin.start(init_bad_name, shutdown_probe) == VISE_ERR_INVALID_ARG);
        CHECK(shutdown_trace.calls == 2 && shutdown_trace.removal == VISE_OK);
        CHECK(plugin.info() == nullptr);
        CHECK(vise::Host(first_api).unregister_tick(rejected_handle) == VISE_ERR_NOT_FOUND);
        CHECK(core.dispatch(1) == VISE_OK && rejected_calls == 0);

        CHECK(plugin.start(init_first, shutdown_probe) == VISE_OK);
        const vise::Host api(first_api);
        CHECK(api.register_tick(count_tick, &rejected_calls, &rejected_handle) == VISE_OK);
        plugin.stop();
        plugin.stop();
        CHECK(shutdown_trace.calls == 3 && shutdown_trace.removal == VISE_OK);
        CHECK(api.unregister_tick(rejected_handle) == VISE_ERR_NOT_FOUND);
        CHECK(plugin.start(init_first, shutdown_probe) == VISE_OK);
    }
    CHECK(shutdown_trace.calls == 4);
    CHECK(core.dispatch(1) == VISE_OK && rejected_calls == 0);
    return true;
}

struct DeferredStopTrace {
    Core::Plugin& session;
    std::array<char, 4> events{};
    std::size_t count = 0;

    void record(char event) noexcept
    {
        if (count < events.size())
            events[count] = event;
        ++count;
    }
};

DeferredStopTrace* deferred_trace;

void VISE_CALL request_stop(void* userdata, double)
{
    auto& trace = *static_cast<DeferredStopTrace*>(userdata);
    trace.record('B');
    trace.session.stop();
    trace.session.stop();
    trace.record('E');
}

void VISE_CALL finish_deferred_stop(const vise_host_api_v1*)
{
    deferred_trace->record('S');
}

bool deferred_stop()
{
    Core core;
    Core::Plugin stopping(core);
    Core::Plugin survivor(core);
    DeferredStopTrace trace{stopping};
    deferred_trace = &trace;
    CHECK(stopping.start(init_first, finish_deferred_stop) == VISE_OK);
    CHECK(survivor.start(init_second) == VISE_OK);

    const vise::Host first(first_api);
    const vise::Host second(second_api);
    vise_handle_t request{}, skipped{}, peer{};
    int skipped_count = 0;
    int peer_count = 0;
    CHECK(first.register_tick(request_stop, &trace, &request) == VISE_OK);
    CHECK(first.register_tick(count_tick, &skipped_count, &skipped) == VISE_OK);
    CHECK(second.register_tick(count_tick, &peer_count, &peer) == VISE_OK);

    CHECK(core.dispatch(1) == VISE_OK);
    CHECK(trace.count == 3 && std::string_view(trace.events.data(), 3) == "BES");
    CHECK(stopping.info() == nullptr && skipped_count == 0 && peer_count == 1);
    CHECK(first.unregister_tick(request) == VISE_ERR_NOT_FOUND);
    CHECK(first.unregister_tick(skipped) == VISE_ERR_NOT_FOUND);
    stopping.stop();
    CHECK(core.dispatch(1) == VISE_OK);
    CHECK(trace.count == 3 && skipped_count == 0 && peer_count == 2);
    return true;
}

vise_status_t VISE_CALL init_major_mismatch_full(const vise_host_api_v1*,
                                                 vise_plugin_info_v1* info)
{
    const auto status = vise::fill_info(info, "major-full", "1", "test");
    if (status != VISE_OK)
        return status;
    info->abi_major = static_cast<uint16_t>(VISE_ABI_MAJOR + 1);
    info->abi_minor = 0;
    return VISE_OK;
}

vise_status_t VISE_CALL init_major_mismatch_short(const vise_host_api_v1*,
                                                  vise_plugin_info_v1* info)
{
    info->size = 8;
    info->abi_major = static_cast<uint16_t>(VISE_ABI_MAJOR + 1);
    info->abi_minor = 2;
    return VISE_OK;
}

vise_status_t VISE_CALL init_minor_too_new(const vise_host_api_v1*, vise_plugin_info_v1* info)
{
    const auto status = vise::fill_info(info, "minor-new", "1", "test");
    if (status != VISE_OK)
        return status;
    info->abi_minor = static_cast<uint16_t>(VISE_ABI_MINOR + 1);
    return VISE_OK;
}

vise_status_t VISE_CALL init_size_zero(const vise_host_api_v1*, vise_plugin_info_v1* info)
{
    info->size = 0;
    return VISE_OK;
}

vise_status_t VISE_CALL init_size_eight_matching_major(const vise_host_api_v1*,
                                                       vise_plugin_info_v1* info)
{
    info->size = 8;
    info->abi_major = VISE_ABI_MAJOR;
    info->abi_minor = VISE_ABI_MINOR;
    return VISE_OK;
}

vise_status_t VISE_CALL init_reject_host_abi_empty(const vise_host_api_v1*,
                                                   vise_plugin_info_v1*)
{
    return VISE_ERR_ABI_MISMATCH;
}

vise_status_t VISE_CALL init_reject_host_abi_header(const vise_host_api_v1*,
                                                    vise_plugin_info_v1* info)
{
    info->size = 8;
    info->abi_major = VISE_ABI_MAJOR;
    info->abi_minor = static_cast<uint16_t>(VISE_ABI_MINOR + 1);
    return VISE_ERR_ABI_MISMATCH;
}

struct BusyStartTrace {
    Core::Plugin& target;
    vise_status_t status = VISE_OK;
    bool called = false;
};

void VISE_CALL start_from_tick(void* user, double)
{
    auto& trace = *static_cast<BusyStartTrace*>(user);
    trace.called = true;
    trace.status = trace.target.start(init_second);
}

bool diagnostics()
{
    Core core;
    Core::Plugin plugin(core);

    // missing_entry
    CHECK(plugin.start(nullptr) == VISE_ERR_INVALID_ARG);
    {
        const auto& d = plugin.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::missing_entry);
        CHECK(d.status == VISE_ERR_INVALID_ARG);
        CHECK(d.expected_info_size == sizeof(vise_plugin_info_v1));
        CHECK(d.reported_info_size == 0);
        CHECK(d.host_abi_major == VISE_ABI_MAJOR && d.host_abi_minor == VISE_ABI_MINOR);
        CHECK(!d.has_reported_abi);
    }

    // abi_major_mismatch (full info size)
    CHECK(plugin.start(init_major_mismatch_full) == VISE_ERR_ABI_MISMATCH);
    {
        const auto& d = plugin.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::abi_major_mismatch);
        CHECK(d.status == VISE_ERR_ABI_MISMATCH);
        CHECK(d.has_reported_abi);
        CHECK(d.reported_info_size == sizeof(vise_plugin_info_v1));
        CHECK(d.reported_abi_major == VISE_ABI_MAJOR + 1);
        CHECK(d.reported_abi_minor == 0);
    }

    // abi_major_mismatch (size >= 8 and < sizeof(vise_plugin_info_v1))
    CHECK(plugin.start(init_major_mismatch_short) == VISE_ERR_ABI_MISMATCH);
    {
        const auto& d = plugin.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::abi_major_mismatch);
        CHECK(d.status == VISE_ERR_ABI_MISMATCH);
        CHECK(d.has_reported_abi);
        CHECK(d.reported_info_size == 8);
        CHECK(d.reported_abi_major == VISE_ABI_MAJOR + 1);
        CHECK(d.reported_abi_minor == 2);
    }

    // abi_minor_too_new
    CHECK(plugin.start(init_minor_too_new) == VISE_ERR_ABI_MISMATCH);
    {
        const auto& d = plugin.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::abi_minor_too_new);
        CHECK(d.status == VISE_ERR_ABI_MISMATCH);
        CHECK(d.has_reported_abi);
        CHECK(d.reported_info_size == sizeof(vise_plugin_info_v1));
        CHECK(d.reported_abi_major == VISE_ABI_MAJOR);
        CHECK(d.reported_abi_minor == VISE_ABI_MINOR + 1);
    }

    // info_size_too_small (size == 0, without ABI header)
    CHECK(plugin.start(init_size_zero) == VISE_ERR_ABI_MISMATCH);
    {
        const auto& d = plugin.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::info_size_too_small);
        CHECK(d.status == VISE_ERR_ABI_MISMATCH);
        CHECK(!d.has_reported_abi);
        CHECK(d.reported_info_size == 0);
        CHECK(d.expected_info_size == sizeof(vise_plugin_info_v1));
    }

    // info_size_too_small (size == 8 with matching major ABI)
    CHECK(plugin.start(init_size_eight_matching_major) == VISE_ERR_ABI_MISMATCH);
    {
        const auto& d = plugin.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::info_size_too_small);
        CHECK(d.status == VISE_ERR_ABI_MISMATCH);
        CHECK(d.has_reported_abi);
        CHECK(d.reported_info_size == 8);
        CHECK(d.reported_abi_major == VISE_ABI_MAJOR);
        CHECK(d.reported_abi_minor == VISE_ABI_MINOR);
    }

    // plugin_rejected_host_abi (without ABI header)
    CHECK(plugin.start(init_reject_host_abi_empty) == VISE_ERR_ABI_MISMATCH);
    {
        const auto& d = plugin.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::plugin_rejected_host_abi);
        CHECK(d.status == VISE_ERR_ABI_MISMATCH);
        CHECK(!d.has_reported_abi);
        CHECK(d.reported_info_size == 0);
    }

    // plugin_rejected_host_abi (with ABI header)
    CHECK(plugin.start(init_reject_host_abi_header) == VISE_ERR_ABI_MISMATCH);
    {
        const auto& d = plugin.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::plugin_rejected_host_abi);
        CHECK(d.status == VISE_ERR_ABI_MISMATCH);
        CHECK(d.has_reported_abi);
        CHECK(d.reported_info_size == 8);
        CHECK(d.reported_abi_major == VISE_ABI_MAJOR);
        CHECK(d.reported_abi_minor == VISE_ABI_MINOR + 1);
    }

    // invalid_metadata_view
    CHECK(plugin.start(init_bad_name) == VISE_ERR_INVALID_ARG);
    {
        const auto& d = plugin.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::invalid_metadata_view);
        CHECK(d.status == VISE_ERR_INVALID_ARG);
        CHECK(d.has_reported_abi);
        CHECK(d.reported_info_size == sizeof(vise_plugin_info_v1));
    }

    // init_failed
    CHECK(plugin.start(init_rejected) == VISE_ERR_INTERNAL);
    {
        const auto& d = plugin.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::init_failed);
        CHECK(d.status == VISE_ERR_INTERNAL);
        CHECK(d.has_reported_abi);
        CHECK(d.reported_info_size == sizeof(vise_plugin_info_v1));
    }

    // none / VISE_OK on success
    CHECK(plugin.start(init_first) == VISE_OK);
    {
        const auto& d = plugin.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::none);
        CHECK(d.status == VISE_OK);
        CHECK(d.has_reported_abi);
        CHECK(d.reported_info_size == sizeof(vise_plugin_info_v1));
        CHECK(d.reported_abi_major == VISE_ABI_MAJOR);
        CHECK(d.reported_abi_minor == VISE_ABI_MINOR);
        CHECK(d.host_abi_major == VISE_ABI_MAJOR && d.host_abi_minor == VISE_ABI_MINOR);
    }

    // already_started
    CHECK(plugin.start(init_second) == VISE_ERR_ALREADY_REGISTERED);
    {
        const auto& d = plugin.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::already_started);
        CHECK(d.status == VISE_ERR_ALREADY_REGISTERED);
        CHECK(!d.has_reported_abi);
    }

    // host_busy (calling start from a tick callback)
    Core::Plugin peer(core);
    BusyStartTrace busy{peer};
    vise_handle_t tick{};
    CHECK(vise::Host(first_api).register_tick(start_from_tick, &busy, &tick) == VISE_OK);
    CHECK(core.dispatch(0.125) == VISE_OK);
    CHECK(busy.called);
    CHECK(busy.status == VISE_ERR_UNAVAILABLE);
    {
        const auto& d = peer.start_diagnostic();
        CHECK(d.failure == Core::StartFailure::host_busy);
        CHECK(d.status == VISE_ERR_UNAVAILABLE);
        CHECK(!d.has_reported_abi);
        CHECK(d.host_abi_major == VISE_ABI_MAJOR && d.host_abi_minor == VISE_ABI_MINOR);
    }

    CHECK(peer.start(init_second) == VISE_OK);
    CHECK(peer.start_diagnostic().failure == Core::StartFailure::none);
    CHECK(peer.start_diagnostic().status == VISE_OK);
    return true;
}

void VISE_CALL count_ui(void* user)
{
    if (user)
        ++*static_cast<int*>(user);
}

struct UiDispatchTrace {
    Core& core;
    vise::Host api;
    vise_handle_t remove{};
    vise_handle_t added{};
    vise_status_t nested_ui = VISE_ERR_INTERNAL;
    vise_status_t nested_tick = VISE_ERR_INTERNAL;
    vise_status_t removal = VISE_ERR_INTERNAL;
    vise_status_t addition = VISE_ERR_INTERNAL;
    std::string events{};
    std::vector<std::string> observed_tabs{};
};

void observe_ui_tab(void* context, vise_str_view_t tab_name) noexcept
{
    auto& trace = *static_cast<UiDispatchTrace*>(context);
    trace.observed_tabs.emplace_back(tab_name.data, tab_name.len);
}

void VISE_CALL ui_b(void* user)
{
    static_cast<UiDispatchTrace*>(user)->events.push_back('B');
}

void VISE_CALL ui_c(void* user)
{
    static_cast<UiDispatchTrace*>(user)->events.push_back('C');
}

void VISE_CALL ui_d(void* user)
{
    static_cast<UiDispatchTrace*>(user)->events.push_back('D');
}

void VISE_CALL ui_a(void* user)
{
    auto& trace = *static_cast<UiDispatchTrace*>(user);
    trace.events.push_back('A');
    if (trace.events.size() == 1) {
        trace.nested_ui = trace.core.dispatch_ui();
        trace.nested_tick = trace.core.dispatch(0.25);
        trace.removal = trace.api.unregister_ui(trace.remove);
        trace.addition = trace.api.register_ui("Delta", ui_d, user, &trace.added);
    }
}

struct CrossDispatchTrace {
    Core& core;
    vise_status_t status = VISE_ERR_INTERNAL;
    bool called = false;
};

void VISE_CALL dispatch_ui_from_tick(void* user, double)
{
    auto& trace = *static_cast<CrossDispatchTrace*>(user);
    trace.called = true;
    trace.status = trace.core.dispatch_ui();
}

void VISE_CALL request_ui_stop(void* userdata)
{
    auto& trace = *static_cast<DeferredStopTrace*>(userdata);
    trace.record('B');
    trace.session.stop();
    trace.session.stop();
    trace.record('E');
}

int rejected_ui_calls;
vise_handle_t rejected_ui_handle;

vise_status_t VISE_CALL init_ui_rejected(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const auto filled = init_first(host, info);
    if (filled != VISE_OK)
        return filled;

    const vise::Host api(host);
    const auto status = api.register_ui("Rollback", count_ui, &rejected_ui_calls,
                                        &rejected_ui_handle);
    return status == VISE_OK ? VISE_ERR_INTERNAL : status;
}

vise_status_t VISE_CALL init_ui_bad_metadata(const vise_host_api_v1* host,
                                             vise_plugin_info_v1* info)
{
    const auto status = init_ui_rejected(host, info);
    if (status != VISE_ERR_INTERNAL)
        return status;

    ++info->abi_major;
    return VISE_OK;
}

bool ui_overlay()
{
    // Default Core keeps overlay disabled.
    {
        Core disabled;
        CHECK(!disabled.overlay_enabled());
        CHECK(disabled.ui_count() == 0);
        CHECK(disabled.dispatch_ui() == VISE_ERR_NOT_SUPPORTED);

        Core::Plugin plugin(disabled);
        CHECK(plugin.start(init_first) == VISE_OK);
        const vise::Host api(first_api);
        CHECK(api.has_capability("script_tick"));
        CHECK(!api.has_capability("overlay"));

        vise_handle_t rejected{1, 1};
        CHECK(api.register_ui("Tab", count_ui, nullptr, &rejected) == VISE_ERR_NOT_SUPPORTED);
        CHECK(rejected.id == 0 && rejected.generation == 0);
        CHECK(api.register_ui("Tab", count_ui, nullptr, nullptr) == VISE_ERR_NOT_SUPPORTED);
        CHECK(api.unregister_ui({static_cast<uint32_t>(Core::tick_capacity + 1), 1}) ==
              VISE_ERR_NOT_SUPPORTED);
        CHECK(disabled.ui_count() == 0);
    }

    // Registration validation, capacity, ownership, handle disjointness, and generation reuse.
    {
        Core core(nullptr, nullptr, true);
        CHECK(core.overlay_enabled());
        CHECK(core.ui_count() == 0);

        Core::Plugin first(core);
        Core::Plugin second(core);
        CHECK(first.start(init_first) == VISE_OK);
        CHECK(second.start(init_second) == VISE_OK);
        const vise::Host api(first_api);
        const vise::Host other(second_api);

        CHECK(api.has_capability("script_tick"));
        CHECK(api.has_capability("overlay"));

        CHECK(api.register_ui("Tab", count_ui, nullptr, nullptr) == VISE_ERR_INVALID_ARG);

        vise_handle_t rejected{1, 1};
        CHECK(api.register_ui("Tab", nullptr, nullptr, &rejected) == VISE_ERR_INVALID_ARG);
        CHECK(rejected.id == 0 && rejected.generation == 0);

        rejected = {1, 1};
        CHECK(api.register_ui("", count_ui, nullptr, &rejected) == VISE_ERR_INVALID_ARG);
        CHECK(rejected.id == 0 && rejected.generation == 0);

        rejected = {1, 1};
        CHECK(first_api->register_ui(first_api->ctx, {nullptr, 3}, count_ui, nullptr, &rejected) ==
              VISE_ERR_INVALID_ARG);
        CHECK(rejected.id == 0 && rejected.generation == 0);

        rejected = {1, 1};
        CHECK(first_api->register_ui(first_api->ctx, {nullptr, 0}, count_ui, nullptr, &rejected) ==
              VISE_ERR_INVALID_ARG);
        CHECK(rejected.id == 0 && rejected.generation == 0);

        const std::string too_long(Core::max_ui_tab_name + 1, 'x');
        rejected = {1, 1};
        CHECK(api.register_ui(too_long, count_ui, nullptr, &rejected) == VISE_ERR_INVALID_ARG);
        CHECK(rejected.id == 0 && rejected.generation == 0);

        CHECK(api.unregister_ui({}) == VISE_ERR_NOT_FOUND);

        std::array<int, Core::ui_capacity> calls{};
        std::array<vise_handle_t, Core::ui_capacity> handles{};
        const std::string max_tab(Core::max_ui_tab_name, 'm');
        for (std::size_t i = 0; i < handles.size(); ++i) {
            const std::string_view name = i == 0 ? std::string_view(max_tab) : "Tab";
            CHECK(api.register_ui(name, count_ui, &calls[i], &handles[i]) == VISE_OK);
        }
        CHECK(core.ui_count() == Core::ui_capacity);

        rejected = handles.front();
        CHECK(api.register_ui("DifferentName", count_ui, &calls.front(), &rejected) ==
              VISE_ERR_ALREADY_REGISTERED);
        CHECK(rejected.id == 0 && rejected.generation == 0);

        rejected = handles.front();
        CHECK(api.register_ui("Overflow", count_ui, nullptr, &rejected) == VISE_ERR_OUT_OF_MEMORY);
        CHECK(rejected.id == 0 && rejected.generation == 0);

        CHECK(other.unregister_ui(handles.front()) == VISE_ERR_NOT_FOUND);

        // Tick and UI handle spaces must be disjoint.
        int tick_calls = 0;
        vise_handle_t tick_handle{};
        CHECK(api.register_tick(count_tick, &tick_calls, &tick_handle) == VISE_OK);
        CHECK(api.unregister_ui(tick_handle) == VISE_ERR_NOT_FOUND);
        CHECK(api.unregister_tick(handles.front()) == VISE_ERR_NOT_FOUND);
        CHECK(core.dispatch(0.25) == VISE_OK && tick_calls == 1);
        CHECK(core.dispatch_ui() == VISE_OK);
        for (int count : calls)
            CHECK(count == 1);
        CHECK(api.unregister_tick(tick_handle) == VISE_OK);

        const auto old = handles.front();
        CHECK(api.unregister_ui(old) == VISE_OK);
        CHECK(core.ui_count() == Core::ui_capacity - 1);
        CHECK(api.unregister_ui(old) == VISE_ERR_NOT_FOUND);

        vise_handle_t reused{};
        CHECK(other.register_ui("Reused", count_ui, &calls[1], &reused) == VISE_OK);
        CHECK(reused.id == old.id && reused.generation != old.generation);
        CHECK(other.unregister_ui(old) == VISE_ERR_NOT_FOUND);
        CHECK(api.unregister_ui(reused) == VISE_ERR_NOT_FOUND);

        first.stop();
        CHECK(core.ui_count() == 1);
        CHECK(core.dispatch_ui() == VISE_OK);
        CHECK(calls.front() == 1 && calls[1] == 2);
        CHECK(other.unregister_ui(reused) == VISE_OK);
        CHECK(core.ui_count() == 0);
    }

    // Dispatch order, copied tab names, mutation during dispatch, and re-entrancy guards.
    {
        Core core(nullptr, nullptr, true);
        Core::Plugin first(core);
        Core::Plugin second(core);
        CHECK(first.start(init_first) == VISE_OK);
        CHECK(second.start(init_second) == VISE_OK);
        const vise::Host api(first_api);
        const vise::Host other(second_api);

        UiDispatchTrace trace{core, api};
        char tab_a[] = "Alpha";
        char tab_b[] = "Beta";
        char tab_c[] = "Gamma";
        vise_handle_t a{}, c{};
        CHECK(api.register_ui(tab_a, ui_a, &trace, &a) == VISE_OK);
        CHECK(api.register_ui(tab_b, ui_b, &trace, &trace.remove) == VISE_OK);
        CHECK(other.register_ui(tab_c, ui_c, &trace, &c) == VISE_OK);

        // Overwrite caller stack strings to verify tab names were copied into slot storage.
        std::memset(tab_a, '#', sizeof(tab_a) - 1);
        std::memset(tab_b, '#', sizeof(tab_b) - 1);
        std::memset(tab_c, '#', sizeof(tab_c) - 1);

        CHECK(core.dispatch_ui(observe_ui_tab, &trace) == VISE_OK);
        CHECK(trace.nested_ui == VISE_ERR_UNAVAILABLE);
        CHECK(trace.nested_tick == VISE_ERR_UNAVAILABLE);
        CHECK(trace.removal == VISE_OK && trace.addition == VISE_OK);
        CHECK(trace.added.id == trace.remove.id &&
              trace.added.generation != trace.remove.generation);
        CHECK(trace.events == "AC");
        CHECK(trace.observed_tabs.size() == 2);
        CHECK(trace.observed_tabs[0] == "Alpha" && trace.observed_tabs[1] == "Gamma");

        CHECK(core.dispatch_ui(observe_ui_tab, &trace) == VISE_OK);
        CHECK(trace.events == "ACACD");
        CHECK(trace.observed_tabs.size() == 5);
        CHECK(trace.observed_tabs[2] == "Alpha");
        CHECK(trace.observed_tabs[3] == "Gamma");
        CHECK(trace.observed_tabs[4] == "Delta");

        // dispatch_ui from inside tick dispatch is also rejected.
        CrossDispatchTrace cross{core};
        vise_handle_t tick{};
        CHECK(api.register_tick(dispatch_ui_from_tick, &cross, &tick) == VISE_OK);
        CHECK(core.dispatch(0.1) == VISE_OK);
        CHECK(cross.called && cross.status == VISE_ERR_UNAVAILABLE);
    }

    // Deferred stop from a UI callback.
    {
        Core core(nullptr, nullptr, true);
        Core::Plugin stopping(core);
        Core::Plugin survivor(core);
        DeferredStopTrace trace{stopping};
        deferred_trace = &trace;
        CHECK(stopping.start(init_first, finish_deferred_stop) == VISE_OK);
        CHECK(survivor.start(init_second) == VISE_OK);

        const vise::Host first(first_api);
        const vise::Host second(second_api);
        vise_handle_t request{}, skipped{}, peer{};
        int skipped_count = 0;
        int peer_count = 0;
        CHECK(first.register_ui("Stopper", request_ui_stop, &trace, &request) == VISE_OK);
        CHECK(first.register_ui("Skipped", count_ui, &skipped_count, &skipped) == VISE_OK);
        CHECK(second.register_ui("Peer", count_ui, &peer_count, &peer) == VISE_OK);
        CHECK(core.ui_count() == 3);

        CHECK(core.dispatch_ui() == VISE_OK);
        CHECK(trace.count == 3 && std::string_view(trace.events.data(), 3) == "BES");
        CHECK(stopping.info() == nullptr && skipped_count == 0 && peer_count == 1);
        CHECK(core.ui_count() == 1);
        CHECK(!first.has_capability("overlay"));
        CHECK(first.unregister_ui(request) == VISE_ERR_NOT_FOUND);
        CHECK(first.unregister_ui(skipped) == VISE_ERR_NOT_FOUND);

        vise_handle_t denied = peer;
        CHECK(first.register_ui("Denied", count_ui, nullptr, &denied) == VISE_ERR_UNAVAILABLE);
        CHECK(denied.id == 0 && denied.generation == 0);

        stopping.stop();
        CHECK(core.dispatch_ui() == VISE_OK);
        CHECK(trace.count == 3 && skipped_count == 0 && peer_count == 2);
    }

    // Failed init, rejected metadata, and explicit stop clean up registered UI callbacks.
    {
        Core core(nullptr, nullptr, true);
        Core::Plugin survivor(core);
        CHECK(survivor.start(init_second) == VISE_OK);
        const vise::Host other(second_api);
        int survivor_calls = 0;
        vise_handle_t survivor_handle{};
        CHECK(other.register_ui("Survivor", count_ui, &survivor_calls, &survivor_handle) ==
              VISE_OK);
        CHECK(core.ui_count() == 1);

        rejected_ui_calls = 0;
        rejected_ui_handle = {};
        Core::Plugin plugin(core);
        CHECK(plugin.start(init_ui_rejected) == VISE_ERR_INTERNAL);
        const vise::Host api(first_api);
        CHECK(core.ui_count() == 1);
        CHECK(api.unregister_ui(rejected_ui_handle) == VISE_ERR_NOT_FOUND);
        CHECK(core.dispatch_ui() == VISE_OK && rejected_ui_calls == 0 && survivor_calls == 1);

        CHECK(plugin.start(init_ui_bad_metadata) == VISE_ERR_ABI_MISMATCH);
        CHECK(core.ui_count() == 1);
        CHECK(api.unregister_ui(rejected_ui_handle) == VISE_ERR_NOT_FOUND);
        CHECK(core.dispatch_ui() == VISE_OK && rejected_ui_calls == 0 && survivor_calls == 2);

        CHECK(plugin.start(init_first) == VISE_OK);
        int active_calls = 0;
        vise_handle_t h1{}, h2{};
        CHECK(api.register_ui("One", count_ui, &active_calls, &h1) == VISE_OK);
        CHECK(api.register_ui("Two", count_ui, &rejected_ui_calls, &h2) == VISE_OK);
        CHECK(core.ui_count() == 3);
        CHECK(core.dispatch_ui() == VISE_OK && active_calls == 1 && rejected_ui_calls == 1 &&
              survivor_calls == 3);

        plugin.stop();
        CHECK(core.ui_count() == 1);
        CHECK(api.unregister_ui(h1) == VISE_ERR_NOT_FOUND);
        CHECK(api.unregister_ui(h2) == VISE_ERR_NOT_FOUND);
        CHECK(core.dispatch_ui() == VISE_OK && active_calls == 1 && rejected_ui_calls == 1 &&
              survivor_calls == 4);
    }

    return true;
}

constexpr uint64_t native_hash_add_i32 = 0x1000000000000001ULL;
constexpr uint64_t native_hash_echo_handle = 0x1111222233334444ULL;
constexpr uint64_t native_hash_echo_vec3 = 0x2222333344445555ULL;
constexpr uint64_t native_hash_echo_f32 = 0x3333444455556666ULL;
constexpr uint64_t native_hash_echo_bool = 0x4444555566667777ULL;
constexpr uint64_t native_hash_iface_alias = 0x5555666677778888ULL;
constexpr uint32_t native_iface_type_id = 0x1A2B3C4Du;
constexpr uint32_t native_iface_method_slot = 3u;

vise_status_t handler_add_i32(void*, vise::core::NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 2u)
        return VISE_ERR_INVALID_ARG;
    const int32_t sum = ctx.arg_i32(0u) + ctx.arg_i32(1u);
    return ctx.set_return_i32(sum, 0u) ? VISE_OK : VISE_ERR_INTERNAL;
}

vise_status_t handler_echo_handle(void*, vise::core::NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 2u)
        return VISE_ERR_INVALID_ARG;
    if (!ctx.set_return_u64(ctx.arg_u64(0u), 0u) || !ctx.set_return_u64(ctx.arg_u64(1u), 1u))
        return VISE_ERR_INTERNAL;
    return VISE_OK;
}

vise_status_t handler_echo_vec3(void*, vise::core::NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 2u)
        return VISE_ERR_INVALID_ARG;
    if (!ctx.set_return_u64(ctx.arg_u64(0u), 0u) || !ctx.set_return_u64(ctx.arg_u64(1u), 1u))
        return VISE_ERR_INTERNAL;
    return VISE_OK;
}

vise_status_t handler_echo_f32(void*, vise::core::NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 1u)
        return VISE_ERR_INVALID_ARG;
    return ctx.set_return_f32(ctx.arg_f32(0u), 0u) ? VISE_OK : VISE_ERR_INTERNAL;
}

vise_status_t handler_echo_bool(void*, vise::core::NativeCallContext& ctx) noexcept
{
    if (ctx.arg_count != 1u)
        return VISE_ERR_INVALID_ARG;
    const uint64_t flag = static_cast<uint32_t>(ctx.arg_u64(0u)) != 0u ? 1u : 0u;
    return ctx.set_return_u64(flag, 0u) ? VISE_OK : VISE_ERR_INTERNAL;
}

vise_status_t handler_iface_coords(void*, vise::core::NativeCallContext& ctx) noexcept
{
    // Expects 16-byte handle (slots 0..1) + bool (slot 2), returns 2-slot Vec3.
    if (ctx.arg_count != 3u)
        return VISE_ERR_INVALID_ARG;
    const bool negate = static_cast<uint32_t>(ctx.arg_u64(2u)) != 0u;
    const float x = negate ? -0.0f : 12.5f;
    const float y = negate ? -24.25f : 24.25f;
    const float z = static_cast<float>(ctx.arg_u64(0u) & 0xFFu) +
                    static_cast<float>(ctx.arg_u64(1u) & 0xFFu);
    const uint64_t lo = static_cast<uint64_t>(std::bit_cast<uint32_t>(x)) |
                        (static_cast<uint64_t>(std::bit_cast<uint32_t>(y)) << 32u);
    const uint64_t hi = static_cast<uint64_t>(std::bit_cast<uint32_t>(z));
    if (!ctx.set_return_u64(lo, 0u) || !ctx.set_return_u64(hi, 1u))
        return VISE_ERR_INTERNAL;
    return VISE_OK;
}

struct NativeAbiTrace {
    const vise_host_api_v1* host = nullptr;

    // Observed during init
    bool init_ran = false;
    vise_status_t init_cap_status = VISE_ERR_INTERNAL;
    int32_t init_cap_present = -1;
    vise_status_t init_resolve_ok = VISE_ERR_INTERNAL;
    uint64_t init_resolved_hash = 0u;
    vise_status_t init_resolve_unknown = VISE_ERR_INTERNAL;
    uint64_t init_unknown_hash = 1u;
    vise_status_t init_resolve_empty = VISE_ERR_INTERNAL;
    vise_status_t init_resolve_null_empty = VISE_ERR_INTERNAL;
    vise_status_t init_resolve_null_nonempty = VISE_ERR_INTERNAL;
    vise_status_t init_resolve_null_out = VISE_ERR_INTERNAL;
    vise_status_t init_invoke_native = VISE_ERR_INTERNAL;
    vise_status_t init_invoke_interface = VISE_ERR_INTERNAL;

    // Observed during dispatch_ui
    bool ui_ran = false;
    vise_status_t ui_invoke_native = VISE_ERR_INTERNAL;
    vise_status_t ui_invoke_interface = VISE_ERR_INTERNAL;
    vise_status_t ui_resolve_ok = VISE_ERR_INTERNAL;

    // Observed during tick
    bool tick_ran = false;
    bool tick_ok = false;

    // Observed during shutdown
    bool shutdown_ran = false;
    vise_status_t shutdown_cap_status = VISE_ERR_INTERNAL;
    int32_t shutdown_cap_present = -1;
    vise_status_t shutdown_resolve = VISE_ERR_INTERNAL;
    vise_status_t shutdown_invoke_native = VISE_ERR_INTERNAL;
    vise_status_t shutdown_invoke_interface = VISE_ERR_INTERNAL;
};

NativeAbiTrace* native_abi_trace = nullptr;

vise_status_t VISE_CALL init_native_abi(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    auto& trace = *native_abi_trace;
    trace.host = host;
    trace.init_ran = true;

    const vise::Host api(host);
    if (const auto status = api.check(); status != VISE_OK)
        return status;

    trace.init_cap_status = api.query_capability("natives", &trace.init_cap_present);
    trace.init_resolve_ok = api.resolve_native_name("TEST::ECHO_HANDLE", &trace.init_resolved_hash);
    trace.init_resolve_unknown = api.resolve_native_name("TEST::UNKNOWN", &trace.init_unknown_hash);
    uint64_t scratch_hash = 0xAAu;
    trace.init_resolve_empty = api.resolve_native_name("", &scratch_hash);
    trace.init_resolve_null_empty = host->resolve_native_name(host->ctx, {nullptr, 0u}, &scratch_hash);
    trace.init_resolve_null_nonempty =
        host->resolve_native_name(host->ctx, {nullptr, 5u}, &scratch_hash);
    trace.init_resolve_null_out = api.resolve_native_name("TEST::ECHO_HANDLE", nullptr);

    vise::NativeCall call{};
    trace.init_invoke_native = api.invoke_native(native_hash_add_i32, call);
    trace.init_invoke_interface =
        api.invoke_interface(native_iface_type_id, native_iface_method_slot, call);

    return vise::fill_info(info, "native-abi-test", "1", "test");
}

void VISE_CALL shutdown_native_abi(const vise_host_api_v1* host)
{
    auto& trace = *native_abi_trace;
    trace.shutdown_ran = true;
    const vise::Host api(host);
    trace.shutdown_cap_status = api.query_capability("natives", &trace.shutdown_cap_present);
    uint64_t hash = 0xFFu;
    trace.shutdown_resolve = api.resolve_native_name("TEST::ECHO_HANDLE", &hash);
    vise::NativeCall call{};
    trace.shutdown_invoke_native = api.invoke_native(native_hash_add_i32, call);
    trace.shutdown_invoke_interface =
        api.invoke_interface(native_iface_type_id, native_iface_method_slot, call);
}

void VISE_CALL ui_native_abi(void* user)
{
    auto& trace = *static_cast<NativeAbiTrace*>(user);
    trace.ui_ran = true;
    const vise::Host api(trace.host);
    vise::NativeCall call{};
    trace.ui_invoke_native = api.invoke_native(native_hash_add_i32, call);
    trace.ui_invoke_interface =
        api.invoke_interface(native_iface_type_id, native_iface_method_slot, call);
    uint64_t hash = 0u;
    trace.ui_resolve_ok = api.resolve_native_name("TEST::ECHO_HANDLE", &hash);
}

bool run_native_tick_checks(const vise_host_api_v1* host)
{
    const vise::Host api(host);

    // Capability and name resolution during tick.
    int32_t present = 0;
    CHECK(api.query_capability("natives", &present) == VISE_OK && present == 1);
    CHECK(api.has_natives());

    uint64_t hash = 0u;
    CHECK(api.resolve_native_name("TEST::ADD_I32", &hash) == VISE_OK && hash == native_hash_add_i32);
    CHECK(api.resolve_native_name("TEST::MISSING", &hash) == VISE_ERR_NOT_FOUND && hash == 0u);
    CHECK(api.resolve_native_name("", &hash) == VISE_ERR_INVALID_ARG);
    CHECK(host->resolve_native_name(host->ctx, {nullptr, 0u}, &hash) == VISE_ERR_INVALID_ARG);
    CHECK(host->resolve_native_name(host->ctx, {nullptr, 3u}, &hash) == VISE_ERR_INVALID_ARG);
    CHECK(api.resolve_native_name("TEST::ADD_I32", nullptr) == VISE_ERR_INVALID_ARG);

    // Raw C vise_native_ctx_v1 invoke_native.
    {
        vise_native_ctx_v1 raw{};
        raw.size = sizeof(vise_native_ctx_v1);
        raw.arg_count = 2u;
        raw.args[0] = static_cast<uint64_t>(static_cast<uint32_t>(-17));
        raw.args[1] = static_cast<uint64_t>(static_cast<uint32_t>(42));
        CHECK(host->invoke_native(host->ctx, native_hash_add_i32, &raw) == VISE_OK);
        CHECK(raw.return_count == 1u);
        CHECK(static_cast<int32_t>(static_cast<uint32_t>(raw.returns[0])) == 25);
    }

    // Raw C vise_native_ctx_v1 invoke_interface.
    {
        vise_native_ctx_v1 raw{};
        raw.size = sizeof(vise_native_ctx_v1);
        raw.arg_count = 3u;
        raw.args[0] = 0x0000000000000003ULL;
        raw.args[1] = 0x0000000000000004ULL;
        raw.args[2] = 0u;
        CHECK(host->invoke_interface(host->ctx, native_iface_type_id, native_iface_method_slot,
                                     &raw) == VISE_OK);
        CHECK(raw.return_count == 2u);
        const float rx = std::bit_cast<float>(static_cast<uint32_t>(raw.returns[0] & 0xFFFFFFFFu));
        const float ry = std::bit_cast<float>(static_cast<uint32_t>(raw.returns[0] >> 32u));
        const float rz = std::bit_cast<float>(static_cast<uint32_t>(raw.returns[1] & 0xFFFFFFFFu));
        CHECK(std::bit_cast<uint32_t>(rx) == std::bit_cast<uint32_t>(12.5f));
        CHECK(std::bit_cast<uint32_t>(ry) == std::bit_cast<uint32_t>(24.25f));
        CHECK(std::bit_cast<uint32_t>(rz) == std::bit_cast<uint32_t>(7.0f));
    }

    // C++ vise::NativeCall: push_handle / return_handle 16-byte round-trip.
    {
        vise::NativeCall call{};
        const vise::NativeHandle expected{0xFEDCBA9876543210ULL, 0x0123456789ABCDEFULL};
        CHECK(expected.valid());
        CHECK(call.push_handle(expected));
        CHECK(call.ctx.arg_count == 2u);
        CHECK(api.invoke_native(native_hash_echo_handle, call) == VISE_OK);
        CHECK(call.ctx.return_count == 2u);
        const auto got = call.return_handle();
        CHECK(got.valid() && got.lo == expected.lo && got.hi == expected.hi);

        call.reset();
        const vise::NativeHandle zero{};
        CHECK(!zero.valid());
        CHECK(call.push_handle(zero));
        CHECK(api.invoke_native(native_hash_echo_handle, call) == VISE_OK);
        const auto got_zero = call.return_handle();
        CHECK(!got_zero.valid() && got_zero.lo == 0u && got_zero.hi == 0u);
    }

    // C++ vise::NativeCall: push_vec3 / return_vec3 exact float bit round-trip.
    {
        vise::NativeCall call{};
        const vise::Vec3 expected{-0.0f, 123.75f, -456.125f};
        CHECK(call.push_vec3(expected));
        CHECK(call.ctx.arg_count == 2u);
        CHECK(api.invoke_native(native_hash_echo_vec3, call) == VISE_OK);
        CHECK(call.ctx.return_count == 2u);
        const auto got = call.return_vec3();
        CHECK(std::bit_cast<uint32_t>(got.x) == std::bit_cast<uint32_t>(expected.x));
        CHECK(std::bit_cast<uint32_t>(got.y) == std::bit_cast<uint32_t>(expected.y));
        CHECK(std::bit_cast<uint32_t>(got.z) == std::bit_cast<uint32_t>(expected.z));
    }

    // C++ vise::NativeCall: push_f32 / return_f32 including -0.0f.
    {
        for (const float value : {-0.0f, 0.0f, 3.5f, -42.25f}) {
            vise::NativeCall call{};
            CHECK(call.push_f32(value));
            CHECK(api.invoke_native(native_hash_echo_f32, call) == VISE_OK);
            CHECK(call.ctx.return_count == 1u);
            CHECK(std::bit_cast<uint32_t>(call.return_f32()) == std::bit_cast<uint32_t>(value));
        }
    }

    // C++ vise::NativeCall: push_bool / return_bool.
    {
        for (const bool value : {true, false}) {
            vise::NativeCall call{};
            CHECK(call.push_bool(value));
            CHECK(api.invoke_native(native_hash_echo_bool, call) == VISE_OK);
            CHECK(call.ctx.return_count == 1u);
            CHECK(call.return_bool() == value);
        }
    }

    // C++ vise::NativeCall: invoke_interface with handle + bool -> Vec3 (including -0.0f).
    {
        vise::NativeCall call{};
        CHECK(call.push_handle({0x1000000000000005ULL, 0x2000000000000009ULL}));
        CHECK(call.push_bool(true));
        CHECK(api.invoke_interface(native_iface_type_id, native_iface_method_slot, call) ==
              VISE_OK);
        CHECK(call.ctx.return_count == 2u);
        const auto coords = call.return_vec3();
        CHECK(std::bit_cast<uint32_t>(coords.x) == std::bit_cast<uint32_t>(-0.0f));
        CHECK(std::bit_cast<uint32_t>(coords.y) == std::bit_cast<uint32_t>(-24.25f));
        CHECK(std::bit_cast<uint32_t>(coords.z) == std::bit_cast<uint32_t>(14.0f));

        // Same interface method dispatched via its alias hash.
        uint64_t alias_hash = 0u;
        CHECK(api.resolve_native_name("Entity::GetCoords", &alias_hash) == VISE_OK &&
              alias_hash == native_hash_iface_alias);
        call.reset();
        CHECK(call.push_handle({0x01ULL, 0x02ULL}));
        CHECK(call.push_bool(false));
        CHECK(api.invoke_native(alias_hash, call) == VISE_OK);
        const auto alias_coords = call.return_vec3();
        CHECK(std::bit_cast<uint32_t>(alias_coords.x) == std::bit_cast<uint32_t>(12.5f));
        CHECK(std::bit_cast<uint32_t>(alias_coords.y) == std::bit_cast<uint32_t>(24.25f));
        CHECK(std::bit_cast<uint32_t>(alias_coords.z) == std::bit_cast<uint32_t>(3.0f));
    }

    // Validation errors -> VISE_ERR_INVALID_ARG.
    {
        CHECK(api.invoke_native(native_hash_add_i32, nullptr) == VISE_ERR_INVALID_ARG);
        CHECK(api.invoke_interface(native_iface_type_id, native_iface_method_slot, nullptr) ==
              VISE_ERR_INVALID_ARG);

        vise_native_ctx_v1 small_ctx{};
        small_ctx.size = static_cast<uint32_t>(sizeof(vise_native_ctx_v1) - 1u);
        CHECK(api.invoke_native(native_hash_add_i32, &small_ctx) == VISE_ERR_INVALID_ARG);
        CHECK(api.invoke_interface(native_iface_type_id, native_iface_method_slot, &small_ctx) ==
              VISE_ERR_INVALID_ARG);

        vise_native_ctx_v1 zero_size_ctx{};
        zero_size_ctx.size = 0u;
        CHECK(api.invoke_native(native_hash_add_i32, &zero_size_ctx) == VISE_ERR_INVALID_ARG);
        CHECK(api.invoke_interface(native_iface_type_id, native_iface_method_slot,
                                   &zero_size_ctx) == VISE_ERR_INVALID_ARG);

        vise_native_ctx_v1 too_many_args{};
        too_many_args.size = sizeof(vise_native_ctx_v1);
        too_many_args.arg_count = VISE_NATIVE_MAX_ARGS + 1u;
        CHECK(api.invoke_native(native_hash_add_i32, &too_many_args) == VISE_ERR_INVALID_ARG);
        CHECK(api.invoke_interface(native_iface_type_id, native_iface_method_slot,
                                   &too_many_args) == VISE_ERR_INVALID_ARG);

        vise_native_ctx_v1 bad_flags{};
        bad_flags.size = sizeof(vise_native_ctx_v1);
        bad_flags.flags = 1u;
        CHECK(api.invoke_native(native_hash_add_i32, &bad_flags) == VISE_ERR_INVALID_ARG);
        CHECK(api.invoke_interface(native_iface_type_id, native_iface_method_slot, &bad_flags) ==
              VISE_ERR_INVALID_ARG);

        vise::NativeCall valid_call{};
        CHECK(api.invoke_native(0u, valid_call) == VISE_ERR_INVALID_ARG);
        CHECK(api.invoke_interface(0u, 0u, valid_call) == VISE_ERR_INVALID_ARG);
    }

    // Unknown hash / unknown interface key -> VISE_ERR_NOT_FOUND.
    {
        vise::NativeCall valid_call{};
        CHECK(api.invoke_native(0xDEADBEEFCAFEBABEULL, valid_call) == VISE_ERR_NOT_FOUND);
        CHECK(api.invoke_interface(0x99999999u, 0u, valid_call) == VISE_ERR_NOT_FOUND);
        CHECK(api.invoke_interface(native_iface_type_id, native_iface_method_slot + 1u,
                                   valid_call) == VISE_ERR_NOT_FOUND);
    }

    return true;
}

void VISE_CALL tick_native_abi(void* user, double)
{
    auto& trace = *static_cast<NativeAbiTrace*>(user);
    trace.tick_ran = true;
    trace.tick_ok = run_native_tick_checks(trace.host);
}

struct UnavailableTickTrace {
    const vise_host_api_v1* host = nullptr;
    bool ran = false;
    vise_status_t cap_status = VISE_ERR_INTERNAL;
    int32_t cap_present = -1;
    vise_status_t resolve_status = VISE_ERR_INTERNAL;
    vise_status_t invoke_native_status = VISE_ERR_INTERNAL;
    vise_status_t invoke_interface_status = VISE_ERR_INTERNAL;
};

void VISE_CALL tick_native_unavailable(void* user, double)
{
    auto& trace = *static_cast<UnavailableTickTrace*>(user);
    trace.ran = true;
    const vise::Host api(trace.host);
    trace.cap_status = api.query_capability("natives", &trace.cap_present);
    uint64_t hash = 0x1234u;
    trace.resolve_status = api.resolve_native_name("TEST::ADD_I32", &hash);
    vise::NativeCall call{};
    trace.invoke_native_status = api.invoke_native(native_hash_add_i32, call);
    trace.invoke_interface_status =
        api.invoke_interface(native_iface_type_id, native_iface_method_slot, call);
}

bool natives_abi()
{
    // 1. Without set_native_registry(...): capability is 0 and all ABI 1.1 calls return UNAVAILABLE.
    {
        Core core;
        CHECK(!core.natives_enabled());

        Core::Plugin plugin(core);
        CHECK(plugin.start(init_first) == VISE_OK);
        const vise::Host api(first_api);

        int32_t present = 1;
        CHECK(api.query_capability("natives", &present) == VISE_OK && present == 0);
        CHECK(!api.has_natives());

        uint64_t hash = 0x99u;
        CHECK(api.resolve_native_name("TEST::ADD_I32", &hash) == VISE_ERR_UNAVAILABLE);
        CHECK(hash == 0u);

        vise::NativeCall call{};
        CHECK(api.invoke_native(native_hash_add_i32, call) == VISE_ERR_UNAVAILABLE);
        CHECK(api.invoke_interface(native_iface_type_id, native_iface_method_slot, call) ==
              VISE_ERR_UNAVAILABLE);

        UnavailableTickTrace tick_trace{first_api};
        vise_handle_t handle{};
        CHECK(api.register_tick(tick_native_unavailable, &tick_trace, &handle) == VISE_OK);
        CHECK(core.dispatch(0.016) == VISE_OK);
        CHECK(tick_trace.ran);
        CHECK(tick_trace.cap_status == VISE_OK && tick_trace.cap_present == 0);
        CHECK(tick_trace.resolve_status == VISE_ERR_UNAVAILABLE);
        CHECK(tick_trace.invoke_native_status == VISE_ERR_UNAVAILABLE);
        CHECK(tick_trace.invoke_interface_status == VISE_ERR_UNAVAILABLE);
    }

    // Prepare a populated NativeRegistry for full ABI 1.1 testing.
    vise::core::NativeRegistry registry;
    CHECK(registry.register_native(native_hash_add_i32, handler_add_i32, nullptr,
                                   "TEST::ADD_I32") == VISE_OK);
    CHECK(registry.register_native(native_hash_echo_handle, handler_echo_handle, nullptr,
                                   "TEST::ECHO_HANDLE") == VISE_OK);
    CHECK(registry.register_native(native_hash_echo_vec3, handler_echo_vec3, nullptr,
                                   "TEST::ECHO_VEC3") == VISE_OK);
    CHECK(registry.register_native(native_hash_echo_f32, handler_echo_f32, nullptr,
                                   "TEST::ECHO_F32") == VISE_OK);
    CHECK(registry.register_native(native_hash_echo_bool, handler_echo_bool, nullptr,
                                   "TEST::ECHO_BOOL") == VISE_OK);
    CHECK(registry.register_interface_method({native_iface_type_id, native_iface_method_slot},
                                             handler_iface_coords, nullptr, native_hash_iface_alias,
                                             "Entity::GetCoords") == VISE_OK);

    // 2. With set_native_registry(&registry): init, UI thread rejection, script tick, and shutdown.
    {
        Core core(nullptr, nullptr, true);
        core.set_native_registry(&registry);
        CHECK(core.natives_enabled());

        NativeAbiTrace trace{};
        native_abi_trace = &trace;
        Core::Plugin plugin(core);
        CHECK(plugin.start(init_native_abi, shutdown_native_abi) == VISE_OK);

        // Verify init-time behavior.
        CHECK(trace.init_ran);
        CHECK(trace.init_cap_status == VISE_OK && trace.init_cap_present == 1);
        CHECK(trace.init_resolve_ok == VISE_OK &&
              trace.init_resolved_hash == native_hash_echo_handle);
        CHECK(trace.init_resolve_unknown == VISE_ERR_NOT_FOUND && trace.init_unknown_hash == 0u);
        CHECK(trace.init_resolve_empty == VISE_ERR_INVALID_ARG);
        CHECK(trace.init_resolve_null_empty == VISE_ERR_INVALID_ARG);
        CHECK(trace.init_resolve_null_nonempty == VISE_ERR_INVALID_ARG);
        CHECK(trace.init_resolve_null_out == VISE_ERR_INVALID_ARG);
        CHECK(trace.init_invoke_native == VISE_ERR_UNAVAILABLE);
        CHECK(trace.init_invoke_interface == VISE_ERR_UNAVAILABLE);

        // Outside script tick (between init and dispatch): invoke_* unavailable, resolve_native_name works.
        const vise::Host api(trace.host);
        {
            vise::NativeCall call{};
            CHECK(api.invoke_native(native_hash_add_i32, call) == VISE_ERR_UNAVAILABLE);
            CHECK(api.invoke_interface(native_iface_type_id, native_iface_method_slot, call) ==
                  VISE_ERR_UNAVAILABLE);
            uint64_t hash = 0u;
            CHECK(api.resolve_native_name("TEST::ADD_I32", &hash) == VISE_OK &&
                  hash == native_hash_add_i32);
        }

        // During dispatch_ui (overlay thread): invoke_* MUST return VISE_ERR_UNAVAILABLE.
        vise_handle_t ui_handle{};
        CHECK(api.register_ui("Natives", ui_native_abi, &trace, &ui_handle) == VISE_OK);
        CHECK(core.dispatch_ui() == VISE_OK);
        CHECK(trace.ui_ran);
        CHECK(trace.ui_invoke_native == VISE_ERR_UNAVAILABLE);
        CHECK(trace.ui_invoke_interface == VISE_ERR_UNAVAILABLE);
        CHECK(trace.ui_resolve_ok == VISE_OK);

        // During Core::dispatch (script tick): full C + C++ marshaling, validation, and NOT_FOUND checks.
        vise_handle_t tick_handle{};
        CHECK(api.register_tick(tick_native_abi, &trace, &tick_handle) == VISE_OK);
        CHECK(core.dispatch(0.016) == VISE_OK);
        CHECK(trace.tick_ran && trace.tick_ok);

        // During shutdown (while registry is still attached): capability is 0 and ABI 1.1 calls return UNAVAILABLE.
        plugin.stop();
        CHECK(trace.shutdown_ran);
        CHECK(trace.shutdown_cap_status == VISE_OK && trace.shutdown_cap_present == 0);
        CHECK(trace.shutdown_resolve == VISE_ERR_UNAVAILABLE);
        CHECK(trace.shutdown_invoke_native == VISE_ERR_UNAVAILABLE);
        CHECK(trace.shutdown_invoke_interface == VISE_ERR_UNAVAILABLE);
        native_abi_trace = nullptr;
    }

    // 3. Clearing registry with set_native_registry(nullptr) before shutdown disables "natives" immediately.
    {
        Core core;
        core.set_native_registry(&registry);
        CHECK(core.natives_enabled());

        Core::Plugin plugin(core);
        CHECK(plugin.start(init_first) == VISE_OK);
        const vise::Host api(first_api);

        int32_t present = 0;
        CHECK(api.query_capability("natives", &present) == VISE_OK && present == 1);
        uint64_t hash = 0u;
        CHECK(api.resolve_native_name("TEST::ADD_I32", &hash) == VISE_OK &&
              hash == native_hash_add_i32);

        core.set_native_registry(nullptr);
        CHECK(!core.natives_enabled());

        present = 1;
        CHECK(api.query_capability("natives", &present) == VISE_OK && present == 0);
        CHECK(!api.has_natives());
        CHECK(api.resolve_native_name("TEST::ADD_I32", &hash) == VISE_ERR_UNAVAILABLE);
        CHECK(hash == 0u);

        UnavailableTickTrace tick_trace{first_api};
        vise_handle_t handle{};
        CHECK(api.register_tick(tick_native_unavailable, &tick_trace, &handle) == VISE_OK);
        CHECK(core.dispatch(0.016) == VISE_OK);
        CHECK(tick_trace.ran);
        CHECK(tick_trace.cap_status == VISE_OK && tick_trace.cap_present == 0);
        CHECK(tick_trace.resolve_status == VISE_ERR_UNAVAILABLE);
        CHECK(tick_trace.invoke_native_status == VISE_ERR_UNAVAILABLE);
        CHECK(tick_trace.invoke_interface_status == VISE_ERR_UNAVAILABLE);

        plugin.stop();
    }

    return true;
}

bool abi_12_accessors()
{
    Core core;
    CHECK(!core.menu_open());
    CHECK(!core.has_target_image());

    Core::Plugin plugin(core);
    CHECK(plugin.start(init_first) == VISE_OK);
    const vise::Host api(first_api);

    // 1. is_menu_open reflects Core::set_menu_open and validates null output.
    int32_t open = -1;
    CHECK(api.is_menu_open(nullptr) == VISE_ERR_INVALID_ARG);
    CHECK(api.is_menu_open(&open) == VISE_OK && open == 0);
    CHECK(!api.is_menu_open());

    core.set_menu_open(true);
    CHECK(core.menu_open());
    CHECK(api.is_menu_open(&open) == VISE_OK && open == 1);
    CHECK(api.is_menu_open());

    core.set_menu_open(false);
    CHECK(api.is_menu_open(&open) == VISE_OK && open == 0);
    CHECK(!api.is_menu_open());

    // 2. target_image is unavailable until set_target_image is called.
    int32_t cap_present = -1;
    CHECK(api.query_capability("target_image", &cap_present) == VISE_OK && cap_present == 0);
    vise_target_image_info_v1 info{};
    info.size = sizeof(info);
    CHECK(api.target_image(&info) == VISE_ERR_UNAVAILABLE);
    CHECK(api.target_image(nullptr) == VISE_ERR_INVALID_ARG);

    // Undersized struct must be rejected with INVALID_ARG.
    vise_target_image_info_v1 bad_info{};
    bad_info.size = sizeof(bad_info) - 1u;
    CHECK(first_api->target_image(first_api->ctx, &bad_info) == VISE_ERR_INVALID_ARG);

    // 3. Populate target image and verify every field + capability.
    core.set_target_image(0x00007FF712340000ULL, 184995840ULL, 0x6AF783D4u, "1.0.2.1");
    CHECK(core.has_target_image());
    CHECK(api.query_capability("target_image", &cap_present) == VISE_OK && cap_present == 1);

    info = {};
    CHECK(api.target_image(&info) == VISE_OK);
    CHECK(info.size == sizeof(vise_target_image_info_v1));
    CHECK(info.base_address == 0x00007FF712340000ULL);
    CHECK(info.image_size == 184995840ULL);
    CHECK(info.coff_timestamp == 0x6AF783D4u);
    CHECK(vise::view(info.build) == "1.0.2.1");

    // 4. Clearing target image returns UNAVAILABLE again.
    core.clear_target_image();
    CHECK(!core.has_target_image());
    CHECK(api.query_capability("target_image", &cap_present) == VISE_OK && cap_present == 0);
    CHECK(api.target_image(&info) == VISE_ERR_UNAVAILABLE);

    // 5. Stopped plugin gets UNAVAILABLE.
    plugin.stop();
    CHECK(api.is_menu_open(&open) == VISE_ERR_UNAVAILABLE);
    CHECK(api.target_image(&info) == VISE_ERR_UNAVAILABLE);

    return true;
}


struct FakePlayerInput final : vise::core::PlayerInputService {
    int assigns = 0;
    uint32_t last_slot = 0;
    const void* last_owner = nullptr;
    vise_entity_handle_v1 last_ped{};
    int routes = 0;
    int releases = 0;
    const void* released = nullptr;

    vise_status_t assign_pad(uint32_t user_slot, int32_t& out_assigned) noexcept override
    {
        ++assigns;
        last_slot = user_slot;
        out_assigned = 1;
        return VISE_OK;
    }
    vise_status_t route_ped(const void* owner, const vise_entity_handle_v1& ped,
                            uint32_t user_slot) noexcept override
    {
        ++routes;
        last_owner = owner;
        last_ped = ped;
        last_slot = user_slot;
        return VISE_OK;
    }
    void release(const void* owner) noexcept override
    {
        ++releases;
        released = owner;
    }
};

struct PlayerInputTickState {
    const vise_host_api_v1* api = nullptr;
    vise_status_t assign = VISE_ERR_INTERNAL;
    int32_t assigned = -1;
    vise_status_t route = VISE_ERR_INTERNAL;
    vise_status_t bad_slot = VISE_ERR_INTERNAL;
    vise_status_t bad_ped = VISE_ERR_INTERNAL;
};

void VISE_CALL player_input_tick(void* user, double)
{
    auto& st = *static_cast<PlayerInputTickState*>(user);
    const vise::Host api(st.api);
    st.assign = api.input_assign_pad(1u, &st.assigned);
    st.route = api.input_route_ped(vise::NativeHandle{0x873AFF2Eu, 0x200066B1D621Cu}, 1u);
    int32_t ignored = 0;
    st.bad_slot = api.input_assign_pad(0u, &ignored);
    st.bad_ped = api.input_route_ped(vise::NativeHandle{}, 1u);
}

bool abi_13_player_input()
{
    Core core;
    CHECK(!core.player_input_enabled());
    Core::Plugin plugin(core);
    CHECK(plugin.start(init_first) == VISE_OK);
    const vise::Host api(first_api);

    // 1. Without a service the capability is absent and calls are UNAVAILABLE.
    int32_t present = -1;
    CHECK(api.query_capability("player_input", &present) == VISE_OK && present == 0);
    int32_t assigned = -1;
    CHECK(api.input_assign_pad(1u, &assigned) == VISE_ERR_UNAVAILABLE && assigned == 0);

    FakePlayerInput fake;
    core.set_player_input(&fake);
    CHECK(core.player_input_enabled());
    CHECK(api.query_capability("player_input", &present) == VISE_OK && present == 1);

    // 2. Outside a script tick the calls are UNAVAILABLE and never reach the service.
    CHECK(api.input_assign_pad(1u, &assigned) == VISE_ERR_UNAVAILABLE);
    CHECK(api.input_route_ped(vise::NativeHandle{1u, 2u}, 1u) == VISE_ERR_UNAVAILABLE);
    CHECK(fake.assigns == 0 && fake.routes == 0);
    CHECK(api.input_assign_pad(1u, nullptr) == VISE_ERR_INVALID_ARG);

    // 3. Inside a script tick they reach the service; bad arguments are refused first.
    PlayerInputTickState st;
    st.api = first_api;
    vise_handle_t tick{};
    CHECK(api.register_tick(&player_input_tick, &st, &tick) == VISE_OK);
    CHECK(core.dispatch(0.016) == VISE_OK);
    CHECK(st.assign == VISE_OK && st.assigned == 1);
    CHECK(st.route == VISE_OK);
    CHECK(st.bad_slot == VISE_ERR_INVALID_ARG);
    CHECK(st.bad_ped == VISE_ERR_INVALID_ARG);
    CHECK(fake.assigns == 1 && fake.routes == 1);
    CHECK(fake.last_slot == 1u);
    CHECK(fake.last_ped.lo == 0x873AFF2Eu && fake.last_ped.hi == 0x200066B1D621Cu);
    CHECK(fake.last_owner != nullptr);

    // 4. Stopping the plugin releases its routes, with the same owner.
    const void* owner = fake.last_owner;
    plugin.stop();
    CHECK(fake.releases >= 1 && fake.released == owner);
    core.set_player_input(nullptr);
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    const std::string_view scenario = argc == 2 ? argv[1] : "";
    if (scenario == "registration")
        return registration() ? 0 : 1;
    if (scenario == "dispatch")
        return (dispatch() && natives_abi()) ? 0 : 1;
    if (scenario == "lifecycle")
        return lifecycle() ? 0 : 1;

    if (scenario == "shutdown")
        return shutdown() ? 0 : 1;

    if (scenario == "deferred_stop")
        return deferred_stop() ? 0 : 1;

    if (scenario == "diagnostics")
        return diagnostics() ? 0 : 1;

    if (scenario == "ui_overlay")
        return ui_overlay() ? 0 : 1;

    if (scenario == "natives_abi")
        return (natives_abi() && abi_12_accessors() && abi_13_player_input()) ? 0 : 1;

    std::fputs(
        "Expected registration, dispatch, lifecycle, shutdown, deferred_stop, diagnostics, "
        "ui_overlay, or natives_abi\n",
        stderr);
    return 2;
}
