/* ntdll_sec.c -- User-mode in-memory security descriptors, ACLs, trustees, and SDDL
 * for PetraOS (advapi32.dll fallback in both 64-bit ntdll.dll and 32-bit SysWOW64/ntdll.dll).
 *
 * Compiled as freestanding /Zl zero-CRT C for both x64 and x86. All heap-allocated
 * outputs (SetEntriesInAclW/A, BuildSecurityDescriptorW,
 * ConvertStringSecurityDescriptorToSecurityDescriptorW) use ntdll LocalAlloc so callers
 * release them with LocalFree.
 *
 * What works:
 *   - Absolute and self-relative SECURITY_DESCRIPTOR construction, validation,
 *     length computation, control flags, owner/group/DACL/SACL get/set, and
 *     MakeSelfRelativeSD / MakeAbsoluteSD conversion.
 *   - ACL construction, validation, revision/size queries, ACCESS_ALLOWED_ACE /
 *     ACCESS_DENIED_ACE insertion (normal and Ex), GetAce, DeleteAce, and MapGenericMask.
 *   - BuildTrusteeWithSidW, BuildTrusteeWithNameW, SetEntriesInAclW / SetEntriesInAclA,
 *     and BuildSecurityDescriptorW.
 *   - SDDL parsing via ConvertStringSecurityDescriptorToSecurityDescriptorW
 *     (O:, G:, D:, S: sections, control flags, well-known SIDs, literal S-1-... SIDs,
 *     standard/generic/file/key/DS/mandatory-label rights and hex masks).
 *
 * Known gaps:
 *   - exFAT has no on-disk NTFS ACL storage, so filesystem and kernel object ACL
 *     enforcement is not active.
 *   - Object-specific GUID ACE types (OA, OD, OU, OL) and conditional ACEs (XA, XD)
 *     in SDDL are not supported and fail with ERROR_INVALID_ACL.
 *   - TRUSTEE_IS_OBJECTS_AND_SID and TRUSTEE_IS_OBJECTS_AND_NAME trustee forms are
 *     not supported and fail with ERROR_INVALID_PARAMETER.
 *   - Domain-relative account lookup by arbitrary username is not available;
 *     SetEntriesInAcl and BuildSecurityDescriptor resolve SIDs, literal S-1-... strings,
 *     and well-known names (EVERYONE, SYSTEM, ADMINISTRATORS, USERS, GUESTS,
 *     POWER USERS, AUTHENTICATED USERS, INTERACTIVE, LOCAL SERVICE, NETWORK SERVICE,
 *     CREATOR OWNER, CREATOR GROUP, CURRENT_USER).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <intrin.h>
#include <stddef.h>

#pragma warning(disable : 4273)

/* Internal ntdll definitions (ntdll_heap.c on x64, ntdll32.c on x86) so calls resolve
 * within ntdll.dll without importing kernel32.dll. */
HLOCAL WINAPI LocalAlloc(UINT uFlags, SIZE_T uBytes);
HLOCAL WINAPI LocalFree(HLOCAL hMem);

/* ABI layout assertions for both x64 and x86 Windows structures. */
#ifdef _WIN64
typedef char chk_sd_abs_size[sizeof(SECURITY_DESCRIPTOR) == 40 ? 1 : -1];
typedef char chk_trustee_w_size[sizeof(TRUSTEE_W) == 32 ? 1 : -1];
typedef char chk_trustee_a_size[sizeof(TRUSTEE_A) == 32 ? 1 : -1];
typedef char chk_ea_w_size[sizeof(EXPLICIT_ACCESS_W) == 48 ? 1 : -1];
typedef char chk_ea_a_size[sizeof(EXPLICIT_ACCESS_A) == 48 ? 1 : -1];
#else
typedef char chk_sd_abs_size[sizeof(SECURITY_DESCRIPTOR) == 20 ? 1 : -1];
typedef char chk_trustee_w_size[sizeof(TRUSTEE_W) == 20 ? 1 : -1];
typedef char chk_trustee_a_size[sizeof(TRUSTEE_A) == 20 ? 1 : -1];
typedef char chk_ea_w_size[sizeof(EXPLICIT_ACCESS_W) == 32 ? 1 : -1];
typedef char chk_ea_a_size[sizeof(EXPLICIT_ACCESS_A) == 32 ? 1 : -1];
#endif
typedef char chk_sd_rel_size[sizeof(SECURITY_DESCRIPTOR_RELATIVE) == 20 ? 1 : -1];
typedef char chk_acl_size[sizeof(ACL) == 8 ? 1 : -1];
typedef char chk_ace_hdr_size[sizeof(ACE_HEADER) == 4 ? 1 : -1];
typedef char chk_allow_ace_off[offsetof(ACCESS_ALLOWED_ACE, SidStart) == 8 ? 1 : -1];
typedef char chk_deny_ace_off[offsetof(ACCESS_DENIED_ACE, SidStart) == 8 ? 1 : -1];
typedef char chk_acl_rev_info[sizeof(ACL_REVISION_INFORMATION) == 4 ? 1 : -1];
typedef char chk_acl_size_info[sizeof(ACL_SIZE_INFORMATION) == 12 ? 1 : -1];
typedef char chk_generic_map[sizeof(GENERIC_MAPPING) == 16 ? 1 : -1];

#define SEC_MAX_SID_SIZE (8u + 4u * SID_MAX_SUB_AUTHORITIES)
#define SEC_MAX_ACL_SIZE 65532u
#define SEC_SET_CONTROL_ALLOWED                                                     \
    (SE_DACL_AUTO_INHERIT_REQ | SE_SACL_AUTO_INHERIT_REQ | SE_DACL_AUTO_INHERITED | \
     SE_SACL_AUTO_INHERITED | SE_DACL_PROTECTED | SE_SACL_PROTECTED)
#define SEC_AUDIT_FLAGS_MASK \
    (VALID_INHERIT_FLAGS | SUCCESSFUL_ACCESS_ACE_FLAG | FAILED_ACCESS_ACE_FLAG)

#ifndef SYSTEM_MANDATORY_LABEL_ACE_TYPE
#define SYSTEM_MANDATORY_LABEL_ACE_TYPE 0x11
#endif
#ifndef SYSTEM_MANDATORY_LABEL_NO_WRITE_UP
#define SYSTEM_MANDATORY_LABEL_NO_WRITE_UP   0x1
#define SYSTEM_MANDATORY_LABEL_NO_READ_UP    0x2
#define SYSTEM_MANDATORY_LABEL_NO_EXECUTE_UP 0x4
#endif

/* --------------------------------------------------- Low-level freestanding helpers */

static __forceinline void sec_set_err(DWORD err)
{
#ifdef _M_IX86
    __writefsdword(0x34u, err);
#else
    __writegsdword(0x68u, err);
#endif
}

static __forceinline DWORD sec_align4(DWORD n) { return (n + 3u) & ~3u; }

static void sec_copy(void *dst, const void *src, SIZE_T n)
{
    if (n) {
        __movsb((BYTE *)dst, (const BYTE *)src, n);
    }
}

static void sec_zero(void *dst, SIZE_T n)
{
    if (n) {
        __stosb((BYTE *)dst, 0, n);
    }
}

static void sec_move(void *dst, const void *src, SIZE_T n)
{
    BYTE *d = (BYTE *)dst;

    const BYTE *s = (const BYTE *)src;
    if (!n || d == s) {
        return;
    }

    if (d < s || d >= s + n) {
        __movsb(d, s, n);
    } else {
        for (SIZE_T i = n; i > 0; i--) {
            d[i - 1] = s[i - 1];
        }
    }
}

static WCHAR sec_upper(WCHAR c) { return (c >= L'a' && c <= L'z') ? (WCHAR)(c - 32) : c; }

static int sec_eq_ci_ascii(const void *s, int wide, const char *lit)
{
    SIZE_T i = 0;
    for (;;) {
        WCHAR a = wide ? ((const WCHAR *)s)[i] : (WCHAR)((const BYTE *)s)[i];

        WCHAR b = (WCHAR)(BYTE)lit[i];
        if (sec_upper(a) != sec_upper(b)) {
            return 0;
        }

        if (!b) {
            return 1;
        }

        i++;
    }
}

static int sec_eq_n_w(const WCHAR *s, SIZE_T len, const char *lit)
{
    for (SIZE_T i = 0; i < len; i++) {
        if (!lit[i] || s[i] != (WCHAR)(BYTE)lit[i]) {
            return 0;
        }
    }
    return lit[len] == 0;
}

/* --------------------------------------------------- Internal SID helpers */

static int sec_sid_valid(const void *pSid)
{
    if (!pSid) {
        return 0;
    }

    const SID *s = (const SID *)pSid;
    if (s->Revision != SID_REVISION) {
        return 0;
    }

    if (s->SubAuthorityCount > SID_MAX_SUB_AUTHORITIES) {
        return 0;
    }

    return 1;
}

static DWORD sec_sid_len(const void *pSid)
{
    const SID *s = (const SID *)pSid;
    return 8u + 4u * (DWORD)s->SubAuthorityCount;
}

static int sec_sid_equal(const void *a, const void *b)
{
    if (!sec_sid_valid(a) || !sec_sid_valid(b)) {
        return 0;
    }

    DWORD la = sec_sid_len(a);
    if (la != sec_sid_len(b)) {
        return 0;
    }

    const BYTE *pa = (const BYTE *)a;
    const BYTE *pb = (const BYTE *)b;
    for (DWORD i = 0; i < la; i++) {
        if (pa[i] != pb[i]) {
            return 0;
        }
    }
    return 1;
}

static void sec_build_sid(BYTE out[SEC_MAX_SID_SIZE], BYTE auth_low, BYTE nsub, const DWORD *subs,
                          DWORD *out_len)
{
    sec_zero(out, SEC_MAX_SID_SIZE);
    SID *s = (SID *)out;
    s->Revision = SID_REVISION;
    s->SubAuthorityCount = nsub;
    s->IdentifierAuthority.Value[5] = auth_low;
    for (BYTE i = 0; i < nsub; i++) {
        s->SubAuthority[i] = subs[i];
    }

    if (out_len) {
        *out_len = 8u + 4u * (DWORD)nsub;
    }
}

/* Parse a literal "S-1-<auth>(-<sub>)*" SID from wide or narrow text of length n. */
static int sec_parse_sid_str(const void *src, SIZE_T n, int wide, BYTE out[SEC_MAX_SID_SIZE],
                             DWORD *out_len)
{
    if (!src || n < 5) {
        return 0;
    }

    SIZE_T pos = 0;
    WCHAR c0 = wide ? ((const WCHAR *)src)[0] : (WCHAR)((const BYTE *)src)[0];

    WCHAR c1 = wide ? ((const WCHAR *)src)[1] : (WCHAR)((const BYTE *)src)[1];
    if (sec_upper(c0) != L'S' || c1 != L'-') {
        return 0;
    }

    pos = 2;

    /* Revision must be 1. */
    ULONGLONG rev = 0;
    SIZE_T rev_digits = 0;
    while (pos < n) {
        WCHAR c = wide ? ((const WCHAR *)src)[pos] : (WCHAR)((const BYTE *)src)[pos];
        if (c == L'-') {
            break;
        }

        if (c < L'0' || c > L'9') {
            return 0;
        }

        rev = rev * 10u + (ULONGLONG)(c - L'0');
        if (rev > 255u) {
            return 0;
        }

        rev_digits++;
        pos++;
    }

    if (!rev_digits || rev != SID_REVISION || pos >= n) {
        return 0;
    }

    pos++; /* skip '-' */

    /* 48-bit identifier authority (decimal or 0x hex). */
    ULONGLONG auth = 0;
    SIZE_T auth_digits = 0;

    if (pos + 2 <= n) {
        WCHAR h0 = wide ? ((const WCHAR *)src)[pos] : (WCHAR)((const BYTE *)src)[pos];

        WCHAR h1 = wide ? ((const WCHAR *)src)[pos + 1] : (WCHAR)((const BYTE *)src)[pos + 1];
        if (h0 == L'0' && (h1 == L'x' || h1 == L'X')) {
            pos += 2;
            while (pos < n) {
                WCHAR c = wide ? ((const WCHAR *)src)[pos] : (WCHAR)((const BYTE *)src)[pos];
                if (c == L'-') {
                    break;
                }

                DWORD d;

                if (c >= L'0' && c <= L'9') {
                    d = (DWORD)(c - L'0');
                } else if (c >= L'a' && c <= L'f') {
                    d = (DWORD)(c - L'a' + 10);
                } else if (c >= L'A' && c <= L'F') {
                    d = (DWORD)(c - L'A' + 10);
                } else {
                    return 0;
                }

                if (auth > 0x0FFFFFFFFFFFULL) {
                    return 0;
                }

                auth = (auth << 4) | d;
                auth_digits++;
                pos++;
            }
        }
    }

    if (!auth_digits) {
        while (pos < n) {
            WCHAR c = wide ? ((const WCHAR *)src)[pos] : (WCHAR)((const BYTE *)src)[pos];
            if (c == L'-') {
                break;
            }

            if (c < L'0' || c > L'9') {
                return 0;
            }

            auth = auth * 10u + (ULONGLONG)(c - L'0');
            if (auth > 0xFFFFFFFFFFFFULL) {
                return 0;
            }

            auth_digits++;
            pos++;
        }
    }

    if (!auth_digits) {
        return 0;
    }

    DWORD subs[SID_MAX_SUB_AUTHORITIES];
    BYTE nsub = 0;
    while (pos < n) {
        WCHAR sep = wide ? ((const WCHAR *)src)[pos] : (WCHAR)((const BYTE *)src)[pos];
        if (sep != L'-') {
            return 0;
        }

        pos++;

        if (pos >= n || nsub >= SID_MAX_SUB_AUTHORITIES) {
            return 0;
        }

        ULONGLONG sub = 0;
        SIZE_T sub_digits = 0;

        if (pos + 2 <= n) {
            WCHAR h0 = wide ? ((const WCHAR *)src)[pos] : (WCHAR)((const BYTE *)src)[pos];

            WCHAR h1 = wide ? ((const WCHAR *)src)[pos + 1] : (WCHAR)((const BYTE *)src)[pos + 1];
            if (h0 == L'0' && (h1 == L'x' || h1 == L'X')) {
                pos += 2;
                while (pos < n) {
                    WCHAR c = wide ? ((const WCHAR *)src)[pos] : (WCHAR)((const BYTE *)src)[pos];
                    if (c == L'-') {
                        break;
                    }

                    DWORD d;

                    if (c >= L'0' && c <= L'9') {
                        d = (DWORD)(c - L'0');
                    } else if (c >= L'a' && c <= L'f') {
                        d = (DWORD)(c - L'a' + 10);
                    } else if (c >= L'A' && c <= L'F') {
                        d = (DWORD)(c - L'A' + 10);
                    } else {
                        return 0;
                    }

                    if (sub > 0x0FFFFFFFULL) {
                        return 0;
                    }

                    sub = (sub << 4) | d;
                    sub_digits++;
                    pos++;
                }
            }
        }

        if (!sub_digits) {
            while (pos < n) {
                WCHAR c = wide ? ((const WCHAR *)src)[pos] : (WCHAR)((const BYTE *)src)[pos];
                if (c == L'-') {
                    break;
                }

                if (c < L'0' || c > L'9') {
                    return 0;
                }

                sub = sub * 10u + (ULONGLONG)(c - L'0');
                if (sub > 0xFFFFFFFFULL) {
                    return 0;
                }

                sub_digits++;
                pos++;
            }
        }

        if (!sub_digits) {
            return 0;
        }

        subs[nsub++] = (DWORD)sub;
    }

    sec_zero(out, SEC_MAX_SID_SIZE);
    SID *s = (SID *)out;
    s->Revision = SID_REVISION;
    s->SubAuthorityCount = nsub;
    s->IdentifierAuthority.Value[0] = (BYTE)((auth >> 40) & 0xFFu);
    s->IdentifierAuthority.Value[1] = (BYTE)((auth >> 32) & 0xFFu);
    s->IdentifierAuthority.Value[2] = (BYTE)((auth >> 24) & 0xFFu);
    s->IdentifierAuthority.Value[3] = (BYTE)((auth >> 16) & 0xFFu);
    s->IdentifierAuthority.Value[4] = (BYTE)((auth >> 8) & 0xFFu);
    s->IdentifierAuthority.Value[5] = (BYTE)(auth & 0xFFu);
    for (BYTE i = 0; i < nsub; i++) {
        s->SubAuthority[i] = subs[i];
    }

    if (out_len) {
        *out_len = 8u + 4u * (DWORD)nsub;
    }

    return 1;
}

typedef struct _SEC_WELL_KNOWN_SDDL {
    char code[2];
    BYTE auth;
    BYTE nsub;
    DWORD subs[5];
} SEC_WELL_KNOWN_SDDL;

/* Well-known 2-character SDDL SIDs. Domain-relative SIDs use PetraOS's local
 * machine domain S-1-5-21-0-0-0 (matching kernel win32_support.c). */
static const SEC_WELL_KNOWN_SDDL g_sddl_sids[] = {
    {{'W', 'D'}, 1, 1, {0, 0, 0, 0, 0}},        /* Everyone */
    {{'C', 'O'}, 3, 1, {0, 0, 0, 0, 0}},        /* Creator Owner */
    {{'C', 'G'}, 3, 1, {1, 0, 0, 0, 0}},        /* Creator Group */
    {{'O', 'W'}, 3, 1, {4, 0, 0, 0, 0}},        /* Owner Rights */
    {{'N', 'U'}, 5, 1, {2, 0, 0, 0, 0}},        /* Network */
    {{'I', 'U'}, 5, 1, {4, 0, 0, 0, 0}},        /* Interactive */
    {{'S', 'U'}, 5, 1, {6, 0, 0, 0, 0}},        /* Service */
    {{'A', 'N'}, 5, 1, {7, 0, 0, 0, 0}},        /* Anonymous */
    {{'P', 'S'}, 5, 1, {10, 0, 0, 0, 0}},       /* Principal Self */
    {{'A', 'U'}, 5, 1, {11, 0, 0, 0, 0}},       /* Authenticated Users */
    {{'R', 'C'}, 5, 1, {12, 0, 0, 0, 0}},       /* Restricted Code */
    {{'S', 'Y'}, 5, 1, {18, 0, 0, 0, 0}},       /* Local System */
    {{'L', 'S'}, 5, 1, {19, 0, 0, 0, 0}},       /* Local Service */
    {{'N', 'S'}, 5, 1, {20, 0, 0, 0, 0}},       /* Network Service */
    {{'B', 'A'}, 5, 2, {32, 544, 0, 0, 0}},     /* Builtin Administrators */
    {{'B', 'U'}, 5, 2, {32, 545, 0, 0, 0}},     /* Builtin Users */
    {{'B', 'G'}, 5, 2, {32, 546, 0, 0, 0}},     /* Builtin Guests */
    {{'P', 'U'}, 5, 2, {32, 547, 0, 0, 0}},     /* Power Users */
    {{'A', 'O'}, 5, 2, {32, 548, 0, 0, 0}},     /* Account Operators */
    {{'S', 'O'}, 5, 2, {32, 549, 0, 0, 0}},     /* Server Operators */
    {{'P', 'O'}, 5, 2, {32, 550, 0, 0, 0}},     /* Printer Operators */
    {{'B', 'O'}, 5, 2, {32, 551, 0, 0, 0}},     /* Backup Operators */
    {{'R', 'E'}, 5, 2, {32, 552, 0, 0, 0}},     /* Replicator */
    {{'R', 'D'}, 5, 2, {32, 555, 0, 0, 0}},     /* Remote Desktop Users */
    {{'N', 'O'}, 5, 2, {32, 556, 0, 0, 0}},     /* Network Config Ops */
    {{'L', 'A'}, 5, 5, {21, 0, 0, 0, 500}},     /* Local Administrator */
    {{'L', 'G'}, 5, 5, {21, 0, 0, 0, 501}},     /* Local Guest */
    {{'D', 'A'}, 5, 5, {21, 0, 0, 0, 512}},     /* Domain Admins */
    {{'D', 'U'}, 5, 5, {21, 0, 0, 0, 513}},     /* Domain Users */
    {{'D', 'G'}, 5, 5, {21, 0, 0, 0, 514}},     /* Domain Guests */
    {{'L', 'W'}, 16, 1, {0x1000u, 0, 0, 0, 0}}, /* Low Mandatory Level */
    {{'M', 'E'}, 16, 1, {0x2000u, 0, 0, 0, 0}}, /* Medium Mandatory Level */
    {{'H', 'I'}, 16, 1, {0x3000u, 0, 0, 0, 0}}, /* High Mandatory Level */
    {{'S', 'I'}, 16, 1, {0x4000u, 0, 0, 0, 0}}, /* System Mandatory Level */
};

static int sec_parse_sddl_sid(const WCHAR *s, SIZE_T len, BYTE out[SEC_MAX_SID_SIZE],
                              DWORD *out_len)
{
    if (!s || len < 2) {
        return 0;
    }

    if (len == 2) {
        for (SIZE_T i = 0; i < sizeof(g_sddl_sids) / sizeof(g_sddl_sids[0]); i++) {
            if (s[0] == (WCHAR)(BYTE)g_sddl_sids[i].code[0] &&
                s[1] == (WCHAR)(BYTE)g_sddl_sids[i].code[1]) {
                sec_build_sid(out, g_sddl_sids[i].auth, g_sddl_sids[i].nsub, g_sddl_sids[i].subs,
                              out_len);
                return 1;
            }
        }
        return 0;
    }

    return sec_parse_sid_str(s, len, 1, out, out_len);
}

static DWORD sec_resolve_name_to_sid(const void *name, int wide, BYTE out[SEC_MAX_SID_SIZE],
                                     DWORD *out_len)
{
    if (!name) {
        return ERROR_INVALID_PARAMETER;
    }

    static const struct {
        const char *name;
        BYTE auth;
        BYTE nsub;
        DWORD subs[5];
    } k_names[] = {
        {"EVERYONE", 1, 1, {0, 0, 0, 0, 0}},
        {"WORLD", 1, 1, {0, 0, 0, 0, 0}},
        {"CREATOR OWNER", 3, 1, {0, 0, 0, 0, 0}},
        {"CREATOR GROUP", 3, 1, {1, 0, 0, 0, 0}},
        {"INTERACTIVE", 5, 1, {4, 0, 0, 0, 0}},
        {"NT AUTHORITY\\INTERACTIVE", 5, 1, {4, 0, 0, 0, 0}},
        {"AUTHENTICATED USERS", 5, 1, {11, 0, 0, 0, 0}},
        {"NT AUTHORITY\\AUTHENTICATED USERS", 5, 1, {11, 0, 0, 0, 0}},
        {"SYSTEM", 5, 1, {18, 0, 0, 0, 0}},
        {"LOCAL SYSTEM", 5, 1, {18, 0, 0, 0, 0}},
        {"NT AUTHORITY\\SYSTEM", 5, 1, {18, 0, 0, 0, 0}},
        {"LOCAL SERVICE", 5, 1, {19, 0, 0, 0, 0}},
        {"NT AUTHORITY\\LOCAL SERVICE", 5, 1, {19, 0, 0, 0, 0}},
        {"NETWORK SERVICE", 5, 1, {20, 0, 0, 0, 0}},
        {"NT AUTHORITY\\NETWORK SERVICE", 5, 1, {20, 0, 0, 0, 0}},
        {"ADMINISTRATORS", 5, 2, {32, 544, 0, 0, 0}},
        {"BUILTIN\\ADMINISTRATORS", 5, 2, {32, 544, 0, 0, 0}},
        {"USERS", 5, 2, {32, 545, 0, 0, 0}},
        {"BUILTIN\\USERS", 5, 2, {32, 545, 0, 0, 0}},
        {"GUESTS", 5, 2, {32, 546, 0, 0, 0}},
        {"BUILTIN\\GUESTS", 5, 2, {32, 546, 0, 0, 0}},
        {"POWER USERS", 5, 2, {32, 547, 0, 0, 0}},
        {"BUILTIN\\POWER USERS", 5, 2, {32, 547, 0, 0, 0}},
        {"CURRENT_USER", 5, 5, {21, 0, 0, 0, 1000}},
        {"USER", 5, 5, {21, 0, 0, 0, 1000}},
    };

    for (SIZE_T i = 0; i < sizeof(k_names) / sizeof(k_names[0]); i++) {
        if (sec_eq_ci_ascii(name, wide, k_names[i].name)) {
            sec_build_sid(out, k_names[i].auth, k_names[i].nsub, k_names[i].subs, out_len);
            return ERROR_SUCCESS;
        }
    }

    /* Fall back to literal SID string (S-1-...). */
    SIZE_T len = 0;
    while (len < 256u) {
        WCHAR c = wide ? ((const WCHAR *)name)[len] : (WCHAR)((const BYTE *)name)[len];
        if (!c) {
            break;
        }

        len++;
    }

    if (len >= 5 && sec_parse_sid_str(name, len, wide, out, out_len)) {
        return ERROR_SUCCESS;
    }

    return ERROR_NONE_MAPPED;
}

static DWORD sec_resolve_trustee(const TRUSTEE_W *trustee, int wide, BYTE out[SEC_MAX_SID_SIZE],
                                 DWORD *out_len)
{
    if (!trustee) {
        return ERROR_INVALID_PARAMETER;
    }

    if (trustee->MultipleTrusteeOperation != NO_MULTIPLE_TRUSTEE) {
        return ERROR_INVALID_PARAMETER;
    }

    if (trustee->TrusteeForm == TRUSTEE_IS_SID) {
        const void *psid = (const void *)trustee->ptstrName;
        if (!sec_sid_valid(psid)) {
            return ERROR_INVALID_SID;
        }

        DWORD slen = sec_sid_len(psid);
        sec_copy(out, psid, slen);

        if (out_len) {
            *out_len = slen;
        }

        return ERROR_SUCCESS;
    }

    if (trustee->TrusteeForm == TRUSTEE_IS_NAME) {
        return sec_resolve_name_to_sid((const void *)trustee->ptstrName, wide, out, out_len);
    }

    return ERROR_INVALID_PARAMETER;
}

/* --------------------------------------------------- ACL validation & operations */

static int sec_ace_has_std_sid(BYTE ace_type)
{
    return ace_type == ACCESS_ALLOWED_ACE_TYPE || ace_type == ACCESS_DENIED_ACE_TYPE ||
           ace_type == SYSTEM_AUDIT_ACE_TYPE || ace_type == SYSTEM_ALARM_ACE_TYPE ||
           ace_type == SYSTEM_MANDATORY_LABEL_ACE_TYPE;
}

static int sec_acl_validate(const ACL *acl, DWORD *out_bytes_used)
{
    if (!acl) {
        return 0;
    }

    if (acl->AclRevision != ACL_REVISION && acl->AclRevision != ACL_REVISION_DS) {
        return 0;
    }

    DWORD acl_sz = (DWORD)acl->AclSize;
    if (acl_sz < (DWORD)sizeof(ACL) || (acl_sz & 3u) != 0) {
        return 0;
    }

    DWORD off = (DWORD)sizeof(ACL);
    const BYTE *base = (const BYTE *)acl;
    for (DWORD i = 0; i < (DWORD)acl->AceCount; i++) {
        if (off + (DWORD)sizeof(ACE_HEADER) > acl_sz) {
            return 0;
        }

        const ACE_HEADER *hdr = (const ACE_HEADER *)(base + off);

        DWORD ace_sz = (DWORD)hdr->AceSize;
        if (ace_sz < (DWORD)sizeof(ACE_HEADER) || (ace_sz & 3u) != 0) {
            return 0;
        }

        if (off + ace_sz > acl_sz) {
            return 0;
        }

        if (sec_ace_has_std_sid(hdr->AceType)) {
            const DWORD sid_off = (DWORD)offsetof(ACCESS_ALLOWED_ACE, SidStart);
            if (ace_sz < sid_off + 8u) {
                return 0;
            }

            const BYTE *sid = (const BYTE *)hdr + sid_off;
            if (!sec_sid_valid(sid)) {
                return 0;
            }

            if (sid_off + sec_sid_len(sid) > ace_sz) {
                return 0;
            }
        }

        off += ace_sz;
    }

    if (out_bytes_used) {
        *out_bytes_used = off;
    }

    return 1;
}

BOOL WINAPI InitializeAcl(PACL pAcl, DWORD nAclLength, DWORD dwAclRevision)
{
    if (!pAcl) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (dwAclRevision != ACL_REVISION && dwAclRevision != ACL_REVISION_DS) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (nAclLength < (DWORD)sizeof(ACL)) {
        sec_set_err(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }

    if (nAclLength > SEC_MAX_ACL_SIZE) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    sec_zero(pAcl, sizeof(ACL));
    pAcl->AclRevision = (BYTE)dwAclRevision;
    pAcl->Sbz1 = 0;
    pAcl->AclSize = (WORD)(nAclLength & ~3u);
    pAcl->AceCount = 0;
    pAcl->Sbz2 = 0;
    return TRUE;
}

BOOL WINAPI IsValidAcl(PACL pAcl) { return sec_acl_validate(pAcl, NULL) ? TRUE : FALSE; }

BOOL WINAPI GetAclInformation(PACL pAcl, LPVOID pAclInformation, DWORD nAclInformationLength,
                              ACL_INFORMATION_CLASS dwAclInformationClass)
{
    if (!pAcl || !pAclInformation) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    DWORD bytes_used = 0;
    if (!sec_acl_validate(pAcl, &bytes_used)) {
        sec_set_err(ERROR_INVALID_ACL);
        return FALSE;
    }

    if (dwAclInformationClass == AclRevisionInformation) {
        if (nAclInformationLength < (DWORD)sizeof(ACL_REVISION_INFORMATION)) {
            sec_set_err(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }

        ((PACL_REVISION_INFORMATION)pAclInformation)->AclRevision = (DWORD)pAcl->AclRevision;
        return TRUE;
    }

    if (dwAclInformationClass == AclSizeInformation) {
        if (nAclInformationLength < (DWORD)sizeof(ACL_SIZE_INFORMATION)) {
            sec_set_err(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }

        PACL_SIZE_INFORMATION info = (PACL_SIZE_INFORMATION)pAclInformation;
        info->AceCount = (DWORD)pAcl->AceCount;
        info->AclBytesInUse = bytes_used;
        info->AclBytesFree = (DWORD)pAcl->AclSize - bytes_used;
        return TRUE;
    }

    sec_set_err(ERROR_INVALID_PARAMETER);
    return FALSE;
}

static BOOL sec_add_std_ace(PACL pAcl, BYTE ace_type, DWORD dwAceRevision, DWORD AceFlags,
                            DWORD AccessMask, const void *pSid, DWORD allowed_flags_mask)
{
    if (!pAcl || !pSid) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (dwAceRevision != ACL_REVISION && dwAceRevision != ACL_REVISION_DS) {
        sec_set_err(ERROR_REVISION_MISMATCH);
        return FALSE;
    }

    if ((AceFlags & ~allowed_flags_mask) != 0) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (!sec_sid_valid(pSid)) {
        sec_set_err(ERROR_INVALID_SID);
        return FALSE;
    }

    DWORD bytes_used = 0;
    if (!sec_acl_validate(pAcl, &bytes_used)) {
        sec_set_err(ERROR_INVALID_ACL);
        return FALSE;
    }

    DWORD sid_len = sec_sid_len(pSid);

    DWORD ace_sz = (DWORD)offsetof(ACCESS_ALLOWED_ACE, SidStart) + sid_len;
    if (pAcl->AceCount == 0xFFFFu || bytes_used + ace_sz > (DWORD)pAcl->AclSize) {
        sec_set_err(ERROR_ALLOTTED_SPACE_EXCEEDED);
        return FALSE;
    }

    ACCESS_ALLOWED_ACE *ace = (ACCESS_ALLOWED_ACE *)((BYTE *)pAcl + bytes_used);
    ace->Header.AceType = ace_type;
    ace->Header.AceFlags = (BYTE)AceFlags;
    ace->Header.AceSize = (WORD)ace_sz;
    ace->Mask = AccessMask;
    sec_copy(&ace->SidStart, pSid, sid_len);
    pAcl->AceCount++;

    if ((BYTE)dwAceRevision > pAcl->AclRevision) {
        pAcl->AclRevision = (BYTE)dwAceRevision;
    }

    return TRUE;
}

BOOL WINAPI AddAccessAllowedAceEx(PACL pAcl, DWORD dwAceRevision, DWORD AceFlags, DWORD AccessMask,
                                  PSID pSid)
{
    return sec_add_std_ace(pAcl, ACCESS_ALLOWED_ACE_TYPE, dwAceRevision, AceFlags, AccessMask, pSid,
                           VALID_INHERIT_FLAGS);
}

BOOL WINAPI AddAccessAllowedAce(PACL pAcl, DWORD dwAceRevision, DWORD AccessMask, PSID pSid)
{
    return AddAccessAllowedAceEx(pAcl, dwAceRevision, 0, AccessMask, pSid);
}

BOOL WINAPI AddAccessDeniedAceEx(PACL pAcl, DWORD dwAceRevision, DWORD AceFlags, DWORD AccessMask,
                                 PSID pSid)
{
    return sec_add_std_ace(pAcl, ACCESS_DENIED_ACE_TYPE, dwAceRevision, AceFlags, AccessMask, pSid,
                           VALID_INHERIT_FLAGS);
}

BOOL WINAPI AddAccessDeniedAce(PACL pAcl, DWORD dwAceRevision, DWORD AccessMask, PSID pSid)
{
    return AddAccessDeniedAceEx(pAcl, dwAceRevision, 0, AccessMask, pSid);
}

BOOL WINAPI GetAce(PACL pAcl, DWORD dwAceIndex, LPVOID *pAce)
{
    if (!pAcl || !pAce) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (!sec_acl_validate(pAcl, NULL)) {
        sec_set_err(ERROR_INVALID_ACL);
        return FALSE;
    }

    if (dwAceIndex >= (DWORD)pAcl->AceCount) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    BYTE *cur = (BYTE *)pAcl + sizeof(ACL);
    for (DWORD i = 0; i < dwAceIndex; i++) {
        cur += ((const ACE_HEADER *)cur)->AceSize;
    }
    *pAce = cur;
    return TRUE;
}

BOOL WINAPI DeleteAce(PACL pAcl, DWORD dwAceIndex)
{
    if (!pAcl) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    DWORD bytes_used = 0;
    if (!sec_acl_validate(pAcl, &bytes_used)) {
        sec_set_err(ERROR_INVALID_ACL);
        return FALSE;
    }

    if (dwAceIndex >= (DWORD)pAcl->AceCount) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    BYTE *base = (BYTE *)pAcl;
    DWORD off = (DWORD)sizeof(ACL);
    for (DWORD i = 0; i < dwAceIndex; i++) {
        off += ((const ACE_HEADER *)(base + off))->AceSize;
    }
    DWORD ace_sz = ((const ACE_HEADER *)(base + off))->AceSize;

    DWORD tail = bytes_used - (off + ace_sz);
    if (tail) {
        sec_move(base + off, base + off + ace_sz, tail);
    }

    sec_zero(base + bytes_used - ace_sz, ace_sz);
    pAcl->AceCount--;
    return TRUE;
}

VOID WINAPI MapGenericMask(PDWORD AccessMask, PGENERIC_MAPPING GenericMapping)
{
    if (!AccessMask || !GenericMapping) {
        return;
    }

    DWORD m = *AccessMask;
    if (m & GENERIC_READ) {
        m |= GenericMapping->GenericRead;
    }

    if (m & GENERIC_WRITE) {
        m |= GenericMapping->GenericWrite;
    }

    if (m & GENERIC_EXECUTE) {
        m |= GenericMapping->GenericExecute;
    }

    if (m & GENERIC_ALL) {
        m |= GenericMapping->GenericAll;
    }

    m &= ~(GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | GENERIC_ALL);
    *AccessMask = m;
}

/* --------------------------------------------------- Security Descriptor operations */

BOOL WINAPI InitializeSecurityDescriptor(PSECURITY_DESCRIPTOR pSecurityDescriptor, DWORD dwRevision)
{
    if (!pSecurityDescriptor) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (dwRevision != SECURITY_DESCRIPTOR_REVISION) {
        sec_set_err(ERROR_UNKNOWN_REVISION);
        return FALSE;
    }

    sec_zero(pSecurityDescriptor, sizeof(SECURITY_DESCRIPTOR));
    SECURITY_DESCRIPTOR *sd = (SECURITY_DESCRIPTOR *)pSecurityDescriptor;
    sd->Revision = SECURITY_DESCRIPTOR_REVISION;
    sd->Control = 0;
    return TRUE;
}

static int sec_rel_span_ok(DWORD off, DWORD len, DWORD spans[4][2], int *nspans)
{
    if (off < (DWORD)sizeof(SECURITY_DESCRIPTOR_RELATIVE) || (off & 3u) != 0) {
        return 0;
    }

    if ((ULONG64)off + (ULONG64)len > 0x10000000ULL) {
        return 0;
    }

    DWORD end = off + len;
    for (int i = 0; i < *nspans; i++) {
        if (!(end <= spans[i][0] || spans[i][1] <= off)) {
            return 0;
        }
    }
    spans[*nspans][0] = off;
    spans[*nspans][1] = end;
    (*nspans)++;
    return 1;
}

BOOL WINAPI IsValidSecurityDescriptor(PSECURITY_DESCRIPTOR pSecurityDescriptor)
{
    if (!pSecurityDescriptor) {
        return FALSE;
    }

    const SECURITY_DESCRIPTOR_RELATIVE *rel =
        (const SECURITY_DESCRIPTOR_RELATIVE *)pSecurityDescriptor;
    if (rel->Revision != SECURITY_DESCRIPTOR_REVISION) {
        return FALSE;
    }

    if (rel->Control & SE_SELF_RELATIVE) {
        const BYTE *base = (const BYTE *)pSecurityDescriptor;
        DWORD spans[4][2];
        int nspans = 0;

        if (rel->Owner) {
            if (rel->Owner < (DWORD)sizeof(SECURITY_DESCRIPTOR_RELATIVE) || (rel->Owner & 3u)) {
                return FALSE;
            }

            const SID *own = (const SID *)(base + rel->Owner);
            if (!sec_sid_valid(own)) {
                return FALSE;
            }

            if (!sec_rel_span_ok(rel->Owner, sec_sid_len(own), spans, &nspans)) {
                return FALSE;
            }
        }

        if (rel->Group) {
            if (rel->Group < (DWORD)sizeof(SECURITY_DESCRIPTOR_RELATIVE) || (rel->Group & 3u)) {
                return FALSE;
            }

            const SID *grp = (const SID *)(base + rel->Group);
            if (!sec_sid_valid(grp)) {
                return FALSE;
            }

            if (!sec_rel_span_ok(rel->Group, sec_sid_len(grp), spans, &nspans)) {
                return FALSE;
            }
        }

        if (rel->Sacl) {
            if (rel->Sacl < (DWORD)sizeof(SECURITY_DESCRIPTOR_RELATIVE) || (rel->Sacl & 3u)) {
                return FALSE;
            }

            const ACL *sacl = (const ACL *)(base + rel->Sacl);
            if (!sec_acl_validate(sacl, NULL)) {
                return FALSE;
            }

            if (!sec_rel_span_ok(rel->Sacl, (DWORD)sacl->AclSize, spans, &nspans)) {
                return FALSE;
            }
        }

        if (rel->Dacl) {
            if (rel->Dacl < (DWORD)sizeof(SECURITY_DESCRIPTOR_RELATIVE) || (rel->Dacl & 3u)) {
                return FALSE;
            }

            const ACL *dacl = (const ACL *)(base + rel->Dacl);
            if (!sec_acl_validate(dacl, NULL)) {
                return FALSE;
            }

            if (!sec_rel_span_ok(rel->Dacl, (DWORD)dacl->AclSize, spans, &nspans)) {
                return FALSE;
            }
        }

        return TRUE;
    }

    const SECURITY_DESCRIPTOR *abs_sd = (const SECURITY_DESCRIPTOR *)pSecurityDescriptor;
    if (abs_sd->Owner && !sec_sid_valid(abs_sd->Owner)) {
        return FALSE;
    }

    if (abs_sd->Group && !sec_sid_valid(abs_sd->Group)) {
        return FALSE;
    }

    if (abs_sd->Sacl && !sec_acl_validate(abs_sd->Sacl, NULL)) {
        return FALSE;
    }

    if (abs_sd->Dacl && !sec_acl_validate(abs_sd->Dacl, NULL)) {
        return FALSE;
    }

    return TRUE;
}

static void sec_sd_parts(const void *pSD, const SID **owner, const SID **group, const ACL **sacl,
                         const ACL **dacl)
{
    const SECURITY_DESCRIPTOR_RELATIVE *rel = (const SECURITY_DESCRIPTOR_RELATIVE *)pSD;
    if (rel->Control & SE_SELF_RELATIVE) {
        const BYTE *b = (const BYTE *)pSD;
        *owner = rel->Owner ? (const SID *)(b + rel->Owner) : NULL;
        *group = rel->Group ? (const SID *)(b + rel->Group) : NULL;
        *sacl =
            ((rel->Control & SE_SACL_PRESENT) && rel->Sacl) ? (const ACL *)(b + rel->Sacl) : NULL;
        *dacl =
            ((rel->Control & SE_DACL_PRESENT) && rel->Dacl) ? (const ACL *)(b + rel->Dacl) : NULL;
    } else {
        const SECURITY_DESCRIPTOR *abs_sd = (const SECURITY_DESCRIPTOR *)pSD;
        *owner = (const SID *)abs_sd->Owner;
        *group = (const SID *)abs_sd->Group;
        *sacl = (abs_sd->Control & SE_SACL_PRESENT) ? (const ACL *)abs_sd->Sacl : NULL;
        *dacl = (abs_sd->Control & SE_DACL_PRESENT) ? (const ACL *)abs_sd->Dacl : NULL;
    }
}

DWORD WINAPI GetSecurityDescriptorLength(PSECURITY_DESCRIPTOR pSecurityDescriptor)
{
    if (!IsValidSecurityDescriptor(pSecurityDescriptor)) {
        return 0;
    }

    const SID *owner = NULL, *group = NULL;
    const ACL *sacl = NULL, *dacl = NULL;
    sec_sd_parts(pSecurityDescriptor, &owner, &group, &sacl, &dacl);
    DWORD len = (DWORD)sizeof(SECURITY_DESCRIPTOR_RELATIVE);

    if (owner) {
        len += sec_align4(sec_sid_len(owner));
    }

    if (group) {
        len += sec_align4(sec_sid_len(group));
    }

    if (sacl) {
        len += sec_align4((DWORD)sacl->AclSize);
    }

    if (dacl) {
        len += sec_align4((DWORD)dacl->AclSize);
    }

    return len;
}

BOOL WINAPI GetSecurityDescriptorControl(PSECURITY_DESCRIPTOR pSecurityDescriptor,
                                         PSECURITY_DESCRIPTOR_CONTROL pControl,
                                         LPDWORD lpdwRevision)
{
    if (!pSecurityDescriptor || !pControl || !lpdwRevision) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (!IsValidSecurityDescriptor(pSecurityDescriptor)) {
        sec_set_err(ERROR_INVALID_SECURITY_DESCR);
        return FALSE;
    }

    const SECURITY_DESCRIPTOR_RELATIVE *sd =
        (const SECURITY_DESCRIPTOR_RELATIVE *)pSecurityDescriptor;
    *pControl = sd->Control;
    *lpdwRevision = (DWORD)sd->Revision;
    return TRUE;
}

BOOL WINAPI SetSecurityDescriptorControl(PSECURITY_DESCRIPTOR pSecurityDescriptor,
                                         SECURITY_DESCRIPTOR_CONTROL ControlBitsOfInterest,
                                         SECURITY_DESCRIPTOR_CONTROL ControlBitsToSet)
{
    if (!pSecurityDescriptor) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (!IsValidSecurityDescriptor(pSecurityDescriptor)) {
        sec_set_err(ERROR_INVALID_SECURITY_DESCR);
        return FALSE;
    }

    if ((ControlBitsOfInterest & ~SEC_SET_CONTROL_ALLOWED) != 0 ||
        (ControlBitsToSet & ~ControlBitsOfInterest) != 0) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    SECURITY_DESCRIPTOR_RELATIVE *sd = (SECURITY_DESCRIPTOR_RELATIVE *)pSecurityDescriptor;
    sd->Control = (SECURITY_DESCRIPTOR_CONTROL)((sd->Control & ~ControlBitsOfInterest) |
                                                (ControlBitsToSet & ControlBitsOfInterest));
    return TRUE;
}

BOOL WINAPI SetSecurityDescriptorDacl(PSECURITY_DESCRIPTOR pSecurityDescriptor, BOOL bDaclPresent,
                                      PACL pDacl, BOOL bDaclDefaulted)
{
    if (!pSecurityDescriptor) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    SECURITY_DESCRIPTOR *sd = (SECURITY_DESCRIPTOR *)pSecurityDescriptor;
    if (sd->Revision != SECURITY_DESCRIPTOR_REVISION) {
        sec_set_err(ERROR_UNKNOWN_REVISION);
        return FALSE;
    }

    if (sd->Control & SE_SELF_RELATIVE) {
        sec_set_err(ERROR_INVALID_SECURITY_DESCR);
        return FALSE;
    }

    if (bDaclPresent) {
        if (pDacl && !sec_acl_validate(pDacl, NULL)) {
            sec_set_err(ERROR_INVALID_ACL);
            return FALSE;
        }

        sd->Control |= SE_DACL_PRESENT;
        sd->Dacl = pDacl;

        if (bDaclDefaulted) {
            sd->Control |= SE_DACL_DEFAULTED;
        } else {
            sd->Control &= (SECURITY_DESCRIPTOR_CONTROL)~SE_DACL_DEFAULTED;
        }
    } else {
        sd->Control &= (SECURITY_DESCRIPTOR_CONTROL) ~(SE_DACL_PRESENT | SE_DACL_DEFAULTED);
        sd->Dacl = NULL;
    }

    return TRUE;
}

BOOL WINAPI GetSecurityDescriptorDacl(PSECURITY_DESCRIPTOR pSecurityDescriptor,
                                      LPBOOL lpbDaclPresent, PACL *pDacl, LPBOOL lpbDaclDefaulted)
{
    if (!pSecurityDescriptor || !lpbDaclPresent || !pDacl || !lpbDaclDefaulted) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (!IsValidSecurityDescriptor(pSecurityDescriptor)) {
        sec_set_err(ERROR_INVALID_SECURITY_DESCR);
        return FALSE;
    }

    const SECURITY_DESCRIPTOR_RELATIVE *rel =
        (const SECURITY_DESCRIPTOR_RELATIVE *)pSecurityDescriptor;
    if (rel->Control & SE_DACL_PRESENT) {
        *lpbDaclPresent = TRUE;

        if (rel->Control & SE_SELF_RELATIVE) {
            *pDacl = rel->Dacl ? (PACL)((BYTE *)pSecurityDescriptor + rel->Dacl) : NULL;
        } else {
            *pDacl = ((const SECURITY_DESCRIPTOR *)pSecurityDescriptor)->Dacl;
        }

        *lpbDaclDefaulted = (rel->Control & SE_DACL_DEFAULTED) ? TRUE : FALSE;
    } else {
        *lpbDaclPresent = FALSE;
        *pDacl = NULL;
        *lpbDaclDefaulted = FALSE;
    }

    return TRUE;
}

BOOL WINAPI SetSecurityDescriptorSacl(PSECURITY_DESCRIPTOR pSecurityDescriptor, BOOL bSaclPresent,
                                      PACL pSacl, BOOL bSaclDefaulted)
{
    if (!pSecurityDescriptor) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    SECURITY_DESCRIPTOR *sd = (SECURITY_DESCRIPTOR *)pSecurityDescriptor;
    if (sd->Revision != SECURITY_DESCRIPTOR_REVISION) {
        sec_set_err(ERROR_UNKNOWN_REVISION);
        return FALSE;
    }

    if (sd->Control & SE_SELF_RELATIVE) {
        sec_set_err(ERROR_INVALID_SECURITY_DESCR);
        return FALSE;
    }

    if (bSaclPresent) {
        if (pSacl && !sec_acl_validate(pSacl, NULL)) {
            sec_set_err(ERROR_INVALID_ACL);
            return FALSE;
        }

        sd->Control |= SE_SACL_PRESENT;
        sd->Sacl = pSacl;

        if (bSaclDefaulted) {
            sd->Control |= SE_SACL_DEFAULTED;
        } else {
            sd->Control &= (SECURITY_DESCRIPTOR_CONTROL)~SE_SACL_DEFAULTED;
        }
    } else {
        sd->Control &= (SECURITY_DESCRIPTOR_CONTROL) ~(SE_SACL_PRESENT | SE_SACL_DEFAULTED);
        sd->Sacl = NULL;
    }

    return TRUE;
}

BOOL WINAPI GetSecurityDescriptorSacl(PSECURITY_DESCRIPTOR pSecurityDescriptor,
                                      LPBOOL lpbSaclPresent, PACL *pSacl, LPBOOL lpbSaclDefaulted)
{
    if (!pSecurityDescriptor || !lpbSaclPresent || !pSacl || !lpbSaclDefaulted) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (!IsValidSecurityDescriptor(pSecurityDescriptor)) {
        sec_set_err(ERROR_INVALID_SECURITY_DESCR);
        return FALSE;
    }

    const SECURITY_DESCRIPTOR_RELATIVE *rel =
        (const SECURITY_DESCRIPTOR_RELATIVE *)pSecurityDescriptor;
    if (rel->Control & SE_SACL_PRESENT) {
        *lpbSaclPresent = TRUE;

        if (rel->Control & SE_SELF_RELATIVE) {
            *pSacl = rel->Sacl ? (PACL)((BYTE *)pSecurityDescriptor + rel->Sacl) : NULL;
        } else {
            *pSacl = ((const SECURITY_DESCRIPTOR *)pSecurityDescriptor)->Sacl;
        }

        *lpbSaclDefaulted = (rel->Control & SE_SACL_DEFAULTED) ? TRUE : FALSE;
    } else {
        *lpbSaclPresent = FALSE;
        *pSacl = NULL;
        *lpbSaclDefaulted = FALSE;
    }

    return TRUE;
}

BOOL WINAPI SetSecurityDescriptorOwner(PSECURITY_DESCRIPTOR pSecurityDescriptor, PSID pOwner,
                                       BOOL bOwnerDefaulted)
{
    if (!pSecurityDescriptor) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    SECURITY_DESCRIPTOR *sd = (SECURITY_DESCRIPTOR *)pSecurityDescriptor;
    if (sd->Revision != SECURITY_DESCRIPTOR_REVISION) {
        sec_set_err(ERROR_UNKNOWN_REVISION);
        return FALSE;
    }

    if (sd->Control & SE_SELF_RELATIVE) {
        sec_set_err(ERROR_INVALID_SECURITY_DESCR);
        return FALSE;
    }

    if (pOwner && !sec_sid_valid(pOwner)) {
        sec_set_err(ERROR_INVALID_SID);
        return FALSE;
    }

    sd->Owner = pOwner;

    if (bOwnerDefaulted) {
        sd->Control |= SE_OWNER_DEFAULTED;
    } else {
        sd->Control &= (SECURITY_DESCRIPTOR_CONTROL)~SE_OWNER_DEFAULTED;
    }

    return TRUE;
}

BOOL WINAPI GetSecurityDescriptorOwner(PSECURITY_DESCRIPTOR pSecurityDescriptor, PSID *pOwner,
                                       LPBOOL lpbOwnerDefaulted)
{
    if (!pSecurityDescriptor || !pOwner || !lpbOwnerDefaulted) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (!IsValidSecurityDescriptor(pSecurityDescriptor)) {
        sec_set_err(ERROR_INVALID_SECURITY_DESCR);
        return FALSE;
    }

    const SECURITY_DESCRIPTOR_RELATIVE *rel =
        (const SECURITY_DESCRIPTOR_RELATIVE *)pSecurityDescriptor;
    if (rel->Control & SE_SELF_RELATIVE) {
        *pOwner = rel->Owner ? (PSID)((BYTE *)pSecurityDescriptor + rel->Owner) : NULL;
    } else {
        *pOwner = ((const SECURITY_DESCRIPTOR *)pSecurityDescriptor)->Owner;
    }

    *lpbOwnerDefaulted = (rel->Control & SE_OWNER_DEFAULTED) ? TRUE : FALSE;
    return TRUE;
}

BOOL WINAPI SetSecurityDescriptorGroup(PSECURITY_DESCRIPTOR pSecurityDescriptor, PSID pGroup,
                                       BOOL bGroupDefaulted)
{
    if (!pSecurityDescriptor) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    SECURITY_DESCRIPTOR *sd = (SECURITY_DESCRIPTOR *)pSecurityDescriptor;
    if (sd->Revision != SECURITY_DESCRIPTOR_REVISION) {
        sec_set_err(ERROR_UNKNOWN_REVISION);
        return FALSE;
    }

    if (sd->Control & SE_SELF_RELATIVE) {
        sec_set_err(ERROR_INVALID_SECURITY_DESCR);
        return FALSE;
    }

    if (pGroup && !sec_sid_valid(pGroup)) {
        sec_set_err(ERROR_INVALID_SID);
        return FALSE;
    }

    sd->Group = pGroup;

    if (bGroupDefaulted) {
        sd->Control |= SE_GROUP_DEFAULTED;
    } else {
        sd->Control &= (SECURITY_DESCRIPTOR_CONTROL)~SE_GROUP_DEFAULTED;
    }

    return TRUE;
}

BOOL WINAPI GetSecurityDescriptorGroup(PSECURITY_DESCRIPTOR pSecurityDescriptor, PSID *pGroup,
                                       LPBOOL lpbGroupDefaulted)
{
    if (!pSecurityDescriptor || !pGroup || !lpbGroupDefaulted) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (!IsValidSecurityDescriptor(pSecurityDescriptor)) {
        sec_set_err(ERROR_INVALID_SECURITY_DESCR);
        return FALSE;
    }

    const SECURITY_DESCRIPTOR_RELATIVE *rel =
        (const SECURITY_DESCRIPTOR_RELATIVE *)pSecurityDescriptor;
    if (rel->Control & SE_SELF_RELATIVE) {
        *pGroup = rel->Group ? (PSID)((BYTE *)pSecurityDescriptor + rel->Group) : NULL;
    } else {
        *pGroup = ((const SECURITY_DESCRIPTOR *)pSecurityDescriptor)->Group;
    }

    *lpbGroupDefaulted = (rel->Control & SE_GROUP_DEFAULTED) ? TRUE : FALSE;
    return TRUE;
}

BOOL WINAPI MakeSelfRelativeSD(PSECURITY_DESCRIPTOR pAbsoluteSecurityDescriptor,
                               PSECURITY_DESCRIPTOR pSelfRelativeSecurityDescriptor,
                               LPDWORD lpdwBufferLength)
{
    if (!pAbsoluteSecurityDescriptor || !lpdwBufferLength) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (!IsValidSecurityDescriptor(pAbsoluteSecurityDescriptor)) {
        sec_set_err(ERROR_INVALID_SECURITY_DESCR);
        return FALSE;
    }

    DWORD need = GetSecurityDescriptorLength(pAbsoluteSecurityDescriptor);
    if (!pSelfRelativeSecurityDescriptor || *lpdwBufferLength < need) {
        *lpdwBufferLength = need;
        sec_set_err(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }

    if (pSelfRelativeSecurityDescriptor == pAbsoluteSecurityDescriptor) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    SECURITY_DESCRIPTOR_CONTROL ctrl =
        ((const SECURITY_DESCRIPTOR_RELATIVE *)pAbsoluteSecurityDescriptor)->Control;
    const SID *owner = NULL, *group = NULL;
    const ACL *sacl = NULL, *dacl = NULL;
    sec_sd_parts(pAbsoluteSecurityDescriptor, &owner, &group, &sacl, &dacl);

    SECURITY_DESCRIPTOR_RELATIVE *out =
        (SECURITY_DESCRIPTOR_RELATIVE *)pSelfRelativeSecurityDescriptor;
    sec_zero(out, need);
    out->Revision = SECURITY_DESCRIPTOR_REVISION;
    out->Sbz1 = 0;
    out->Control = (SECURITY_DESCRIPTOR_CONTROL)(ctrl | SE_SELF_RELATIVE);

    DWORD pos = (DWORD)sizeof(SECURITY_DESCRIPTOR_RELATIVE);

    if (owner) {
        DWORD sz = sec_sid_len(owner);
        out->Owner = pos;
        sec_copy((BYTE *)out + pos, owner, sz);
        pos += sec_align4(sz);
    }

    if (group) {
        DWORD sz = sec_sid_len(group);
        out->Group = pos;
        sec_copy((BYTE *)out + pos, group, sz);
        pos += sec_align4(sz);
    }

    if (sacl) {
        DWORD sz = (DWORD)sacl->AclSize;
        out->Sacl = pos;
        sec_copy((BYTE *)out + pos, sacl, sz);
        pos += sec_align4(sz);
    }

    if (dacl) {
        DWORD sz = (DWORD)dacl->AclSize;
        out->Dacl = pos;
        sec_copy((BYTE *)out + pos, dacl, sz);
        pos += sec_align4(sz);
    }

    *lpdwBufferLength = need;
    return TRUE;
}

BOOL WINAPI MakeAbsoluteSD(PSECURITY_DESCRIPTOR pSelfRelativeSecurityDescriptor,
                           PSECURITY_DESCRIPTOR pAbsoluteSecurityDescriptor,
                           LPDWORD lpdwAbsoluteSecurityDescriptorSize, PACL pDacl,
                           LPDWORD lpdwDaclSize, PACL pSacl, LPDWORD lpdwSaclSize, PSID pOwner,
                           LPDWORD lpdwOwnerSize, PSID pPrimaryGroup, LPDWORD lpdwPrimaryGroupSize)
{
    if (!pSelfRelativeSecurityDescriptor || !lpdwAbsoluteSecurityDescriptorSize || !lpdwDaclSize ||
        !lpdwSaclSize || !lpdwOwnerSize || !lpdwPrimaryGroupSize) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (!IsValidSecurityDescriptor(pSelfRelativeSecurityDescriptor)) {
        sec_set_err(ERROR_INVALID_SECURITY_DESCR);
        return FALSE;
    }

    const SECURITY_DESCRIPTOR_RELATIVE *rel =
        (const SECURITY_DESCRIPTOR_RELATIVE *)pSelfRelativeSecurityDescriptor;
    if (!(rel->Control & SE_SELF_RELATIVE)) {
        sec_set_err(ERROR_BAD_DESCRIPTOR_FORMAT);
        return FALSE;
    }

    const SID *owner = NULL, *group = NULL;
    const ACL *sacl = NULL, *dacl = NULL;
    sec_sd_parts(pSelfRelativeSecurityDescriptor, &owner, &group, &sacl, &dacl);

    DWORD need_sd = (DWORD)sizeof(SECURITY_DESCRIPTOR);
    DWORD need_dacl = dacl ? (DWORD)dacl->AclSize : 0u;
    DWORD need_sacl = sacl ? (DWORD)sacl->AclSize : 0u;
    DWORD need_owner = owner ? sec_sid_len(owner) : 0u;
    DWORD need_group = group ? sec_sid_len(group) : 0u;

    int too_small = 0;

    if (*lpdwAbsoluteSecurityDescriptorSize < need_sd || !pAbsoluteSecurityDescriptor) {
        too_small = 1;
    }

    if (need_dacl && (*lpdwDaclSize < need_dacl || !pDacl)) {
        too_small = 1;
    }

    if (need_sacl && (*lpdwSaclSize < need_sacl || !pSacl)) {
        too_small = 1;
    }

    if (need_owner && (*lpdwOwnerSize < need_owner || !pOwner)) {
        too_small = 1;
    }

    if (need_group && (*lpdwPrimaryGroupSize < need_group || !pPrimaryGroup)) {
        too_small = 1;
    }

    *lpdwAbsoluteSecurityDescriptorSize = need_sd;
    *lpdwDaclSize = need_dacl;
    *lpdwSaclSize = need_sacl;
    *lpdwOwnerSize = need_owner;
    *lpdwPrimaryGroupSize = need_group;

    if (too_small) {
        sec_set_err(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }

    SECURITY_DESCRIPTOR *out = (SECURITY_DESCRIPTOR *)pAbsoluteSecurityDescriptor;
    sec_zero(out, sizeof(SECURITY_DESCRIPTOR));
    out->Revision = SECURITY_DESCRIPTOR_REVISION;
    out->Control = (SECURITY_DESCRIPTOR_CONTROL)(rel->Control & ~SE_SELF_RELATIVE);

    if (owner) {
        sec_copy(pOwner, owner, need_owner);
        out->Owner = pOwner;
    }

    if (group) {
        sec_copy(pPrimaryGroup, group, need_group);
        out->Group = pPrimaryGroup;
    }

    if (sacl) {
        sec_copy(pSacl, sacl, need_sacl);
        out->Sacl = pSacl;
    }

    if (dacl) {
        sec_copy(pDacl, dacl, need_dacl);
        out->Dacl = pDacl;
    }

    return TRUE;
}

/* --------------------------------------------------- Trustees, SetEntriesInAcl,
 * BuildSecurityDescriptor */

VOID WINAPI BuildTrusteeWithSidW(PTRUSTEE_W pTrustee, PSID pSid)
{
    if (!pTrustee) {
        return;
    }

    pTrustee->pMultipleTrustee = NULL;
    pTrustee->MultipleTrusteeOperation = NO_MULTIPLE_TRUSTEE;
    pTrustee->TrusteeForm = TRUSTEE_IS_SID;
    pTrustee->TrusteeType = TRUSTEE_IS_UNKNOWN;
    pTrustee->ptstrName = (LPWCH)pSid;
}

VOID WINAPI BuildTrusteeWithNameW(PTRUSTEE_W pTrustee, LPWSTR pName)
{
    if (!pTrustee) {
        return;
    }

    pTrustee->pMultipleTrustee = NULL;
    pTrustee->MultipleTrusteeOperation = NO_MULTIPLE_TRUSTEE;
    pTrustee->TrusteeForm = TRUSTEE_IS_NAME;
    pTrustee->TrusteeType = TRUSTEE_IS_UNKNOWN;
    pTrustee->ptstrName = pName;
}

typedef struct _SEC_ACE_ITEM {
    BYTE type;
    BYTE flags;
    WORD raw_len; /* non-zero only for preserved non-standard ACEs */
    DWORD mask;
    BYTE sid[SEC_MAX_SID_SIZE];
    DWORD sid_len;
    const BYTE *raw_ptr;
} SEC_ACE_ITEM;

static int sec_ace_order_bucket(const SEC_ACE_ITEM *it)
{
    int inh = (it->flags & INHERITED_ACE) ? 1 : 0;
    if (!inh) {
        if (it->type == ACCESS_DENIED_ACE_TYPE) {
            return 0;
        }

        if (it->type == ACCESS_ALLOWED_ACE_TYPE) {
            return 1;
        }

        return 2;
    }

    if (it->type == ACCESS_DENIED_ACE_TYPE) {
        return 3;
    }

    if (it->type == ACCESS_ALLOWED_ACE_TYPE) {
        return 4;
    }

    return 5;
}

static DWORD sec_set_entries_in_acl_impl(ULONG cCountOfExplicitEntries,
                                         const EXPLICIT_ACCESS_W *pList, PACL OldAcl, PACL *NewAcl,
                                         int wide)
{
    if (!NewAcl) {
        return ERROR_INVALID_PARAMETER;
    }

    *NewAcl = NULL;

    if (cCountOfExplicitEntries > 0 && !pList) {
        return ERROR_INVALID_PARAMETER;
    }

    if (OldAcl && !sec_acl_validate(OldAcl, NULL)) {
        return ERROR_INVALID_ACL;
    }

    ULONG old_cnt = OldAcl ? (ULONG)OldAcl->AceCount : 0u;
    if (cCountOfExplicitEntries > 0xFFFFu || old_cnt + cCountOfExplicitEntries > 0xFFFFu) {
        return ERROR_INVALID_PARAMETER;
    }

    ULONG cap = old_cnt + cCountOfExplicitEntries;
    SEC_ACE_ITEM *items = NULL;

    if (cap > 0) {
        items = (SEC_ACE_ITEM *)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT,
                                           (SIZE_T)cap * sizeof(SEC_ACE_ITEM));
        if (!items) {
            return ERROR_NOT_ENOUGH_MEMORY;
        }
    }

    ULONG nitems = 0;

    if (OldAcl) {
        const BYTE *cur = (const BYTE *)OldAcl + sizeof(ACL);
        for (ULONG i = 0; i < old_cnt; i++) {
            const ACE_HEADER *hdr = (const ACE_HEADER *)cur;
            SEC_ACE_ITEM *it = &items[nitems++];
            it->type = hdr->AceType;
            it->flags = hdr->AceFlags;

            if (sec_ace_has_std_sid(hdr->AceType)) {
                const ACCESS_ALLOWED_ACE *a = (const ACCESS_ALLOWED_ACE *)hdr;
                const BYTE *sid = (const BYTE *)&a->SidStart;
                it->mask = a->Mask;
                it->sid_len = sec_sid_len(sid);
                sec_copy(it->sid, sid, it->sid_len);
                it->raw_len = 0;
                it->raw_ptr = NULL;
            } else {
                it->raw_len = hdr->AceSize;
                it->raw_ptr = cur;
            }

            cur += hdr->AceSize;
        }
    }

    DWORD err = ERROR_SUCCESS;
    for (ULONG i = 0; i < cCountOfExplicitEntries; i++) {
        const EXPLICIT_ACCESS_W *ea = &pList[i];
        if (ea->grfAccessMode == NOT_USED_ACCESS) {
            continue;
        }

        BYTE sid[SEC_MAX_SID_SIZE];
        DWORD sid_len = 0;

        err = sec_resolve_trustee(&ea->Trustee, wide, sid, &sid_len);
        if (err != ERROR_SUCCESS) {
            goto cleanup;
        }

        BYTE ace_flags = (BYTE)(ea->grfInheritance & VALID_INHERIT_FLAGS);

        if (ea->grfAccessMode == REVOKE_ACCESS) {
            ULONG w = 0;
            for (ULONG j = 0; j < nitems; j++) {
                if (items[j].raw_len == 0 && items[j].type == ACCESS_ALLOWED_ACE_TYPE &&
                    sec_sid_equal(items[j].sid, sid)) {
                    continue;
                }

                if (w != j) {
                    items[w] = items[j];
                }

                w++;
            }
            nitems = w;
        } else if (ea->grfAccessMode == SET_ACCESS) {
            ULONG w = 0;
            for (ULONG j = 0; j < nitems; j++) {
                if (items[j].raw_len == 0 &&
                    (items[j].type == ACCESS_ALLOWED_ACE_TYPE ||
                     items[j].type == ACCESS_DENIED_ACE_TYPE) &&
                    sec_sid_equal(items[j].sid, sid)) {
                    continue;
                }

                if (w != j) {
                    items[w] = items[j];
                }

                w++;
            }
            nitems = w;
            SEC_ACE_ITEM *it = &items[nitems++];
            sec_zero(it, sizeof(*it));
            it->type = ACCESS_ALLOWED_ACE_TYPE;
            it->flags = ace_flags;
            it->mask = ea->grfAccessPermissions;
            it->sid_len = sid_len;
            sec_copy(it->sid, sid, sid_len);
        } else if (ea->grfAccessMode == GRANT_ACCESS) {
            int merged = 0;
            for (ULONG j = 0; j < nitems; j++) {
                if (items[j].raw_len == 0 && items[j].type == ACCESS_ALLOWED_ACE_TYPE &&
                    items[j].flags == ace_flags && sec_sid_equal(items[j].sid, sid)) {
                    items[j].mask |= ea->grfAccessPermissions;
                    merged = 1;
                    break;
                }
            }

            if (!merged) {
                SEC_ACE_ITEM *it = &items[nitems++];
                sec_zero(it, sizeof(*it));
                it->type = ACCESS_ALLOWED_ACE_TYPE;
                it->flags = ace_flags;
                it->mask = ea->grfAccessPermissions;
                it->sid_len = sid_len;
                sec_copy(it->sid, sid, sid_len);
            }
        } else if (ea->grfAccessMode == DENY_ACCESS) {
            int merged = 0;
            for (ULONG j = 0; j < nitems; j++) {
                if (items[j].raw_len == 0 && items[j].type == ACCESS_DENIED_ACE_TYPE &&
                    items[j].flags == ace_flags && sec_sid_equal(items[j].sid, sid)) {
                    items[j].mask |= ea->grfAccessPermissions;
                    merged = 1;
                    break;
                }
            }

            if (!merged) {
                SEC_ACE_ITEM *it = &items[nitems++];
                sec_zero(it, sizeof(*it));
                it->type = ACCESS_DENIED_ACE_TYPE;
                it->flags = ace_flags;
                it->mask = ea->grfAccessPermissions;
                it->sid_len = sid_len;
                sec_copy(it->sid, sid, sid_len);
            }
        } else if (ea->grfAccessMode == SET_AUDIT_SUCCESS ||
                   ea->grfAccessMode == SET_AUDIT_FAILURE) {
            BYTE aflags =
                ace_flags | (ea->grfAccessMode == SET_AUDIT_SUCCESS ? SUCCESSFUL_ACCESS_ACE_FLAG
                                                                    : FAILED_ACCESS_ACE_FLAG);
            SEC_ACE_ITEM *it = &items[nitems++];
            sec_zero(it, sizeof(*it));
            it->type = SYSTEM_AUDIT_ACE_TYPE;
            it->flags = aflags;
            it->mask = ea->grfAccessPermissions;
            it->sid_len = sid_len;
            sec_copy(it->sid, sid, sid_len);
        } else {
            err = ERROR_INVALID_PARAMETER;
            goto cleanup;
        }
    }

    DWORD total = (DWORD)sizeof(ACL);
    for (ULONG i = 0; i < nitems; i++) {
        DWORD sz = items[i].raw_len
                       ? (DWORD)items[i].raw_len
                       : (DWORD)offsetof(ACCESS_ALLOWED_ACE, SidStart) + items[i].sid_len;
        if (total + sz > SEC_MAX_ACL_SIZE) {
            err = ERROR_INVALID_ACL;
            goto cleanup;
        }

        total += sz;
    }

    PACL acl = (PACL)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, total);
    if (!acl) {
        err = ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
    }

    DWORD rev = (OldAcl && OldAcl->AclRevision == ACL_REVISION_DS) ? ACL_REVISION_DS : ACL_REVISION;
    if (!InitializeAcl(acl, total, rev)) {
        LocalFree(acl);
        err = ERROR_INVALID_ACL;
        goto cleanup;
    }

    BYTE *dst = (BYTE *)acl + sizeof(ACL);
    for (int bucket = 0; bucket < 6; bucket++) {
        for (ULONG i = 0; i < nitems; i++) {
            if (sec_ace_order_bucket(&items[i]) != bucket) {
                continue;
            }

            if (items[i].raw_len) {
                sec_copy(dst, items[i].raw_ptr, items[i].raw_len);
                dst += items[i].raw_len;
            } else {
                DWORD ace_sz = (DWORD)offsetof(ACCESS_ALLOWED_ACE, SidStart) + items[i].sid_len;
                ACCESS_ALLOWED_ACE *ace = (ACCESS_ALLOWED_ACE *)dst;
                ace->Header.AceType = items[i].type;
                ace->Header.AceFlags = items[i].flags;
                ace->Header.AceSize = (WORD)ace_sz;
                ace->Mask = items[i].mask;
                sec_copy(&ace->SidStart, items[i].sid, items[i].sid_len);
                dst += ace_sz;
            }

            acl->AceCount++;
        }
    }

    *NewAcl = acl;
    err = ERROR_SUCCESS;

cleanup:
    if (items) {
        LocalFree(items);
    }

    return err;
}

DWORD WINAPI SetEntriesInAclW(ULONG cCountOfExplicitEntries,
                              PEXPLICIT_ACCESS_W pListOfExplicitEntries, PACL OldAcl, PACL *NewAcl)
{
    return sec_set_entries_in_acl_impl(cCountOfExplicitEntries, pListOfExplicitEntries, OldAcl,
                                       NewAcl, 1);
}

DWORD WINAPI SetEntriesInAclA(ULONG cCountOfExplicitEntries,
                              PEXPLICIT_ACCESS_A pListOfExplicitEntries, PACL OldAcl, PACL *NewAcl)
{
    return sec_set_entries_in_acl_impl(cCountOfExplicitEntries,
                                       (const EXPLICIT_ACCESS_W *)pListOfExplicitEntries, OldAcl,
                                       NewAcl, 0);
}

DWORD WINAPI BuildSecurityDescriptorW(PTRUSTEE_W pOwner, PTRUSTEE_W pGroup,
                                      ULONG cCountOfAccessEntries,
                                      PEXPLICIT_ACCESS_W pListOfAccessEntries,
                                      ULONG cCountOfAuditEntries,
                                      PEXPLICIT_ACCESS_W pListOfAuditEntries,
                                      PSECURITY_DESCRIPTOR pOldSD, PULONG pSizeNewSD,
                                      PSECURITY_DESCRIPTOR *pNewSD)
{
    if (!pSizeNewSD || !pNewSD) {
        return ERROR_INVALID_PARAMETER;
    }

    *pSizeNewSD = 0;
    *pNewSD = NULL;

    if (cCountOfAccessEntries > 0 && !pListOfAccessEntries) {
        return ERROR_INVALID_PARAMETER;
    }

    if (cCountOfAuditEntries > 0 && !pListOfAuditEntries) {
        return ERROR_INVALID_PARAMETER;
    }

    if (pOldSD && !IsValidSecurityDescriptor(pOldSD)) {
        return ERROR_INVALID_SECURITY_DESCR;
    }

    const SID *old_owner = NULL, *old_group = NULL;
    const ACL *old_sacl = NULL, *old_dacl = NULL;
    SECURITY_DESCRIPTOR_CONTROL old_ctrl = 0;

    if (pOldSD) {
        old_ctrl = ((const SECURITY_DESCRIPTOR_RELATIVE *)pOldSD)->Control;
        sec_sd_parts(pOldSD, &old_owner, &old_group, &old_sacl, &old_dacl);
    }

    BYTE owner_buf[SEC_MAX_SID_SIZE], group_buf[SEC_MAX_SID_SIZE];
    PSID final_owner = (PSID)old_owner;
    PSID final_group = (PSID)old_group;
    BOOL owner_def = (old_ctrl & SE_OWNER_DEFAULTED) ? TRUE : FALSE;
    BOOL group_def = (old_ctrl & SE_GROUP_DEFAULTED) ? TRUE : FALSE;

    DWORD err = ERROR_SUCCESS;
    PACL alloc_dacl = NULL, alloc_sacl = NULL;

    if (pOwner) {
        err = sec_resolve_trustee(pOwner, 1, owner_buf, NULL);
        if (err != ERROR_SUCCESS) {
            goto cleanup;
        }

        final_owner = (PSID)owner_buf;
        owner_def = FALSE;
    }

    if (pGroup) {
        err = sec_resolve_trustee(pGroup, 1, group_buf, NULL);
        if (err != ERROR_SUCCESS) {
            goto cleanup;
        }

        final_group = (PSID)group_buf;
        group_def = FALSE;
    }

    BOOL dacl_present = (pOldSD && (old_ctrl & SE_DACL_PRESENT)) ? TRUE : FALSE;
    BOOL dacl_def = (old_ctrl & SE_DACL_DEFAULTED) ? TRUE : FALSE;
    PACL final_dacl = (PACL)old_dacl;

    if (cCountOfAccessEntries > 0) {
        err = SetEntriesInAclW(cCountOfAccessEntries, pListOfAccessEntries, (PACL)old_dacl,
                               &alloc_dacl);
        if (err != ERROR_SUCCESS) {
            goto cleanup;
        }

        final_dacl = alloc_dacl;
        dacl_present = TRUE;
        dacl_def = FALSE;
    }

    BOOL sacl_present = (pOldSD && (old_ctrl & SE_SACL_PRESENT)) ? TRUE : FALSE;
    BOOL sacl_def = (old_ctrl & SE_SACL_DEFAULTED) ? TRUE : FALSE;
    PACL final_sacl = (PACL)old_sacl;

    if (cCountOfAuditEntries > 0) {
        err = SetEntriesInAclW(cCountOfAuditEntries, pListOfAuditEntries, (PACL)old_sacl,
                               &alloc_sacl);
        if (err != ERROR_SUCCESS) {
            goto cleanup;
        }

        final_sacl = alloc_sacl;
        sacl_present = TRUE;
        sacl_def = FALSE;
    }

    SECURITY_DESCRIPTOR abs_sd;
    InitializeSecurityDescriptor(&abs_sd, SECURITY_DESCRIPTOR_REVISION);

    if (final_owner) {
        SetSecurityDescriptorOwner(&abs_sd, final_owner, owner_def);
    }

    if (final_group) {
        SetSecurityDescriptorGroup(&abs_sd, final_group, group_def);
    }

    if (dacl_present) {
        SetSecurityDescriptorDacl(&abs_sd, TRUE, final_dacl, dacl_def);
    }

    if (sacl_present) {
        SetSecurityDescriptorSacl(&abs_sd, TRUE, final_sacl, sacl_def);
    }

    abs_sd.Control |= (SECURITY_DESCRIPTOR_CONTROL)(old_ctrl & SEC_SET_CONTROL_ALLOWED);

    DWORD need = GetSecurityDescriptorLength(&abs_sd);

    PSECURITY_DESCRIPTOR rel_sd =
        (PSECURITY_DESCRIPTOR)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, need);
    if (!rel_sd) {
        err = ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
    }

    if (!MakeSelfRelativeSD(&abs_sd, rel_sd, &need)) {
        LocalFree(rel_sd);
        err = ERROR_INVALID_SECURITY_DESCR;
        goto cleanup;
    }

    *pSizeNewSD = need;
    *pNewSD = rel_sd;
    err = ERROR_SUCCESS;

cleanup:
    if (alloc_dacl) {
        LocalFree(alloc_dacl);
    }

    if (alloc_sacl) {
        LocalFree(alloc_sacl);
    }

    return err;
}

/* --------------------------------------------------- SDDL parser */

static int sec_is_sddl_section(const WCHAR *p)
{
    if (!p[0] || p[1] != L':') {
        return 0;
    }

    return p[0] == L'O' || p[0] == L'G' || p[0] == L'D' || p[0] == L'S';
}

static int sec_parse_sddl_rights(const WCHAR *s, SIZE_T len, DWORD *out_mask)
{
    *out_mask = 0;

    if (len == 0) {
        return 1;
    }

    /* Hexadecimal literal 0x... */
    if (len >= 3 && s[0] == L'0' && (s[1] == L'x' || s[1] == L'X')) {
        if (len - 2 > 8) {
            return 0;
        }

        DWORD val = 0;
        for (SIZE_T i = 2; i < len; i++) {
            WCHAR c = s[i];
            DWORD d;

            if (c >= L'0' && c <= L'9') {
                d = (DWORD)(c - L'0');
            } else if (c >= L'a' && c <= L'f') {
                d = (DWORD)(c - L'a' + 10);
            } else if (c >= L'A' && c <= L'F') {
                d = (DWORD)(c - L'A' + 10);
            } else {
                return 0;
            }

            val = (val << 4) | d;
        }
        *out_mask = val;
        return 1;
    }

    /* Decimal literal */
    if (s[0] >= L'0' && s[0] <= L'9') {
        ULONGLONG val = 0;
        for (SIZE_T i = 0; i < len; i++) {
            if (s[i] < L'0' || s[i] > L'9') {
                return 0;
            }

            val = val * 10u + (ULONGLONG)(s[i] - L'0');
            if (val > 0xFFFFFFFFULL) {
                return 0;
            }
        }
        *out_mask = (DWORD)val;
        return 1;
    }

    /* Concatenation of 2-character SDDL right mnemonics */
    if ((len & 1u) != 0) {
        return 0;
    }

    static const struct {
        char code[2];
        DWORD mask;
    } k_rights[] = {
        {{'G', 'A'}, GENERIC_ALL},
        {{'G', 'R'}, GENERIC_READ},
        {{'G', 'W'}, GENERIC_WRITE},
        {{'G', 'X'}, GENERIC_EXECUTE},
        {{'R', 'C'}, READ_CONTROL},
        {{'S', 'D'}, DELETE},
        {{'W', 'D'}, WRITE_DAC},
        {{'W', 'O'}, WRITE_OWNER},
        {{'F', 'A'}, FILE_ALL_ACCESS},
        {{'F', 'R'}, FILE_GENERIC_READ},
        {{'F', 'W'}, FILE_GENERIC_WRITE},
        {{'F', 'X'}, FILE_GENERIC_EXECUTE},
        {{'K', 'A'}, KEY_ALL_ACCESS},
        {{'K', 'R'}, KEY_READ},
        {{'K', 'W'}, KEY_WRITE},
        {{'K', 'X'}, KEY_EXECUTE},
        {{'C', 'C'}, 0x00000001u},
        {{'D', 'C'}, 0x00000002u},
        {{'L', 'C'}, 0x00000004u},
        {{'S', 'W'}, 0x00000008u},
        {{'R', 'P'}, 0x00000010u},
        {{'W', 'P'}, 0x00000020u},
        {{'D', 'T'}, 0x00000040u},
        {{'L', 'O'}, 0x00000080u},
        {{'C', 'R'}, 0x00000100u},
        {{'N', 'W'}, SYSTEM_MANDATORY_LABEL_NO_WRITE_UP},
        {{'N', 'R'}, SYSTEM_MANDATORY_LABEL_NO_READ_UP},
        {{'N', 'X'}, SYSTEM_MANDATORY_LABEL_NO_EXECUTE_UP},
    };

    DWORD mask = 0;
    for (SIZE_T i = 0; i < len; i += 2) {
        int found = 0;
        for (SIZE_T k = 0; k < sizeof(k_rights) / sizeof(k_rights[0]); k++) {
            if (s[i] == (WCHAR)(BYTE)k_rights[k].code[0] &&
                s[i + 1] == (WCHAR)(BYTE)k_rights[k].code[1]) {
                mask |= k_rights[k].mask;
                found = 1;
                break;
            }
        }

        if (!found) {
            return 0;
        }
    }
    *out_mask = mask;
    return 1;
}

static int sec_parse_sddl_ace_flags(const WCHAR *s, SIZE_T len, BYTE *out_flags)
{
    *out_flags = 0;

    if ((len & 1u) != 0) {
        return 0;
    }

    BYTE flags = 0;
    for (SIZE_T i = 0; i < len; i += 2) {
        WCHAR a = s[i], b = s[i + 1];
        if (a == L'C' && b == L'I') {
            flags |= CONTAINER_INHERIT_ACE;
        } else if (a == L'O' && b == L'I') {
            flags |= OBJECT_INHERIT_ACE;
        } else if (a == L'N' && b == L'P') {
            flags |= NO_PROPAGATE_INHERIT_ACE;
        } else if (a == L'I' && b == L'O') {
            flags |= INHERIT_ONLY_ACE;
        } else if (a == L'I' && b == L'D') {
            flags |= INHERITED_ACE;
        } else if (a == L'S' && b == L'A') {
            flags |= SUCCESSFUL_ACCESS_ACE_FLAG;
        } else if (a == L'F' && b == L'A') {
            flags |= FAILED_ACCESS_ACE_FLAG;
        } else {
            return 0;
        }
    }
    *out_flags = flags;
    return 1;
}

static DWORD sec_parse_sddl_acl(const WCHAR **pp, int is_sacl,
                                SECURITY_DESCRIPTOR_CONTROL *ctrl_out, PACL *acl_out)
{
    const WCHAR *p = *pp;
    *acl_out = NULL;

    /* Check for NO_ACCESS_CONTROL (NULL DACL/SACL). */
    static const char k_no_ac[] = "NO_ACCESS_CONTROL";
    SIZE_T nac_len = sizeof(k_no_ac) - 1;
    SIZE_T k = 0;
    while (k < nac_len && p[k] == (WCHAR)(BYTE)k_no_ac[k]) {
        k++;
    }

    if (k == nac_len && (!p[nac_len] || sec_is_sddl_section(p + nac_len))) {
        *pp = p + nac_len;
        return ERROR_SUCCESS;
    }

    /* Optional ACL control flags: P, AR, AI. */
    while (*p && *p != L'(' && !sec_is_sddl_section(p)) {
        if (p[0] == L'A' && p[1] == L'R') {
            *ctrl_out |= is_sacl ? SE_SACL_AUTO_INHERIT_REQ : SE_DACL_AUTO_INHERIT_REQ;
            p += 2;
        } else if (p[0] == L'A' && p[1] == L'I') {
            *ctrl_out |= is_sacl ? SE_SACL_AUTO_INHERITED : SE_DACL_AUTO_INHERITED;
            p += 2;
        } else if (p[0] == L'P') {
            *ctrl_out |= is_sacl ? SE_SACL_PROTECTED : SE_DACL_PROTECTED;
            p += 1;
        } else {
            return ERROR_INVALID_ACL;
        }
    }

    /* Count ACEs first to size temporary array. */
    ULONG ace_cap = 0;
    const WCHAR *scan = p;
    while (*scan == L'(') {
        scan++;
        while (*scan && *scan != L')') {
            scan++;
        }

        if (*scan != L')') {
            return ERROR_INVALID_ACL;
        }

        scan++;
        ace_cap++;
    }

    if (*scan && !sec_is_sddl_section(scan)) {
        return ERROR_INVALID_ACL;
    }

    SEC_ACE_ITEM *aces = NULL;

    if (ace_cap > 0) {
        aces = (SEC_ACE_ITEM *)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT,
                                          (SIZE_T)ace_cap * sizeof(SEC_ACE_ITEM));
        if (!aces) {
            return ERROR_NOT_ENOUGH_MEMORY;
        }
    }

    DWORD err = ERROR_SUCCESS;
    ULONG naces = 0;
    DWORD acl_bytes = (DWORD)sizeof(ACL);

    while (*p == L'(') {
        p++;
        const WCHAR *start = p;
        const WCHAR *fields[6];
        SIZE_T flens[6];
        int fidx = 0;
        fields[0] = start;
        while (*p && *p != L')') {
            if (*p == L';') {
                if (fidx >= 5) {
                    err = ERROR_INVALID_ACL;
                    goto fail;
                }

                flens[fidx] = (SIZE_T)(p - fields[fidx]);
                fidx++;
                fields[fidx] = p + 1;
            }

            p++;
        }

        if (*p != L')' || fidx != 5) {
            err = ERROR_INVALID_ACL;
            goto fail;
        }

        flens[5] = (SIZE_T)(p - fields[5]);
        p++;

        /* Field 0: ACE type */
        BYTE ace_type;

        if (sec_eq_n_w(fields[0], flens[0], "A")) {
            ace_type = ACCESS_ALLOWED_ACE_TYPE;
        } else if (sec_eq_n_w(fields[0], flens[0], "D")) {
            ace_type = ACCESS_DENIED_ACE_TYPE;
        } else if (sec_eq_n_w(fields[0], flens[0], "AU")) {
            ace_type = SYSTEM_AUDIT_ACE_TYPE;
        } else if (sec_eq_n_w(fields[0], flens[0], "AL")) {
            ace_type = SYSTEM_ALARM_ACE_TYPE;
        } else if (sec_eq_n_w(fields[0], flens[0], "ML")) {
            ace_type = SYSTEM_MANDATORY_LABEL_ACE_TYPE;
        } else {
            err = ERROR_INVALID_ACL;
            goto fail;
        }

        /* Field 1: ACE flags */
        BYTE ace_flags = 0;
        if (!sec_parse_sddl_ace_flags(fields[1], flens[1], &ace_flags)) {
            err = ERROR_INVALID_ACL;
            goto fail;
        }

        /* Field 2: Rights */
        DWORD mask = 0;
        if (!sec_parse_sddl_rights(fields[2], flens[2], &mask)) {
            err = ERROR_INVALID_ACL;
            goto fail;
        }

        /* Fields 3 and 4: object GUIDs must be empty for non-object ACE types. */
        if (flens[3] != 0 || flens[4] != 0) {
            err = ERROR_INVALID_ACL;
            goto fail;
        }

        /* Field 5: Account SID */
        SEC_ACE_ITEM *it = &aces[naces++];
        if (!sec_parse_sddl_sid(fields[5], flens[5], it->sid, &it->sid_len)) {
            err = ERROR_INVALID_ACL;
            goto fail;
        }

        it->type = ace_type;
        it->flags = ace_flags;
        it->mask = mask;

        DWORD ace_sz = (DWORD)offsetof(ACCESS_ALLOWED_ACE, SidStart) + it->sid_len;
        if (acl_bytes + ace_sz > SEC_MAX_ACL_SIZE) {
            err = ERROR_INVALID_ACL;
            goto fail;
        }

        acl_bytes += ace_sz;
    }

    PACL acl = (PACL)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, acl_bytes);
    if (!acl) {
        err = ERROR_NOT_ENOUGH_MEMORY;
        goto fail;
    }

    InitializeAcl(acl, acl_bytes, ACL_REVISION);
    for (ULONG i = 0; i < naces; i++) {
        DWORD allowed =
            (aces[i].type == SYSTEM_AUDIT_ACE_TYPE || aces[i].type == SYSTEM_ALARM_ACE_TYPE)
                ? SEC_AUDIT_FLAGS_MASK
                : VALID_INHERIT_FLAGS;
        if (!sec_add_std_ace(acl, aces[i].type, ACL_REVISION, aces[i].flags, aces[i].mask,
                             aces[i].sid, allowed)) {
            LocalFree(acl);
            err = ERROR_INVALID_ACL;
            goto fail;
        }
    }

    if (aces) {
        LocalFree(aces);
    }

    *acl_out = acl;
    *pp = p;
    return ERROR_SUCCESS;

fail:
    if (aces) {
        LocalFree(aces);
    }

    return err;
}

BOOL WINAPI ConvertStringSecurityDescriptorToSecurityDescriptorW(
    LPCWSTR StringSecurityDescriptor, DWORD StringSDRevision,
    PSECURITY_DESCRIPTOR *SecurityDescriptor, PULONG SecurityDescriptorSize)
{
    if (SecurityDescriptorSize) {
        *SecurityDescriptorSize = 0;
    }

    if (SecurityDescriptor) {
        *SecurityDescriptor = NULL;
    }

    if (!StringSecurityDescriptor || !SecurityDescriptor) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (StringSDRevision != SDDL_REVISION_1) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (!StringSecurityDescriptor[0]) {
        sec_set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    BYTE owner_buf[SEC_MAX_SID_SIZE], group_buf[SEC_MAX_SID_SIZE];
    int has_owner = 0, has_group = 0, has_dacl = 0, has_sacl = 0;
    PACL dacl = NULL, sacl = NULL;
    SECURITY_DESCRIPTOR_CONTROL extra_ctrl = 0;
    DWORD err = ERROR_SUCCESS;

    const WCHAR *p = StringSecurityDescriptor;
    while (*p) {
        if (!sec_is_sddl_section(p)) {
            err = ERROR_INVALID_PARAMETER;
            goto fail;
        }

        WCHAR sec = p[0];
        p += 2;

        if (sec == L'O' || sec == L'G') {
            if ((sec == L'O' && has_owner) || (sec == L'G' && has_group)) {
                err = ERROR_INVALID_PARAMETER;
                goto fail;
            }

            const WCHAR *tok = p;
            while (*p && !sec_is_sddl_section(p)) {
                p++;
            }
            SIZE_T tlen = (SIZE_T)(p - tok);

            BYTE *dst = (sec == L'O') ? owner_buf : group_buf;
            if (!sec_parse_sddl_sid(tok, tlen, dst, NULL)) {
                err = ERROR_INVALID_PARAMETER;
                goto fail;
            }

            if (sec == L'O') {
                has_owner = 1;
            } else {
                has_group = 1;
            }
        } else if (sec == L'D') {
            if (has_dacl) {
                err = ERROR_INVALID_PARAMETER;
                goto fail;
            }

            err = sec_parse_sddl_acl(&p, 0, &extra_ctrl, &dacl);
            if (err != ERROR_SUCCESS) {
                goto fail;
            }

            has_dacl = 1;
        } else if (sec == L'S') {
            if (has_sacl) {
                err = ERROR_INVALID_PARAMETER;
                goto fail;
            }

            err = sec_parse_sddl_acl(&p, 1, &extra_ctrl, &sacl);
            if (err != ERROR_SUCCESS) {
                goto fail;
            }

            has_sacl = 1;
        }
    }

    SECURITY_DESCRIPTOR abs_sd;
    InitializeSecurityDescriptor(&abs_sd, SECURITY_DESCRIPTOR_REVISION);

    if (has_owner) {
        SetSecurityDescriptorOwner(&abs_sd, (PSID)owner_buf, FALSE);
    }

    if (has_group) {
        SetSecurityDescriptorGroup(&abs_sd, (PSID)group_buf, FALSE);
    }

    if (has_dacl) {
        SetSecurityDescriptorDacl(&abs_sd, TRUE, dacl, FALSE);
    }

    if (has_sacl) {
        SetSecurityDescriptorSacl(&abs_sd, TRUE, sacl, FALSE);
    }

    abs_sd.Control |= extra_ctrl;

    DWORD need = GetSecurityDescriptorLength(&abs_sd);

    PSECURITY_DESCRIPTOR rel_sd =
        (PSECURITY_DESCRIPTOR)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, need);
    if (!rel_sd) {
        err = ERROR_NOT_ENOUGH_MEMORY;
        goto fail;
    }

    if (!MakeSelfRelativeSD(&abs_sd, rel_sd, &need)) {
        LocalFree(rel_sd);
        err = ERROR_INVALID_SECURITY_DESCR;
        goto fail;
    }

    if (dacl) {
        LocalFree(dacl);
    }

    if (sacl) {
        LocalFree(sacl);
    }

    *SecurityDescriptor = rel_sd;

    if (SecurityDescriptorSize) {
        *SecurityDescriptorSize = need;
    }

    return TRUE;

fail:
    if (dacl) {
        LocalFree(dacl);
    }

    if (sacl) {
        LocalFree(sacl);
    }

    sec_set_err(err);
    return FALSE;
}
