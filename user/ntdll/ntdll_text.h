/* ntdll_text.h -- Architecture-independent WinINet/shlwapi constants and text
 * helpers shared by 64-bit ntdll.dll and 32-bit SysWOW64/ntdll.dll.
 *
 * The headers of shlwapi.dll and wininet.dll are omitted so these functions
 * are not declared as dllimport entries.
 */
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#pragma warning(disable : 4273)

void *memset(void *dest, int value, size_t byte_count);
VOID WINAPI SetLastError(DWORD dwErrCode);

enum {
    HEX_NIBBLE_SHIFT = 4,
    HEX_RADIX_OFFSET = 10,
    PERCENT_HEX_DIGITS = 2,
    URL_SCHEME_SLASHES_LENGTH = 2,
};

/* WinINet constants (matching wininet.h). */
enum {
    INTERNET_SCHEME_UNKNOWN = -1,
    INTERNET_SCHEME_FTP = 1,
    INTERNET_SCHEME_HTTP = 3,
    INTERNET_SCHEME_HTTPS = 4,
    INTERNET_SCHEME_FILE = 5,
    INTERNET_DEFAULT_FTP_PORT = 21,
    INTERNET_DEFAULT_HTTP_PORT = 80,
    INTERNET_DEFAULT_HTTPS_PORT = 443,
    ICU_DECODE = 0x10000000u,
    ICU_ESCAPE = 0x80000000u,
    ERROR_INTERNET_UNRECOGNIZED_SCHEME = 12006u,
};

static __forceinline WCHAR nt_read_char(const void *text, SIZE_T index, int wide)
{
    return wide ? ((const WCHAR *)text)[index] : (WCHAR)((const BYTE *)text)[index];
}

static __forceinline void nt_write_char(void *text, SIZE_T index, int wide, WCHAR value)
{
    if (wide) {
        ((WCHAR *)text)[index] = value;
    } else {
        ((BYTE *)text)[index] = (BYTE)value;
    }
}

static inline int nt_is_ascii_letter(WCHAR character)
{
    return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z');
}

static inline INT64 nt_text_length(const void *text, int wide, INT64 max_chars)
{
    for (INT64 i = 0; i <= max_chars; i++) {
        if (nt_read_char(text, (SIZE_T)i, wide) == 0) {
            return i;
        }
    }

    return -1;
}

static inline SIZE_T nt_find_file_name_offset(const void *path, SIZE_T path_length, int wide)
{
    SIZE_T best = 0;

    for (SIZE_T i = 0; i < path_length; i++) {
        WCHAR character = nt_read_char(path, i, wide);
        if ((character == '\\' || character == '/' || character == ':') && i + 1u < path_length) {
            best = i + 1u;
        }
    }

    return best;
}

static inline int nt_hex_digit_value(WCHAR character)
{
    if (character >= '0' && character <= '9') {
        return (int)(character - '0');
    }

    if (character >= 'a' && character <= 'f') {
        return (int)(character - 'a') + HEX_RADIX_OFFSET;
    }

    if (character >= 'A' && character <= 'F') {
        return (int)(character - 'A') + HEX_RADIX_OFFSET;
    }

    return -1;
}

static inline int nt_equals_ascii_ignore_case(const void *text, SIZE_T start, SIZE_T length,
                                              int wide, const char *literal)
{
    for (SIZE_T i = 0; i < length; i++) {
        if (!literal[i]) {
            return 0;
        }

        WCHAR character = nt_read_char(text, start + i, wide);
        if (character >= 'A' && character <= 'Z') {
            character = (WCHAR)(character + ('a' - 'A'));
        }

        if (character != (WCHAR)(BYTE)literal[i]) {
            return 0;
        }
    }

    return literal[length] == '\0';
}

static inline void nt_decode_percent(const void *text, SIZE_T *index_io, SIZE_T limit, int wide,
                                     WCHAR *character_io)
{
    SIZE_T index = *index_io;

    if (*character_io != '%' || index + PERCENT_HEX_DIGITS >= limit) {
        return;
    }

    int high = nt_hex_digit_value(nt_read_char(text, index + 1u, wide));
    int low = nt_hex_digit_value(nt_read_char(text, index + PERCENT_HEX_DIGITS, wide));

    if (high >= 0 && low >= 0) {
        *character_io = (WCHAR)((high << HEX_NIBBLE_SHIFT) | low);
        *index_io = index + PERCENT_HEX_DIGITS;
    }
}
