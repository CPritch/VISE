#include <vise.h>

#include <string.h>

_Static_assert(sizeof(vise_handle_t) == 8, "handle uses fixed-width fields");
#if UINTPTR_MAX == UINT64_MAX
_Static_assert(sizeof(vise_str_view_t) == 16, "x64 string view layout");
_Static_assert(sizeof(vise_native_ctx_v1) == 304, "x64 native call context layout");
_Static_assert(sizeof(vise_target_image_info_v1) == 40, "x64 target image info layout");
_Static_assert(sizeof(vise_host_api_v1) == 120, "x64 host table layout");
_Static_assert(offsetof(vise_host_api_v1, ctx) == 8, "x64 context offset");
_Static_assert(offsetof(vise_host_api_v1, unregister_ui) == 56, "x64 ABI 1.0 final function offset");
_Static_assert(offsetof(vise_host_api_v1, invoke_native) == 64, "x64 ABI 1.1 invoke_native offset");
_Static_assert(offsetof(vise_host_api_v1, resolve_native_name) == 80, "x64 ABI 1.1 final function offset");
_Static_assert(offsetof(vise_host_api_v1, is_menu_open) == 88, "x64 ABI 1.2 is_menu_open offset");
_Static_assert(offsetof(vise_host_api_v1, target_image) == 96, "x64 ABI 1.2 target_image offset");
_Static_assert(offsetof(vise_host_api_v1, input_assign_pad) == 104, "x64 ABI 1.3 input_assign_pad offset");
_Static_assert(offsetof(vise_host_api_v1, input_route_ped) == 112, "x64 ABI 1.3 input_route_ped offset");
_Static_assert(sizeof(vise_entity_handle_v1) == 16, "x64 entity handle layout");
_Static_assert(sizeof(vise_plugin_info_v1) == 56, "x64 plugin info layout");
#endif

static struct {
    const vise_host_api_v1 *host;
    vise_handle_t tick;
} fixture;

static vise_str_view_t view(const char *text)
{
    const vise_str_view_t result = {text, strlen(text)};
    return result;
}

static void VISE_CALL tick(void *user, double dt_seconds)
{
    const int *expected = user;
    if (dt_seconds == *expected * 0.125)
        fixture.host->log(fixture.host->ctx, VISE_LOG_INFO, view("C fixture tick"));
}

VISE_PLUGIN_ENTRY(const vise_host_api_v1 *host, vise_plugin_info_v1 *info)
{
    static int expected = 3;
    int32_t present = 0;
    vise_status_t status;
    if (!vise_host_compatible(host))
        return VISE_ERR_ABI_MISMATCH;
    if (!info || !host->log || !host->query_capability || !host->register_tick ||
        !host->unregister_tick)
        return VISE_ERR_INVALID_ARG;
    if (fixture.host)
        return VISE_ERR_ALREADY_REGISTERED;
    status = host->query_capability(host->ctx, view("script_tick"), &present);
    if (status != VISE_OK || present != 1)
        return VISE_ERR_NOT_SUPPORTED;
    status = host->register_tick(host->ctx, tick, &expected, &fixture.tick);
    if (status != VISE_OK)
        return status;

    *info = (vise_plugin_info_v1){
        sizeof(*info), VISE_ABI_MAJOR, VISE_ABI_MINOR,
        view("c-abi-fixture"), view("1"), view("VISE")
    };
    fixture.host = host;
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1 *host)
{
    if (host != fixture.host)
        return;
    if (host->unregister_tick(host->ctx, fixture.tick) == VISE_OK &&
        host->unregister_tick(host->ctx, fixture.tick) == VISE_ERR_NOT_FOUND)
        host->log(host->ctx, VISE_LOG_INFO, view("C fixture shutdown"));
    fixture.host = NULL;
}
