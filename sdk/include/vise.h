#ifndef VISE_H
#define VISE_H

/*
 * VISE public C ABI.
 *
 * Plugins talk to the host through this header only. No C++ types, no
 * exceptions, and no raw pointers into the game image cross this boundary.
 * See docs/abi.md for versioning and lifetime rules.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VISE_ABI_MAJOR 1
#define VISE_ABI_MINOR 4

#if defined(_WIN32)
#  define VISE_CALL __cdecl
#  ifdef VISE_BUILDING_CORE
#    define VISE_EXPORT __declspec(dllexport)
#  else
#    define VISE_EXPORT __declspec(dllimport)
#  endif
#  define VISE_PLUGIN_EXPORT __declspec(dllexport)
#else
#  define VISE_CALL
#  if defined(VISE_BUILDING_CORE)
#    define VISE_EXPORT __attribute__((visibility("default")))
#  else
#    define VISE_EXPORT
#  endif
#  define VISE_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

typedef enum vise_status {
    VISE_OK = 0,
    VISE_ERR_INVALID_ARG = 1,
    VISE_ERR_ABI_MISMATCH = 2,
    VISE_ERR_NOT_SUPPORTED = 3,
    VISE_ERR_ALREADY_REGISTERED = 4,
    VISE_ERR_OUT_OF_MEMORY = 5,
    VISE_ERR_NOT_FOUND = 6,
    VISE_ERR_UNAVAILABLE = 7,
    VISE_ERR_INTERNAL = 8
} vise_status_t;

/* Borrowed view. Valid only for the duration of the call, unless a
 * function's docs say otherwise. data may be NULL when len is 0. */
typedef struct vise_str_view {
    const char *data;
    size_t len;
} vise_str_view_t;

/* Opaque generation-counted handle. id == 0 is never a valid object. */
typedef struct vise_handle {
    uint32_t id;
    uint32_t generation;
} vise_handle_t;

typedef enum vise_log_level {
    VISE_LOG_TRACE = 0,
    VISE_LOG_DEBUG = 1,
    VISE_LOG_INFO = 2,
    VISE_LOG_WARN = 3,
    VISE_LOG_ERROR = 4
} vise_log_level_t;

/* dt_seconds is the time since the previous tick delivered to this callback. */
typedef void (VISE_CALL *vise_tick_fn)(void *user, double dt_seconds);

/* Called on the overlay thread once the shared UI is up. May be a no-op
 * until the DX12 host lands. */
typedef void (VISE_CALL *vise_ui_fn)(void *user);

/* Fixed-capacity, allocation-free call context for ABI 1.1 native and
 * typed interface calls. Each 64-bit slot matches an 8-byte RAGE script
 * stack cell (16-byte entity handles and 3D vectors span 2 consecutive slots). */
#define VISE_NATIVE_MAX_ARGS    32u
#define VISE_NATIVE_MAX_RETURNS 4u

typedef struct vise_native_ctx_v1 {
    uint32_t size;                             /* Must be sizeof(vise_native_ctx_v1) */
    uint32_t arg_count;                        /* 0..VISE_NATIVE_MAX_ARGS */
    uint32_t return_count;                     /* Written by host/handler: 0..VISE_NATIVE_MAX_RETURNS */
    uint32_t flags;                            /* Reserved; must be 0 in ABI 1.1 */
    uint64_t args[VISE_NATIVE_MAX_ARGS];       /* Caller-populated argument slots */
    uint64_t returns[VISE_NATIVE_MAX_RETURNS]; /* Host-populated return slots */
} vise_native_ctx_v1;

/* Matched target game image identity reported by the host (ABI 1.2). */
typedef struct vise_target_image_info_v1 {
    uint32_t size;          /* Must be sizeof(vise_target_image_info_v1) */
    uint32_t coff_timestamp;
    uint64_t base_address;
    uint64_t image_size;
    vise_str_view_t build;  /* Borrowed view valid for the life of the host session */
} vise_target_image_info_v1;

/* A script entity handle as natives take and return it: 2 consecutive
 * 64-bit script stack cells (ABI 1.3). */
typedef struct vise_entity_handle_v1 {
    uint64_t lo;
    uint64_t hi;
} vise_entity_handle_v1;

/* ABI 1.4 split screen: a view's camera in world space. right, forward and
 * up are unit vectors at right angles (forward is where the camera looks). */
typedef struct vise_view_camera_v1 {
    uint32_t size; /* sizeof(vise_view_camera_v1) */
    float position[3];
    float right[3];
    float forward[3];
    float up[3];
} vise_view_camera_v1;

/*
 * Size-tagged host vtable. Always check size, abi_major, and abi_minor
 * before calling anything. ctx is an opaque host pointer; pass it back
 * as the first argument of every function in this struct.
 *
 * Major must match exactly. A host is usable if its minor is >= the
 * minor this plugin was compiled against and size >= sizeof(*host)
 * as known to the plugin.
 */
typedef struct vise_host_api_v1 {
    uint32_t size;
    uint16_t abi_major;
    uint16_t abi_minor;
    void *ctx;

    void (VISE_CALL *log)(
        void *ctx,
        vise_log_level_t level,
        vise_str_view_t message);

    vise_status_t (VISE_CALL *register_tick)(
        void *ctx,
        vise_tick_fn fn,
        void *user,
        vise_handle_t *out_handle);

    vise_status_t (VISE_CALL *unregister_tick)(
        void *ctx,
        vise_handle_t handle);

    /* out_present is set to 1 if the named capability is available, 0 if not.
     * Unknown names return VISE_OK and 0, not an error. */
    vise_status_t (VISE_CALL *query_capability)(
        void *ctx,
        vise_str_view_t name,
        int32_t *out_present);

    vise_status_t (VISE_CALL *register_ui)(
        void *ctx,
        vise_str_view_t tab_name,
        vise_ui_fn fn,
        void *user,
        vise_handle_t *out_handle);

    vise_status_t (VISE_CALL *unregister_ui)(
        void *ctx,
        vise_handle_t handle);

    /* --- Appended in ABI 1.1 --- */

    /* Invoke a 64-bit hash-addressed native on the active script thread. */
    vise_status_t (VISE_CALL *invoke_native)(
        void *ctx,
        uint64_t native_hash,
        vise_native_ctx_v1 *call_ctx);

    /* Invoke a typed interface virtual-slot method (type_id != 0, 0-based method_slot). */
    vise_status_t (VISE_CALL *invoke_interface)(
        void *ctx,
        uint32_t type_id,
        uint32_t method_slot,
        vise_native_ctx_v1 *call_ctx);

    /* Look up a canonical native name from the loaded build native map. */
    vise_status_t (VISE_CALL *resolve_native_name)(
        void *ctx,
        vise_str_view_t name,
        uint64_t *out_hash);

    /* --- Appended in ABI 1.2 --- */

    /* Sets *out_open to 1 while a VISE menu or UI capturing input is open, 0 otherwise. */
    vise_status_t (VISE_CALL *is_menu_open)(
        void *ctx,
        int32_t *out_open);

    /* Fills *out_info with the matched game image base, size, COFF timestamp,
     * and build string. Returns VISE_ERR_UNAVAILABLE when no target image is matched. */
    vise_status_t (VISE_CALL *target_image)(
        void *ctx,
        vise_target_image_info_v1 *out_info);

    /* --- Appended in ABI 1.3: local multiplayer input ("player_input") --- */

    /* Gives input user slot user_slot (1..3) a connected controller that no
     * user has claimed yet. Sets *out_assigned to 1 if one was assigned, 0 if
     * none was waiting or the slot already has one. Script thread only. */
    vise_status_t (VISE_CALL *input_assign_pad)(
        void *ctx,
        uint32_t user_slot,
        int32_t *out_assigned);

    /* Routes a ped's player controls to input user slot user_slot: the game
     * reads that ped's controls from that user's controller. user_slot 0
     * removes the route. A plugin's routes end when it stops. Script thread
     * only. */
    vise_status_t (VISE_CALL *input_route_ped)(
        void *ctx,
        const vise_entity_handle_v1 *ped,
        uint32_t user_slot);

    /* --- Appended in ABI 1.4: split screen ("split_view") --- */

    /* Starts (on != 0) or stops drawing a second view. The game then draws
     * its own camera (view 0) and view 1 on alternate frames, every frame a
     * camera cut, and a presenter that asks vise_split_view_drawing_view()
     * shows them side by side (vise_split_view_drawing_view in vise_core.dll). View 1 follows view 0 until it is given a
     * camera. A plugin's split ends when it stops. Script thread only. */
    vise_status_t (VISE_CALL *view_split)(
        void *ctx,
        int32_t on);

    /* Sets view 1's camera (view must be 1), drawn from the next frame on;
     * camera NULL makes view 1 follow view 0 again. Script thread only. */
    vise_status_t (VISE_CALL *view_set_camera)(
        void *ctx,
        uint32_t view,
        const vise_view_camera_v1 *camera);
} vise_host_api_v1;

typedef struct vise_plugin_info_v1 {
    uint32_t size;
    uint16_t abi_major;
    uint16_t abi_minor;
    vise_str_view_t name;
    vise_str_view_t version;
    vise_str_view_t author;
} vise_plugin_info_v1;

/* Exported by every .asi as vise_plugin_init. Fill *info before returning.
 * The name/version/author views must remain valid for the life of the plugin. */
typedef vise_status_t (VISE_CALL *vise_plugin_entry_fn)(
    const vise_host_api_v1 *host,
    vise_plugin_info_v1 *info);

/* Optional vise_plugin_shutdown export. Called with the original host table
 * after init has returned VISE_OK, before the session or module is destroyed. */
typedef void (VISE_CALL *vise_plugin_shutdown_fn)(const vise_host_api_v1 *host);

#ifdef __cplusplus
#define VISE_PLUGIN_ENTRY_LINKAGE extern "C"
#else
#define VISE_PLUGIN_ENTRY_LINKAGE
#endif

#define VISE_PLUGIN_ENTRY \
    VISE_PLUGIN_ENTRY_LINKAGE VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_plugin_init

#define VISE_PLUGIN_SHUTDOWN \
    VISE_PLUGIN_ENTRY_LINKAGE VISE_PLUGIN_EXPORT void VISE_CALL vise_plugin_shutdown

static inline int vise_handle_valid(vise_handle_t handle)
{
    return handle.id != 0;
}

static inline int vise_host_compatible(const vise_host_api_v1 *host)
{
    if (!host || host->size < sizeof(vise_host_api_v1))
        return 0;
    if (host->abi_major != VISE_ABI_MAJOR)
        return 0;
#if VISE_ABI_MINOR > 0
    if (host->abi_minor < VISE_ABI_MINOR)
        return 0;
#endif
    return 1;
}

static inline const char *vise_status_name(vise_status_t status)
{
    switch (status) {
    case VISE_OK:                    return "ok";
    case VISE_ERR_INVALID_ARG:       return "invalid_arg";
    case VISE_ERR_ABI_MISMATCH:      return "abi_mismatch";
    case VISE_ERR_NOT_SUPPORTED:     return "not_supported";
    case VISE_ERR_ALREADY_REGISTERED: return "already_registered";
    case VISE_ERR_OUT_OF_MEMORY:     return "out_of_memory";
    case VISE_ERR_NOT_FOUND:         return "not_found";
    case VISE_ERR_UNAVAILABLE:       return "unavailable";
    case VISE_ERR_INTERNAL:          return "internal";
    default:                         return "unknown";
    }
}

#ifdef __cplusplus
}
#endif

#endif /* VISE_H */
