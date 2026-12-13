#pragma once

/* Thin C++20 wrapper over vise.h. Types that cross the DLL boundary
 * are still the C ones; this header just makes them less awkward to call. */

#include "vise.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace vise {

struct NativeHandle {
    uint64_t lo = 0;
    uint64_t hi = 0;

    [[nodiscard]] constexpr bool valid() const noexcept { return lo != 0 || hi != 0; }
    [[nodiscard]] constexpr bool operator==(const NativeHandle &) const noexcept = default;
};

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct NativeCall {
    static_assert(VISE_NATIVE_MAX_ARGS >= 2u, "VISE_NATIVE_MAX_ARGS must fit 2-slot values");
    static_assert(VISE_NATIVE_MAX_RETURNS >= 2u, "VISE_NATIVE_MAX_RETURNS must fit 2-slot values");

    vise_native_ctx_v1 ctx{sizeof(vise_native_ctx_v1), 0u, 0u, 0u, {}, {}};

    constexpr void reset() noexcept
    {
        ctx = vise_native_ctx_v1{sizeof(vise_native_ctx_v1), 0u, 0u, 0u, {}, {}};
    }

    constexpr bool push_u64(uint64_t value) noexcept
    {
        if (ctx.arg_count >= VISE_NATIVE_MAX_ARGS)
            return false;
        ctx.args[ctx.arg_count++] = value;
        return true;
    }

    constexpr bool push_i64(int64_t value) noexcept
    {
        return push_u64(static_cast<uint64_t>(value));
    }

    constexpr bool push_u32(uint32_t value) noexcept
    {
        return push_u64(static_cast<uint64_t>(value));
    }

    constexpr bool push_i32(int32_t value) noexcept
    {
        return push_u64(static_cast<uint64_t>(static_cast<uint32_t>(value)));
    }

    constexpr bool push_bool(bool value) noexcept { return push_u64(value ? 1u : 0u); }

    constexpr bool push_f32(float value) noexcept
    {
        return push_u64(static_cast<uint64_t>(std::bit_cast<uint32_t>(value)));
    }

    constexpr bool push_handle(NativeHandle handle) noexcept
    {
        if (ctx.arg_count > VISE_NATIVE_MAX_ARGS - 2u)
            return false;
        ctx.args[ctx.arg_count++] = handle.lo;
        ctx.args[ctx.arg_count++] = handle.hi;
        return true;
    }

    constexpr bool push_vec3(Vec3 v) noexcept
    {
        if (ctx.arg_count > VISE_NATIVE_MAX_ARGS - 2u)
            return false;
        const uint32_t bx = std::bit_cast<uint32_t>(v.x);
        const uint32_t by = std::bit_cast<uint32_t>(v.y);
        const uint32_t bz = std::bit_cast<uint32_t>(v.z);
        const uint64_t lo = static_cast<uint64_t>(bx) | (static_cast<uint64_t>(by) << 32u);
        const uint64_t hi = static_cast<uint64_t>(bz);
        ctx.args[ctx.arg_count++] = lo;
        ctx.args[ctx.arg_count++] = hi;
        return true;
    }

    [[nodiscard]] constexpr uint64_t return_u64(uint32_t index = 0u) const noexcept
    {
        return (index < ctx.return_count && index < VISE_NATIVE_MAX_RETURNS) ? ctx.returns[index]
                                                                              : 0u;
    }

    [[nodiscard]] constexpr int64_t return_i64(uint32_t index = 0u) const noexcept
    {
        return static_cast<int64_t>(return_u64(index));
    }

    [[nodiscard]] constexpr uint32_t return_u32(uint32_t index = 0u) const noexcept
    {
        return static_cast<uint32_t>(return_u64(index));
    }

    [[nodiscard]] constexpr int32_t return_i32(uint32_t index = 0u) const noexcept
    {
        return static_cast<int32_t>(return_u32(index));
    }

    [[nodiscard]] constexpr bool return_bool(uint32_t index = 0u) const noexcept
    {
        return return_u32(index) != 0u;
    }

    [[nodiscard]] constexpr float return_f32(uint32_t index = 0u) const noexcept
    {
        return std::bit_cast<float>(return_u32(index));
    }

    [[nodiscard]] constexpr NativeHandle return_handle(uint32_t index = 0u) const noexcept
    {
        const uint32_t limit = (ctx.return_count < VISE_NATIVE_MAX_RETURNS)
                                   ? ctx.return_count
                                   : VISE_NATIVE_MAX_RETURNS;
        if (limit < 2u || index > limit - 2u)
            return {};
        return {ctx.returns[index], ctx.returns[index + 1u]};
    }

    [[nodiscard]] constexpr Vec3 return_vec3(uint32_t index = 0u) const noexcept
    {
        const uint32_t limit = (ctx.return_count < VISE_NATIVE_MAX_RETURNS)
                                   ? ctx.return_count
                                   : VISE_NATIVE_MAX_RETURNS;
        if (limit < 2u || index > limit - 2u)
            return {};
        const uint64_t lo = ctx.returns[index];
        const uint64_t hi = ctx.returns[index + 1u];
        return {
            std::bit_cast<float>(static_cast<uint32_t>(lo & 0xFFFFFFFFu)),
            std::bit_cast<float>(static_cast<uint32_t>(lo >> 32u)),
            std::bit_cast<float>(static_cast<uint32_t>(hi & 0xFFFFFFFFu)),
        };
    }
};

[[nodiscard]] inline constexpr vise_str_view_t view(std::string_view s) noexcept
{
    return {s.data(), s.size()};
}

[[nodiscard]] inline constexpr std::string_view view(vise_str_view_t s) noexcept
{
    return s.data != nullptr ? std::string_view{s.data, s.len} : std::string_view{};
}

inline constexpr vise_status_t fill_info(vise_plugin_info_v1 *info,
                                         std::string_view name,
                                         std::string_view version,
                                         std::string_view author) noexcept
{
    if (!info)
        return VISE_ERR_INVALID_ARG;

    info->size = sizeof(*info);
    info->abi_major = VISE_ABI_MAJOR;
    info->abi_minor = VISE_ABI_MINOR;
    info->name = view(name);
    info->version = view(version);
    info->author = view(author);
    return VISE_OK;
}

class Host {
public:
    constexpr Host() noexcept = default;
    explicit constexpr Host(const vise_host_api_v1 *api) noexcept : api_(api) {}

    [[nodiscard]] explicit constexpr operator bool() const noexcept { return api_ != nullptr; }

    [[nodiscard]] constexpr const vise_host_api_v1 *get() const noexcept { return api_; }

    /* Major must match, host minor must be >= this header, size must cover
     * the vtable this plugin was compiled against. */
    [[nodiscard]] vise_status_t check() const noexcept
    {
        if (!api_)
            return VISE_ERR_INVALID_ARG;
        return vise_host_compatible(api_) ? VISE_OK : VISE_ERR_ABI_MISMATCH;
    }

    void log(vise_log_level_t level, std::string_view message) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, log), sizeof(api_->log)) || !api_->log)
            return;
        api_->log(api_->ctx, level, view(message));
    }

    vise_status_t register_tick(vise_tick_fn fn, void *user,
                                vise_handle_t *out_handle) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, register_tick), sizeof(api_->register_tick)) ||
            !api_->register_tick)
            return VISE_ERR_NOT_SUPPORTED;
        return api_->register_tick(api_->ctx, fn, user, out_handle);
    }

    vise_status_t unregister_tick(vise_handle_t handle) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, unregister_tick), sizeof(api_->unregister_tick)) ||
            !api_->unregister_tick)
            return VISE_ERR_NOT_SUPPORTED;
        return api_->unregister_tick(api_->ctx, handle);
    }

    vise_status_t query_capability(std::string_view name, int32_t *out_present) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, query_capability),
                      sizeof(api_->query_capability)) ||
            !api_->query_capability)
            return VISE_ERR_NOT_SUPPORTED;
        if (!out_present)
            return VISE_ERR_INVALID_ARG;
        return api_->query_capability(api_->ctx, view(name), out_present);
    }

    [[nodiscard]] bool has_capability(std::string_view name) const noexcept
    {
        int32_t present = 0;
        return query_capability(name, &present) == VISE_OK && present != 0;
    }

    vise_status_t register_ui(std::string_view tab_name, vise_ui_fn fn, void *user,
                              vise_handle_t *out_handle) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, register_ui), sizeof(api_->register_ui)) ||
            !api_->register_ui)
            return VISE_ERR_NOT_SUPPORTED;
        return api_->register_ui(api_->ctx, view(tab_name), fn, user, out_handle);
    }

    vise_status_t unregister_ui(vise_handle_t handle) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, unregister_ui), sizeof(api_->unregister_ui)) ||
            !api_->unregister_ui)
            return VISE_ERR_NOT_SUPPORTED;
        return api_->unregister_ui(api_->ctx, handle);
    }

    [[nodiscard]] bool has_natives() const noexcept { return has_capability("natives"); }

    vise_status_t invoke_native(uint64_t native_hash, vise_native_ctx_v1 *call_ctx) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, invoke_native), sizeof(api_->invoke_native)) ||
            !api_->invoke_native)
            return VISE_ERR_NOT_SUPPORTED;
        if (!call_ctx)
            return VISE_ERR_INVALID_ARG;
        return api_->invoke_native(api_->ctx, native_hash, call_ctx);
    }

    vise_status_t invoke_native(uint64_t native_hash, NativeCall &call) const noexcept
    {
        return invoke_native(native_hash, &call.ctx);
    }

    vise_status_t invoke_interface(uint32_t type_id, uint32_t method_slot,
                                   vise_native_ctx_v1 *call_ctx) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, invoke_interface),
                      sizeof(api_->invoke_interface)) ||
            !api_->invoke_interface)
            return VISE_ERR_NOT_SUPPORTED;
        if (!call_ctx)
            return VISE_ERR_INVALID_ARG;
        return api_->invoke_interface(api_->ctx, type_id, method_slot, call_ctx);
    }

    vise_status_t invoke_interface(uint32_t type_id, uint32_t method_slot,
                                   NativeCall &call) const noexcept
    {
        return invoke_interface(type_id, method_slot, &call.ctx);
    }

    vise_status_t resolve_native_name(std::string_view name, uint64_t *out_hash) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, resolve_native_name),
                      sizeof(api_->resolve_native_name)) ||
            !api_->resolve_native_name)
            return VISE_ERR_NOT_SUPPORTED;
        if (!out_hash)
            return VISE_ERR_INVALID_ARG;
        return api_->resolve_native_name(api_->ctx, view(name), out_hash);
    }

    vise_status_t is_menu_open(int32_t *out_open) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, is_menu_open), sizeof(api_->is_menu_open)) ||
            !api_->is_menu_open)
            return VISE_ERR_NOT_SUPPORTED;
        if (!out_open)
            return VISE_ERR_INVALID_ARG;
        return api_->is_menu_open(api_->ctx, out_open);
    }

    [[nodiscard]] bool is_menu_open() const noexcept
    {
        int32_t open = 0;
        return is_menu_open(&open) == VISE_OK && open != 0;
    }

    vise_status_t target_image(vise_target_image_info_v1 *out_info) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, target_image), sizeof(api_->target_image)) ||
            !api_->target_image)
            return VISE_ERR_NOT_SUPPORTED;
        if (!out_info)
            return VISE_ERR_INVALID_ARG;
        if (out_info->size == 0u)
            out_info->size = sizeof(*out_info);
        return api_->target_image(api_->ctx, out_info);
    }

    // ABI 1.3, capability "player_input".
    vise_status_t input_assign_pad(uint32_t user_slot, int32_t *out_assigned) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, input_assign_pad),
                      sizeof(api_->input_assign_pad)) ||
            !api_->input_assign_pad)
            return VISE_ERR_NOT_SUPPORTED;
        return api_->input_assign_pad(api_->ctx, user_slot, out_assigned);
    }

    vise_status_t input_route_ped(NativeHandle ped, uint32_t user_slot) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, input_route_ped),
                      sizeof(api_->input_route_ped)) ||
            !api_->input_route_ped)
            return VISE_ERR_NOT_SUPPORTED;
        const vise_entity_handle_v1 h{ped.lo, ped.hi};
        return api_->input_route_ped(api_->ctx, &h, user_slot);
    }

    vise_status_t view_split(bool on) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, view_split), sizeof(api_->view_split)) ||
            !api_->view_split)
            return VISE_ERR_NOT_SUPPORTED;
        return api_->view_split(api_->ctx, on ? 1 : 0);
    }

    // camera nullptr: view 1 follows view 0 again.
    vise_status_t view_set_camera(uint32_t view, const vise_view_camera_v1 *camera) const noexcept
    {
        if (!has_slot(offsetof(vise_host_api_v1, view_set_camera),
                      sizeof(api_->view_set_camera)) ||
            !api_->view_set_camera)
            return VISE_ERR_NOT_SUPPORTED;
        return api_->view_set_camera(api_->ctx, view, camera);
    }

private:
    [[nodiscard]] bool has_slot(std::size_t offset, std::size_t slot_size) const noexcept
    {
        return api_ != nullptr && api_->size >= offset + slot_size;
    }

    const vise_host_api_v1 *api_ = nullptr;
};

} /* namespace vise */
