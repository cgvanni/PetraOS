/* vulkan_loader.c -- Minimalist Ring-3 Vulkan ICD loader (vulkan-1.dll) for PetraOS.
 *
 * Resolves the active Vulkan ICD (via VK_DRIVER_FILES, VK_ICD_FILENAMES,
 * HKLM\SOFTWARE\Khronos\Vulkan\Drivers, or system fallback to
 * C:\PetraOS\system\vulkan_radeon.dll / vulkan_lvp.dll), negotiates the ICD
 * interface version, and forwards instance and device entry points cleanly to
 * the ICD while providing loader-level layer queries.
 *
 * Built with /nodefaultlib /entry:DllMain (imports only kernel32.dll and advapi32.dll).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include "../../kernel/gpu/petragpu_abi.h"
#include "../../kernel/gpu/petranv_abi.h"

#define VKAPI_ATTR
#define VKAPI_CALL __stdcall
#define VKAPI_PTR  __stdcall

typedef int32_t VkResult;
typedef uint32_t VkFlags;
typedef void *VkInstance;
typedef void *VkPhysicalDevice;
typedef void *VkDevice;
typedef void(VKAPI_PTR *PFN_vkVoidFunction)(void);

#define VK_SUCCESS                     0
#define VK_ERROR_INITIALIZATION_FAILED (-3)
#define VK_ERROR_LAYER_NOT_PRESENT     (-6)
#define VK_ERROR_INCOMPATIBLE_DRIVER   (-9)
#define VK_API_VERSION_1_0             ((1u << 22) | (0u << 12) | 0u)

typedef struct VkInstanceCreateInfoHead {
    int32_t sType;
    const void *pNext;
    VkFlags flags;
    const void *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfoHead;

typedef VkResult(VKAPI_PTR *PFN_vk_icdNegotiateLoaderICDInterfaceVersion)(
    uint32_t *pSupportedVersion);
typedef PFN_vkVoidFunction(VKAPI_PTR *PFN_vk_icdGetInstanceProcAddr)(VkInstance instance,
                                                                     const char *pName);
typedef PFN_vkVoidFunction(VKAPI_PTR *PFN_vk_icdGetPhysicalDeviceProcAddr)(VkInstance instance,
                                                                           const char *pName);

typedef VkResult(VKAPI_PTR *PFN_vkCreateInstance)(const VkInstanceCreateInfoHead *, const void *,
                                                  VkInstance *);
typedef void(VKAPI_PTR *PFN_vkDestroyInstance)(VkInstance, const void *);
typedef VkResult(VKAPI_PTR *PFN_vkEnumerateInstanceVersion)(uint32_t *);
typedef VkResult(VKAPI_PTR *PFN_vkEnumerateInstanceExtensionProperties)(const char *, uint32_t *,
                                                                        void *);
typedef PFN_vkVoidFunction(VKAPI_PTR *PFN_vkGetDeviceProcAddr)(VkDevice, const char *);
typedef VkResult(VKAPI_PTR *PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t *,
                                                            VkPhysicalDevice *);
typedef void(VKAPI_PTR *PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, void *);
typedef void(VKAPI_PTR *PFN_vkGetPhysicalDeviceFeatures)(VkPhysicalDevice, void *);
typedef void(VKAPI_PTR *PFN_vkGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, uint32_t *,
                                                                      void *);
typedef void(VKAPI_PTR *PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, void *);
typedef VkResult(VKAPI_PTR *PFN_vkCreateDevice)(VkPhysicalDevice, const void *, const void *,
                                                VkDevice *);
typedef void(VKAPI_PTR *PFN_vkDestroyDevice)(VkDevice, const void *);

typedef struct IcdState {
    HMODULE mod;
    PFN_vk_icdGetInstanceProcAddr gipa;
    PFN_vk_icdGetPhysicalDeviceProcAddr gpda;
    PFN_vkGetDeviceProcAddr gdpa;
} IcdState;

static SRWLOCK s_lock = SRWLOCK_INIT;
static volatile LONG s_init_done = 0;
static IcdState s_icd;

/* Cached static ICD entry points populated on vkCreateInstance so static
 * exports never dereference a potentially-destroyed VkInstance handle. */
static PFN_vkEnumeratePhysicalDevices s_pfn_enum_phys = NULL;
static PFN_vkGetPhysicalDeviceProperties s_pfn_phys_props = NULL;
static PFN_vkGetPhysicalDeviceFeatures s_pfn_phys_feats = NULL;
static PFN_vkGetPhysicalDeviceQueueFamilyProperties s_pfn_phys_queues = NULL;
static PFN_vkGetPhysicalDeviceMemoryProperties s_pfn_phys_mem = NULL;
static PFN_vkCreateDevice s_pfn_create_dev = NULL;

/* ----------------------------------------------------------- tiny string helpers */

#pragma function(memcpy, memset)
void *__cdecl memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

void *__cdecl memset(void *dst, int val, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    while (n--) {
        *d++ = (unsigned char)val;
    }
    return dst;
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int str_len(const char *s)
{
    int n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static int str_ends_with_ci(const char *s, const char *suffix)
{
    int sl = str_len(s);
    int pl = str_len(suffix);
    int i;

    if (sl < pl) {
        return 0;
    }

    for (i = 0; i < pl; i++) {
        char a = s[sl - pl + i];
        char b = suffix[i];

        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }

        if (b >= 'A' && b <= 'Z') {
            b = (char)(b - 'A' + 'a');
        }

        if (a != b) {
            return 0;
        }
    }
    return 1;
}

static int path_is_absolute(const char *p)
{
    if (!p || !p[0]) {
        return 0;
    }

    if (p[0] == '\\' || p[0] == '/') {
        return 1;
    }

    if (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':') {
        return 1;
    }

    return 0;
}

static int icd_json_arch_matches(const char *buf)
{
    static const char key[] = "\"library_arch\"";
    int klen = 14;
    const char *p;
    for (p = buf; *p; p++) {
        int i;
        const char *q;

        if (*p != '"') {
            continue;
        }

        for (i = 0; i < klen && p[i] == key[i]; i++) {
        }

        if (i < klen) {
            continue;
        }

        q = p + klen;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
            q++;
        }

        if (*q != ':') {
            continue;
        }

        q++;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
            q++;
        }

        if (*q != '"') {
            return 1;
        }

        q++;
#ifdef _M_IX86
        if (q[0] == '6' && q[1] == '4' && q[2] == '"') {
            return 0;
        }
#else
        if (q[0] == '3' && q[1] == '2' && q[2] == '"') {
            return 0;
        }
#endif
        return 1;
    }
    return 1;
}

/* Extracts "library_path" from a Khronos ICD JSON file into out[cap].
 * Per the Khronos ICD manifest spec, a relative library_path is resolved
 * against the directory containing json_path. */
static int parse_icd_json_library_path(const char *json_path, char *out, int cap)
{
    HANDLE h;
    char buf[2048];
    char raw[512];
    DWORD got = 0;
    const char *p;
    static const char key[] = "\"library_path\"";
    int klen = 14;
    int o = 0;
    int truncated = 0;

    if (cap <= 0) {
        return 0;
    }

    out[0] = 0;

    h = CreateFileA(json_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }

    if (!ReadFile(h, buf, (DWORD)(sizeof(buf) - 1), &got, NULL)) {
        got = 0;
    }

    CloseHandle(h);
    buf[got] = 0;

    if (!icd_json_arch_matches(buf)) {
        return 0;
    }

    for (p = buf; *p; p++) {
        int i;
        const char *q;

        if (*p != '"') {
            continue;
        }

        for (i = 0; i < klen && p[i] == key[i]; i++) {
        }

        if (i < klen) {
            continue;
        }

        q = p + klen;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
            q++;
        }

        if (*q != ':') {
            continue;
        }

        q++;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
            q++;
        }

        if (*q != '"') {
            return 0;
        }

        q++;
        while (*q && *q != '"') {
            char c = *q++;
            if (c == '\\' && *q) {
                char esc = *q++;
                if (esc == '\\' || esc == '/' || esc == '"') {
                    c = esc;
                } else if (esc == 't') {
                    c = '\t';
                } else {
                    c = esc;
                }
            }

            if (o + 1 < (int)sizeof(raw)) {
                raw[o++] = c;
            } else {
                truncated = 1;
            }
        }
        raw[o] = 0;

        if (o <= 0 || truncated) {
            return 0;
        }

        if (path_is_absolute(raw)) {
            if (o + 1 > cap) {
                return 0;
            }

            for (i = 0; i <= o; i++) {
                out[i] = raw[i];
            }
            return 1;
        }

        /* Resolve relative library_path against the JSON manifest's own directory. */
        {
            int dir_len = -1;
            int jlen = str_len(json_path);
            int dst = 0;
            for (i = 0; i < jlen; i++) {
                if (json_path[i] == '\\' || json_path[i] == '/') {
                    dir_len = i + 1;
                }
            }

            if (dir_len < 0) {
                dir_len = 0;
            }

            if (dir_len + o + 1 > cap) {
                return 0;
            }

            for (i = 0; i < dir_len; i++) {
                out[dst++] = json_path[i];
            }
            for (i = 0; i <= o; i++) {
                out[dst++] = raw[i];
            }
            return 1;
        }
    }
    return 0;
}

/* ----------------------------------------------------------- ICD discovery */

static int try_load_icd_dll(const char *dll_path, IcdState *out)
{
    HMODULE mod;
    PFN_vk_icdGetInstanceProcAddr gipa;
    PFN_vk_icdGetPhysicalDeviceProcAddr gpda;
    PFN_vk_icdNegotiateLoaderICDInterfaceVersion neg;

    if (!dll_path || !dll_path[0]) {
        return 0;
    }

    mod = LoadLibraryA(dll_path);
    if (!mod) {
        return 0;
    }

    gipa = (PFN_vk_icdGetInstanceProcAddr)GetProcAddress(mod, "vk_icdGetInstanceProcAddr");
    if (!gipa) {
        FreeLibrary(mod);
        return 0;
    }

    gpda =
        (PFN_vk_icdGetPhysicalDeviceProcAddr)GetProcAddress(mod, "vk_icdGetPhysicalDeviceProcAddr");

    neg = (PFN_vk_icdNegotiateLoaderICDInterfaceVersion)GetProcAddress(
        mod, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (neg) {
        uint32_t ver = 5;

        VkResult nr = neg(&ver);
        if (nr != VK_SUCCESS || ver < 2) {
            FreeLibrary(mod);
            return 0;
        }
    }

    out->mod = mod;
    out->gipa = gipa;
    out->gpda = gpda;
    out->gdpa = (PFN_vkGetDeviceProcAddr)gipa(NULL, "vkGetDeviceProcAddr");
    return 1;
}

static int try_load_icd_spec(const char *spec, IcdState *out)
{
    char dll_path[512];

    if (!spec || !spec[0]) {
        return 0;
    }

    if (str_ends_with_ci(spec, ".json")) {
        if (parse_icd_json_library_path(spec, dll_path, (int)sizeof(dll_path))) {
            if (try_load_icd_dll(dll_path, out)) {
                return 1;
            }
        }

        return 0;
    }

    return try_load_icd_dll(spec, out);
}

static int try_load_from_env(const char *var_name, IcdState *out)
{
    char val[1024];
    DWORD len = GetEnvironmentVariableA(var_name, val, (DWORD)sizeof(val));
    const char *p;

    if (len == 0 || len >= sizeof(val)) {
        return 0;
    }

    p = val;
    while (*p) {
        char item[512];
        int n = 0;
        int truncated = 0;
        while (*p && *p != ';') {
            if (n + 1 < (int)sizeof(item)) {
                item[n++] = *p;
            } else {
                truncated = 1;
            }

            p++;
        }
        item[n] = 0;

        if (*p == ';') {
            p++;
        }

        if (n > 0 && !truncated && try_load_icd_spec(item, out)) {
            return 1;
        }
    }
    return 0;
}

static int try_load_from_registry(IcdState *out)
{
    HKEY key = NULL;
    DWORD idx;

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Khronos\\Vulkan\\Drivers", 0, KEY_READ,
                      &key) != ERROR_SUCCESS) {
        return 0;
    }

    for (idx = 0; idx < 64; idx++) {
        char val_name[512];
        DWORD name_len = (DWORD)sizeof(val_name);
        DWORD type = 0;
        DWORD disabled = 0;
        DWORD data_len = (DWORD)sizeof(disabled);

        LSTATUS st =
            RegEnumValueA(key, idx, val_name, &name_len, NULL, &type, (LPBYTE)&disabled, &data_len);
        if (st == ERROR_MORE_DATA) {
            continue;
        }

        if (st != ERROR_SUCCESS) {
            break;
        }

        if (type == REG_DWORD && data_len == sizeof(DWORD) && disabled == 0) {
            if (try_load_icd_spec(val_name, out)) {
                RegCloseKey(key);
                return 1;
            }
        }
    }
    RegCloseKey(key);
    return 0;
}

typedef uint64_t(__cdecl *PFN_PetraGpuGetInfo)(void *out);
typedef uint64_t(__cdecl *PFN_PetraNvGetInfo)(void *out);

static int amdgpu_hw_present(void)
{
    HMODULE amd = LoadLibraryA("petragpu.dll");
    PFN_PetraGpuGetInfo fn;
    uint32_t info[32];
    int present = 0;

    if (!amd) {
        return 0;
    }

    fn = (PFN_PetraGpuGetInfo)GetProcAddress(amd, "PetraGpuGetInfo");
    if (fn) {
        memset(info, 0, sizeof(info));
        ((PetraGpuInfoAbi *)info)->size = (uint32_t)sizeof(PetraGpuInfoAbi);

        if (fn(info) && ((PetraGpuInfoAbi *)info)->present != 0) {
            present = 1;
        }
    }

    FreeLibrary(amd);
    return present;
}

static int nvgpu_should_prefer_nvk(void)
{
    HMODULE nv;
    PFN_PetraNvGetInfo fn;
    uint32_t info[64];
    int live = 0;

    /* On hybrid AMD+NVIDIA systems (e.g. Ryzen 780M + GeForce), keep RADV first
     * so working AMD Vulkan never regresses if NVK is absent or uninitialized. */
    if (amdgpu_hw_present()) {
        return 0;
    }

    nv = LoadLibraryA("petranv.dll");
    if (!nv) {
        return 0;
    }

    fn = (PFN_PetraNvGetInfo)GetProcAddress(nv, "PetraNvGetInfo");
    if (fn) {
        memset(info, 0, sizeof(info));
        ((PetraNvInfoAbi *)info)->size = (uint32_t)sizeof(PetraNvInfoAbi);

        /* Require live GSP-RM, not merely PCI presence. */
        if (fn(info) && ((PetraNvInfoAbi *)info)->present != 0 &&
            ((PetraNvInfoAbi *)info)->live != 0) {
            live = 1;
        }
    }

    FreeLibrary(nv);
    return live;
}

/* Load the ICD outside s_lock so LoadLibraryA (kernel loader_mtx) is never
 * invoked while holding s_lock, avoiding any lock-order inversion. */
static void ensure_icd_loaded(void)
{
    static const char *const amd_first[] = {
#ifdef _M_IX86
        "C:\\PetraOS\\system\\SysWOW64\\vulkan_radeon.dll",
        "C:\\PetraOS\\system\\SysWOW64\\vulkan_lvp.dll",
#else
        "C:\\PetraOS\\system\\vulkan_radeon.dll",
        "C:\\PetraOS\\system\\vulkan_lvp.dll",
#endif
        "vulkan_radeon.dll",
        "vulkan_lvp.dll",
    };
    static const char *const nv_first[] = {
#ifdef _M_IX86
        "C:\\PetraOS\\system\\SysWOW64\\vulkan_nouveau.dll",
        "C:\\PetraOS\\system\\SysWOW64\\vulkan_radeon.dll",
        "C:\\PetraOS\\system\\SysWOW64\\vulkan_lvp.dll",
#else
        "C:\\PetraOS\\system\\vulkan_nouveau.dll",
        "C:\\PetraOS\\system\\vulkan_radeon.dll",
        "C:\\PetraOS\\system\\vulkan_lvp.dll",
#endif
        "vulkan_nouveau.dll",
        "vulkan_radeon.dll",
        "vulkan_lvp.dll",
    };
    const char *const *fallbacks;
    int nfallbacks;
    IcdState cand;
    int loaded = 0;
    int i;

    if (InterlockedCompareExchange(&s_init_done, 0, 0) != 0) {
        return;
    }

    cand.mod = NULL;
    cand.gipa = NULL;
    cand.gpda = NULL;
    cand.gdpa = NULL;

    if (try_load_from_env("VK_DRIVER_FILES", &cand) ||
        try_load_from_env("VK_ICD_FILENAMES", &cand) || try_load_from_registry(&cand)) {
        loaded = 1;
    } else {
        if (nvgpu_should_prefer_nvk()) {
            fallbacks = nv_first;
            nfallbacks = (int)(sizeof(nv_first) / sizeof(nv_first[0]));
        } else {
            fallbacks = amd_first;
            nfallbacks = (int)(sizeof(amd_first) / sizeof(amd_first[0]));
        }

        for (i = 0; i < nfallbacks; i++) {
            if (try_load_icd_dll(fallbacks[i], &cand)) {
                loaded = 1;
                break;
            }
        }
    }

    AcquireSRWLockExclusive(&s_lock);

    if (!s_init_done) {
        if (loaded) {
            s_icd = cand;
        }

        InterlockedExchange(&s_init_done, 1);
    } else if (loaded && cand.mod) {
        FreeLibrary(cand.mod);
    }

    ReleaseSRWLockExclusive(&s_lock);
}

/* ----------------------------------------------------------- Vulkan entry points */

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t *pPropertyCount,
                                                                  void *pProperties)
{
    (void)pProperties;

    if (!pPropertyCount) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    *pPropertyCount = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceLayerProperties(VkPhysicalDevice physicalDevice,
                                                                uint32_t *pPropertyCount,
                                                                void *pProperties)
{
    (void)physicalDevice;
    (void)pProperties;

    if (!pPropertyCount) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    *pPropertyCount = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceVersion(uint32_t *pApiVersion)
{
    PFN_vkEnumerateInstanceVersion fn;

    if (!pApiVersion) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    ensure_icd_loaded();

    if (!s_icd.gipa) {
        *pApiVersion = VK_API_VERSION_1_0;
        return VK_SUCCESS;
    }

    fn = (PFN_vkEnumerateInstanceVersion)s_icd.gipa(NULL, "vkEnumerateInstanceVersion");
    if (!fn) {
        *pApiVersion = VK_API_VERSION_1_0;
        return VK_SUCCESS;
    }

    return fn(pApiVersion);
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char *pLayerName,
                                                                      uint32_t *pPropertyCount,
                                                                      void *pProperties)
{
    PFN_vkEnumerateInstanceExtensionProperties fn;

    if (pLayerName && pLayerName[0]) {
        return VK_ERROR_LAYER_NOT_PRESENT;
    }

    if (!pPropertyCount) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    ensure_icd_loaded();

    if (!s_icd.gipa) {
        *pPropertyCount = 0;
        return VK_SUCCESS;
    }

    fn = (PFN_vkEnumerateInstanceExtensionProperties)s_icd.gipa(
        NULL, "vkEnumerateInstanceExtensionProperties");
    if (!fn) {
        *pPropertyCount = 0;
        return VK_SUCCESS;
    }

    return fn(NULL, pPropertyCount, pProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfoHead *pCreateInfo,
                                                const void *pAllocator, VkInstance *pInstance)
{
    PFN_vkCreateInstance fn;
    VkResult res;

    if (!pCreateInfo || !pInstance) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    if (pCreateInfo->enabledLayerCount > 0) {
        return VK_ERROR_LAYER_NOT_PRESENT;
    }

    ensure_icd_loaded();

    if (!s_icd.gipa) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }

    fn = (PFN_vkCreateInstance)s_icd.gipa(NULL, "vkCreateInstance");
    if (!fn) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }

    res = fn(pCreateInfo, pAllocator, pInstance);
    if (res == VK_SUCCESS && *pInstance) {
        VkInstance inst = *pInstance;
        PFN_vkGetDeviceProcAddr gdpa =
            (PFN_vkGetDeviceProcAddr)s_icd.gipa(inst, "vkGetDeviceProcAddr");
        PFN_vkEnumeratePhysicalDevices epd =
            (PFN_vkEnumeratePhysicalDevices)s_icd.gipa(inst, "vkEnumeratePhysicalDevices");
        PFN_vkGetPhysicalDeviceProperties gp =
            (PFN_vkGetPhysicalDeviceProperties)s_icd.gipa(inst, "vkGetPhysicalDeviceProperties");
        PFN_vkGetPhysicalDeviceFeatures gf =
            (PFN_vkGetPhysicalDeviceFeatures)s_icd.gipa(inst, "vkGetPhysicalDeviceFeatures");
        PFN_vkGetPhysicalDeviceQueueFamilyProperties gq =
            (PFN_vkGetPhysicalDeviceQueueFamilyProperties)s_icd.gipa(
                inst, "vkGetPhysicalDeviceQueueFamilyProperties");
        PFN_vkGetPhysicalDeviceMemoryProperties gm =
            (PFN_vkGetPhysicalDeviceMemoryProperties)s_icd.gipa(
                inst, "vkGetPhysicalDeviceMemoryProperties");
        PFN_vkCreateDevice cd = (PFN_vkCreateDevice)s_icd.gipa(inst, "vkCreateDevice");

        AcquireSRWLockExclusive(&s_lock);

        if (!s_icd.gdpa && gdpa) {
            s_icd.gdpa = gdpa;
        }

        if (!s_pfn_enum_phys && epd) {
            s_pfn_enum_phys = epd;
        }

        if (!s_pfn_phys_props && gp) {
            s_pfn_phys_props = gp;
        }

        if (!s_pfn_phys_feats && gf) {
            s_pfn_phys_feats = gf;
        }

        if (!s_pfn_phys_queues && gq) {
            s_pfn_phys_queues = gq;
        }

        if (!s_pfn_phys_mem && gm) {
            s_pfn_phys_mem = gm;
        }

        if (!s_pfn_create_dev && cd) {
            s_pfn_create_dev = cd;
        }

        ReleaseSRWLockExclusive(&s_lock);
    }

    return res;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyInstance(VkInstance instance, const void *pAllocator)
{
    PFN_vkDestroyInstance fn;

    if (!instance) {
        return;
    }

    ensure_icd_loaded();

    if (!s_icd.gipa) {
        return;
    }

    fn = (PFN_vkDestroyInstance)s_icd.gipa(instance, "vkDestroyInstance");
    if (fn) {
        fn(instance, pAllocator);
    }
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *pName)
{
    PFN_vkGetDeviceProcAddr fn;

    if (!device || !pName) {
        return NULL;
    }

    ensure_icd_loaded();

    fn = s_icd.gdpa;
    if (!fn) {
        return NULL;
    }

    return fn(device, pName);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance,
                                                               const char *pName)
{
    PFN_vkVoidFunction fn;

    if (!pName) {
        return NULL;
    }

    if (str_eq(pName, "vkGetInstanceProcAddr")) {
        return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    }

    if (str_eq(pName, "vkCreateInstance")) {
        return (PFN_vkVoidFunction)vkCreateInstance;
    }

    if (str_eq(pName, "vkDestroyInstance")) {
        return (PFN_vkVoidFunction)vkDestroyInstance;
    }

    if (str_eq(pName, "vkEnumerateInstanceVersion")) {
        return (PFN_vkVoidFunction)vkEnumerateInstanceVersion;
    }

    if (str_eq(pName, "vkEnumerateInstanceExtensionProperties")) {
        return (PFN_vkVoidFunction)vkEnumerateInstanceExtensionProperties;
    }

    if (str_eq(pName, "vkEnumerateInstanceLayerProperties")) {
        return (PFN_vkVoidFunction)vkEnumerateInstanceLayerProperties;
    }

    if (str_eq(pName, "vkEnumerateDeviceLayerProperties")) {
        return (PFN_vkVoidFunction)vkEnumerateDeviceLayerProperties;
    }

    ensure_icd_loaded();

    if (!s_icd.gipa) {
        if (str_eq(pName, "vkGetDeviceProcAddr")) {
            return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
        }

        return NULL;
    }

    fn = s_icd.gipa(instance, pName);
    if (!fn && instance && s_icd.gpda) {
        fn = s_icd.gpda(instance, pName);
    }

    if (!fn && str_eq(pName, "vkGetDeviceProcAddr")) {
        return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    }

    return fn;
}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumeratePhysicalDevices(VkInstance instance, uint32_t *pCount,
                                                          VkPhysicalDevice *pDevices)
{
    PFN_vkEnumeratePhysicalDevices fn = s_pfn_enum_phys;
    if (!fn) {
        fn = (PFN_vkEnumeratePhysicalDevices)vkGetInstanceProcAddr(instance,
                                                                   "vkEnumeratePhysicalDevices");
    }

    return fn ? fn(instance, pCount, pDevices) : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties(VkPhysicalDevice physDev, void *pProps)
{
    if (s_pfn_phys_props) {
        s_pfn_phys_props(physDev, pProps);
    }
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures(VkPhysicalDevice physDev, void *pFeatures)
{
    if (s_pfn_phys_feats) {
        s_pfn_phys_feats(physDev, pFeatures);
    }
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice physDev,
                                                                    uint32_t *pCount, void *pProps)
{
    if (s_pfn_phys_queues) {
        s_pfn_phys_queues(physDev, pCount, pProps);
    }
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice physDev,
                                                               void *pProps)
{
    if (s_pfn_phys_mem) {
        s_pfn_phys_mem(physDev, pProps);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice physDev, const void *pCreateInfo,
                                              const void *pAllocator, VkDevice *pDevice)
{
    return s_pfn_create_dev ? s_pfn_create_dev(physDev, pCreateInfo, pAllocator, pDevice)
                            : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyDevice(VkDevice device, const void *pAllocator)
{
    PFN_vkDestroyDevice fn = (PFN_vkDestroyDevice)vkGetDeviceProcAddr(device, "vkDestroyDevice");
    if (fn) {
        fn(device, pAllocator);
    }
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)hinst;
    (void)reason;
    (void)reserved;
    return TRUE;
}
