#pragma once

#include <vise.h>
#include <vise/fault_guard.hpp>
#include <vise/native_registry.hpp>
#include <vise/player_input.hpp>
#include <vise/split_view.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace vise::offline {

// One host thread owns this core and its plugin sessions. The host keeps the
// core alive until all its sessions have been destroyed.
class Core {
public:
    static constexpr std::size_t tick_capacity = 16;
    static constexpr std::size_t ui_capacity = 16;
    static constexpr std::size_t max_ui_tab_name = 64;
    using LogSink = void (*)(void*, vise_log_level_t, vise_str_view_t) noexcept;
    using UiTabObserver = void (*)(void*, vise_str_view_t) noexcept;

    enum class StartFailure {
        none,
        missing_entry,
        already_started,
        host_busy,
        init_failed,
        plugin_rejected_host_abi,
        info_size_too_small,
        abi_major_mismatch,
        abi_minor_too_new,
        invalid_metadata_view,
        plugin_faulted,
    };

    struct StartDiagnostic {
        StartFailure failure = StartFailure::none;
        vise_status_t status = VISE_OK;
        uint32_t expected_info_size = static_cast<uint32_t>(sizeof(vise_plugin_info_v1));
        uint32_t reported_info_size = 0;
        uint16_t host_abi_major = VISE_ABI_MAJOR;
        uint16_t host_abi_minor = VISE_ABI_MINOR;
        uint16_t reported_abi_major = 0;
        uint16_t reported_abi_minor = 0;
        bool has_reported_abi = false;
        vise::core::FaultReport fault{};
    };

    explicit Core(LogSink sink = nullptr, void* log_context = nullptr,
                  bool enable_overlay = false) noexcept;
    Core(const Core&) = delete;
    Core& operator=(const Core&) = delete;

    bool overlay_enabled() const noexcept;
    std::size_t ui_count() const noexcept;
    void log(vise_log_level_t level, std::string_view message) const noexcept;

    // Optional native/interface registry exposed via ABI 1.1 ("natives" capability).
    // Caller must keep the registry alive until Core is destroyed or cleared with nullptr.
    void set_native_registry(const vise::core::NativeRegistry* registry) noexcept;
    bool natives_enabled() const noexcept;

    // Menu/UI input capture state exposed via ABI 1.2 (host->is_menu_open).
    void set_menu_open(bool open) noexcept;
    bool menu_open() const noexcept;

    // Matched target game image identity exposed via ABI 1.2 (host->target_image).
    void set_target_image(uint64_t base_address, uint64_t image_size, uint32_t coff_timestamp,
                          std::string_view build) noexcept;
    void clear_target_image() noexcept;
    bool has_target_image() const noexcept;

    // Local multiplayer input exposed via ABI 1.3 ("player_input" capability).
    // Caller keeps the service alive until Core is destroyed or cleared with nullptr.
    void set_player_input(vise::core::PlayerInputService* service) noexcept;
    bool player_input_enabled() const noexcept;

    // Split screen exposed via ABI 1.4 ("split_view" capability).
    void set_split_view(vise::core::SplitViewService* service) noexcept;

    // Each dispatch uses the registration order at its start. Removals take
    // effect immediately, and new registrations begin on the next dispatch.
    vise_status_t dispatch(double dt_seconds) noexcept;
    vise_status_t dispatch_ui(UiTabObserver observer = nullptr,
                              void* observer_context = nullptr) noexcept;

    class Plugin {
    public:
        explicit Plugin(Core& core) noexcept;
        ~Plugin();
        Plugin(const Plugin&) = delete;
        Plugin& operator=(const Plugin&) = delete;

        // Entry and the metadata views belong to the caller's loaded module.
        // Keep the session and its module alive until dispatch returns.
        vise_status_t start(vise_plugin_entry_fn entry,
                            vise_plugin_shutdown_fn shutdown = nullptr) noexcept;
        // A stop from the session's own tick or UI callback finishes after that callback returns.
        void stop() noexcept;
        const vise_plugin_info_v1* info() const noexcept;
        const StartDiagnostic& start_diagnostic() const noexcept;
        const vise::core::FaultReport& last_fault() const noexcept;
        bool faulted() const noexcept;

    private:
        friend class Core;
        enum class State { stopped, starting, running, stop_requested, stopping };

        void finish(vise_plugin_shutdown_fn shutdown) noexcept;
        void quarantine() noexcept;

        static void VISE_CALL log(void*, vise_log_level_t, vise_str_view_t) noexcept;
        static vise_status_t VISE_CALL register_tick(void*, vise_tick_fn, void*,
                                                       vise_handle_t*) noexcept;
        static vise_status_t VISE_CALL unregister_tick(void*, vise_handle_t) noexcept;
        static vise_status_t VISE_CALL query(void*, vise_str_view_t, int32_t*) noexcept;
        static vise_status_t VISE_CALL register_ui(void*, vise_str_view_t, vise_ui_fn,
                                                     void*, vise_handle_t*) noexcept;
        static vise_status_t VISE_CALL unregister_ui(void*, vise_handle_t) noexcept;
        static vise_status_t VISE_CALL invoke_native(void*, uint64_t,
                                                     vise_native_ctx_v1*) noexcept;
        static vise_status_t VISE_CALL invoke_interface(void*, uint32_t, uint32_t,
                                                        vise_native_ctx_v1*) noexcept;
        static vise_status_t VISE_CALL resolve_native_name(void*, vise_str_view_t,
                                                           uint64_t*) noexcept;
        static vise_status_t VISE_CALL is_menu_open(void*, int32_t*) noexcept;
        static vise_status_t VISE_CALL target_image(void*,
                                                    vise_target_image_info_v1*) noexcept;
        static vise_status_t VISE_CALL input_assign_pad(void*, uint32_t, int32_t*) noexcept;
        static vise_status_t VISE_CALL input_route_ped(void*, const vise_entity_handle_v1*,
                                                       uint32_t) noexcept;
        static vise_status_t VISE_CALL view_split(void*, int32_t) noexcept;
        static vise_status_t VISE_CALL view_set_camera(void*, uint32_t,
                                                       const vise_view_camera_v1*) noexcept;

        Core& core_;
        const vise_host_api_v1 api_;
        vise_plugin_info_v1 info_{};
        StartDiagnostic start_diagnostic_{};
        vise::core::FaultReport last_fault_{};
        vise_plugin_shutdown_fn shutdown_ = nullptr;
        std::atomic<State> state_{State::stopped};
    };

private:
    struct Slot {
        Plugin* owner = nullptr;
        vise_tick_fn callback = nullptr;
        void* user = nullptr;
        uint32_t generation = 0;
    };

    struct UiSlot {
        Plugin* owner = nullptr;
        vise_ui_fn callback = nullptr;
        void* user = nullptr;
        uint32_t generation = 0;
        std::array<char, max_ui_tab_name> tab_name{};
        std::size_t tab_name_len = 0;
    };

    Slot* find(vise_handle_t handle) noexcept;
    void erase(Slot& slot) noexcept;
    UiSlot* find_ui(vise_handle_t handle) noexcept;
    void erase_ui(UiSlot& slot) noexcept;
    void clear(Plugin& owner) noexcept;
    vise_status_t add(Plugin& owner, vise_tick_fn callback, void* user,
                      vise_handle_t& handle) noexcept;
    vise_status_t add_ui(Plugin& owner, vise_str_view_t tab_name, vise_ui_fn callback,
                         void* user, vise_handle_t& handle) noexcept;

    std::array<Slot, tick_capacity> slots_{};
    std::array<vise_handle_t, tick_capacity> order_{};
    std::size_t count_ = 0;
    std::array<UiSlot, ui_capacity> ui_slots_{};
    std::array<vise_handle_t, ui_capacity> ui_order_{};
    std::size_t ui_count_ = 0;
    LogSink sink_;
    void* log_context_;
    const vise::core::NativeRegistry* native_registry_ = nullptr;
    vise::core::PlayerInputService* player_input_ = nullptr;
    vise::core::SplitViewService* split_view_ = nullptr;
    bool overlay_enabled_ = false;
    bool lifecycle_active_ = false;
    bool dispatching_ = false;
    bool in_script_tick_ = false;
    std::atomic<bool> menu_open_{false};
    std::atomic<bool> has_target_image_{false};
    uint64_t target_base_address_ = 0u;
    uint64_t target_image_size_ = 0u;
    uint32_t target_coff_timestamp_ = 0u;
    std::array<char, 64> target_build_{};
    std::size_t target_build_len_ = 0u;
    Plugin* active_callback_owner_ = nullptr;
};

} // namespace vise::offline
