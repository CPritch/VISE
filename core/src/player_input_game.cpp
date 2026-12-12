#include <vise/player_input_game.hpp>

#include <vise/fault_guard.hpp>

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <intrin.h>
#include <malloc.h>

namespace vise::core {
namespace {

template <class T> T& at(void* p, std::size_t off)
{
    return *reinterpret_cast<T*>(static_cast<uint8_t*>(p) + off);
}


// Build 1.0.2.1 RVAs. Sources: couch-vi docs/re/slot1-recipe.md,
// docs/re/second-control.md.
constexpr uintptr_t kInputUserMgr = 0x09AB3020;
constexpr uintptr_t kMgrLock = 0x5D0;
constexpr uintptr_t kUnassignedCount = 0x564;  // u32
constexpr uintptr_t kUnassignedData = 0x568;   // record*
constexpr uintptr_t kPendingSlot0 = 0x28;      // + slot * kSlotStride
constexpr uintptr_t kSlotStride = 0xA0;
constexpr uintptr_t kSlotCount = 0x24;
constexpr std::size_t kRecord = 0x48;

constexpr uintptr_t kLock = 0x00004B40;           // void(lock*), recursive
constexpr uintptr_t kUnlock = 0x04D9DAB0;         // void(lock*)
constexpr uintptr_t kCopyRecord = 0x02211310;     // void(dst*, const src*), adds a device ref
constexpr uintptr_t kRemoveFromAll = 0x02211520;  // void(mgr*, const rec*)
constexpr uintptr_t kAddToSlot = 0x022115F0;      // void(slot*, const rec*)
constexpr uintptr_t kControlForPed = 0x050718C0;  // CControl*(CPed*, bool check_disabled)
constexpr uintptr_t kPadObject = 0x052F40F0;      // pad*(int index)
constexpr uintptr_t kPedFromHandle = 0x0526E340;  // CPed*(const ScriptHandle*), NULL if not a ped
constexpr uintptr_t kDeviceSlot = 0x054579F0;     // int(device*): index in g_InputDevices
constexpr uintptr_t kC12 = 0x04E59150;            // C12*(u32 ecs handle), NULL if none
constexpr uintptr_t kC33Pool = 0x099AAFF8;        // pool* (element 0x33C0)
constexpr uintptr_t kPoolHook = 0x0004C030;       // void(pool*, elem*)
constexpr uintptr_t kC33Ctor = 0x03CB18C0;        // void(c33*)
constexpr uintptr_t kC33SubInit = 0x05CAD3E0;     // void(c33+0xA0, ctx)
constexpr uintptr_t kC33SubCtx = 0x00388470;      // ctx*()
constexpr uintptr_t kEnsureC33 = 0x05A87A70;      // void(ped*, c33*), no-op if it has one
constexpr uintptr_t kAttachC33 = 0x040FC2B0;      // void(ped*): attach C12+0x80 if set
constexpr uintptr_t kSetPlayerBit = 0x00B4AF80;   // void(C12*, bool): C12+0x2B bit 0x02
constexpr uintptr_t kIsPlayer = 0x04DA28F0;       // bool(u32 ecs)
constexpr uintptr_t kGetC46 = 0x04DA10F0;         // task component; +0x120 is the running set
constexpr uintptr_t kTaskRunning = 0x04E92640;    // int(set*, task id), -1 if not running
constexpr uintptr_t kGetC2E = 0x04DD79F0;         // task request queue component
constexpr uintptr_t kBuildRequest = 0x00F20BB0;   // (req*, type, param, 0)
constexpr uintptr_t kPostRequest = 0x00F20540;    // (C2E*, out*, req*)
constexpr uintptr_t kRequestDtor = 0x00A2ABA0;    // (req*)
constexpr uintptr_t kFreefallTag = 0x04EAD890;    // bool(ped): tag 0x7EC1E531 set (skydive/freefall)
constexpr uintptr_t kGetC32 = 0x04E63D10;         // physics/motion component; +0x234 bit 0x10 air, 0x20 ground
constexpr uintptr_t kPostRequestMgr = 0x00F205A0; // (mgr*, out*, req*); ped at mgr+0x30
constexpr uintptr_t kInitRequestOut = 0x00F20690; // (out*, serial, u8)
constexpr std::size_t kPostRequestMgrMove = 7;     // push rsi; push rdi; push rbx; sub rsp,0x20
// Inner SetTask(tree, task, slot): both tree classes' vfunc[0x40] (0x004816D0,
// 0x004835B0) end here.
constexpr uintptr_t kSetTask = 0x00481720;
constexpr std::size_t kSetTaskMove = 5;            // push r14; push rsi; push rdi; push rbx
constexpr uint32_t kAmbientBrainTask = 0x2E;
constexpr uint32_t kOnFootTask = 0xE;
constexpr int kOnFootRequest = 0x19;
constexpr uintptr_t kGetC33 = 0x04DA6540;         // C33*(u32 ecs handle) via the ECS table
constexpr uintptr_t kPoolSize = 0x050CEF40;       // u32(cfg table*, count, hash, default)
constexpr uintptr_t kNewPlayerPed = 0x0A951B2C;   // u32 written by the player attach path
constexpr uintptr_t kLocalOnlyUpdate = 0x00C81710; // void(ped*): local player proximity system + prune
constexpr uintptr_t kLocalPlayerPed = 0x0AB56E38;  // CPed* g_LocalPlayerPed
constexpr std::size_t kLocalOnlyMove = 6;          // push r15; push r14; push r13
constexpr uintptr_t kPlayerPedRef = 0x0A02DFC8;   // global ped reference, ped* at +8
constexpr uintptr_t kSetPedRef = 0x050BC1B0;      // void(ref*, ped*)

// Per-player sub-object pools filled when a C33 attaches to a player ped
// (docs/re/second-player-ped.md), with their pool-size config hashes.
struct SubPool {
    uintptr_t global;
    uint32_t hash;
};
constexpr SubPool kSubPools[] = {
    {0x099AAA18, 0x63D8F1E2}, {0x099AAA28, 0xCD37870A}, {0x099AAA40, 0x8000FACE},
    {0x099AAC80, 0xCB21697A}, {0x099AAA70, 0xB8DB172F}, {0x099AAA78, 0x79714074},
    {0x099AAAA8, 0x8F506D23}, {0x092DEBA0, 0x856CB1E6},
};
constexpr uint32_t kPlayerPools = 2;  // room for Jason and one partner

constexpr uintptr_t kPlayerControl = 0x0AB778D0;
constexpr std::size_t kControlSize = 0x38C0;
constexpr std::size_t kValueEntry = 0x160;
constexpr std::size_t kSourceEntry = 0x30;

struct Expected {
    uintptr_t rva;
    std::array<uint8_t, 16> bytes;
    std::size_t len;
};

// Prologues of everything this service calls or hooks.
constexpr Expected kExpected[] = {
    {kLock, {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28}, 12},
    {kUnlock, {0x48, 0x8B, 0x01, 0xFF, 0x49, 0x10, 0x75, 0x2A}, 8},
    {kCopyRecord, {0x56, 0x48, 0x83, 0xEC, 0x20, 0xC5, 0xFC, 0x10, 0x02}, 9},
    {kRemoveFromAll, {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x28}, 9},
    {kAddToSlot, {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0xD7}, 9},
    {kControlForPed,
     {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0xB9, 0x9C, 0x00, 0x00, 0x00}, 13},
    {kPadObject, {0x85, 0xC9, 0x78, 0x26, 0x89, 0xC8, 0x48, 0x8D, 0x0D}, 9},
    {kPedFromHandle, {0x56, 0x48, 0x83, 0xEC, 0x20, 0xE8}, 6},
    {kDeviceSlot, {0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE, 0x48, 0x8D, 0x0D}, 11},
    {kC12, {0x89, 0xC8, 0x25, 0x00, 0x00, 0x3E, 0x00, 0x3D, 0x00, 0x00, 0x06, 0x00}, 12},
    {kPoolHook, {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20}, 11},
    {kC33Ctor, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53}, 12},
    {kC33SubInit, {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x85, 0xD2}, 9},
    {kC33SubCtx, {0x48, 0x83, 0xEC, 0x28, 0xE8}, 5},
    {kEnsureC33, {0x44, 0x8B, 0x81, 0x9C, 0x00, 0x00, 0x00, 0x49, 0x89, 0xD1}, 10},
    {kAttachC33, {0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE, 0x8B, 0x89, 0x9C, 0x00}, 12},
    {kSetPlayerBit, {0x8A, 0x41, 0x2B, 0xA8, 0x02, 0x41, 0x0F, 0x94, 0xC0, 0x41, 0x30, 0xD0}, 12},
    {kLocalOnlyUpdate, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53}, 12},
    {kSetPedRef, {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83}, 12},
    {kGetC33, {0x89, 0xC8, 0x25, 0x00, 0x00, 0x3E, 0x00, 0x3D, 0x00, 0x00, 0x06, 0x00}, 12},
    {kIsPlayer, {0x81, 0xE1, 0xFF, 0xFF, 0x01, 0x00, 0x81, 0xF9, 0xFF, 0xFF, 0x01, 0x00}, 12},
    {kGetC46, {0x89, 0xC8, 0x25, 0x00, 0x00, 0x3E, 0x00, 0x3D, 0x00, 0x00, 0x06, 0x00}, 12},
    {kTaskRunning, {0x56, 0x48, 0x8B, 0x41, 0x70, 0x48, 0x0F, 0xA3, 0xD0, 0x72, 0x07, 0xB8}, 12},
    {kGetC2E, {0x89, 0xC8, 0x25, 0x00, 0x00, 0x3E, 0x00, 0x3D, 0x00, 0x00, 0x06, 0x00}, 12},
    {kBuildRequest, {0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x40, 0xC5, 0xF8}, 12},
    {kPostRequest, {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0xD7, 0x41, 0x8A, 0x90}, 12},
    {kRequestDtor, {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8D, 0x05, 0xAA, 0x18}, 12},
    {kFreefallTag, {0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x85, 0xC9, 0x74, 0x3A, 0x8B, 0x89, 0x9C, 0x00}, 14},
    {kGetC32, {0x89, 0xC8, 0x25, 0x00, 0x00, 0x3E, 0x00, 0x3D, 0x00, 0x00, 0x06, 0x00}, 12},
    {kPostRequestMgr, {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xD3, 0x8B, 0x91, 0x80, 0x0D}, 14},
    {kInitRequestOut, {0xC5, 0xF8, 0x57, 0xC0, 0x48, 0x89, 0xC8, 0x4C, 0x8D, 0x0D}, 10},
    {kSetTask, {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0x18, 0x01, 0x00, 0x00}, 12},
    // The whole function: it is replaced, not trampolined.
    {kPoolSize, {0x85, 0xD2, 0x74, 0x2A, 0x41, 0x89, 0xD2, 0x44, 0x89, 0xC0, 0x31, 0xD2, 0x41, 0xF7, 0xF2, 0x48}, 16},
};

// Gamepad input codes (docs/re/handles-bindings.md): 0x3000 + k is button bit
// k of the pad's mask at +0x30, except the analog triggers.
constexpr uint32_t kCodeFirst = 0x3000;
constexpr uint32_t kCodeLT = 0x3009;
constexpr uint32_t kCodeRT = 0x300C;
constexpr uint32_t kCodeSticks = 0x3010;  // LX, LY, RX, RY
constexpr uint32_t kCodeLast = 0x3013;
constexpr uint32_t kCodeNone = 0xF000;

// push rsi; push rdi; push rbx; sub rsp,0x20 (7 bytes, no RIP-relative operand).
constexpr std::size_t kControlForPedMove = 7;

using LockFn = void (*)(void*);
using RecordFn = void (*)(void*, const void*);
using ControlForPedFn = void* (*)(void*, bool);
using PadObjectFn = void* (*)(int);
using PedFromHandleFn = void* (*)(const vise_entity_handle_v1*);
using DeviceSlotFn = int (*)(void*);
using C12Fn = uint8_t* (*)(uint32_t);
using VoidPtrFn = void (*)(void*);
using VoidPtrPtrFn = void (*)(void*, void*);
using CtxFn = void* (*)();
using SetBitFn = void (*)(void*, bool);

bool pad_code(uint32_t code)
{
    return code >= kCodeFirst && code <= kCodeLast;
}

// The pad's current value for a gamepad code.
float pad_value(uint8_t* pad, uint32_t code)
{
    if (code >= kCodeSticks)
        return at<float>(pad, 0x38 + (code - kCodeSticks) * 4);
    if (code == kCodeLT)
        return at<float>(pad, 0x48);
    if (code == kCodeRT)
        return at<float>(pad, 0x4C);
    return (at<uint32_t>(pad, 0x30) >> (code - kCodeFirst)) & 1u ? 1.0f : 0.0f;
}

// One binding entry's contribution, as the trigger path computes it (0x00EE9030):
// flags bit 1 = full signed axis, bit 0 = invert.
float entry_value(float v, uint8_t flags)
{
    if (flags & 1u)
        v = -v;
    return (flags & 2u) ? v : (v > 0.0f ? v : 0.0f);
}

void reset_lock(uint8_t* lock)
{
    at<uint64_t>(lock, 0x00) = 0xFFFFFFFF00000000ull;
    at<uint64_t>(lock, 0x08) = 0x7F;
    at<uint32_t>(lock, 0x10) = 0;
    at<uint32_t>(lock, 0x1C) = 0x3E8;
}

bool readable(const void* p, std::size_t len)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT)
        return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
        return false;
    const auto end = static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
    return static_cast<const uint8_t*>(p) + len <= end;
}

} // namespace

std::atomic<GamePlayerInput*> GamePlayerInput::instance_{nullptr};

GamePlayerInput::~GamePlayerInput()
{
    stop();
}

void GamePlayerInput::log(vise_log_level_t level, const std::string& line) const
{
    if (log_)
        log_(level, "player_input: " + line);
}

bool GamePlayerInput::start(uintptr_t image_base, uint64_t image_size, LogFn log)
{
    log_ = std::move(log);
    if (!image_base || image_size < kPlayerControl + kControlSize) {
        this->log(VISE_LOG_WARN, "not offered: no matched image");
        return false;
    }
    for (const auto& e : kExpected) {
        const auto* p = reinterpret_cast<const uint8_t*>(image_base + e.rva);
        if (!readable(p, e.len) || std::memcmp(p, e.bytes.data(), e.len) != 0) {
            char buf[96];
            std::snprintf(buf, sizeof buf, "not offered: code at rva 0x%08llX differs",
                          static_cast<unsigned long long>(e.rva));
            this->log(VISE_LOG_WARN, buf);
            return false;
        }
    }
    GamePlayerInput* expected = nullptr;
    if (!instance_.compare_exchange_strong(expected, this)) {
        this->log(VISE_LOG_WARN, "not offered: another instance is live");
        return false;
    }
    base_ = image_base;
    started_ = true;
    {
        std::string err;
        const Expected* pe = nullptr;
        for (const auto& x : kExpected)
            if (x.rva == kPoolSize)
                pe = &x;
        const auto& e = *pe;
        if (pool_hook_.install(reinterpret_cast<void*>(base_ + kPoolSize),
                               reinterpret_cast<void*>(&pool_size_detour),
                               std::span<const uint8_t>(e.bytes.data(), e.len), 0, std::nullopt, &err))
            this->log(VISE_LOG_INFO, "pool size hook on (player pools sized for 2)");
        else
            this->log(VISE_LOG_WARN, "pool size hook failed: " + err);
        std::string why;
        this->log(VISE_LOG_INFO, pools_have_room(why) ? "player pools have room now"
                                                       : "player pools at start: " + why);
    }
    this->log(VISE_LOG_INFO, "offered (assign_pad, route_ped)");
    return true;
}

void GamePlayerInput::stop() noexcept
{
    if (!started_)
        return;
    for (auto& l : live_) {
        l.ped.store(nullptr, std::memory_order_release);
        l.control.store(nullptr, std::memory_order_release);
    }
    if (hook_.installed() && !hook_.uninstall())
        log(VISE_LOG_WARN, "hook could not be removed; routes stay off");
    if (pool_hook_.installed())
        (void)pool_hook_.uninstall();
    if (local_only_hook_.installed())
        (void)local_only_hook_.uninstall();
    if (post_request_hook_.installed())
        (void)post_request_hook_.uninstall();
    if (set_task_hook_.installed())
        (void)set_task_hook_.uninstall();
    // Shadows are leaked on purpose: a game thread may still hold one.
    started_ = false;
    GamePlayerInput* self = this;
    instance_.compare_exchange_strong(self, nullptr);
}

vise_status_t GamePlayerInput::assign_pad(uint32_t user_slot, int32_t& out_assigned) noexcept
{
    out_assigned = 0;
    if (!started_)
        return VISE_ERR_UNAVAILABLE;
    if (user_slot == 0 || user_slot >= max_user_slots)
        return VISE_ERR_INVALID_ARG;

    auto* mgr = reinterpret_cast<uint8_t*>(base_ + kInputUserMgr);
    void* lock = mgr + kMgrLock;
    const auto lock_fn = reinterpret_cast<LockFn>(base_ + kLock);
    const auto unlock_fn = reinterpret_cast<LockFn>(base_ + kUnlock);
    uint8_t* slot = mgr + kPendingSlot0 + user_slot * kSlotStride;

    lock_fn(lock);
    const uint32_t unassigned = at<uint32_t>(mgr, kUnassignedCount);
    const uint32_t have = at<uint32_t>(slot, kSlotCount);
    if (unassigned == 0 || have != 0) {
        unlock_fn(lock);
        return VISE_OK;
    }
    const auto* data = at<uint8_t*>(mgr, kUnassignedData);
    alignas(16) uint8_t rec[kRecord] = {};
    reinterpret_cast<RecordFn>(base_ + kCopyRecord)(rec, data);
    reinterpret_cast<RecordFn>(base_ + kRemoveFromAll)(mgr, rec);
    reinterpret_cast<RecordFn>(base_ + kAddToSlot)(slot, rec);
    // Drop the copy's device reference (IUnknown::Release), as the claim path does.
    if (auto* dev = at<void*>(rec, 0x20)) {
        using ReleaseFn = uint32_t (*)(void*);
        reinterpret_cast<ReleaseFn>((*reinterpret_cast<void***>(dev))[2])(dev);
    }
    out_assigned = at<uint32_t>(slot, kSlotCount) != 0 ? 1 : 0;
    unlock_fn(lock);

    char buf[96];
    std::snprintf(buf, sizeof buf, "assigned a controller to user slot %u (%s)", user_slot,
                  out_assigned ? "ok" : "slot still empty");
    log(VISE_LOG_INFO, buf);
    return VISE_OK;
}

vise_status_t GamePlayerInput::route_ped(const void* owner, const vise_entity_handle_v1& ped,
                                         uint32_t user_slot) noexcept
{
    if (!started_)
        return VISE_ERR_UNAVAILABLE;
    if (user_slot >= max_user_slots)
        return VISE_ERR_INVALID_ARG;
    std::lock_guard lock(routes_mutex_);
    auto same = [&](const Route& r) {
        return r.owner == owner && r.ped.lo == ped.lo && r.ped.hi == ped.hi;
    };
    std::erase_if(routes_, same);
    if (user_slot == 0)
        return VISE_OK;
    for (const auto& r : routes_) {
        if (r.user_slot == user_slot || (r.ped.lo == ped.lo && r.ped.hi == ped.hi))
            return VISE_ERR_ALREADY_REGISTERED;
    }
    if (!hook_.installed() && !install_hook())
        return VISE_ERR_INTERNAL;
    routes_.push_back({owner, ped, user_slot});
    char buf[96];
    std::snprintf(buf, sizeof buf, "routed a ped to user slot %u", user_slot);
    log(VISE_LOG_INFO, buf);
    return VISE_OK;
}

void GamePlayerInput::release(const void* owner) noexcept
{
    std::lock_guard lock(routes_mutex_);
    const auto removed = std::erase_if(routes_, [&](const Route& r) { return r.owner == owner; });
    if (removed)
        log(VISE_LOG_INFO, "released " + std::to_string(removed) + " route(s)");
}

void GamePlayerInput::local_only_detour(void* ped)
{
    auto* self = instance_.load(std::memory_order_acquire);
    if (!self)
        return;
    const auto original = reinterpret_cast<VoidPtrFn>(
        self->local_only_original_.load(std::memory_order_acquire));
    // Only the local player drives it, as in the unmodded game.
    if (!original || ped != *reinterpret_cast<void**>(self->base_ + kLocalPlayerPed))
        return;
    original(ped);
}

// Task requests posted to a routed ped's queue. Only the player-task request
// (type 25) gets through; anything else (ambient brain, routine, default
// task) would take the ped away from its player. The caller still gets a
// valid, empty result handle, as if the request had been queued.
void GamePlayerInput::post_request_detour(void* mgr, void* out, uint8_t* req)
{
    auto* self = instance_.load(std::memory_order_acquire);
    const auto original = reinterpret_cast<void (*)(void*, void*, void*)>(
        self ? self->post_request_original_.load(std::memory_order_acquire) : nullptr);
    if (self && mgr && req) {
        void* ped = *reinterpret_cast<void**>(static_cast<uint8_t*>(mgr) + 0x30);
        const uint32_t type = *reinterpret_cast<uint32_t*>(req + 0x2F0);
        if (ped && type != static_cast<uint32_t>(kOnFootRequest)) {
            for (uint32_t i = 1; i < max_user_slots; ++i) {
                if (self->live_[i].ped.load(std::memory_order_acquire) != ped)
                    continue;
                const uintptr_t rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - self->base_;
                const uint32_t n = self->dropped_requests_.fetch_add(1, std::memory_order_relaxed);
                if (n < 32) {
                    char b[96];
                    std::snprintf(b, sizeof b, "dropped task request type %u for user slot %u (from %08llX)",
                                  type, i, static_cast<unsigned long long>(rva));
                    self->log(VISE_LOG_INFO, b);
                }
                req[0x358] = 1;
                reinterpret_cast<void (*)(void*, uint32_t, uint8_t)>(self->base_ + kInitRequestOut)(
                    out, *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mgr) + 0xD80), req[0x35A]);
                return;
            }
        }
    }
    if (original)
        original(mgr, out, req);
}

// Tasks set straight into a routed ped's task trees (not through the request
// queue). Her routine re-tasks her this way (task 0xA4 into the primary slot,
// then the ambient brain 0x2E), so only the player task may take the primary
// slot and 0x2E is refused anywhere. The first 64 sets are logged.
void GamePlayerInput::set_task_detour(uint8_t* tree, uint8_t* task, uint32_t slot)
{
    auto* self = instance_.load(std::memory_order_acquire);
    const auto original = reinterpret_cast<void (*)(void*, void*, uint32_t)>(
        self ? self->set_task_original_.load(std::memory_order_acquire) : nullptr);
    if (self && tree) {
        void* ped = reinterpret_cast<void*>(*reinterpret_cast<uintptr_t*>(tree + 8) & ~uintptr_t{0xF});
        for (uint32_t i = 1; ped && i < max_user_slots; ++i) {
            if (self->live_[i].ped.load(std::memory_order_acquire) != ped)
                continue;
            const uint32_t id = task ? (*reinterpret_cast<uint32_t*>(task + 0xD0) & 0x7FF) : 0xFFFF;
            int tree_ix = -1;
            if (auto* c46 = reinterpret_cast<C12Fn>(self->base_ + kGetC46)(at<uint32_t>(ped, 0x9C)))
                for (int k = 0; k < 4; ++k)
                    if (at<uint8_t*>(c46, 0x650 + 8 * k) == tree)
                        tree_ix = k;
            // Tree 2 slot 0 is the ped's primary task: only the player task may
            // take it. The ambient brain is refused anywhere.
            // Tree 0 slot 3 is where her routine puts its own tasks (0x1, 0x72).
            const bool refuse = task && (id == kAmbientBrainTask ||
                                         (tree_ix == 2 && slot == 0 && id != kOnFootTask) ||
                                         (tree_ix == 0 && slot == 3));
            const uintptr_t rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - self->base_;
            // Log each distinct (id, tree, slot, caller) once, up to 64 of them.
            const uint64_t key = (static_cast<uint64_t>(id) << 48) ^ (static_cast<uint64_t>(tree_ix & 0xF) << 44) ^
                                 (static_cast<uint64_t>(slot & 0xF) << 40) ^ rva;
            bool fresh = true;
            const uint32_t seen = std::min<uint32_t>(self->set_task_logged_.load(std::memory_order_relaxed), 64);
            for (uint32_t k = 0; k < seen; ++k)
                if (self->set_task_seen_[k].load(std::memory_order_relaxed) == key)
                    fresh = false;
            const uint32_t n = fresh ? self->set_task_logged_.fetch_add(1, std::memory_order_relaxed) : 64;
            if (n < 64) {
                self->set_task_seen_[n].store(key, std::memory_order_relaxed);
                char b[128];
                SYSTEMTIME t{};
                GetLocalTime(&t);
                std::snprintf(b, sizeof b, "%02u:%02u:%02u.%03u set task 0x%X on user slot %u ped: tree %d slot %u from %08llX%s",
                              t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, id, i, tree_ix, slot, static_cast<unsigned long long>(rva),
                              refuse ? " (refused)" : "");
                self->log(VISE_LOG_INFO, b);
            }
            if (refuse) {
                // Same disposal as the game uses for a task it drops (0x011E4B61).
                (*reinterpret_cast<void (***)(void*, int)>(task))[0](task, 1);
                return;
            }
            break;
        }
    }
    if (original)
        original(tree, task, slot);
}

bool GamePlayerInput::install_hook() noexcept
{
    if (!set_task_hook_.installed()) {
        std::string err;
        const Expected* e = nullptr;
        for (const auto& x : kExpected)
            if (x.rva == kSetTask)
                e = &x;
        if (!set_task_hook_.install(reinterpret_cast<void*>(base_ + kSetTask),
                                    reinterpret_cast<void*>(&set_task_detour),
                                    std::span<const uint8_t>(e->bytes.data(), e->len), kSetTaskMove,
                                    std::nullopt, &err, &set_task_original_)) {
            log(VISE_LOG_ERROR, "set task hook failed: " + err);
            return false;
        }
    }
    if (!post_request_hook_.installed()) {
        std::string err;
        const Expected* e = nullptr;
        for (const auto& x : kExpected)
            if (x.rva == kPostRequestMgr)
                e = &x;
        if (!post_request_hook_.install(reinterpret_cast<void*>(base_ + kPostRequestMgr),
                                        reinterpret_cast<void*>(&post_request_detour),
                                        std::span<const uint8_t>(e->bytes.data(), e->len), kPostRequestMgrMove,
                                        std::nullopt, &err, &post_request_original_)) {
            log(VISE_LOG_ERROR, "task request hook failed: " + err);
            return false;
        }
    }
    if (!local_only_hook_.installed()) {
        std::string err;
        const Expected* e = nullptr;
        for (const auto& x : kExpected)
            if (x.rva == kLocalOnlyUpdate)
                e = &x;
        if (!local_only_hook_.install(reinterpret_cast<void*>(base_ + kLocalOnlyUpdate),
                                      reinterpret_cast<void*>(&local_only_detour),
                                      std::span<const uint8_t>(e->bytes.data(), e->len), kLocalOnlyMove,
                                      std::nullopt, &err, &local_only_original_)) {
            log(VISE_LOG_ERROR, "local-only system hook failed: " + err);
            return false;
        }
    }
    const Expected* lookup = nullptr;
    for (const auto& x : kExpected)
        if (x.rva == kControlForPed)
            lookup = &x;
    const auto* expected = lookup->bytes.data();
    std::string err;
    if (!hook_.install(reinterpret_cast<void*>(base_ + kControlForPed),
                       reinterpret_cast<void*>(&control_for_ped_detour),
                       std::span<const uint8_t>(expected, lookup->len), kControlForPedMove,
                       std::nullopt, &err, &original_)) {
        log(VISE_LOG_ERROR, "hook install failed: " + err);
        return false;
    }
    log(VISE_LOG_INFO, "hooked the ped -> player control lookup");
    return true;
}

void* GamePlayerInput::control_for_ped_detour(void* ped, bool check_disabled)
{
    auto* self = instance_.load(std::memory_order_acquire);
    const auto original = reinterpret_cast<ControlForPedFn>(
        self ? self->original_.load(std::memory_order_acquire) : nullptr);
    if (self && ped) {
        for (uint32_t i = 1; i < max_user_slots; ++i) {
            if (self->live_[i].ped.load(std::memory_order_acquire) != ped)
                continue;
            self->asked_.fetch_add(1, std::memory_order_relaxed);
            {
                const uintptr_t r = reinterpret_cast<uintptr_t>(_ReturnAddress()) - self->base_;
                if (r == 0x00DF51A9 || r == 0x00DF2F7C)
                    self->onfoot_asked_.fetch_add(1, std::memory_order_relaxed);
            }
            {
                const uintptr_t rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - self->base_;
                for (std::size_t k = 0; k < kCallers; ++k) {
                    uintptr_t cur = self->caller_rva_[k].load(std::memory_order_relaxed);
                    if (cur == 0 && self->caller_rva_[k].compare_exchange_strong(cur, rva))
                        cur = rva;
                    if (cur == rva) {
                        self->caller_count_[k].fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
            }
            void* shadow = self->live_[i].control.load(std::memory_order_acquire);
            // Keep the game's own checks (player bits, C33, global input block):
            // route only when it would have given this ped a control at all.
            if (shadow && original && original(ped, check_disabled)) {
                self->routed_hits_.fetch_add(1, std::memory_order_relaxed);
                return shadow;
            }
            self->refused_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    return original ? original(ped, check_disabled) : nullptr;
}

void* GamePlayerInput::resolve_ped(const vise_entity_handle_v1& ped) const noexcept
{
    vise_entity_handle_v1 copy = ped;
    return reinterpret_cast<PedFromHandleFn>(base_ + kPedFromHandle)(&copy);
}

bool GamePlayerInput::build_shadow(Shadow& s) noexcept
{
    auto* pc = reinterpret_cast<uint8_t*>(base_ + kPlayerControl);
    const uint32_t n = at<uint32_t>(pc, 0x304);
    auto* pc_table = at<uint8_t*>(pc, 0x308);
    if (n == 0 || !pc_table)
        return false;

    auto* control = static_cast<uint8_t*>(_aligned_malloc(kControlSize, 16));
    auto* table = static_cast<uint8_t*>(std::malloc(n * kValueEntry));
    if (!control || !table) {
        _aligned_free(control);
        std::free(table);
        return false;
    }
    std::memcpy(control, pc, kControlSize);
    reset_lock(control + 0x268);
    reset_lock(control + 0x2C8);
    // PC's event queue (mapper+0x26B0): S must not share the buffer.
    at<void*>(control, 0x2970) = nullptr;
    at<uint16_t>(control, 0x2978) = 0;
    at<uint16_t>(control, 0x297A) = 0;
    std::memcpy(table, pc_table, n * kValueEntry);
    std::vector<void*> owned;
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t* e = table + i * kValueEntry;
        const uint32_t cnt = at<uint32_t>(e, 0xD4);
        void* src = at<void*>(e, 0xD8);
        {
            // Every entry gets its own source array, so no write can land in PC's.
            const uint32_t alloc = cnt ? cnt : 1;
            void* own = std::calloc(alloc, kSourceEntry);
            if (!own)
                return false;  // leaks the partial build; out of memory anyway
            if (cnt && src)
                std::memcpy(own, src, cnt * kSourceEntry);
            for (uint32_t k = 0; k < cnt; ++k) {
                // Start idle: nothing P1 held at copy time carries over.
                at<float>(own, k * kSourceEntry + 0x04) = 0.0f;
                at<float>(own, k * kSourceEntry + 0x0C) = 0.0f;
            }
            owned.push_back(own);
            at<void*>(e, 0xD8) = own;
        }
        at<uint32_t>(e, 0x34) = 0;  // no on-change delegates into game systems
        at<void*>(e, 0x38) = nullptr;  // and no shared delegate array to grow
    }
    at<uint8_t*>(control, 0x308) = table;
    // Old shadows are leaked, never freed: a game thread may still hold one.
    s.control = control;
    s.table = table;
    s.values = n;
    s.built_from = reinterpret_cast<uint64_t>(pc_table);
    s.owned = std::move(owned);
    return true;
}

void GamePlayerInput::fill_shadow(Shadow& s, uint32_t user_slot) noexcept
{
    auto* pad = static_cast<uint8_t*>(reinterpret_cast<PadObjectFn>(base_ + kPadObject)(
        static_cast<int>(user_slot)));
    if (!pad)
        return;
    const int dev = reinterpret_cast<DeviceSlotFn>(base_ + kDeviceSlot)(pad);
    const uint32_t dev_slot = static_cast<uint32_t>(dev) & 0xFFu;
    s.pad = pad;
    s.dev_slot = dev_slot;
    uint32_t bound_values = 0;

    // PC's own value table, same layout as S's (S is rebuilt when it changes).
    auto* pc_table = at<uint8_t*>(reinterpret_cast<uint8_t*>(base_ + kPlayerControl), 0x308);

    // Each value's own trigger list is the static binding table (0x001D67C0).
    // The trigger objects are PC's; they are only read here.
    uint32_t active = 0;
    for (uint32_t h = 1; h < s.values; ++h) {
        uint8_t* e = s.table + h * kValueEntry;
        const uint32_t ntrig = at<uint32_t>(e, 0x04);
        auto** trig = at<uint8_t**>(e, 0x08);
        auto* src = at<uint8_t*>(e, 0xD8);
        // The game enables and disables values on PC as contexts change (bit
        // 0x02 of +0x158; readers return zero when it is clear). Follow it.
        if (pc_table)
            at<uint8_t>(e, 0x158) = at<uint8_t>(pc_table + h * kValueEntry, 0x158);
        if (!trig || !src || at<uint32_t>(e, 0xD4) == 0)
            continue;
        bool bound = false;
        float best = 0.0f;
        uint32_t best_code = 0;
        for (uint32_t t = 0; t < ntrig && t < 32; ++t) {
            if (!trig[t])
                continue;
            auto* combo = at<uint8_t*>(trig[t], 0x10);
            if (!combo)
                continue;
            const uint32_t count = at<uint32_t>(combo, 0x04);
            auto* entries = at<uint8_t*>(combo, 0x08);
            for (uint32_t k = 0; entries && k < count && k < 16; ++k) {
                const uint8_t* en = entries + k * 12;
                const uint32_t code = *reinterpret_cast<const uint32_t*>(en);
                const uint32_t code2 = *reinterpret_cast<const uint32_t*>(en + 4);
                const uint8_t flags = en[8];
                if (!pad_code(code))
                    continue;
                bound = true;
                float v = entry_value(pad_value(pad, code), flags);
                if (code2 != kCodeNone && pad_code(code2))
                    v -= entry_value(pad_value(pad, code2), flags);
                if (std::fabs(v) > std::fabs(best)) {
                    best = v;
                    best_code = code;
                }
            }
        }
        if (!bound)
            continue;
        ++bound_values;
        // Source 0, as the frame advance and event write leave it.
        at<uint64_t>(src, 0x08) = at<uint64_t>(src, 0x00);
        at<uint32_t>(src, 0x00) = best_code ? (best_code << 8) | dev_slot : at<uint32_t>(src, 0x00);
        at<float>(src, 0x04) = best;
        if (std::fabs(best) > 0.5f)
            ++active;
    }
    s.bound = bound_values;
    if (active != s.last_active) {
        s.last_active = active;
        // What the on-foot task reads for movement: handles at S+0x2B54 (X) / +0x2B58 (Y).
        std::string mv;
        for (std::size_t off : {std::size_t{0x2B54}, std::size_t{0x2B58}}) {
            const uint32_t raw = at<uint32_t>(s.control, off);
            const uint32_t h = raw & 0xFFFFu;
            char m[160];
            if (h < s.values) {
                uint8_t* e = s.table + h * kValueEntry;
                auto* src0 = at<uint8_t*>(e, 0xD8);
                std::snprintf(m, sizeof m, " [+%zX raw=%08X layer=%u/%u flags158=%X io45=%u io46=%u src0=%.2f n=%u]",
                              off, raw, (raw >> 16) & 0xFFu, at<uint8_t>(s.control, 0x2A45),
                              at<uint32_t>(e, 0x158), at<uint8_t>(e, 0xD0 + 0x45), at<uint8_t>(e, 0xD0 + 0x46),
                              src0 ? static_cast<double>(at<float>(src0, 4)) : -99.0, at<uint32_t>(e, 0xD4));
            } else {
                std::snprintf(m, sizeof m, " [+%zX raw=%08X out of range]", off, raw);
            }
            mv += m;
        }
        char buf[512];
        SYSTEMTIME t{};
        GetLocalTime(&t);
        std::snprintf(buf, sizeof buf, "%02u:%02u:%02u.%03u user slot %u: %u control value(s) active (device slot %u) move:%s",
                      t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, user_slot, active, dev_slot, mv.c_str());
        log(VISE_LOG_INFO, buf);
    }
}

uint32_t GamePlayerInput::pool_size_detour(void* table, uint32_t count, uint32_t hash, uint32_t def)
{
    // Same lookup as the original: buckets of {u32 hash, u32 value, next*}.
    uint32_t value = def;
    if (count) {
        auto* node = static_cast<uint8_t**>(table)[hash % count];
        while (node) {
            if (*reinterpret_cast<uint32_t*>(node) == hash) {
                const uint32_t v = *reinterpret_cast<uint32_t*>(node + 4);
                if (v != 0xFFFFFFFFu)
                    value = v;
                break;
            }
            node = *reinterpret_cast<uint8_t**>(node + 8);
        }
    }
    for (const auto& p : kSubPools) {
        if (p.hash == hash && value < kPlayerPools)
            return kPlayerPools;
    }
    return value;
}

bool GamePlayerInput::pools_have_room(std::string& why) const noexcept
{
    bool ok = true;
    why.clear();
    for (const auto& p : kSubPools) {
        auto* pool = *reinterpret_cast<uint8_t**>(base_ + p.global);
        const uint32_t cap = pool ? at<uint32_t>(pool, 0x0C) : 0;
        const uint32_t used = pool ? at<uint32_t>(pool, 0x10) : 0;
        char b[48];
        std::snprintf(b, sizeof b, "%s%u/%u", why.empty() ? "used/cap " : " ", used, cap);
        why += b;
        if (!pool || used >= cap)
            ok = false;
    }
    return ok;
}

// Mirrors the game's own poster (0x03A48FA0): if the ped is a player and its
// on-foot player task is not running, queue a request for it. Without this
// the ambient brain re-tasks a promoted ped and nothing reads its control.
bool GamePlayerInput::ensure_player_task(void* ped) noexcept
{
    const uint32_t ecs = at<uint32_t>(ped, 0x9C);
    if (!reinterpret_cast<bool (*)(uint32_t)>(base_ + kIsPlayer)(ecs))
        return false;
    auto* c46 = reinterpret_cast<C12Fn>(base_ + kGetC46)(ecs);
    if (!c46)
        return false;
    if (reinterpret_cast<int (*)(void*, uint32_t)>(base_ + kTaskRunning)(c46 + 0x120, kOnFootTask) != -1)
        return false;
    auto* c2e = reinterpret_cast<C12Fn>(base_ + kGetC2E)(ecs);
    if (!c2e)
        return false;
    // The game's frame gives the request 0x360 bytes and the result 0x90.
    alignas(16) uint8_t req[0x400];
    alignas(16) uint8_t out[0x100];
    std::memset(req, 0, sizeof req);
    std::memset(out, 0, sizeof out);
    reinterpret_cast<void (*)(void*, int, int, int)>(base_ + kBuildRequest)(req, kOnFootRequest, -1, 0);
    reinterpret_cast<void (*)(void*, void*, void*)>(base_ + kPostRequest)(c2e, out, req);
    reinterpret_cast<void (*)(void*)>(base_ + kRequestDtor)(req);
    return true;
}

bool GamePlayerInput::promote(void* ped) noexcept
{
    const uint32_t ecs = at<uint32_t>(ped, 0x9C);
    auto describe = [&](const char* when) {
        auto* got = reinterpret_cast<C12Fn>(base_ + kGetC33)(ecs);
        auto* pool = *reinterpret_cast<uint8_t**>(base_ + kC33Pool);
        long long idx = -1;
        if (got && pool)
            idx = (got - at<uint8_t*>(pool, 0x00)) / static_cast<long long>(at<uint32_t>(pool, 0x08));
        char b[160];
        std::snprintf(b, sizeof b, "promote: %s: ECS C33=%s pool index=%lld +0x08 ped=%s +0x10C0=%s",
                      when, got ? "set" : "null", idx,
                      got ? (at<void*>(got, 0x08) == ped ? "this" : at<void*>(got, 0x08) ? "other" : "null") : "-",
                      got ? (at<void*>(got, 0x10C0) ? "set" : "null") : "-");
        log(VISE_LOG_INFO, b);
    };
    describe("before");
    auto* c12 = reinterpret_cast<C12Fn>(base_ + kC12)(ecs);
    if (!c12) {
        log(VISE_LOG_WARN, "promote: ped has no C12");
        return false;
    }
    void* comp = at<void*>(c12, 0x80);
    if (comp) {
        reinterpret_cast<VoidPtrFn>(base_ + kAttachC33)(ped);
        log(VISE_LOG_INFO, "promote: ped already had a player control component; attached it");
    } else {
        std::string why;
        if (!pools_have_room(why)) {
            log(VISE_LOG_WARN, "promote: refused, " + why);
            return false;
        }
        auto* pool = *reinterpret_cast<uint8_t**>(base_ + kC33Pool);
        if (!pool || at<uint32_t>(pool, 0x10) >= at<uint32_t>(pool, 0x0C)) {
            log(VISE_LOG_WARN, "promote: player control component pool is full");
            return false;
        }
        // Pop a slot exactly as the player factory does (0x024A6520).
        auto* head = reinterpret_cast<volatile long long*>(pool + 0x20);
        auto* next = at<uint32_t*>(pool, 0x28);
        uint32_t idx = 0;
        for (;;) {
            const long long old = *head;
            idx = static_cast<uint32_t>(old);
            if (idx == 0x1FFFE) {
                log(VISE_LOG_WARN, "promote: pool free list empty");
                return false;
            }
            const long long neu = static_cast<long long>(
                (static_cast<uint64_t>(old) & 0xFFFFFFFF00000000ull) | (next[idx] & 0x1FFFFu));
            if (InterlockedCompareExchange64(head, neu, old) == old)
                break;
        }
        InterlockedIncrement(reinterpret_cast<volatile long*>(pool + 0x10));
        next[idx] |= at<uint32_t>(pool, 0x30);
        comp = at<uint8_t*>(pool, 0x00) + static_cast<std::size_t>(at<uint32_t>(pool, 0x08)) * idx;
        if (at<void*>(pool, 0x18))
            reinterpret_cast<VoidPtrPtrFn>(base_ + kPoolHook)(pool, comp);
        reinterpret_cast<VoidPtrFn>(base_ + kC33Ctor)(comp);
        void* ctx = reinterpret_cast<CtxFn>(base_ + kC33SubCtx)();
        reinterpret_cast<VoidPtrPtrFn>(base_ + kC33SubInit)(static_cast<uint8_t*>(comp) + 0xA0, ctx);
        // Player bit first: the attach builds the per-player sub-objects only
        // for a ped that is already a player (0x0576BA30).
        at<void*>(c12, 0x80) = comp;
        reinterpret_cast<SetBitFn>(base_ + kSetPlayerBit)(c12, true);
        const uint32_t saved = *reinterpret_cast<uint32_t*>(base_ + kNewPlayerPed);
        void* ref_ped = *reinterpret_cast<void**>(base_ + kPlayerPedRef + 8);
        reinterpret_cast<VoidPtrPtrFn>(base_ + kEnsureC33)(ped, comp);
        *reinterpret_cast<uint32_t*>(base_ + kNewPlayerPed) = saved;
        // The attach's player branch points the global player ped reference at
        // the new ped (0x050BC1B0); hand it back to the local player.
        if (ref_ped && *reinterpret_cast<void**>(base_ + kPlayerPedRef + 8) != ref_ped) {
            reinterpret_cast<VoidPtrPtrFn>(base_ + kSetPedRef)(
                reinterpret_cast<void*>(base_ + kPlayerPedRef), ref_ped);
            log(VISE_LOG_INFO, "promote: player ped reference handed back to the local player");
        }
        auto* c = static_cast<uint8_t*>(comp);
        int missing = 0;
        for (std::size_t off = 0x10B0; off <= 0x10E8; off += 8)
            missing += at<void*>(c, off) ? 0 : 1;
        missing += at<void*>(c, 0x1130) ? 0 : 1;
        void* sub3 = at<void*>(c, 0x10C0);
        char mbuf[128];
        std::snprintf(mbuf, sizeof mbuf, "promote: attach built %d of 9 player sub-objects; +0x10C0 owner %s",
                      9 - missing, sub3 ? (at<void*>(sub3, 0x08) == ped ? "is this ped" : "is another ped") : "-");
        log(VISE_LOG_INFO, mbuf);
        log(VISE_LOG_INFO, "promote: gave the ped its own player control component (pool slot " +
                               std::to_string(idx) + ")");
    }
    describe("after attach");
    reinterpret_cast<SetBitFn>(base_ + kSetPlayerBit)(c12, true);
    char buf[96];
    std::snprintf(buf, sizeof buf, "promote: player bit set (C12+0x2B = 0x%02X)", c12[0x2B]);
    log(VISE_LOG_INFO, buf);
    return true;
}

void GamePlayerInput::demote(void* ped) noexcept
{
    // The component stays attached; only the player bit goes.
    if (auto* c12 = reinterpret_cast<C12Fn>(base_ + kC12)(at<uint32_t>(ped, 0x9C))) {
        reinterpret_cast<SetBitFn>(base_ + kSetPlayerBit)(c12, false);
        log(VISE_LOG_INFO, "demote: player bit cleared");
    }
}

void GamePlayerInput::tick() noexcept
{
    if (!started_)
        return;
    std::array<vise_entity_handle_v1, max_user_slots> wanted{};
    {
        std::lock_guard lock(routes_mutex_);
        for (const auto& r : routes_)
            wanted[r.user_slot] = r.ped;
    }
    auto* pc = reinterpret_cast<uint8_t*>(base_ + kPlayerControl);
    for (uint32_t i = 1; i < max_user_slots; ++i) {
        if (!wanted[i].lo && !wanted[i].hi) {
            live_[i].ped.store(nullptr, std::memory_order_release);
            if (promoted_[i]) {
                // Only if the handle still names the same ped (it may be gone).
                if (resolve_ped(promoted_handle_[i]) == promoted_[i])
                    demote(promoted_[i]);
                promoted_[i] = nullptr;
            }
            continue;
        }
        Shadow& s = shadows_[i];
        // Rebuild after a controls remap reallocates PC's value table.
        if (s.control && (reinterpret_cast<uint64_t>(at<uint8_t*>(pc, 0x308)) != s.built_from ||
                          at<uint32_t>(pc, 0x304) != s.values)) {
            log(VISE_LOG_INFO, "player control table changed; rebuilding shadow");
            live_[i].control.store(nullptr, std::memory_order_release);
            s = Shadow{};
        }
        if (!s.control && !build_shadow(s))
            continue;
        fill_shadow(s, i);
        live_[i].control.store(s.control, std::memory_order_release);
        void* ped = resolve_ped(wanted[i]);
        if (ped && ped != promoted_[i]) {
            // A previous ped for this slot is gone or replaced: leave it alone.
            promoted_[i] = promote(ped) ? ped : nullptr;
            promoted_handle_[i] = wanted[i];
        }
        live_[i].ped.store(ped, std::memory_order_release);
        if (ped && ped == promoted_[i] && ticks_ % 30 == 0 && ensure_player_task(ped)) {
            ++task_posts_;
            if (task_posts_ <= 5 || task_posts_ % 50 == 0)
                log(VISE_LOG_INFO, "user slot " + std::to_string(i) +
                                       ": queued on-foot player task (post " + std::to_string(task_posts_) + ")");
        }
        if ((ped != nullptr) != resolved_[i]) {
            resolved_[i] = ped != nullptr;
            log(VISE_LOG_INFO, "user slot " + std::to_string(i) +
                                   (ped ? ": routed ped resolved" : ": routed ped not found"));
        }
    }
    if (ticks_ % 600 == 0) {
        for (uint32_t i = 1; i < max_user_slots; ++i) {
            if (!wanted[i].lo && !wanted[i].hi)
                continue;
            const Shadow& s = shadows_[i];
            const auto padb = base_ + 0x09AB1CE0 + i * 0x4B0;
            char buf[256];
            std::snprintf(buf, sizeof buf,
                          "status slot %u: shadow=%s values=%u bound=%u dev_slot=%u pad=%s "
                          "ped=%s promoted=%s asked=%llu refused=%llu hits=%llu",
                          i, s.control ? "yes" : "no", s.values, s.bound, s.dev_slot,
                          !s.pad ? "null" : reinterpret_cast<uintptr_t>(s.pad) == padb ? "PadB" : "other",
                          live_[i].ped.load() ? "resolved" : "null",
                          promoted_[i] ? "yes" : "no",
                          static_cast<unsigned long long>(asked_.load()),
                          static_cast<unsigned long long>(refused_.load()),
                          static_cast<unsigned long long>(routed_hits_.load()));
            log(VISE_LOG_INFO, buf);
        }
    }
    if (ticks_ == 3000 && !callers_logged_) {
        callers_logged_ = true;
        std::string line = "callers asking for a routed ped's control (rva:count):";
        for (std::size_t k = 0; k < kCallers; ++k) {
            const uintptr_t rva = caller_rva_[k].load();
            if (!rva)
                break;
            char b[40];
            std::snprintf(b, sizeof b, " %08llX:%u", static_cast<unsigned long long>(rva),
                          caller_count_[k].load());
            line += b;
        }
        log(VISE_LOG_INFO, line);
    }
    if (ticks_ % 15 == 0) {
        // Diagnostic: running-task masks (bit = task id) of slot 1's ped and the local player.
        auto mask_of = [&](void* p) -> uint64_t {
            if (!p)
                return 0;
            auto* c46 = reinterpret_cast<C12Fn>(base_ + kGetC46)(at<uint32_t>(p, 0x9C));
            return c46 ? at<uint64_t>(c46 + 0x120, 0x70) : 0;
        };
        void* jason = at<void*>(reinterpret_cast<void*>(base_ + 0x0AB56E38), 0);
        auto ground_of = [&](void* p) -> uint32_t {
            if (!p)
                return 0;
            auto* c32 = reinterpret_cast<C12Fn>(base_ + kGetC32)(at<uint32_t>(p, 0x9C));
            return c32 ? at<uint32_t>(c32, 0x234) : 0xFFFFFFFF;
        };
        auto tag_of = [&](void* p) -> bool {
            return p && reinterpret_cast<bool (*)(void*)>(base_ + kFreefallTag)(p);
        };
        const uint64_t lm = mask_of(promoted_[1]);
        const uint64_t jm = mask_of(jason);
        const uint32_t lg = ground_of(promoted_[1]), jg = ground_of(jason);
        const bool lt = tag_of(promoted_[1]), jt = tag_of(jason);
        const uint64_t sig = (static_cast<uint64_t>(lg & 0x30) << 8) | (jg & 0x30) | (lt ? 1u : 0u) | (jt ? 2u : 0u);
        if (promoted_[1] && (lm != last_mask_[0] || jm != last_mask_[1] || sig != last_sig_)) {
            last_mask_[0] = lm;
            last_mask_[1] = jm;
            last_sig_ = sig;
            SYSTEMTIME t{};
            GetLocalTime(&t);
            char b[224];
            std::snprintf(b, sizeof b,
                          "%02u:%02u:%02u.%03u running tasks: routed=%016llX local=%016llX "
                          "c32+234 routed=%08X local=%08X freefall routed=%d local=%d",
                          t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                          static_cast<unsigned long long>(lm), static_cast<unsigned long long>(jm),
                          lg, jg, lt ? 1 : 0, jt ? 1 : 0);
            log(VISE_LOG_INFO, b);
        }
    }
    if (ticks_ % 60 == 0) {
        const uint64_t n = onfoot_asked_.load(std::memory_order_relaxed);
        const bool on = n != onfoot_logged_;
        static bool was_on = false;
        if (on != was_on) {
            was_on = on;
            log(VISE_LOG_INFO, std::string(on ? "routed ped: on-foot player task running"
                                              : "routed ped: on-foot player task not running") +
                                   " (tick " + std::to_string(ticks_) + ", " + [] {
                                       SYSTEMTIME t{};
                                       GetLocalTime(&t);
                                       char b[16];
                                       std::snprintf(b, sizeof b, "%02u:%02u:%02u", t.wHour, t.wMinute, t.wSecond);
                                       return std::string(b);
                                   }() + ")");
        }
        onfoot_logged_ = n;
    }
    if (++ticks_ % 300 == 0) {
        const uint64_t hits = routed_hits_.load(std::memory_order_relaxed);
        if (hits != logged_hits_) {
            log(VISE_LOG_INFO, "lookup gave a shadow control " + std::to_string(hits - logged_hits_) +
                                   " time(s) in the last 300 ticks");
            logged_hits_ = hits;
        }
    }
}

} // namespace vise::core
