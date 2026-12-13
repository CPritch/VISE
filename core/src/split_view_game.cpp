#include <vise/split_view_game.hpp>

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>

namespace vise::core {

std::atomic<GameSplitView*> GameSplitView::instance_{nullptr};

namespace {

// docs/re/split-screen.md (couch-vi): the frame's draw-list "chunk" pipeline.
constexpr uintptr_t kBuildChunk = 0x03D97300;    // graph B + close chunk; replaced, not trampolined
constexpr uintptr_t kCloseChunk = 0x00511A80;    // (drawlist mgr*): terminate, release, flip 0A210D10
constexpr uintptr_t kHandoff = 0x023CF6A0;       // (u8): close if open, wait/kick render thread, open
constexpr uintptr_t kRenderFrame = 0x023CF210;   // (render thread*): one render-thread loop iteration
constexpr uintptr_t kCamApply = 0x04A247E0;      // (cam frame*, camera*, CViewport*): apply the frame to the view
constexpr uintptr_t kFrameCamFlags = 0x0A02CFE4; // u16 flags of the frame's camera (0x0A02CF40 + 0xA4); 0xC = cut
constexpr uint16_t kCut = 0xC;
constexpr uintptr_t kGameViewport = 0x0A94D9F0;  // CViewport* of the game view; grcViewport at +0x10
constexpr uintptr_t kSetWindow = 0x05B02F40;     // (grcViewport*, x, y, w, h), normalized to the screen
constexpr uintptr_t kScreenW = 0x0A9438CC;       // i32
constexpr uintptr_t kScreenH = 0x0A9438D0;       // i32                    // tested by 0x04DACD70 "camera cut this frame"
constexpr uintptr_t kUpdateIndex = 0x0A210D10;   // u32, flipped per closed chunk
constexpr uintptr_t kRenderIndex = 0x0A210D14;   // u32, flipped per rendered chunk
// Callees of the replaced build function.
constexpr uintptr_t kBuildPre = 0x026786C0;
constexpr uintptr_t kGraphB = 0x093F3628;        // graph object*
constexpr uintptr_t kRunGraphB = 0x02097AC0;     // (graph*)
constexpr uintptr_t kFinishGraphB = 0x03D97350;  // (graph*): wait, close the chunk
constexpr uintptr_t kFrameFlags = 0x075DE450;    // object; vfunc+0xA0 -> bool
constexpr uintptr_t kBuildPost = 0x023CA960;     // (u8)

constexpr uint8_t kBuildBytes[] = {
    0x48, 0x83, 0xEC, 0x28, 0xE8, 0xB7, 0x13, 0x8E, 0xFE, 0x48, 0x8B, 0x0D, 0x18, 0xC3, 0x65, 0x05,
    0xE8, 0xAB, 0x07, 0x30, 0xFE, 0x48, 0x8B, 0x0D, 0x0C, 0xC3, 0x65, 0x05, 0xE8, 0x2F, 0x00, 0x00,
    0x00, 0x48, 0x8B, 0x05, 0x28, 0x71, 0x84, 0x03, 0x48, 0x8D, 0x0D, 0x21, 0x71, 0x84, 0x03, 0xFF,
    0x90, 0xA0, 0x00, 0x00, 0x00, 0x84, 0xC0, 0x74, 0x0B, 0xB1, 0x01, 0x48, 0x83, 0xC4, 0x28, 0xE9};
constexpr uint8_t kCloseBytes[] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x01, 0x48, 0x89, 0xCE, 0xFF};
constexpr uint8_t kHandoffBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x35, 0x92, 0xC0};
constexpr uint8_t kRenderBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x81, 0xB8, 0x00};
// sub rsp,0x38, a 9-byte TLS read larp rewrites, then vmovss xmm0,[rsp+0x60].
constexpr uint8_t kSetWindowHead[] = {0x48, 0x83, 0xEC, 0x38};
constexpr uint8_t kSetWindowTail[] = {0xC5, 0xFA, 0x10, 0x44, 0x24, 0x60};
constexpr uint8_t kCamApplyBytes[] = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x48, 0xC5, 0xF8, 0x29};

constexpr int64_t kAltAfterUs = 80'000'000;  // from start, past loading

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

const char* event_name(uint8_t e)
{
    static const char* const names[] = {"build+", "build-", "close", "handoff+", "handoff-", "render+", "render-"};
    return e < sizeof names / sizeof names[0] ? names[e] : "?";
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
    char buf[32] = {};
    const DWORD n = GetEnvironmentVariableA("VISE_SPLIT_VIEW", buf, sizeof buf);
    if (n == 0 || n >= sizeof buf)
        return false;
    base_ = image_base;
    log_ = std::move(log);
    // "trace", or any of alt / cut / half joined by '+'; "split" = all three.
    const std::string spec = std::strcmp(buf, "split") == 0 ? std::string("alt+cut+half") : std::string(buf);
    if (spec == "trace") {
        mode_ = Mode::trace;
    } else {
        size_t at_pos = 0;
        while (at_pos <= spec.size()) {
            const size_t end = (std::min)(spec.find('+', at_pos), spec.size());
            const std::string tok = spec.substr(at_pos, end - at_pos);
            if (tok == "alt")
                alt_ = true;
            else if (tok == "cut")
                cut_ = true;
            else if (tok == "half")
                half_ = true;
            else {
                this->log(VISE_LOG_WARN, "unknown option '" + tok + "'; off");
                return false;
            }
            at_pos = end + 1;
        }
        mode_ = Mode::alt;
    }
    started_us_ = now_us();
    instance_.store(this, std::memory_order_release);

    auto at = [&](uintptr_t rva) { return reinterpret_cast<void*>(base_ + rva); };
    std::string err;
    bool ok = build_hook_.install(at(kBuildChunk), reinterpret_cast<void*>(&build_detour),
                                  std::span<const uint8_t>(kBuildBytes), 0, std::nullopt, &err);
    ok = ok && close_hook_.install(at(kCloseChunk), reinterpret_cast<void*>(&close_detour),
                                   std::span<const uint8_t>(kCloseBytes), 5, std::nullopt, &err,
                                   &close_original_);
    ok = ok && handoff_hook_.install(at(kHandoff), reinterpret_cast<void*>(&handoff_detour),
                                     std::span<const uint8_t>(kHandoffBytes), 7, std::nullopt, &err,
                                     &handoff_original_);
    ok = ok && render_hook_.install(at(kRenderFrame), reinterpret_cast<void*>(&render_detour),
                                    std::span<const uint8_t>(kRenderBytes), 7, std::nullopt, &err,
                                    &render_original_);
    ok = ok && cam_hook_.install(at(kCamApply), reinterpret_cast<void*>(&cam_apply_detour),
                                 std::span<const uint8_t>(kCamApplyBytes), 9, std::nullopt, &err,
                                 &cam_original_);
    if (ok && half_) {
        const auto* code = static_cast<const uint8_t*>(at(kSetWindow));
        if (std::memcmp(code, kSetWindowHead, sizeof kSetWindowHead) != 0 ||
            std::memcmp(code + 13, kSetWindowTail, sizeof kSetWindowTail) != 0) {
            ok = false;
            err = "window setter bytes differ";
        }
    }
    if (!ok) {
        this->log(VISE_LOG_ERROR, "hook install failed: " + err);
        stop();
        return false;
    }
    this->log(VISE_LOG_INFO, std::string("on, mode ") + buf);
    return true;
}

void GameSplitView::stop() noexcept
{
    presenting_split_.store(false, std::memory_order_relaxed);
    if (window_set_)
        set_window(false);
    (void)cam_hook_.uninstall();
    (void)render_hook_.uninstall();
    (void)handoff_hook_.uninstall();
    (void)close_hook_.uninstall();
    (void)build_hook_.uninstall();
    mode_ = Mode::off;
}

void GameSplitView::record(Event e) noexcept
{
    const uint32_t i = events_.fetch_add(1, std::memory_order_relaxed);
    if (i < kTraceSkip || i >= kTraceSkip + kTraceLen)
        return;
    Trace& t = trace_[i - kTraceSkip];
    t.us = now_us();
    t.tid = GetCurrentThreadId();
    t.event = e;
    t.d10 = static_cast<uint8_t>(*reinterpret_cast<uint32_t*>(base_ + kUpdateIndex));
    t.d14 = static_cast<uint8_t>(*reinterpret_cast<uint32_t*>(base_ + kRenderIndex));
    if (i == kTraceSkip + kTraceLen - 1)
        dump();
}

void GameSplitView::dump() noexcept
{
    if (dumped_.exchange(true))
        return;
    const int64_t t0 = trace_[0].us;
    for (const Trace& t : trace_) {
        char b[96];
        std::snprintf(b, sizeof b, "trace %+8lld us tid %5u %-9s d10=%u d14=%u",
                      static_cast<long long>(t.us - t0), t.tid, event_name(t.event), t.d10, t.d14);
        log(VISE_LOG_INFO, b);
    }
}

// One chunk: graph B builds the draw lists, then the chunk is closed (which
// releases it to the render thread and flips the update index).
void GameSplitView::build_chunk() noexcept
{
    const uintptr_t b = base_;
    reinterpret_cast<void (*)(void*)>(b + kRunGraphB)(*reinterpret_cast<void**>(b + kGraphB));
    reinterpret_cast<void (*)(void*)>(b + kFinishGraphB)(*reinterpret_cast<void**>(b + kGraphB));
}

void GameSplitView::build_detour()
{
    auto* self = instance_.load(std::memory_order_acquire);
    const uintptr_t b = self->base_;
    self->record(build_begin);
    if (self->mode_ == Mode::trace && !self->stack_logged_.exchange(true)) {
        void* frames[24] = {};
        const USHORT n = RtlCaptureStackBackTrace(0, 24, frames, nullptr);
        std::string line = "build called from:";
        for (USHORT i = 0; i < n; ++i) {
            const auto a = reinterpret_cast<uintptr_t>(frames[i]);
            char f[24];
            if (a >= b && a < b + 0x10000000)
                std::snprintf(f, sizeof f, " %08llX", static_cast<unsigned long long>(a - b));
            else
                std::snprintf(f, sizeof f, " ext");
            line += f;
        }
        self->log(VISE_LOG_INFO, line);
    }
    {
        const uint32_t d10 = *reinterpret_cast<uint32_t*>(b + kUpdateIndex) & 1;
        self->chunk_view_[d10].store(self->frame_view_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    reinterpret_cast<void (*)()>(b + kBuildPre)();
    self->build_chunk();
    auto* flags = reinterpret_cast<void*>(b + kFrameFlags);
    const bool post = (*reinterpret_cast<bool (***)(void*)>(flags))[0xA0 / 8](flags);
    self->record(build_end);
    if (post)
        reinterpret_cast<void (*)(uint8_t)>(b + kBuildPost)(1);
}

void GameSplitView::close_detour(void* mgr)
{
    auto* self = instance_.load(std::memory_order_acquire);
    if (self)
        self->record(close_chunk);
    reinterpret_cast<void (*)(void*)>(self->close_original_.load(std::memory_order_acquire))(mgr);
}

// The frame's update -> render handoff (called once per frame from 0x00812620
// with kick = 1): close the chunk if open, wait for the render thread to finish
// the previous chunk, reopen, then build and close this frame's chunk
// ([0x0A210CC0]->vfunc 0x38 -> 0x03D97300). Calling it twice per frame (a
// second chunk with the same camera) stalls the render thread for good on the
// third frame, so views alternate frames instead.
void GameSplitView::handoff_detour(uint8_t kick)
{
    auto* self = instance_.load(std::memory_order_acquire);
    const auto original =
        reinterpret_cast<void (*)(uint8_t)>(self->handoff_original_.load(std::memory_order_acquire));
    self->record(handoff_begin);
    original(kick);
    if (kick)
        self->frames_.fetch_add(1, std::memory_order_relaxed);
    self->record(handoff_end);
}

// Applies the frame's camera to the game viewport (from 0x00A81940, once per
// frame, before visibility and the draw lists are built). In alt mode every
// other frame is drawn from a second camera: for now the first one moved
// kAltOffset. Position at frame+0x30: x, y, z floats plus int16 sector
// counts for x and y in the top four bytes (scale 32, see 0x04F2B0E0).
void GameSplitView::cam_apply_detour(void* frame, void* camera, void* viewport)
{
    auto* self = instance_.load(std::memory_order_acquire);
    const auto original = reinterpret_cast<void (*)(void*, void*, void*)>(
        self->cam_original_.load(std::memory_order_acquire));
    const bool active = self->mode_ == Mode::alt && now_us() - self->started_us_ >= kAltAfterUs;
    const bool second = active && self->alt_ && (self->frames_.load(std::memory_order_relaxed) & 1);
    self->frame_view_.store(active ? (second ? 1 : 0) : -1, std::memory_order_relaxed);
    if (active && self->half_ && !self->window_set_) {
        self->set_window(true);
        self->presenting_split_.store(self->alt_, std::memory_order_relaxed);
    }
    if (active && self->cut_) {
        // Every frame is a cut, so temporal effects never mix the two views.
        *reinterpret_cast<uint16_t*>(self->base_ + kFrameCamFlags) |= kCut;
        *reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(frame) + 0xA4) |= kCut;
    }
    if (!second) {
        original(frame, camera, viewport);
        return;
    }
    auto* pos = reinterpret_cast<float*>(static_cast<uint8_t*>(frame) + 0x30);
    float saved[3] = {pos[0], pos[1], pos[2]};
    pos[0] += 3.0f;
    pos[2] += 6.0f;
    original(frame, camera, viewport);
    pos[0] = saved[0];
    pos[1] = saved[1];
    pos[2] = saved[2];
    const uint32_t n = self->alt_frames_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || n == 300 || n == 3000)
        self->log(VISE_LOG_INFO, "alt: second-camera frame " + std::to_string(n));
}

// The game view's window: the left half of its original window (both views
// draw there; the presenter places them), or the original back.
void GameSplitView::set_window(bool half) noexcept
{
    auto* vp = *reinterpret_cast<uint8_t**>(base_ + kGameViewport);
    if (!vp)
        return;
    uint8_t* g = vp + 0x10;
    auto f = [&](size_t o) { return *reinterpret_cast<float*>(g + o); };
    if (!window_set_) {
        orig_window_ = {f(0x718), f(0x71C), f(0x720), f(0x724)};
    }
    const float sw = static_cast<float>(*reinterpret_cast<int*>(base_ + kScreenW));
    const float sh = static_cast<float>(*reinterpret_cast<int*>(base_ + kScreenH));
    if (sw <= 0 || sh <= 0)
        return;
    const auto& o = orig_window_;
    const float w = half ? o[2] / 2 : o[2];
    reinterpret_cast<void (*)(void*, float, float, float, float)>(base_ + kSetWindow)(g, o[0] / sw, o[1] / sh, w / sw,
                                                                                    o[3] / sh);
    window_set_ = half;
    char line[160];
    std::snprintf(line, sizeof line, "window %s: (%.0f,%.0f %.0fx%.0f) -> (%.0f,%.0f %.0fx%.0f)", half ? "half" : "restored",
                  double(o[0]), double(o[1]), double(o[2]), double(o[3]), double(f(0x718)), double(f(0x71C)),
                  double(f(0x720)), double(f(0x724)));
    log(VISE_LOG_INFO, line);
}

int GameSplitView::presenting_view() noexcept
{
    auto* self = instance_.load(std::memory_order_acquire);
    if (!self || !self->presenting_split_.load(std::memory_order_relaxed))
        return -1;
    const uint32_t d14 = *reinterpret_cast<uint32_t*>(self->base_ + kRenderIndex) & 1;
    return self->chunk_view_[d14].load(std::memory_order_relaxed);
}

void GameSplitView::render_detour(void* thread)
{
    // The render thread polls in a tight loop; not traced.
    auto* self = instance_.load(std::memory_order_acquire);
    reinterpret_cast<void (*)(void*)>(self->render_original_.load(std::memory_order_acquire))(thread);
}

} // namespace vise::core
