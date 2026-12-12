#pragma once

// Game implementation of PlayerInputService for build 1.0.2.1 (Windows x64).
//
// - assign_pad moves an unclaimed controller into an input user slot with the
//   game's own input user manager functions.
// - route_ped hooks the ped -> player control lookup. For a routed ped it
//   returns a shadow copy of the player control whose values VISE fills each
//   script tick from that user slot's pad.
//
// Every game function it calls or hooks is checked against its expected bytes
// at start(); on any mismatch the service is not offered.

#include <vise/jump_hook.hpp>
#include <vise/player_input.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace vise::core {

class GamePlayerInput final : public PlayerInputService {
public:
    using LogFn = std::function<void(vise_log_level_t, const std::string&)>;

    GamePlayerInput() noexcept = default;
    ~GamePlayerInput() override;
    GamePlayerInput(const GamePlayerInput&) = delete;
    GamePlayerInput& operator=(const GamePlayerInput&) = delete;

    // Checks the game image. Returns false (and logs why) if anything differs.
    bool start(uintptr_t image_base, uint64_t image_size, LogFn log);
    // Removes the hook. Shadow controls stay allocated: a game thread may
    // still hold a pointer it got from the lookup.
    void stop() noexcept;

    // Script thread, once per tick before plugins run: resolves routed peds
    // and fills each routed user slot's shadow control from its pad.
    void tick() noexcept;

    vise_status_t assign_pad(uint32_t user_slot, int32_t& out_assigned) noexcept override;
    vise_status_t route_ped(const void* owner, const vise_entity_handle_v1& ped,
                            uint32_t user_slot) noexcept override;
    void release(const void* owner) noexcept override;

private:
    struct Route {
        const void* owner = nullptr;
        vise_entity_handle_v1 ped{};
        uint32_t user_slot = 0;
    };

    // One per user slot; [0] is unused (slot 0 is the game's own control).
    struct Shadow {
        uint8_t* control = nullptr;
        uint8_t* table = nullptr;
        uint32_t values = 0;
        uint64_t built_from = 0;  // PC's value table pointer when built
        uint32_t last_active = 0;
        uint32_t bound = 0;
        uint32_t dev_slot = 0;
        void* pad = nullptr;
        std::vector<void*> owned;
    };

    static void* control_for_ped_detour(void* ped, bool check_disabled);
    void* resolve_ped(const vise_entity_handle_v1& ped) const noexcept;
    bool build_shadow(Shadow& s) noexcept;
    void fill_shadow(Shadow& s, uint32_t user_slot) noexcept;
    bool install_hook() noexcept;
    // Makes a routed ped player-capable: its own C33 (player control
    // component) and the C12 player bit. Returns false if it could not.
    bool promote(void* ped) noexcept;
    void demote(void* ped) noexcept;
    bool ensure_player_task(void* ped) noexcept;
    void log(vise_log_level_t level, const std::string& line) const;

    uintptr_t base_ = 0;
    LogFn log_;
    bool started_ = false;

    std::mutex routes_mutex_;
    std::vector<Route> routes_;

    // Read by the detour on any thread.
    struct Live {
        std::atomic<void*> ped{nullptr};
        std::atomic<void*> control{nullptr};
    };
    std::array<Live, max_user_slots> live_{};

    std::array<Shadow, max_user_slots> shadows_{};
    std::atomic<uint64_t> routed_hits_{0};
    std::atomic<uint64_t> asked_{0};
    std::atomic<uint64_t> onfoot_asked_{0};  // from the on-foot player task (diagnostic)
    uint64_t onfoot_logged_ = 0;
    // Who asks for a routed ped's control (diagnostic): return RVAs and counts.
    static constexpr std::size_t kCallers = 96;
    std::array<std::atomic<uintptr_t>, kCallers> caller_rva_{};
    std::array<std::atomic<uint32_t>, kCallers> caller_count_{};
    bool callers_logged_ = false;
    std::atomic<uint64_t> refused_{0};
    std::array<void*, max_user_slots> promoted_{};
    std::array<vise_entity_handle_v1, max_user_slots> promoted_handle_{};
    uint64_t logged_hits_ = 0;
    uint32_t ticks_ = 0;
    uint32_t task_posts_ = 0;
    uint64_t last_mask_[2] = {};
    uint64_t last_sig_ = 0;
    std::array<bool, max_user_slots> resolved_{};
    JumpHook hook_;
    JumpHook pool_hook_;
    // Local-player-only systems that run from each player ped's update job;
    // a second player ped would run them concurrently (double free).
    JumpHook local_only_hook_;
    std::atomic<void*> local_only_original_{nullptr};
    static void local_only_detour(void* ped);
    JumpHook post_request_hook_;
    std::atomic<void*> post_request_original_{nullptr};
    std::atomic<uint32_t> dropped_requests_{0};
    static void post_request_detour(void* mgr, void* out, uint8_t* req);
    JumpHook set_task_hook_;
    std::atomic<void*> set_task_original_{nullptr};
    std::atomic<uint32_t> set_task_logged_{0};
    std::array<std::atomic<uint64_t>, 64> set_task_seen_{};
    static void set_task_detour(uint8_t* tree, uint8_t* task, uint32_t slot);
    static uint32_t pool_size_detour(void* table, uint32_t count, uint32_t hash, uint32_t def);
    bool pools_have_room(std::string& why) const noexcept;
    std::atomic<void*> original_{nullptr};

    static std::atomic<GamePlayerInput*> instance_;
};

} // namespace vise::core
