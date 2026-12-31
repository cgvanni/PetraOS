/* sensapi.c -- Ring-3 System Event Notification Service API (sensapi.dll) for PetraOS.
 *
 * Implements IsNetworkAlive and IsDestinationReachableA/W using iphlpapi.dll
 * (GetAdaptersAddresses) and ws2_32.dll (gethostbyname) with zero CRT dependencies.
 *
 * Known gaps:
 *   - IsDestinationReachableA/W verifies live network connectivity and DNS/address
 *     resolution for the host, and reports the active adapter's link speed in
 *     QOCINFO (or 0 when unavailable, including for 32-bit callers) without
 *     sending ICMP echo probes or measuring live end-to-end bandwidth.
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <sensapi.h>
#include <stddef.h>

enum {
    SENS_BITS_PER_BYTE = 8u,
    SENS_HOST_MAX_LENGTH = 256u,
    SENS_HOST_MIN_CAPACITY = 2u,
    SENS_ASCII_MAX = 0x7Fu,
    SENS_SECOND_SLASH_OFFSET = 2u,
    SENS_SCHEME_SEPARATOR_LENGTH = 3u,
};

typedef ULONG(WINAPI *get_adapters_addresses_function)(ULONG family, ULONG flags, void *reserved,
                                                       void *adapter_addresses,
                                                       ULONG *size_pointer);
typedef int(WINAPI *wsa_startup_function)(WORD version_requested, LPWSADATA wsa_data);
typedef int(WINAPI *wsa_cleanup_function)(void);
typedef int(WINAPI *wsa_get_last_error_function)(void);
typedef struct hostent *(WINAPI *gethostbyname_function)(const char *name);

static WCHAR read_char(const void *text, size_t index, int wide)
{
    return wide ? ((const WCHAR *)text)[index] : (WCHAR)((const BYTE *)text)[index];
}

static size_t sens_skip_scheme(const void *destination, int wide)
{
    size_t cursor = 0;

    while (1) {
        WCHAR character = read_char(destination, cursor, wide);

        if (character == 0) {
            return 0;
        }

        if (character == ':' && read_char(destination, cursor + 1u, wide) == '/' &&
            read_char(destination, cursor + SENS_SECOND_SLASH_OFFSET, wide) == '/') {
            cursor += SENS_SCHEME_SEPARATOR_LENGTH;
            return read_char(destination, cursor, wide) == 0 ? 0 : cursor;
        }

        cursor++;
    }
}

static int sens_extract_host(const void *destination, int wide, char *host_out,
                             size_t host_capacity)
{
    if (!destination || host_capacity < SENS_HOST_MIN_CAPACITY) {
        return 0;
    }

    size_t cursor = sens_skip_scheme(destination, wide);
    size_t output_length = 0;

    while (1) {
        WCHAR character = read_char(destination, cursor, wide);

        if (character == 0 || character == '/' || character == '\\' || character == '?' ||
            character == '#' || character == ':') {
            break;
        }

        if (character > SENS_ASCII_MAX || output_length + 1u >= host_capacity) {
            return 0;
        }

        host_out[output_length++] = (char)character;
        cursor++;
    }

    host_out[output_length] = '\0';
    return output_length > 0u;
}

#ifdef _WIN64
static DWORD bps_to_bytes_per_sec(ULONG64 bits_per_sec)
{
    if (bits_per_sec == 0u || bits_per_sec == (ULONG64)-1) {
        return 0;
    }

    ULONG64 bytes_per_sec = bits_per_sec / SENS_BITS_PER_BYTE;
    if (bytes_per_sec > MAXDWORD) {
        return MAXDWORD;
    }

    return (DWORD)bytes_per_sec;
}

static void read_adapter_speeds(get_adapters_addresses_function get_adapters, ULONG required_size,
                                DWORD *in_speed_out, DWORD *out_speed_out)
{
    if (required_size < sizeof(IP_ADAPTER_ADDRESSES)) {
        return;
    }

    IP_ADAPTER_ADDRESSES *adapters = (IP_ADAPTER_ADDRESSES *)LocalAlloc(LPTR, required_size);
    if (!adapters) {
        return;
    }

    ULONG buffer_size = required_size;
    if (get_adapters(AF_INET, 0, NULL, adapters, &buffer_size) == ERROR_SUCCESS &&
        buffer_size >= sizeof(IP_ADAPTER_ADDRESSES)) {
        *in_speed_out = bps_to_bytes_per_sec(adapters->ReceiveLinkSpeed);
        *out_speed_out = bps_to_bytes_per_sec(adapters->TransmitLinkSpeed);
    }

    LocalFree(adapters);
}
#endif

static BOOL query_lan_status(DWORD *flags_out, DWORD *in_speed_out, DWORD *out_speed_out)
{
    *flags_out = 0;

    if (in_speed_out) {
        *in_speed_out = 0;
    }

    if (out_speed_out) {
        *out_speed_out = 0;
    }

    HMODULE iphlpapi_module = LoadLibraryA("iphlpapi.dll");
    if (!iphlpapi_module) {
        return FALSE;
    }

    get_adapters_addresses_function get_adapters =
        (get_adapters_addresses_function)GetProcAddress(iphlpapi_module, "GetAdaptersAddresses");
    if (!get_adapters) {
        FreeLibrary(iphlpapi_module);
        return FALSE;
    }

    ULONG required_size = 0;
    ULONG status = get_adapters(AF_INET, 0, NULL, NULL, &required_size);

    if (status == ERROR_BUFFER_OVERFLOW && required_size > 0) {
        *flags_out = NETWORK_ALIVE_LAN;

#ifdef _WIN64
        if (in_speed_out && out_speed_out) {
            read_adapter_speeds(get_adapters, required_size, in_speed_out, out_speed_out);
        }
#endif

        FreeLibrary(iphlpapi_module);
        return TRUE;
    }

    FreeLibrary(iphlpapi_module);
    return FALSE;
}

BOOL APIENTRY IsNetworkAlive(LPDWORD flags_out)
{
    if (!flags_out) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    BOOL alive = query_lan_status(flags_out, NULL, NULL);
    SetLastError(ERROR_SUCCESS);
    return alive;
}

static DWORD resolve_host(const char *host_name)
{
    HMODULE ws2_module = LoadLibraryA("ws2_32.dll");
    if (!ws2_module) {
        return ERROR_NETWORK_UNREACHABLE;
    }

    gethostbyname_function get_host_by_name =
        (gethostbyname_function)GetProcAddress(ws2_module, "gethostbyname");
    wsa_get_last_error_function wsa_get_last_error =
        (wsa_get_last_error_function)GetProcAddress(ws2_module, "WSAGetLastError");
    wsa_startup_function wsa_startup =
        (wsa_startup_function)GetProcAddress(ws2_module, "WSAStartup");
    wsa_cleanup_function wsa_cleanup =
        (wsa_cleanup_function)GetProcAddress(ws2_module, "WSACleanup");

    if (!get_host_by_name) {
        FreeLibrary(ws2_module);
        return ERROR_NETWORK_UNREACHABLE;
    }

    int started_wsa = 0;
    struct hostent *resolved = get_host_by_name(host_name);

    if (!resolved && wsa_get_last_error && wsa_get_last_error() == WSANOTINITIALISED &&
        wsa_startup && wsa_cleanup) {
        WSADATA wsa_data;

        if (wsa_startup(WINSOCK_VERSION, &wsa_data) == 0) {
            started_wsa = 1;
            resolved = get_host_by_name(host_name);
        }
    }

    if (started_wsa) {
        wsa_cleanup();
    }

    FreeLibrary(ws2_module);
    return resolved != NULL ? ERROR_SUCCESS : ERROR_HOST_UNREACHABLE;
}

static BOOL is_destination_reachable_common(const void *destination, LPQOCINFO qoc_info, int wide)
{
    char host_name[SENS_HOST_MAX_LENGTH];

    if (!sens_extract_host(destination, wide, host_name, sizeof host_name)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (qoc_info && qoc_info->dwSize < sizeof(QOCINFO)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    DWORD alive_flags = 0;
    DWORD in_speed = 0;
    DWORD out_speed = 0;

    if (!query_lan_status(&alive_flags, qoc_info ? &in_speed : NULL,
                          qoc_info ? &out_speed : NULL)) {
        SetLastError(ERROR_NETWORK_UNREACHABLE);
        return FALSE;
    }

    DWORD resolve_error = resolve_host(host_name);
    if (resolve_error != ERROR_SUCCESS) {
        SetLastError(resolve_error);
        return FALSE;
    }

    if (qoc_info) {
        qoc_info->dwFlags = alive_flags;
        qoc_info->dwInSpeed = in_speed;
        qoc_info->dwOutSpeed = out_speed;
    }

    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

BOOL APIENTRY IsDestinationReachableA(LPCSTR destination, LPQOCINFO qoc_info)
{
    return is_destination_reachable_common(destination, qoc_info, 0);
}

BOOL APIENTRY IsDestinationReachableW(LPCWSTR destination, LPQOCINFO qoc_info)
{
    return is_destination_reachable_common(destination, qoc_info, 1);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
    (void)instance;
    (void)reason;
    (void)reserved;
    return TRUE;
}
