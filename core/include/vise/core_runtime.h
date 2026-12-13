#ifndef VISE_CORE_RUNTIME_H
#define VISE_CORE_RUNTIME_H

/*
 * VISE core runtime C entry points for proxy adapters and host harnesses.
 */

#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

#include <vise.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#  ifdef VISE_BUILDING_CORE_DLL
#    define VISE_CORE_API __declspec(dllexport)
#  else
#    define VISE_CORE_API __declspec(dllimport)
#  endif
#else
#  if defined(__GNUC__) || defined(__clang__)
#    define VISE_CORE_API __attribute__((visibility("default")))
#  else
#    define VISE_CORE_API
#  endif
#endif

typedef enum vise_core_state {
    VISE_CORE_STOPPED = 0,
    VISE_CORE_WAITING_FOR_IMAGE = 1,
    VISE_CORE_ACTIVE = 2,
    VISE_CORE_FAILED = 3
} vise_core_state_t;

#define VISE_CORE_STATUS_INFO_V1_SIZE 24u

typedef struct vise_core_status_info {
    uint32_t size;
    int32_t state;
    uint32_t loaded_plugins;
    uint32_t failed_plugins;
    uint64_t matched_image_base;
    uint64_t tick_count;
    uint32_t luau_watch_active;
    uint32_t reserved;
} vise_core_status_info_t;

/* Starts the core runtime asynchronously using root_dir (or the directory of
 * vise_core.dll when root_dir is NULL or empty). Idempotent; returns 1 when
 * started or already running, 0 on error. */
VISE_CORE_API int VISE_CALL vise_core_bootstrap(const wchar_t* root_dir);

/* UTF-8 variant of vise_core_bootstrap(). Starts the core runtime
 * asynchronously using a non-empty UTF-8 root_dir directly. When root_dir is
 * NULL or empty, Windows uses the directory of vise_core.dll, whereas the
 * Linux preload runtime resolves VISE_ROOT_DIR first, then the core module
 * directory, falling back to the current working directory if unavailable.
 * Idempotent; returns 1 when started or already running, 0 on error. */
VISE_CORE_API int VISE_CALL vise_core_bootstrap_utf8(const char* root_dir);

/* Signals shutdown, waits for the worker thread to unload plugins and exit,
 * resets state to VISE_CORE_STOPPED, and closes the runtime log file.
 * Safe to call multiple times; must be called outside the OS loader lock. */
VISE_CORE_API void VISE_CALL vise_core_shutdown(void);

/* Split screen (ABI 1.4 split_view): the view, 0 or 1, of the frame whose
 * command lists the game is recording now (from when its render thread takes
 * the frame until it takes the next), or -1 for a frame drawn with one view.
 * A presenter tags each list as it is closed and shows a present as the view
 * of the lists submitted before it. */
VISE_CORE_API int VISE_CALL vise_split_view_drawing_view(void);

/* Split screen: 1 while the split is on, else 0. A presenter that renders
 * each view at half the output width resizes the game's targets when this
 * changes. */
VISE_CORE_API int VISE_CALL vise_split_view_active(void);

/* Writes a lock-free snapshot of the current runtime state into out_status.
 * Caller must initialize out_status->size >= VISE_CORE_STATUS_INFO_V1_SIZE (24)
 * (passing either the legacy 24-byte size or sizeof(vise_core_status_info_t)).
 * Copies up to min(out_status->size, sizeof(*out_status)) bytes and updates
 * out_status->size to the number of bytes written.
 * Returns 1 on success, 0 on invalid argument or insufficient size. */
VISE_CORE_API int VISE_CALL vise_core_get_status(vise_core_status_info_t* out_status);

/* Queues a native plugin reload on the runtime worker. Pass a UTF-8 filename,
 * stem, or path, or NULL to reload all eligible plugins. The return value
 * indicates whether the request was queued. Results are written to vise.log. */
VISE_CORE_API int VISE_CALL vise_core_reload_plugin(const char* name_or_path);

/* Snapshot of eligible native plugins, including quarantined generations. */
VISE_CORE_API uint32_t VISE_CALL vise_core_get_reloadable_plugin_count(void);

/* Copies the host's ImGui/Canvas UI draw bridge (ViseUiDrawBridge) into
 * `out_bridge` up to `bridge_size` bytes. Returns 1 on success, 0 on error. */
VISE_CORE_API int VISE_CALL vise_core_get_ui_bridge(void* out_bridge, uint32_t bridge_size);

/* Reports whether a VISE overlay/menu is currently open and capturing input. */
VISE_CORE_API void VISE_CALL vise_core_set_menu_open(int32_t open);

#ifdef __cplusplus
}
#endif

#endif /* VISE_CORE_RUNTIME_H */
