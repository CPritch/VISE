#pragma once

// Local multiplayer input (ABI 1.3, capability "player_input").
//
// The game builds its input users for up to 4 controllers, but only drives
// one player control. This service lets a plugin give a second controller to
// an input user slot, and route a ped's player controls to that slot. The
// game-specific implementation lives in the Windows core (player_input.cpp);
// Core only forwards plugin calls and ends a plugin's routes when it stops.

#include <vise.h>

#include <cstdint>

namespace vise::core {

class PlayerInputService {
public:
    static constexpr uint32_t max_user_slots = 4;

    virtual ~PlayerInputService() = default;

    // Script thread only. user_slot is 1..max_user_slots-1.
    virtual vise_status_t assign_pad(uint32_t user_slot, int32_t& out_assigned) noexcept = 0;

    // Script thread only. user_slot 0 removes owner's route for ped.
    virtual vise_status_t route_ped(const void* owner, const vise_entity_handle_v1& ped,
                                    uint32_t user_slot) noexcept = 0;

    // Removes every route owner made. Called when a plugin stops or faults.
    virtual void release(const void* owner) noexcept = 0;
};

} // namespace vise::core
