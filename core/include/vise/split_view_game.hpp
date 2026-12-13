#pragma once

// Split screen on the game's renderer (Windows only; ABI 1.4 "split_view").
//
// The game draws one camera into one viewport per frame. With the split on,
// frames alternate between the game's camera (view 0) and a second camera
// (view 1), applied where the frame's camera goes to the viewport, before
// visibility and the draw lists are built. Every frame is flagged a camera
// cut so temporal effects (anti-aliasing history, exposure, motion blur) do
// not mix the views. Each frame's draw-list chunk is tagged with its view,
// and drawing_view() tells the presenter (vise_split_view_drawing_view) the
// view of the chunk whose lists are being recorded. Player 2's move stick is turned
// to steer relative to view 1's camera.
//
// VISE_SPLIT_VIEW=split turns the split on from 80 s in without a plugin,
// with view 1 the game camera moved up and to the side (for testing).
//
// Everything here checks the expected bytes of each function it hooks or
// calls and stays off if any differ.

#include <vise/jump_hook.hpp>
#include <vise/split_view.hpp>
#include <vise.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace vise::core {

class GameSplitView final : public SplitViewService {
public:
    using LogFn = std::function<void(vise_log_level_t, const std::string&)>;

    GameSplitView() noexcept = default;
    ~GameSplitView() override;
    GameSplitView(const GameSplitView&) = delete;
    GameSplitView& operator=(const GameSplitView&) = delete;

    // Installs the hooks; false (and nothing installed) if any bytes differ.
    bool start(uintptr_t image_base, LogFn log);
    void stop() noexcept;

    vise_status_t set_split(const void* owner, bool on) noexcept override;
    vise_status_t set_camera(const void* owner, uint32_t view,
                             const vise_view_camera_v1* camera) noexcept override;
    void release(const void* owner) noexcept override;

    // The view (0 or 1) of the chunk the render thread is drawing, whose
    // lists are being recorded; -1 for a chunk drawn with the split off.
    static int drawing_view() noexcept;
    // The split is on (asked for, or the test split's time has come).
    static bool active() noexcept;

private:
    static void handoff_detour(uint8_t kick);
    static void cam_apply_detour(void* frame, void* camera, void* viewport);
    static void move_stick_detour(void* task, float* mv);
    static uint64_t wait_detour(void* semaphore);
    static uint64_t composite_detour(void* a, uint64_t b, uint64_t c, uint64_t d);
    void note_drawing() noexcept;

    bool split_active() const noexcept;
    void log(vise_log_level_t level, const std::string& line) const;

    static std::atomic<GameSplitView*> instance_;

    uintptr_t base_ = 0;
    LogFn log_;

    JumpHook handoff_hook_;
    JumpHook cam_hook_;
    JumpHook move_hook_;
    JumpHook wait_hook_;
    JumpHook composite_hook_;
    std::atomic<void*> composite_original_{nullptr};
    std::atomic<void*> move_original_{nullptr};
    std::atomic<void*> handoff_original_{nullptr};
    std::atomic<void*> cam_original_{nullptr};

    // Set by a plugin (owner_) or the VISE_SPLIT_VIEW test switch.
    std::atomic<bool> split_{false};
    const void* owner_ = nullptr;
    bool test_ = false;
    int64_t started_us_ = 0;

    mutable std::mutex camera_mutex_;
    bool has_camera_ = false;
    vise_view_camera_v1 camera_{};
    std::atomic<bool> steer_{false};      // view 1 has its own camera
    std::atomic<float> heading_{0.0f};    // view 1's heading

    std::atomic<uint32_t> frames_{0};
    std::atomic<uint32_t> second_frames_{0};
    std::atomic<int> frame_view_{-1};
    std::array<std::atomic<int>, 2> chunk_view_{};
    std::atomic<int> drawing_view_{-1};
    std::atomic<uint32_t> render_thread_{0};
};

} // namespace vise::core
