/* ntdll_compat.c -- Pure ring-3 Win32 helpers exported from both 64-bit
 * ntdll.dll and 32-bit SysWOW64/ntdll.dll for shlwapi.dll (paths and HLS
 * color math), user32.dll (IsCharLower), dbghelp.dll (ImageNtHeader), and
 * wininet.dll (InternetCrackUrlA/W).
 *
 * All routines operate solely on caller memory with no kernel state.
 *
 * Known gaps:
 *   - IsCharLowerW classifies ASCII lowercase letters, U+00DF, and U+00E0..U+00FE
 *     (excluding U+00F7); U+00B5, U+00FF, and scripts above U+00FF are not covered.
 *     IsCharLowerA also classifies Windows-1252 lowercase letters 0x9A, 0x9C, and 0x9E.
 */
#include "ntdll_text.h"

enum {
    HLS_MAX = 240,
    HLS_ONE_SIXTH = 40,
    HLS_ONE_THIRD = 80,
    HLS_HALF = 120,
    HLS_TWO_THIRDS = 160,
    HLS_UNDEFINED = 160,
    RGB_MAX = 255,
    LUMA_SCALE_DENOMINATOR = 1000,
    BYTE_MASK = 0xFFu,
    GREEN_SHIFT = 8,
    BLUE_SHIFT = 16,
    ASCII_LOWER_MIN = 'a',
    ASCII_LOWER_MAX = 'z',
    CP1252_S_CARON = 0x009Au,
    CP1252_OE_LIGATURE = 0x009Cu,
    CP1252_Z_CARON = 0x009Eu,
    LATIN1_SHARP_S = 0x00DFu,
    LATIN1_LOWER_MIN = 0x00E0u,
    LATIN1_DIVIDE = 0x00F7u,
    LATIN1_LOWER_MAX = 0x00FEu,
    PORT_MAX = 65535,
    DECIMAL_BASE = 10,
    TEXT_MAX_SCAN_LENGTH = 0x100000,
    PATH_COMPACT_ELLIPSIS_LENGTH = 3,
    PATH_COMPACT_DIR_ELLIPSIS_LENGTH = 7,
    URL_FILE_SCHEME_LENGTH = 5,
    URL_LOCALHOST_SLASH_LENGTH = 10,
    URL_UNC_PREFIX_LENGTH = 2,
    PATH_DEVICE_MARKER_INDEX = 2,
    PATH_DEVICE_SEPARATOR_INDEX = 3,
    PATH_UNC_DEVICE_PREFIX_LENGTH = 4,
    PATH_UNC_TAG_LENGTH = 4,
};

typedef struct PetraUrlComponents {
    DWORD struct_size;
    void *scheme;
    DWORD scheme_length;
    int scheme_id;
    void *host_name;
    DWORD host_name_length;
    WORD port;
    void *user_name;
    DWORD user_name_length;
    void *password;
    DWORD password_length;
    void *url_path;
    DWORD url_path_length;
    void *extra_info;
    DWORD extra_info_length;
} PetraUrlComponents;

#ifdef _WIN64
typedef char check_url_components_size[sizeof(PetraUrlComponents) == 104 ? 1 : -1];
#else
typedef char check_url_components_size[sizeof(PetraUrlComponents) == 60 ? 1 : -1];
#endif

/* ------------------------------------------- shlwapi.dll: path helpers */

static BOOL path_is_network_path_common(const void *path, int wide)
{
    if (!path) {
        return FALSE;
    }

    WCHAR first = nt_read_char(path, 0, wide);
    WCHAR second = nt_read_char(path, 1, wide);

    if (first != '\\' || second != '\\') {
        return FALSE;
    }

    WCHAR third = nt_read_char(path, PATH_DEVICE_MARKER_INDEX, wide);
    WCHAR fourth = nt_read_char(path, PATH_DEVICE_SEPARATOR_INDEX, wide);

    if ((third == '?' || third == '.') && fourth == '\\') {
        if (third == '?' && nt_equals_ascii_ignore_case(path, PATH_UNC_DEVICE_PREFIX_LENGTH,
                                                        PATH_UNC_TAG_LENGTH, wide, "unc\\")) {
            return TRUE;
        }

        return FALSE;
    }

    return TRUE;
}

BOOL WINAPI PathIsNetworkPathA(LPCSTR path) { return path_is_network_path_common(path, 0); }

BOOL WINAPI PathIsNetworkPathW(LPCWSTR path) { return path_is_network_path_common(path, 1); }

static void path_strip_path_common(void *path, int wide)
{
    if (!path) {
        return;
    }

    INT64 path_length = nt_text_length(path, wide, TEXT_MAX_SCAN_LENGTH);
    if (path_length < 0) {
        return;
    }

    SIZE_T file_offset = nt_find_file_name_offset(path, (SIZE_T)path_length, wide);
    if (file_offset == 0u) {
        return;
    }

    for (SIZE_T i = 0; i <= (SIZE_T)path_length - file_offset; i++) {
        nt_write_char(path, i, wide, nt_read_char(path, file_offset + i, wide));
    }
}

VOID WINAPI PathStripPathA(LPSTR path) { path_strip_path_common(path, 0); }

VOID WINAPI PathStripPathW(LPWSTR path) { path_strip_path_common(path, 1); }

static void path_write_ellipsis(void *output, UINT *pos_io, int wide)
{
    for (UINT i = 0; i < (UINT)PATH_COMPACT_ELLIPSIS_LENGTH; i++) {
        nt_write_char(output, *pos_io, wide, '.');
        (*pos_io)++;
    }
}

static void path_write_range(void *output, UINT *pos_io, const void *source, SIZE_T start,
                             UINT count, int wide)
{
    for (UINT i = 0; i < count; i++) {
        nt_write_char(output, *pos_io, wide, nt_read_char(source, start + i, wide));
        (*pos_io)++;
    }
}

static void path_compact_long_filename(void *output, const void *source, SIZE_T name_offset,
                                       int has_separator, WCHAR separator, UINT visible_limit,
                                       int wide)
{
    UINT output_position = 0;

    if (has_separator && visible_limit >= (UINT)PATH_COMPACT_DIR_ELLIPSIS_LENGTH) {
        path_write_ellipsis(output, &output_position, wide);
        nt_write_char(output, output_position, wide, separator);
        output_position++;

        UINT keep_chars = visible_limit - (UINT)PATH_COMPACT_DIR_ELLIPSIS_LENGTH;
        path_write_range(output, &output_position, source, name_offset, keep_chars, wide);
        path_write_ellipsis(output, &output_position, wide);
        nt_write_char(output, output_position, wide, 0);
        return;
    }

    UINT keep_chars = visible_limit - (UINT)PATH_COMPACT_ELLIPSIS_LENGTH;
    path_write_range(output, &output_position, source, name_offset, keep_chars, wide);
    path_write_ellipsis(output, &output_position, wide);
    nt_write_char(output, output_position, wide, 0);
}

static void path_compact_with_ellipsis(void *output, const void *source, SIZE_T source_length,
                                       UINT visible_limit, int wide)
{
    SIZE_T name_offset = nt_find_file_name_offset(source, source_length, wide);
    SIZE_T tail_offset = name_offset;
    int has_separator = 0;
    WCHAR separator = '\\';

    if (tail_offset > 0u) {
        WCHAR prev_char = nt_read_char(source, tail_offset - 1u, wide);
        if (prev_char == '\\' || prev_char == '/') {
            has_separator = 1;
            separator = prev_char;
            tail_offset--;
        }
    }

    UINT tail_length = (UINT)(source_length - tail_offset);
    UINT budget = visible_limit - (UINT)PATH_COMPACT_ELLIPSIS_LENGTH;

    if (tail_length > budget) {
        path_compact_long_filename(output, source, name_offset, has_separator, separator,
                                   visible_limit, wide);
        return;
    }

    UINT prefix_length = budget - tail_length;
    UINT output_position = 0;

    path_write_range(output, &output_position, source, 0, prefix_length, wide);
    path_write_ellipsis(output, &output_position, wide);
    path_write_range(output, &output_position, source, tail_offset, tail_length, wide);
    nt_write_char(output, output_position, wide, 0);
}

static BOOL path_compact_path_ex_common(void *output, const void *source, UINT max_chars,
                                        DWORD flags, int wide)
{
    (void)flags;

    if (!output || !source || max_chars == 0u) {
        return FALSE;
    }

    INT64 source_length = nt_text_length(source, wide, TEXT_MAX_SCAN_LENGTH);
    if (source_length < 0) {
        return FALSE;
    }

    UINT visible_limit = max_chars - 1u;

    if ((SIZE_T)source_length <= (SIZE_T)visible_limit) {
        for (INT64 i = 0; i <= source_length; i++) {
            nt_write_char(output, (SIZE_T)i, wide, nt_read_char(source, (SIZE_T)i, wide));
        }

        return TRUE;
    }

    if (visible_limit <= (UINT)PATH_COMPACT_ELLIPSIS_LENGTH) {
        for (UINT i = 0; i < visible_limit; i++) {
            nt_write_char(output, i, wide, '.');
        }

        nt_write_char(output, visible_limit, wide, 0);
        return TRUE;
    }

    path_compact_with_ellipsis(output, source, (SIZE_T)source_length, visible_limit, wide);
    return TRUE;
}

BOOL WINAPI PathCompactPathExA(LPSTR output, LPCSTR source, UINT max_chars, DWORD flags)
{
    return path_compact_path_ex_common(output, source, max_chars, flags, 0);
}

BOOL WINAPI PathCompactPathExW(LPWSTR output, LPCWSTR source, UINT max_chars, DWORD flags)
{
    return path_compact_path_ex_common(output, source, max_chars, flags, 1);
}

static int path_is_drive_prefix(const void *url, SIZE_T cursor, SIZE_T url_length, int wide)
{
    if (cursor + 1u >= url_length) {
        return 0;
    }

    WCHAR second = nt_read_char(url, cursor + 1u, wide);
    return nt_is_ascii_letter(nt_read_char(url, cursor, wide)) && (second == ':' || second == '|');
}

static int path_parse_file_url_prefix(const void *url, SIZE_T url_length, int wide,
                                      SIZE_T *cursor_out, int *is_unc_out)
{
    if (url_length < URL_FILE_SCHEME_LENGTH ||
        !nt_equals_ascii_ignore_case(url, 0, URL_FILE_SCHEME_LENGTH, wide, "file:")) {
        return 0;
    }

    SIZE_T cursor = URL_FILE_SCHEME_LENGTH;
    int is_unc = 0;

    if (cursor + 1u < url_length && nt_read_char(url, cursor, wide) == '/' &&
        nt_read_char(url, cursor + 1u, wide) == '/') {
        cursor += URL_SCHEME_SLASHES_LENGTH;

        if (cursor + 1u < url_length && nt_read_char(url, cursor, wide) == '/' &&
            nt_read_char(url, cursor + 1u, wide) == '/') {
            cursor += URL_SCHEME_SLASHES_LENGTH;
            is_unc = !path_is_drive_prefix(url, cursor, url_length, wide);
        } else if (cursor < url_length && nt_read_char(url, cursor, wide) == '/') {
            cursor++;
        } else if (cursor + URL_LOCALHOST_SLASH_LENGTH <= url_length &&
                   nt_equals_ascii_ignore_case(url, cursor, URL_LOCALHOST_SLASH_LENGTH, wide,
                                               "localhost/")) {
            cursor += URL_LOCALHOST_SLASH_LENGTH;
        } else if (path_is_drive_prefix(url, cursor, url_length, wide)) {
            is_unc = 0;
        } else {
            is_unc = 1;
        }
    }

    *cursor_out = cursor;
    *is_unc_out = is_unc;
    return 1;
}

static LONG path_create_from_url_common(const void *url, void *path_out, DWORD *path_chars_io,
                                        DWORD flags, int wide)
{
    (void)flags;

    if (!url || !path_out || !path_chars_io || *path_chars_io == 0u) {
        return (LONG)E_INVALIDARG;
    }

    INT64 url_length_signed = nt_text_length(url, wide, TEXT_MAX_SCAN_LENGTH);
    SIZE_T cursor = 0;
    int is_unc = 0;

    if (url_length_signed < 0 ||
        !path_parse_file_url_prefix(url, (SIZE_T)url_length_signed, wide, &cursor, &is_unc)) {
        return (LONG)E_INVALIDARG;
    }

    SIZE_T url_length = (SIZE_T)url_length_signed;
    DWORD capacity = *path_chars_io;
    DWORD written = 0;
    int overflow = 0;

    if (is_unc) {
        if (written + URL_UNC_PREFIX_LENGTH < capacity) {
            nt_write_char(path_out, 0, wide, '\\');
            nt_write_char(path_out, 1, wide, '\\');
        } else {
            overflow = 1;
        }

        written += URL_UNC_PREFIX_LENGTH;
    }

    int has_drive_pipe = !is_unc && path_is_drive_prefix(url, cursor, url_length, wide) &&
                         nt_read_char(url, cursor + 1u, wide) == '|';

    for (SIZE_T i = cursor; i < url_length; i++) {
        WCHAR current = nt_read_char(url, i, wide);
        nt_decode_percent(url, &i, url_length, wide, &current);

        if (has_drive_pipe && i == cursor + 1u && current == '|') {
            current = ':';
        }

        if (current == '/') {
            current = '\\';
        }

        if (!overflow && written + 1u < capacity) {
            nt_write_char(path_out, written, wide, current);
        } else {
            overflow = 1;
        }

        written++;
    }

    if (overflow || written >= capacity) {
        *path_chars_io = written + 1u;
        return (LONG)E_POINTER;
    }

    nt_write_char(path_out, written, wide, 0);
    *path_chars_io = written;
    return (LONG)S_OK;
}

LONG WINAPI PathCreateFromUrlA(LPCSTR url, LPSTR path_out, DWORD *path_chars_io, DWORD flags)
{
    return path_create_from_url_common(url, path_out, path_chars_io, flags, 0);
}

LONG WINAPI PathCreateFromUrlW(LPCWSTR url, LPWSTR path_out, DWORD *path_chars_io, DWORD flags)
{
    return path_create_from_url_common(url, path_out, path_chars_io, flags, 1);
}

/* ------------------------------------------- shlwapi.dll: HLS color math */

static int hls_hue_to_rgb(int low_bound, int high_bound, int hue)
{
    if (hue < 0) {
        hue += HLS_MAX;
    }

    if (hue > HLS_MAX) {
        hue -= HLS_MAX;
    }

    if (hue < HLS_ONE_SIXTH) {
        return low_bound + (((high_bound - low_bound) * hue + HLS_ONE_SIXTH / 2) / HLS_ONE_SIXTH);
    }

    if (hue < HLS_HALF) {
        return high_bound;
    }

    if (hue < HLS_TWO_THIRDS) {
        return low_bound +
               (((high_bound - low_bound) * (HLS_TWO_THIRDS - hue) + HLS_ONE_SIXTH / 2) /
                HLS_ONE_SIXTH);
    }

    return low_bound;
}

static BYTE clamp_channel(int value)
{
    if (value < 0) {
        return 0;
    }

    if (value > RGB_MAX) {
        return (BYTE)RGB_MAX;
    }

    return (BYTE)value;
}

static void rgb_channel_bounds(int red, int green, int blue, int *min_out, int *max_out)
{
    int max_channel = red;
    if (green > max_channel) {
        max_channel = green;
    }

    if (blue > max_channel) {
        max_channel = blue;
    }

    int min_channel = red;
    if (green < min_channel) {
        min_channel = green;
    }

    if (blue < min_channel) {
        min_channel = blue;
    }

    *min_out = min_channel;
    *max_out = max_channel;
}

static int hls_saturation_from_range(int sum, int delta, int luminance)
{
    if (luminance <= HLS_HALF) {
        return ((delta * HLS_MAX) + (sum / 2)) / sum;
    }

    int inverse_sum = 2 * RGB_MAX - sum;
    return ((delta * HLS_MAX) + (inverse_sum / 2)) / inverse_sum;
}

static int hls_hue_from_rgb(int red, int green, int blue, int max_channel, int delta)
{
    int red_delta = (((max_channel - red) * HLS_ONE_SIXTH) + (delta / 2)) / delta;
    int green_delta = (((max_channel - green) * HLS_ONE_SIXTH) + (delta / 2)) / delta;
    int blue_delta = (((max_channel - blue) * HLS_ONE_SIXTH) + (delta / 2)) / delta;
    int hue = 0;

    if (red == max_channel) {
        hue = blue_delta - green_delta;
    } else if (green == max_channel) {
        hue = HLS_ONE_THIRD + red_delta - blue_delta;
    } else {
        hue = HLS_TWO_THIRDS + green_delta - red_delta;
    }

    if (hue < 0) {
        hue += HLS_MAX;
    }

    if (hue > HLS_MAX) {
        hue -= HLS_MAX;
    }

    return hue;
}

VOID WINAPI ColorRGBToHLS(COLORREF color_rgb, WORD *hue_out, WORD *luminance_out,
                          WORD *saturation_out)
{
    int red = (int)(color_rgb & BYTE_MASK);
    int green = (int)((color_rgb >> GREEN_SHIFT) & BYTE_MASK);
    int blue = (int)((color_rgb >> BLUE_SHIFT) & BYTE_MASK);

    int min_channel = 0;
    int max_channel = 0;
    rgb_channel_bounds(red, green, blue, &min_channel, &max_channel);

    int sum = max_channel + min_channel;
    int delta = max_channel - min_channel;
    int luminance = ((sum * HLS_MAX) + RGB_MAX) / (2 * RGB_MAX);
    int saturation = 0;
    int hue = HLS_UNDEFINED;

    if (delta != 0) {
        saturation = hls_saturation_from_range(sum, delta, luminance);
        hue = hls_hue_from_rgb(red, green, blue, max_channel, delta);
    }

    if (hue_out) {
        *hue_out = (WORD)hue;
    }

    if (luminance_out) {
        *luminance_out = (WORD)luminance;
    }

    if (saturation_out) {
        *saturation_out = (WORD)saturation;
    }
}

COLORREF WINAPI ColorHLSToRGB(WORD hue, WORD luminance, WORD saturation)
{
    int luminance_value = (int)luminance;
    int saturation_value = (int)saturation;

    if (saturation_value == 0) {
        BYTE gray = clamp_channel((luminance_value * RGB_MAX + HLS_HALF) / HLS_MAX);
        return (COLORREF)gray | ((COLORREF)gray << GREEN_SHIFT) | ((COLORREF)gray << BLUE_SHIFT);
    }

    int high_bound = 0;

    if (luminance_value <= HLS_HALF) {
        high_bound = (luminance_value * (HLS_MAX + saturation_value) + HLS_HALF) / HLS_MAX;
    } else {
        high_bound = luminance_value + saturation_value -
                     ((luminance_value * saturation_value + HLS_HALF) / HLS_MAX);
    }

    int low_bound = 2 * luminance_value - high_bound;
    int red_scaled = hls_hue_to_rgb(low_bound, high_bound, (int)hue + HLS_ONE_THIRD);
    int green_scaled = hls_hue_to_rgb(low_bound, high_bound, (int)hue);
    int blue_scaled = hls_hue_to_rgb(low_bound, high_bound, (int)hue - HLS_ONE_THIRD);

    BYTE red = clamp_channel((red_scaled * RGB_MAX + HLS_HALF) / HLS_MAX);
    BYTE green = clamp_channel((green_scaled * RGB_MAX + HLS_HALF) / HLS_MAX);
    BYTE blue = clamp_channel((blue_scaled * RGB_MAX + HLS_HALF) / HLS_MAX);

    return (COLORREF)red | ((COLORREF)green << GREEN_SHIFT) | ((COLORREF)blue << BLUE_SHIFT);
}

COLORREF WINAPI ColorAdjustLuma(COLORREF color_rgb, int delta_tenths, BOOL scale)
{
    if (delta_tenths == 0) {
        return color_rgb;
    }

    WORD hue = 0;
    WORD luminance = 0;
    WORD saturation = 0;
    ColorRGBToHLS(color_rgb, &hue, &luminance, &saturation);

    int adjusted = (int)luminance;

    if (scale) {
        if (delta_tenths > 0) {
            adjusted = ((int)luminance * (LUMA_SCALE_DENOMINATOR - delta_tenths) +
                        HLS_MAX * delta_tenths) /
                       LUMA_SCALE_DENOMINATOR;
        } else {
            adjusted =
                ((int)luminance * (LUMA_SCALE_DENOMINATOR + delta_tenths)) / LUMA_SCALE_DENOMINATOR;
        }
    } else {
        adjusted = (int)luminance + (delta_tenths * HLS_MAX) / LUMA_SCALE_DENOMINATOR;
    }

    if (adjusted < 0) {
        adjusted = 0;
    }

    if (adjusted > HLS_MAX) {
        adjusted = HLS_MAX;
    }

    return ColorHLSToRGB(hue, (WORD)adjusted, saturation);
}

/* ------------------------------------------- user32.dll: IsCharLowerA/W */

static BOOL is_char_lower_codepoint(WCHAR character)
{
    if (character >= ASCII_LOWER_MIN && character <= ASCII_LOWER_MAX) {
        return TRUE;
    }

    if (character == LATIN1_SHARP_S) {
        return TRUE;
    }

    if (character >= LATIN1_LOWER_MIN && character <= LATIN1_LOWER_MAX &&
        character != LATIN1_DIVIDE) {
        return TRUE;
    }

    return FALSE;
}

BOOL WINAPI IsCharLowerA(CHAR character)
{
    BYTE code = (BYTE)character;

    if (code == CP1252_S_CARON || code == CP1252_OE_LIGATURE || code == CP1252_Z_CARON) {
        return TRUE;
    }

    return is_char_lower_codepoint((WCHAR)code);
}

BOOL WINAPI IsCharLowerW(WCHAR character) { return is_char_lower_codepoint(character); }

/* ------------------------------------------- dbghelp.dll: ImageNtHeader */

PIMAGE_NT_HEADERS WINAPI ImageNtHeader(PVOID base_address)
{
    if (!base_address) {
        SetLastError(ERROR_BAD_EXE_FORMAT);
        return NULL;
    }

    const IMAGE_DOS_HEADER *dos_header = (const IMAGE_DOS_HEADER *)base_address;
    if (dos_header->e_magic != IMAGE_DOS_SIGNATURE || dos_header->e_lfanew < 0) {
        SetLastError(ERROR_BAD_EXE_FORMAT);
        return NULL;
    }

    PIMAGE_NT_HEADERS nt_headers =
        (PIMAGE_NT_HEADERS)((BYTE *)base_address + (SIZE_T)dos_header->e_lfanew);
    if (nt_headers->Signature != IMAGE_NT_SIGNATURE) {
        SetLastError(ERROR_BAD_EXE_FORMAT);
        return NULL;
    }

    return nt_headers;
}

/* ------------------------------------------- wininet.dll: InternetCrackUrlA/W */

static int url_classify_scheme(const void *url, SIZE_T scheme_length, int wide,
                               WORD *default_port_out)
{
    if (nt_equals_ascii_ignore_case(url, 0, scheme_length, wide, "http")) {
        *default_port_out = INTERNET_DEFAULT_HTTP_PORT;
        return INTERNET_SCHEME_HTTP;
    }

    if (nt_equals_ascii_ignore_case(url, 0, scheme_length, wide, "https")) {
        *default_port_out = INTERNET_DEFAULT_HTTPS_PORT;
        return INTERNET_SCHEME_HTTPS;
    }

    if (nt_equals_ascii_ignore_case(url, 0, scheme_length, wide, "ftp")) {
        *default_port_out = INTERNET_DEFAULT_FTP_PORT;
        return INTERNET_SCHEME_FTP;
    }

    if (nt_equals_ascii_ignore_case(url, 0, scheme_length, wide, "file")) {
        *default_port_out = 0;
        return INTERNET_SCHEME_FILE;
    }

    *default_port_out = 0;
    return INTERNET_SCHEME_UNKNOWN;
}

static int url_copy_component(const void *url, SIZE_T start, SIZE_T length, int wide,
                              int decode_percent, void *destination, DWORD *destination_length_io)
{
    DWORD capacity = *destination_length_io;
    DWORD written = 0;

    for (SIZE_T i = 0; i < length; i++) {
        WCHAR character = nt_read_char(url, start + i, wide);

        if (decode_percent) {
            SIZE_T url_index = start + i;
            nt_decode_percent(url, &url_index, start + length, wide, &character);
            i = url_index - start;
        }

        if (written + 1u >= capacity) {
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return 0;
        }

        nt_write_char(destination, written, wide, character);
        written++;
    }

    nt_write_char(destination, written, wide, 0);
    *destination_length_io = written;
    return 1;
}

static int url_store_component(const void *url, SIZE_T start, SIZE_T length, int wide,
                               int decode_percent, void **destination_io,
                               DWORD *destination_length_io)
{
    if (*destination_io != NULL && *destination_length_io > 0u) {
        return url_copy_component(url, start, length, wide, decode_percent, *destination_io,
                                  destination_length_io);
    }

    if (*destination_io == NULL && *destination_length_io != 0u) {
        if (decode_percent) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }

        *destination_io = (length > 0u) ? (void *)((const BYTE *)url + (start << wide)) : NULL;
        *destination_length_io = (DWORD)length;
    }

    return 1;
}

typedef struct UrlAuthorityParts {
    SIZE_T user_start;
    SIZE_T user_length;
    SIZE_T password_start;
    SIZE_T password_length;
    SIZE_T host_start;
    SIZE_T host_length;
    WORD port;
    SIZE_T end_offset;
} UrlAuthorityParts;

typedef struct UrlParsedParts {
    int scheme_id;
    SIZE_T scheme_length;
    UrlAuthorityParts authority;
    SIZE_T path_start;
    SIZE_T path_length;
    SIZE_T extra_start;
    SIZE_T extra_length;
} UrlParsedParts;

static SIZE_T url_parse_user_info(const void *url, SIZE_T start, SIZE_T authority_end, int wide,
                                  UrlAuthorityParts *out_parts)
{
    SIZE_T at_position = authority_end;
    for (SIZE_T i = start; i < authority_end; i++) {
        if (nt_read_char(url, i, wide) == '@') {
            at_position = i;
            break;
        }
    }

    if (at_position >= authority_end) {
        return start;
    }

    SIZE_T user_colon = at_position;
    for (SIZE_T i = start; i < at_position; i++) {
        if (nt_read_char(url, i, wide) == ':') {
            user_colon = i;
            break;
        }
    }

    out_parts->user_start = start;
    out_parts->user_length = user_colon - start;

    if (user_colon < at_position) {
        out_parts->password_start = user_colon + 1u;
        out_parts->password_length = at_position - out_parts->password_start;
    }

    return at_position + 1u;
}

static SIZE_T url_parse_host(const void *url, SIZE_T host_start, SIZE_T authority_end, int wide,
                             UrlAuthorityParts *out_parts)
{
    SIZE_T port_colon = authority_end;

    if (host_start < authority_end && nt_read_char(url, host_start, wide) == '[') {
        SIZE_T close_bracket = host_start + 1u;
        while (close_bracket < authority_end && nt_read_char(url, close_bracket, wide) != ']') {
            close_bracket++;
        }

        out_parts->host_start = host_start;
        out_parts->host_length = (close_bracket < authority_end) ? (close_bracket - host_start + 1u)
                                                                 : (authority_end - host_start);

        if (close_bracket + 1u < authority_end &&
            nt_read_char(url, close_bracket + 1u, wide) == ':') {
            port_colon = close_bracket + 1u;
        }

        return port_colon;
    }

    for (SIZE_T i = host_start; i < authority_end; i++) {
        if (nt_read_char(url, i, wide) == ':') {
            port_colon = i;
            break;
        }
    }

    out_parts->host_start = host_start;
    out_parts->host_length = port_colon - host_start;
    return port_colon;
}

static int url_parse_port(const void *url, SIZE_T port_colon, SIZE_T authority_end, int wide,
                          WORD *port_io)
{
    if (port_colon >= authority_end) {
        return 1;
    }

    DWORD parsed_port = 0;
    SIZE_T port_digits = 0;

    for (SIZE_T i = port_colon + 1u; i < authority_end; i++) {
        WCHAR character = nt_read_char(url, i, wide);
        if (character < '0' || character > '9') {
            SetLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }

        parsed_port = parsed_port * DECIMAL_BASE + (DWORD)(character - '0');
        if (parsed_port > PORT_MAX) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }

        port_digits++;
    }

    if (port_digits > 0u) {
        *port_io = (WORD)parsed_port;
    }

    return 1;
}

static int url_parse_authority(const void *url, SIZE_T start, SIZE_T total_length, int wide,
                               WORD default_port, UrlAuthorityParts *out_parts)
{
    memset(out_parts, 0, sizeof *out_parts);
    out_parts->port = default_port;
    out_parts->end_offset = start;

    SIZE_T authority_end = start;
    while (authority_end < total_length) {
        WCHAR character = nt_read_char(url, authority_end, wide);
        if (character == '/' || character == '?' || character == '#') {
            break;
        }

        authority_end++;
    }

    SIZE_T host_section_start = url_parse_user_info(url, start, authority_end, wide, out_parts);
    SIZE_T port_colon = url_parse_host(url, host_section_start, authority_end, wide, out_parts);

    if (!url_parse_port(url, port_colon, authority_end, wide, &out_parts->port)) {
        return 0;
    }

    out_parts->end_offset = authority_end;
    return 1;
}

static int url_parse_parts(const void *url, DWORD url_length, int wide, int split_extra,
                           UrlParsedParts *parts_out)
{
    memset(parts_out, 0, sizeof *parts_out);

    SIZE_T total_length = url_length;
    if (total_length == 0u) {
        while (total_length < TEXT_MAX_SCAN_LENGTH && nt_read_char(url, total_length, wide) != 0) {
            total_length++;
        }
    }

    SIZE_T colon_position = 0;
    while (colon_position < total_length && nt_read_char(url, colon_position, wide) != ':') {
        colon_position++;
    }

    if (colon_position == 0u || colon_position >= total_length) {
        SetLastError(ERROR_INTERNET_UNRECOGNIZED_SCHEME);
        return 0;
    }

    WORD default_port = 0;
    parts_out->scheme_id = url_classify_scheme(url, colon_position, wide, &default_port);
    parts_out->scheme_length = colon_position;
    parts_out->authority.port = default_port;

    SIZE_T cursor = colon_position + 1u;

    if (cursor + 1u < total_length && nt_read_char(url, cursor, wide) == '/' &&
        nt_read_char(url, cursor + 1u, wide) == '/') {
        if (!url_parse_authority(url, cursor + URL_SCHEME_SLASHES_LENGTH, total_length, wide,
                                 default_port, &parts_out->authority)) {
            return 0;
        }

        cursor = parts_out->authority.end_offset;
    }

    SIZE_T extra_start = total_length;

    if (split_extra) {
        for (SIZE_T i = cursor; i < total_length; i++) {
            WCHAR character = nt_read_char(url, i, wide);
            if (character == '?' || character == '#') {
                extra_start = i;
                break;
            }
        }
    }

    parts_out->path_start = cursor;
    parts_out->path_length = extra_start - cursor;
    parts_out->extra_start = extra_start;
    parts_out->extra_length = total_length - extra_start;
    return 1;
}

static BOOL url_store_all_components(const void *url, const UrlParsedParts *parts, int wide,
                                     int decode_percent, PetraUrlComponents *components)
{
    components->scheme_id = parts->scheme_id;
    components->port = parts->authority.port;

    if (!url_store_component(url, 0, parts->scheme_length, wide, 0, &components->scheme,
                             &components->scheme_length)) {
        return FALSE;
    }

    if (!url_store_component(url, parts->authority.host_start, parts->authority.host_length, wide,
                             0, &components->host_name, &components->host_name_length)) {
        return FALSE;
    }

    if (!url_store_component(url, parts->authority.user_start, parts->authority.user_length, wide,
                             decode_percent, &components->user_name,
                             &components->user_name_length)) {
        return FALSE;
    }

    if (!url_store_component(url, parts->authority.password_start, parts->authority.password_length,
                             wide, decode_percent, &components->password,
                             &components->password_length)) {
        return FALSE;
    }

    if (!url_store_component(url, parts->path_start, parts->path_length, wide, decode_percent,
                             &components->url_path, &components->url_path_length)) {
        return FALSE;
    }

    if (!url_store_component(url, parts->extra_start, parts->extra_length, wide, decode_percent,
                             &components->extra_info, &components->extra_info_length)) {
        return FALSE;
    }

    return TRUE;
}

static BOOL internet_crack_url_common(const void *url, DWORD url_length, DWORD flags,
                                      PetraUrlComponents *components, int wide)
{
    if (!url || !components || components->struct_size != sizeof(PetraUrlComponents)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    int decode_percent = (flags & (ICU_DECODE | ICU_ESCAPE)) != 0u;
    int split_extra = (components->extra_info != NULL || components->extra_info_length != 0u);
    UrlParsedParts parts;

    if (!url_parse_parts(url, url_length, wide, split_extra, &parts)) {
        return FALSE;
    }

    return url_store_all_components(url, &parts, wide, decode_percent, components);
}

BOOL WINAPI InternetCrackUrlA(LPCSTR url, DWORD url_length, DWORD flags,
                              PetraUrlComponents *components)
{
    return internet_crack_url_common(url, url_length, flags, components, 0);
}

BOOL WINAPI InternetCrackUrlW(LPCWSTR url, DWORD url_length, DWORD flags,
                              PetraUrlComponents *components)
{
    return internet_crack_url_common(url, url_length, flags, components, 1);
}
