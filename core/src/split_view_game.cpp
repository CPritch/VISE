#include <vise/split_view_game.hpp>

#include <windows.h>

#include <cstdlib>
#include <cstring>
#include <span>

namespace vise::core {

std::atomic<GameSplitView*> GameSplitView::instance_{nullptr};

namespace {

// docs/re/split-screen.md (couch-vi).
constexpr uintptr_t kHandoff = 0x023CF6A0;       // (u8 kick): close the chunk, wait for / kick the render thread, build
constexpr uintptr_t kCamApply = 0x04A247E0;      // (cam frame*, camera*, CViewport*): apply the frame to the view
constexpr uintptr_t kUpdateIndex = 0x0A210D10;   // u32, chunk being built (flipped as it closes)
constexpr uintptr_t kRenderIndex = 0x0A210D14;   // u32, chunk being drawn (flipped when drawn)
constexpr uintptr_t kFrameCamFlags = 0x0A02CFE4; // u16 flags of the frame's camera (0x0A02CF40 + 0xA4)
constexpr uint16_t kCut = 0xC;                   // tested by 0x04DACD70 "camera cut this frame"

constexpr uint8_t kHandoffBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x35, 0x92, 0xC0};
constexpr uint8_t kCamApplyBytes[] = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x48, 0xC5, 0xF8, 0x29};

// Camera frame (0x0A02CF40 layout, also the object 0x04A247E0 takes): rows
// right +0x00, forward +0x10, up +0x20 (xyz, w left as is); position +0x30
// as x, y, z floats plus int16 counts of 32 m added to x and y in its top
// four bytes (decoded by 0x04F2B0E0); flags +0xA4.
constexpr size_t kRight = 0x00, kForward = 0x10, kUp = 0x20, kPosition = 0x30, kFlags = 0xA4;
constexpr size_t kFrameBytes = 0x40;
constexpr float kSector = 32.0f;

constexpr int64_t kTestAfterUs = 80'000'000;  // VISE_SPLIT_VIEW: from start, past loading

int64_t now_us()
{
    static const int64_t freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return c.QuadPart * 1000000 / freq;
}

void put3(uint8_t* frame, size_t at, const float (&v)[3])
{
    auto* f = reinterpret_cast<float*>(frame + at);
    f[0] = v[0];
    f[1] = v[1];
    f[2] = v[2];
}

} // namespace

GameSplitView::~GameSplitView()
{
    stop();
}

void GameSplitView::log(vise_log_level_t level, const std::string& line) const
{
    if (log_)
        log_(level, "split_view: " + line);
}

bool GameSplitView::start(uintptr_t image_base, LogFn log)
{
    base_ = image_base;
    log_ = std::move(log);
    started_us_ = now_us();
    instance_.store(this, std::memory_order_release);

    auto at = [&](uintptr_t rva) { return reinterpret_cast<void*>(base_ + rva); };
    std::string err;
    bool ok = handoff_hook_.install(at(kHandoff), reinterpret_cast<void*>(&handoff_detour),
                                    std::span<const uint8_t>(kHandoffBytes), 7, std::nullopt, &err,
                                    &handoff_original_);
    ok = ok && cam_hook_.install(at(kCamApply), reinterpret_cast<void*>(&cam_apply_detour),
                                 std::span<const uint8_t>(kCamApplyBytes), 9, std::nullopt, &err,
                                 &cam_original_);
    if (!ok) {
        this->log(VISE_LOG_ERROR, "hook install failed: " + err + "; split screen unavailable");
        stop();
        return false;
    }
    char buf[16] = {};
    const DWORD n = GetEnvironmentVariableA("VISE_SPLIT_VIEW", buf, sizeof buf);
    test_ = n > 0 && n < sizeof buf && std::strcmp(buf, "split") == 0;
    this->log(VISE_LOG_INFO, test_ ? "ready; VISE_SPLIT_VIEW=split: test split from 80 s" : "ready");
    return true;
}

void GameSplitView::stop() noexcept
{
    split_.store(false, std::memory_order_relaxed);
    (void)cam_hook_.uninstall();
    (void)handoff_hook_.uninstall();
}

vise_status_t GameSplitView::set_split(const void* owner, bool on) noexcept
{
    if (owner_ && owner_ != owner)
        return VISE_ERR_UNAVAILABLE;
    owner_ = on ? owner : nullptr;
    if (split_.exchange(on, std::memory_order_relaxed) != on)
        log(VISE_LOG_INFO, on ? "split on" : "split off");
    if (!on) {
        std::lock_guard lock(camera_mutex_);
        has_camera_ = false;
    }
    return VISE_OK;
}

vise_status_t GameSplitView::set_camera(const void* owner, uint32_t view,
                                        const vise_view_camera_v1* camera) noexcept
{
    if (view != 1)
        return VISE_ERR_INVALID_ARG;
    if (owner_ != owner)
        return VISE_ERR_UNAVAILABLE;
    std::lock_guard lock(camera_mutex_);
    has_camera_ = camera != nullptr;
    if (camera)
        camera_ = *camera;
    return VISE_OK;
}

void GameSplitView::release(const void* owner) noexcept
{
    if (owner_ == owner)
        (void)set_split(owner, false);
}

bool GameSplitView::split_active() const noexcept
{
    return split_.load(std::memory_order_relaxed) || (test_ && now_us() - started_us_ >= kTestAfterUs);
}

int GameSplitView::presenting_view() noexcept
{
    auto* self = instance_.load(std::memory_order_acquire);
    if (!self || self->frame_view_.load(std::memory_order_relaxed) < 0)
        return -1;
    const uint32_t d14 = *reinterpret_cast<uint32_t*>(self->base_ + kRenderIndex) & 1;
    return self->chunk_view_[d14].load(std::memory_order_relaxed);
}

// The frame's update -> render handoff (once per frame from 0x00812620 with
// kick = 1): close the chunk if open, wait for the render thread to finish
// the previous chunk, reopen, then build and close this frame's chunk in the
// buffer the update index names on entry. Calling it twice per frame (a
// second chunk with another camera) stalls the render thread for good on the
// third frame, so views alternate frames instead.
void GameSplitView::handoff_detour(uint8_t kick)
{
    auto* self = instance_.load(std::memory_order_acquire);
    const auto original =
        reinterpret_cast<void (*)(uint8_t)>(self->handoff_original_.load(std::memory_order_acquire));
    if (kick) {
        const uint32_t d10 = *reinterpret_cast<uint32_t*>(self->base_ + kUpdateIndex) & 1;
        self->chunk_view_[d10].store(self->frame_view_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    original(kick);
    if (kick)
        self->frames_.fetch_add(1, std::memory_order_relaxed);
}

// Applies the frame's camera to the game viewport (from 0x00A81940, once per
// frame, before visibility and the draw lists are built). With the split on,
// odd frames are drawn from view 1's camera; every frame is a cut.
void GameSplitView::cam_apply_detour(void* frame, void* camera, void* viewport)
{
    auto* self = instance_.load(std::memory_order_acquire);
    const auto original = reinterpret_cast<void (*)(void*, void*, void*)>(
        self->cam_original_.load(std::memory_order_acquire));
    if (!self->split_active()) {
        self->frame_view_.store(-1, std::memory_order_relaxed);
        original(frame, camera, viewport);
        return;
    }
    auto* f = static_cast<uint8_t*>(frame);
    *reinterpret_cast<uint16_t*>(self->base_ + kFrameCamFlags) |= kCut;
    *reinterpret_cast<uint16_t*>(f + kFlags) |= kCut;
    const bool second = self->frames_.load(std::memory_order_relaxed) & 1;
    self->frame_view_.store(second ? 1 : 0, std::memory_order_relaxed);
    if (!second) {
        original(frame, camera, viewport);
        return;
    }

    uint8_t saved[kFrameBytes];
    std::memcpy(saved, f, kFrameBytes);
    bool has_camera = false;
    vise_view_camera_v1 cam{};
    {
        std::lock_guard lock(self->camera_mutex_);
        has_camera = self->has_camera_;
        cam = self->camera_;
    }
    auto* pos = reinterpret_cast<float*>(f + kPosition);
    if (has_camera) {
        const auto* sectors = reinterpret_cast<const int16_t*>(f + kPosition + 12);
        put3(f, kRight, cam.right);
        put3(f, kForward, cam.forward);
        put3(f, kUp, cam.up);
        pos[0] = cam.position[0] - kSector * static_cast<float>(sectors[0]);
        pos[1] = cam.position[1] - kSector * static_cast<float>(sectors[1]);
        pos[2] = cam.position[2];
    } else if (self->test_ && !self->split_.load(std::memory_order_relaxed)) {
        pos[0] += 3.0f;
        pos[2] += 6.0f;
    }
    original(frame, camera, viewport);
    std::memcpy(f, saved, kFrameBytes);
    const uint32_t n = self->second_frames_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || n == 300 || n == 3000)
        self->log(VISE_LOG_INFO, "view 1 frame " + std::to_string(n) + (has_camera ? " (own camera)" : ""));
}

} // namespace vise::core
