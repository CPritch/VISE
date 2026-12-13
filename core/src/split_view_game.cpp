#include <vise/split_view_game.hpp>

#include <windows.h>
#include <intrin.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>

namespace vise::core {

std::atomic<GameSplitView*> GameSplitView::instance_{nullptr};

namespace {

// docs/re/split-screen.md (couch-vi).
constexpr uintptr_t kHandoff = 0x023CF6A0;       // (u8 kick): close the chunk, wait for / kick the render thread, build
constexpr uintptr_t kCamApply = 0x04A247E0;      // (cam frame*, camera*, CViewport*): apply the frame to the view
constexpr uintptr_t kWaitChunk = 0x017BD6E0;     // (semaphore*): mov edx,1; jmp 0x002A1BE0. The render thread
                                                 //   waits here for the closed chunk it draws next (both paths);
                                                 //   larp hooks the draw (0x043C38A0) itself. Replaced.
constexpr uintptr_t kSemaphoreWait = 0x002A1BE0; // (semaphore*, count)
constexpr uintptr_t kDrawListMgr = 0x09C3B740;   // DL manager*; its chunk semaphore* at +0x4C0
constexpr uintptr_t kMoveStick = 0x009628C0;     // (player task*, float mv[2]): the task ped's move stick, x right, y up
constexpr uintptr_t kFrameForward = 0x0A02CF50;  // the frame camera's forward row (0x0A02CF40 + 0x10)
constexpr uintptr_t kLocalPlayerPed = 0x0AB56E38; // CPed* g_LocalPlayerPed
constexpr uintptr_t kUpdateIndex = 0x0A210D10;   // u32, chunk being built (flipped as it closes)
constexpr uintptr_t kRenderIndex = 0x0A210D14;   // u32, chunk being drawn (flipped when drawn)
constexpr uintptr_t kComposite = 0x00125BA0;     // (target*, u8): blends a 2D target over the back buffer
constexpr uintptr_t kHudCompositeReturn = 0x00FDADB9; // after the HUD phase's call of it (0x00FDAAE0, single
                                                       //   plane: the interface target over the frame)
constexpr uintptr_t kFrameCamFlags = 0x0A02CFE4; // u16 flags of the frame's camera (0x0A02CF40 + 0xA4)
constexpr uint16_t kCut = 0xC;                   // tested by 0x04DACD70 "camera cut this frame"

constexpr uint8_t kHandoffBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x35, 0x92, 0xC0};
constexpr uint8_t kWaitBytes[] = {0xBA, 0x01, 0x00, 0x00, 0x00, 0xE9, 0xF6, 0x44, 0xAE, 0xFE};
constexpr uint8_t kMoveStickBytes[] = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x38, 0x48, 0x89, 0xCB};
constexpr uint8_t kCompositeBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53};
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

// Heading of a forward vector, the game's convention: 0 looks along +y,
// positive turns left (forward = (-sin h, cos h)).
float heading_of(float x, float y)
{
    return std::atan2(-x, y);
}

void put3(uint8_t* frame, size_t at, const float (&v)[3])
{
    auto* f = reinterpret_cast<float*>(frame + at);
    f[0] = v[0];
    f[1] = v[1];
    f[2] = v[2];
}

// Puts a view camera into a camera frame, its position relative to the
// frame's own sector.
void put_camera(uint8_t* f, const vise_view_camera_v1& cam)
{
    const auto* sectors = reinterpret_cast<const int16_t*>(f + kPosition + 12);
    auto* pos = reinterpret_cast<float*>(f + kPosition);
    put3(f, kRight, cam.right);
    put3(f, kForward, cam.forward);
    put3(f, kUp, cam.up);
    pos[0] = cam.position[0] - kSector * static_cast<float>(sectors[0]);
    pos[1] = cam.position[1] - kSector * static_cast<float>(sectors[1]);
    pos[2] = cam.position[2];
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
    std::string failed;
    auto install = [&](const char* name, JumpHook& hook, uintptr_t rva, void* detour, std::span<const uint8_t> bytes,
                       size_t move, std::atomic<void*>* original) {
        if (!failed.empty())
            return;
        if (!hook.install(at(rva), detour, bytes, move, std::nullopt, &err, original))
            failed = name;
    };
    install("handoff", handoff_hook_, kHandoff, reinterpret_cast<void*>(&handoff_detour), kHandoffBytes, 7,
            &handoff_original_);
    install("cam", cam_hook_, kCamApply, reinterpret_cast<void*>(&cam_apply_detour), kCamApplyBytes, 9,
            &cam_original_);
    install("wait", wait_hook_, kWaitChunk, reinterpret_cast<void*>(&wait_detour), kWaitBytes, 0, nullptr);
    install("move", move_hook_, kMoveStick, reinterpret_cast<void*>(&move_stick_detour), kMoveStickBytes, 9,
            &move_original_);
    install("composite", composite_hook_, kComposite, reinterpret_cast<void*>(&composite_detour), kCompositeBytes, 8,
            &composite_original_);
    const bool ok = failed.empty();
    if (!ok)
        err = failed + ": " + err;
    if (!ok) {
        for (const auto& [name, rva] : {std::pair{"handoff", kHandoff}, std::pair{"cam", kCamApply},
                                        std::pair{"wait", kWaitChunk},
                                        std::pair{"move", kMoveStick}, std::pair{"composite", kComposite}}) {
            const auto* b = static_cast<const uint8_t*>(at(rva));
            char line[96];
            std::snprintf(line, sizeof line, "%s %08llX: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X",
                          name, static_cast<unsigned long long>(rva), b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                          b[8], b[9], b[10], b[11]);
            this->log(VISE_LOG_INFO, line);
        }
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
    (void)composite_hook_.uninstall();
    (void)move_hook_.uninstall();
    (void)wait_hook_.uninstall();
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
        steer_.store(false, std::memory_order_relaxed);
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
    if (camera) {
        camera_ = *camera;
        heading_.store(heading_of(camera->forward[0], camera->forward[1]), std::memory_order_relaxed);
    }
    steer_.store(has_camera_, std::memory_order_relaxed);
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

int GameSplitView::drawing_view() noexcept
{
    auto* self = instance_.load(std::memory_order_acquire);
    return self ? self->drawing_view_.load(std::memory_order_relaxed) : -1;
}

bool GameSplitView::active() noexcept
{
    auto* self = instance_.load(std::memory_order_acquire);
    return self && self->split_active();
}

// The HUD phase lays the interface over the frame (single plane). A view-1
// frame shows player 2's view: player 1's interface is left off it.
uint64_t GameSplitView::composite_detour(void* a, uint64_t b, uint64_t c, uint64_t d)
{
    auto* self = instance_.load(std::memory_order_acquire);
    using Fn = uint64_t (*)(void*, uint64_t, uint64_t, uint64_t);
    const auto original = reinterpret_cast<Fn>(self->composite_original_.load(std::memory_order_acquire));
    if (_ReturnAddress() == reinterpret_cast<void*>(self->base_ + kHudCompositeReturn) &&
        GetCurrentThreadId() == self->render_thread_.load(std::memory_order_relaxed) &&
        self->drawing_view_.load(std::memory_order_relaxed) == 1)
        return 0;
    return original(a, b, c, d);
}

// The render thread has taken the closed chunk it draws next: the one the
// render index names (flipped only once it is drawn). Its view holds while
// the chunk's lists are recorded, until the next chunk is taken.
void GameSplitView::note_drawing() noexcept
{
    const uint32_t d14 = *reinterpret_cast<uint32_t*>(base_ + kRenderIndex) & 1;
    drawing_view_.store(chunk_view_[d14].load(std::memory_order_relaxed), std::memory_order_relaxed);
}

uint64_t GameSplitView::wait_detour(void* semaphore)
{
    auto* self = instance_.load(std::memory_order_acquire);
    // Only the chunk semaphore ([DL manager]+0x4C0); 0x057C3174 waits on another.
    if (auto* mgr = *reinterpret_cast<uint8_t**>(self->base_ + kDrawListMgr);
        mgr && semaphore == *reinterpret_cast<void**>(mgr + 0x4C0))
        self->render_thread_.store(GetCurrentThreadId(), std::memory_order_relaxed);
    const uint64_t r = reinterpret_cast<uint64_t (*)(void*, uint32_t)>(self->base_ + kSemaphoreWait)(semaphore, 1);
    if (self->render_thread_.load(std::memory_order_relaxed) == GetCurrentThreadId())
        self->note_drawing();
    return r;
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
        put_camera(f, cam);
    } else if (self->test_ && !self->split_.load(std::memory_order_relaxed)) {
        pos[0] += 3.0f;
        pos[2] += 6.0f;
    }
    original(frame, camera, viewport);
    std::memcpy(f, saved, kFrameBytes);
    const uint32_t n = self->second_frames_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || n == 300 || n == 3000) {
        const auto u32 = [&](uintptr_t rva) { return *reinterpret_cast<const uint32_t*>(self->base_ + rva); };
        char sizes[160];
        std::snprintf(sizes, sizeof sizes, "; output %ux%u, render %ux%u, interface %ux%u, plane flag %u",
                      u32(0x08FDC560), u32(0x091AC9FC), u32(0x099FECF8), u32(0x099FECFC), u32(0x092D7924),
                      u32(0x092D7928), *reinterpret_cast<const uint8_t*>(self->base_ + 0x0A9438F4));
        self->log(VISE_LOG_INFO, "view 1 frame " + std::to_string(n) + (has_camera ? " (own camera)" : "") + sizes);
    }
}

// The move stick of a player task's ped (read by the on-foot player task,
// which turns it into a heading relative to the frame's camera, view 0).
// With view 1 on its own camera, a ped other than the local player's (player
// 2's) has its stick turned by the angle from view 0's heading to view 1's,
// so it steers relative to view 1.
void GameSplitView::move_stick_detour(void* task, float* mv)
{
    auto* self = instance_.load(std::memory_order_acquire);
    reinterpret_cast<void (*)(void*, float*)>(self->move_original_.load(std::memory_order_acquire))(task, mv);
    if (!self->steer_.load(std::memory_order_relaxed) || !self->split_.load(std::memory_order_relaxed) || !mv)
        return;
    void* ped = *reinterpret_cast<void**>(static_cast<uint8_t*>(task) + 0x10);
    if (!ped || ped == *reinterpret_cast<void**>(self->base_ + kLocalPlayerPed))
        return;
    const auto* f = reinterpret_cast<const float*>(self->base_ + kFrameForward);
    const float d = self->heading_.load(std::memory_order_relaxed) - heading_of(f[0], f[1]);
    const float c = std::cos(d), s = std::sin(d);
    const float x = mv[0], y = mv[1];
    mv[0] = x * c - y * s;
    mv[1] = x * s + y * c;
}

} // namespace vise::core
