#pragma once

// Split-screen experiments on the game's renderer (Windows only).
//
// VISE_SPLIT_VIEW selects a mode:
//   trace   log the frame's chunk build / close / render-thread order once
//   any of these joined by '+' (from 80 s in):
//     alt   draw every other frame from a second camera
//     cut   flag every frame a camera cut (no temporal mixing)
//     half  draw in the left half of the game view's window
//   split   alt+cut+half; presenting_view() tells the presenter which view a
//           picture is
//
// Everything here checks the expected bytes of each function it hooks or
// calls and stays off if any differ.

#include <vise/jump_hook.hpp>
#include <vise.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace vise::core {

class GameSplitView {
public:
    using LogFn = std::function<void(vise_log_level_t, const std::string&)>;

    GameSplitView() noexcept = default;
    ~GameSplitView();
    GameSplitView(const GameSplitView&) = delete;
    GameSplitView& operator=(const GameSplitView&) = delete;

    // Reads VISE_SPLIT_VIEW; does nothing (returns false) when it is unset.
    bool start(uintptr_t image_base, LogFn log);
    void stop() noexcept;

    // The view (0 or 1) of the chunk the render thread is drawing, read at a
    // present; -1 when split mode is not drawing two views.
    static int presenting_view() noexcept;

private:
    enum class Mode { off, trace, alt };
    enum Event : uint8_t { build_begin, build_end, close_chunk, handoff_begin, handoff_end, render_begin, render_end };

    static void build_detour();
    static void close_detour(void* mgr);
    static void handoff_detour(uint8_t kick);
    static void render_detour(void* thread);
    static void cam_apply_detour(void* frame, void* camera, void* viewport);

    void build_chunk() noexcept;
    void set_window(bool half) noexcept;
    void record(Event e) noexcept;
    void dump() noexcept;
    void log(vise_log_level_t level, const std::string& line) const;

    static std::atomic<GameSplitView*> instance_;

    uintptr_t base_ = 0;
    LogFn log_;
    Mode mode_ = Mode::off;
    bool alt_ = false;
    bool cut_ = false;
    bool half_ = false;
    bool window_set_ = false;
    std::array<float, 4> orig_window_{};
    std::atomic<int> frame_view_{-1};
    std::array<std::atomic<int>, 2> chunk_view_{};
    std::atomic<bool> presenting_split_{false};

    JumpHook build_hook_;
    JumpHook close_hook_;
    JumpHook handoff_hook_;
    JumpHook render_hook_;
    JumpHook cam_hook_;
    std::atomic<void*> cam_original_{nullptr};
    std::atomic<void*> close_original_{nullptr};
    std::atomic<void*> handoff_original_{nullptr};
    std::atomic<void*> render_original_{nullptr};

    struct Trace {
        int64_t us;
        uint32_t tid;
        uint8_t event;
        uint8_t d10;
        uint8_t d14;
    };
    static constexpr uint32_t kTraceSkip = 2000;  // events before recording (past loading)
    static constexpr uint32_t kTraceLen = 96;
    std::array<Trace, kTraceLen> trace_{};
    std::atomic<uint32_t> events_{0};
    std::atomic<bool> dumped_{false};
    std::atomic<uint32_t> frames_{0};
    std::atomic<uint32_t> alt_frames_{0};
    int64_t started_us_ = 0;
    std::atomic<bool> stack_logged_{false};
};

} // namespace vise::core
