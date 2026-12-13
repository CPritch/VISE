#pragma once

// Split screen (ABI 1.4, capability "split_view").
//
// The game draws one camera into one view. This service has it draw a second
// camera on alternate frames (each frame a camera cut, so temporal effects
// keep the two apart) and tags each frame with its view for the presenter,
// which places the two side by side. The game-specific implementation lives
// in the Windows core (split_view_game.cpp); Core only forwards plugin calls
// and ends a plugin's split when it stops.

#include <vise.h>

#include <cstdint>

namespace vise::core {

class SplitViewService {
public:
    virtual ~SplitViewService() = default;

    // Script thread only. One plugin owns the split at a time.
    virtual vise_status_t set_split(const void* owner, bool on) noexcept = 0;

    // Script thread only. view is 1; camera nullptr follows view 0.
    virtual vise_status_t set_camera(const void* owner, uint32_t view,
                                     const vise_view_camera_v1* camera) noexcept = 0;

    // Ends owner's split. Called when a plugin stops or faults.
    virtual void release(const void* owner) noexcept = 0;
};

} // namespace vise::core
