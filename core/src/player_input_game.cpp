#include <vise/player_input_game.hpp>

#include <vise/fault_guard.hpp>

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>

namespace vise::core {
namespace {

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
};

// push rsi; push rdi; push rbx; sub rsp,0x20 (7 bytes, no RIP-relative operand).
constexpr std::size_t kControlForPedMove = 7;

using LockFn = void (*)(void*);
using RecordFn = void (*)(void*, const void*);
using ControlForPedFn = void* (*)(void*, bool);
using PadObjectFn = void* (*)(int);
using PadReadFn = float (*)(void*, uint32_t, void*);

template <class T> T& at(void* p, std::size_t off)
{
    return *reinterpret_cast<T*>(static_cast<uint8_t*>(p) + off);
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

bool GamePlayerInput::install_hook() noexcept
{
    const auto* expected = kExpected[5].bytes.data();
    std::string err;
    if (!hook_.install(reinterpret_cast<void*>(base_ + kControlForPed),
                       reinterpret_cast<void*>(&control_for_ped_detour),
                       std::span<const uint8_t>(expected, kExpected[5].len), kControlForPedMove,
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
            void* shadow = self->live_[i].control.load(std::memory_order_acquire);
            // Keep the game's own checks (player bits, C33, global input block):
            // route only when it would have given this ped a control at all.
            if (shadow && original && original(ped, check_disabled))
                return shadow;
            break;
        }
    }
    return original ? original(ped, check_disabled) : nullptr;
}

void* GamePlayerInput::resolve_ped(const vise_entity_handle_v1& ped) const noexcept
{
    // TODO(couch-vi RE): script entity handle -> CPed*. Pending.
    (void)ped;
    return nullptr;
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
    std::memcpy(table, pc_table, n * kValueEntry);
    std::vector<void*> owned;
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t* e = table + i * kValueEntry;
        const uint32_t cnt = at<uint32_t>(e, 0xD4);
        void* src = at<void*>(e, 0xD8);
        if (cnt && src) {
            void* own = std::malloc(cnt * kSourceEntry);
            if (!own)
                return false;  // leaks the partial build; out of memory anyway
            std::memcpy(own, src, cnt * kSourceEntry);
            owned.push_back(own);
            at<void*>(e, 0xD8) = own;
        }
        at<uint32_t>(e, 0x34) = 0;  // no on-change delegates into game systems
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
    // TODO(couch-vi RE): pad code -> value handle bindings. Pending.
    (void)s;
    (void)user_slot;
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
        live_[i].ped.store(resolve_ped(wanted[i]), std::memory_order_release);
    }
}

} // namespace vise::core
