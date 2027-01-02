/* user32_icon.c -- user32.dll: real PE-resource bitmaps, icons, CreateIconIndirect,
 * GetIconInfo, CopyImage, and DrawIconEx.
 *
 * Known gaps:
 *   - PNG-compressed RT_ICON entries (256x256 Vista icons) are skipped when a DIB
 *     entry exists in the group, and fail with ERROR_INVALID_DATA if no DIB entry exists.
 *   - LR_LOADFROMFILE in LoadImageA/W is not implemented and fails with
 *     ERROR_CALL_NOT_IMPLEMENTED.
 *   - IMAGE_CURSOR in LoadImageA/W returns the stock cursor handle; RT_GROUP_CURSOR loading,
 *     custom hardware cursor bitmaps, and animated cursors (.ani) are not implemented.
 *   - DrawIconEx targeting an 8 bpp DIB section is not implemented and fails with
 *     ERROR_NOT_SUPPORTED.
 *   - CreateIcon with 4 bpp or 8 bpp XOR bitmaps is not implemented and fails with
 *     ERROR_INVALID_PARAMETER.
 *   - LR_CREATEDIBSECTION always produces a 32 bpp top-down DIB section (clearing alpha
 *     for non-32 bpp sources) rather than preserving 1/4/8/16/24 bpp bottom-up layouts.
 *   - CopyImage(IMAGE_BITMAP, LR_COPYFROMRESOURCE) is not implemented and fails with
 *     ERROR_CALL_NOT_IMPLEMENTED.
 *   - LR_VGACOLOR in LoadImageA/W is ignored because PetraOS renders in 32 bpp true color.
 */
#include "gui32_int.h"

enum {
    ICON_DEFAULT_SIZE = 32,
    ICON_MAX_DIMENSION = 256,
    ICON_MAX_GROUP_ENTRIES = 64,
    ICON_RGBTRIPLE_BYTES = 3,
    ICON_RGBQUAD_BYTES = 4,
    ICON_PALETTE_MAX_ENTRIES = 256,
    ICON_DIB_ALIGN_BITS = 32,
    ICON_DIB_ALIGN_BYTES = 4,
    ICON_INTRESOURCE_MAX = 0xFFFFu,
    ICON_SCORE_DISTANCE_WEIGHT = 64,
    ICON_MONOCHROME_LUMA_THRESHOLD = 128,
    ICON_3D_DKSHADOW_SRC = 0x00808080u,
    ICON_3D_FACE_SRC = 0x00C0C0C0u,
    ICON_3D_LIGHT_SRC = 0x00DFDFDFu,
    ICON_PNG_SIG_BYTES = 8,
    ICON_INFO_EX_MAX_BYTES = 4096,
    ICON_STOCK_BG_COLOR = 0x003B82F6u,
    ICON_STOCK_BORDER_COLOR = 0x001E3A8Au,
    ICON_STOCK_GLYPH_COLOR = 0x00FFFFFFu,
    ICON_STOCK_WARN_COLOR = 0x00F59E0Bu,
    ICON_STOCK_ERR_COLOR = 0x00DC2626u,
    ICON_STOCK_MARGIN_LARGE = 2,
    ICON_STOCK_MARGIN_SMALL = 1,
    ICON_STOCK_BAR_LARGE = 4,
    ICON_STOCK_BAR_SMALL = 2,
    ICON_STOCK_GLYPH_INSET = 2,
    ICON_RGB555_RED_MASK = 0x7C00u,
    ICON_RGB555_GREEN_MASK = 0x03E0u,
    ICON_RGB555_BLUE_MASK = 0x001Fu,
    ICON_RGB888_RED_MASK = 0x00FF0000u,
    ICON_RGB888_GREEN_MASK = 0x0000FF00u,
    ICON_RGB888_BLUE_MASK = 0x000000FFu,
};

typedef char icon_handles_fit
    [(H_ICON0 >= H_DWP_END && H_ICON0 + GUI_HANDLE_STEP * MAX_ICONS <= H_ICON_END) ? 1 : -1];

typedef struct DibBitfieldsMasks {
    u32 red;
    u32 green;
    u32 blue;
    u32 alpha;
} DibBitfieldsMasks;

enum {
    ICON_DIB_RGB_MASK_BYTES = 12,
    ICON_DIB_RGBA_MASK_BYTES = 16,
};

typedef struct DibHeaderInfo {
    i32 width;
    i32 height;
    i32 top_down;
    u16 bit_count;
    u32 compression;
    u32 header_size;
    u32 palette_count;
    u32 palette_entry_bytes;
    DibBitfieldsMasks masks;
} DibHeaderInfo;

/* ------------------------------------------- Shared WORD-aligned bitmap row helpers */

u64 bitmap_word_stride(i32 width, u32 bit_count)
{
    u64 row_bits = (u64)(u32)width * (u64)bit_count;
    return ((row_bits + (BITMAP_WORD_ALIGN_BITS - 1u)) / BITMAP_WORD_ALIGN_BITS) *
           BITMAP_WORD_BYTES;
}

u8 bitmap_read_bit(const u8 *row, i32 x)
{
    return (
        u8)((row[x / BITMAP_BITS_PER_BYTE] >> (BITMAP_TOP_BIT_INDEX - (x & BITMAP_TOP_BIT_INDEX))) &
            1u);
}

typedef struct Bgr24Pixel {
    u8 blue;
    u8 green;
    u8 red;
} Bgr24Pixel;
WIN_CHECK_SIZE(Bgr24Pixel, 3);

static inline u32 bitmap_read_bgr24(const u8 *raw_bytes)
{
    Bgr24Pixel pixel;
    memcpy(&pixel, raw_bytes, sizeof pixel);
    return bitmap_pack_rgb((u32)pixel.red, (u32)pixel.green, (u32)pixel.blue);
}

int bitmap_decode_word_row(const u8 *src_row, u32 bit_count, i32 width, u32 *dest_row)
{
    int any_alpha = 0;

    for (i32 x = 0; x < width; x++) {
        if (bit_count == BITMAP_BPP_1) {
            u8 bit = bitmap_read_bit(src_row, x);
            dest_row[x] = bit ? BITMAP_MASK_TRANSPARENT : BITMAP_MASK_OPAQUE;
        } else if (bit_count == BITMAP_BPP_32) {
            u32 pixel = 0u;
            memcpy(&pixel, src_row + (u64)(u32)x * sizeof(u32), sizeof pixel);
            dest_row[x] = pixel;

            if ((pixel >> BITMAP_ALPHA_SHIFT) != 0u) {
                any_alpha = 1;
            }
        } else if (bit_count == BITMAP_BPP_24) {
            const u8 *blue_green_red = src_row + (u64)(u32)x * ICON_RGBTRIPLE_BYTES;
            dest_row[x] = bitmap_read_bgr24(blue_green_red);
        } else if (bit_count == BITMAP_BPP_16) {
            u16 packed_pixel = 0u;
            memcpy(&packed_pixel, src_row + (u64)(u32)x * sizeof(u16), sizeof packed_pixel);
            u32 red = (((u32)packed_pixel >> BITMAP_RGB555_RED_SHIFT) & BITMAP_RGB555_MASK) *
                      BITMAP_CHANNEL_MAX / BITMAP_RGB555_MASK;
            u32 green = (((u32)packed_pixel >> BITMAP_RGB555_GREEN_SHIFT) & BITMAP_RGB555_MASK) *
                        BITMAP_CHANNEL_MAX / BITMAP_RGB555_MASK;
            u32 blue =
                ((u32)packed_pixel & BITMAP_RGB555_MASK) * BITMAP_CHANNEL_MAX / BITMAP_RGB555_MASK;
            dest_row[x] = bitmap_pack_rgb(red, green, blue);
        }
    }

    return any_alpha;
}

/* ------------------------------------------- Icon table lifecycle */

static int icon_is_png_data(const u8 *data, u32 size)
{
    static const u8 k_png_signature[ICON_PNG_SIG_BYTES] = {0x89u, 0x50u, 0x4Eu, 0x47u,
                                                           0x0Du, 0x0Au, 0x1Au, 0x0Au};

    if (!data || size < ICON_PNG_SIG_BYTES) {
        return 0;
    }

    return memcmp(data, k_png_signature, ICON_PNG_SIG_BYTES) == 0;
}

static u64 icon_handle_of(const GuiProc *gui_process, const IconObj *icon)
{
    return H_ICON0 + GUI_HANDLE_STEP * (u64)(icon - gui_process->icons);
}

static IconObj *icon_lookup(GuiProc *gui_process, u64 handle)
{
    if (!gui_process || handle < H_ICON0 || handle >= H_ICON_END ||
        ((handle - H_ICON0) & (GUI_HANDLE_STEP - 1u)) != 0u) {
        return NULL;
    }

    u64 slot = (handle - H_ICON0) / GUI_HANDLE_STEP;

    if (slot >= MAX_ICONS || !gui_process->icons[slot].used) {
        return NULL;
    }

    return &gui_process->icons[slot];
}

static void icon_free_slot(IconObj *icon)
{
    if (!icon) {
        return;
    }

    gfx_free(&icon->color);
    gfx_free(&icon->mask);
    memset(icon, 0, sizeof *icon);
}

static void icon_release_stock(IconObj *icon, IconObj *stock_icon)
{
    if (icon == stock_icon) {
        icon_free_slot(stock_icon);
    }
}

static IconObj *icon_alloc_slot(GuiProc *gui_process, u64 *handle_out)
{
    if (!gui_process) {
        return NULL;
    }

    for (u32 i = 0; i < MAX_ICONS; i++) {
        if (!gui_process->icons[i].used) {
            memset(&gui_process->icons[i], 0, sizeof gui_process->icons[i]);
            gui_process->icons[i].used = 1;

            if (handle_out) {
                *handle_out = icon_handle_of(gui_process, &gui_process->icons[i]);
            }

            return &gui_process->icons[i];
        }
    }

    static u32 s_last_full_log_ms;
    u32 current_ms = now_ms();

    if (current_ms - s_last_full_log_ms >= TABLE_FULL_LOG_INTERVAL_MS) {
        s_last_full_log_ms = current_ms;
        kprintf("user32: icon table full (%u slots)\n", (u32)MAX_ICONS);
    }

    w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
}

void icon_cleanup(GuiProc *gui_process)
{
    if (!gui_process) {
        return;
    }

    for (u32 i = 0; i < MAX_ICONS; i++) {
        if (gui_process->icons[i].used) {
            icon_free_slot(&gui_process->icons[i]);
        }
    }
}

static void icon_hash_bytes(const u8 *data, u32 size, u64 *hash_low_out, u64 *hash_high_out)
{
    static const u64 SECOND_HASH_SEED = 0x9E3779B97F4A7C15ull;

    u64 hash_low = FNV1A_64_OFFSET;
    u64 hash_high = SECOND_HASH_SEED ^ (u64)size;

    for (u32 i = 0; i < size; i++) {
        hash_low ^= (u64)data[i];
        hash_low *= FNV1A_64_PRIME;
        hash_high ^= (u64)data[i] + (u64)i;
        hash_high *= FNV1A_64_PRIME;
    }

    *hash_low_out = hash_low;
    *hash_high_out = hash_high;
}

static int icon_matches_shared(const IconObj *existing, int is_icon, int monochrome,
                               i32 target_width, i32 target_height)
{
    if (!existing->used || !existing->shared || existing->is_icon != is_icon ||
        existing->monochrome != monochrome) {
        return 0;
    }

    if ((target_width != 0 && existing->width != target_width) ||
        (target_height != 0 && existing->height != target_height)) {
        return 0;
    }

    return 1;
}

static void icon_apply_default_size(u32 load_flags, i32 *width_io, i32 *height_io)
{
    if (*width_io == 0 && (load_flags & LR_DEFAULTSIZE)) {
        *width_io = ICON_DEFAULT_SIZE;
    }

    if (*height_io == 0 && (load_flags & LR_DEFAULTSIZE)) {
        *height_io = ICON_DEFAULT_SIZE;
    }
}

static u64 icon_find_shared_resource(const GuiProc *gui_process, u64 hinst, int is_name,
                                     const char *resource_name, u32 resource_id, int is_icon,
                                     int monochrome, i32 target_width, i32 target_height)
{
    for (u32 i = 0; i < MAX_ICONS; i++) {
        const IconObj *existing = &gui_process->icons[i];

        if (!icon_matches_shared(existing, is_icon, monochrome, target_width, target_height) ||
            existing->shared_data_size != 0u || existing->hinst != hinst) {
            continue;
        }

        if (is_name) {
            if (existing->resource_id == 0u && existing->resource_name[0] != '\0' &&
                resource_name && kstricmp(existing->resource_name, resource_name) == 0) {
                return icon_handle_of(gui_process, existing);
            }
        } else if (existing->resource_name[0] == '\0' && existing->resource_id == resource_id) {
            return icon_handle_of(gui_process, existing);
        }
    }

    return 0u;
}

static u64 icon_find_shared_data(const GuiProc *gui_process, u32 data_size, u64 hash_low,
                                 u64 hash_high, int is_icon, int monochrome, i32 target_width,
                                 i32 target_height)
{
    for (u32 i = 0; i < MAX_ICONS; i++) {
        const IconObj *existing = &gui_process->icons[i];

        if (!icon_matches_shared(existing, is_icon, monochrome, target_width, target_height) ||
            existing->shared_data_size != data_size || existing->shared_hash_low != hash_low ||
            existing->shared_hash_high != hash_high) {
            continue;
        }

        return icon_handle_of(gui_process, existing);
    }

    return 0u;
}

/* ------------------------------------------- Resource name and DIB decoding */

static int icon_read_user_string(u64 src_va, int wide, char *dest, usize capacity)
{
    if (!src_va || !dest || capacity == 0u) {
        return 0;
    }

    usize count = 0u;
    usize step = wide ? sizeof(u16) : sizeof(u8);

    while (count + 1u < capacity) {
        if (!uok(src_va + count * step, step, 0)) {
            return 0;
        }

        u16 character =
            wide ? *(const u16 *)(src_va + count * step) : (u16)(*(const u8 *)(src_va + count));

        if (character == 0u) {
            dest[count] = '\0';
            return 1;
        }

        dest[count++] = (character < WIN_ASCII_LIMIT) ? (char)character : '?';
    }

    dest[count] = '\0';
    return 1;
}

static int icon_parse_resource_name(u64 name_arg, int wide, int *is_name_out,
                                    char name_buf[ICON_RESOURCE_NAME_CAPACITY], u32 *id_out)
{
    if (name_arg == 0u) {
        return 0;
    }

    if (IS_INTRESOURCE(name_arg)) {
        *is_name_out = 0;
        *id_out = (u32)name_arg;
        name_buf[0] = '\0';
        return 1;
    }

    *is_name_out = 1;
    *id_out = 0u;

    if (!icon_read_user_string(name_arg, wide, name_buf, ICON_RESOURCE_NAME_CAPACITY)) {
        return 0;
    }

    if (name_buf[0] == '#') {
        u32 parsed_id = 0u;
        const char *cursor = name_buf + 1;

        if (*cursor < '0' || *cursor > '9') {
            return 0;
        }

        while (*cursor >= '0' && *cursor <= '9') {
            parsed_id = parsed_id * 10u + (u32)(*cursor - '0');
            cursor++;
        }

        if (*cursor == '\0' && parsed_id <= ICON_INTRESOURCE_MAX) {
            *is_name_out = 0;
            *id_out = parsed_id;
            return 1;
        }
    }

    return name_buf[0] != '\0';
}

static u32 icon_channel_from_mask(u32 sample, u32 mask)
{
    if (mask == 0u) {
        return 0u;
    }

    u32 shifted_mask = mask;
    u32 shift = 0u;

    while ((shifted_mask & 1u) == 0u) {
        shifted_mask >>= 1;
        shift++;
    }

    u32 value = (sample & mask) >> shift;
    return (value * BITMAP_CHANNEL_MAX + (shifted_mask / 2u)) / shifted_mask;
}

static int icon_read_dib_fields(const u8 *data, u32 size, DibHeaderInfo *info_out)
{
    if (!data || !info_out || size < sizeof(WinBitmapCoreHeader)) {
        return 0;
    }

    memset(info_out, 0, sizeof *info_out);
    u32 header_size = 0u;
    memcpy(&header_size, data, sizeof header_size);

    if (header_size == sizeof(WinBitmapCoreHeader)) {
        WinBitmapCoreHeader core;
        memcpy(&core, data, sizeof core);
        info_out->width = (i32)core.width;
        info_out->height = (i32)core.height;
        info_out->bit_count = core.bit_count;
        info_out->compression = BI_RGB;
        info_out->header_size = (u32)sizeof(WinBitmapCoreHeader);
        info_out->palette_entry_bytes = ICON_RGBTRIPLE_BYTES;
        return 1;
    }

    if (header_size >= sizeof(WinBitmapInfoHeader) && header_size <= size) {
        WinBitmapInfoHeader header;
        memcpy(&header, data, sizeof header);
        info_out->width = header.width;
        info_out->top_down = header.height < 0;
        info_out->height = header.height < 0 ? -header.height : header.height;
        info_out->bit_count = header.bit_count;
        info_out->compression = header.compression;
        info_out->header_size = header_size;
        info_out->palette_entry_bytes = ICON_RGBQUAD_BYTES;
        info_out->palette_count = header.clr_used;
        return 1;
    }

    return 0;
}

static int icon_load_dib_masks(const u8 *data, u32 size, DibHeaderInfo *info)
{
    if (info->compression == BI_BITFIELDS && info->header_size == sizeof(WinBitmapInfoHeader)) {
        if ((u64)info->header_size + ICON_DIB_RGB_MASK_BYTES > size) {
            return 0;
        }

        memcpy(&info->masks, data + info->header_size, ICON_DIB_RGB_MASK_BYTES);
        info->masks.alpha = 0u;
        info->header_size += ICON_DIB_RGB_MASK_BYTES;
        return 1;
    }

    if (info->compression == BI_BITFIELDS &&
        info->header_size >= sizeof(WinBitmapInfoHeader) + ICON_DIB_RGB_MASK_BYTES) {
        usize mask_bytes =
            (info->header_size >= sizeof(WinBitmapInfoHeader) + ICON_DIB_RGBA_MASK_BYTES)
                ? ICON_DIB_RGBA_MASK_BYTES
                : ICON_DIB_RGB_MASK_BYTES;
        memcpy(&info->masks, data + sizeof(WinBitmapInfoHeader), mask_bytes);

        if (mask_bytes < ICON_DIB_RGBA_MASK_BYTES) {
            info->masks.alpha = 0u;
        }

        return 1;
    }

    if (info->bit_count == BITMAP_BPP_16) {
        info->masks.red = ICON_RGB555_RED_MASK;
        info->masks.green = ICON_RGB555_GREEN_MASK;
        info->masks.blue = ICON_RGB555_BLUE_MASK;
        info->masks.alpha = 0u;
    } else {
        info->masks.red = ICON_RGB888_RED_MASK;
        info->masks.green = ICON_RGB888_GREEN_MASK;
        info->masks.blue = ICON_RGB888_BLUE_MASK;
        info->masks.alpha = 0u;
    }

    return 1;
}

static int icon_parse_dib_header(const u8 *data, u32 size, int is_icon_dib, DibHeaderInfo *info_out)
{
    if (!icon_read_dib_fields(data, size, info_out)) {
        return 0;
    }

    if (is_icon_dib) {
        if ((info_out->height & 1) != 0) {
            return 0;
        }

        info_out->height /= 2;
    }

    if (info_out->width <= 0 || info_out->height <= 0 || info_out->width > MAX_BITMAP ||
        info_out->height > MAX_BITMAP) {
        return 0;
    }

    if (info_out->compression != BI_RGB && info_out->compression != BI_BITFIELDS) {
        return 0;
    }

    if (info_out->bit_count != BITMAP_BPP_1 && info_out->bit_count != BITMAP_BPP_4 &&
        info_out->bit_count != BITMAP_BPP_8 && info_out->bit_count != BITMAP_BPP_16 &&
        info_out->bit_count != BITMAP_BPP_24 && info_out->bit_count != BITMAP_BPP_32) {
        return 0;
    }

    if (info_out->bit_count <= BITMAP_BPP_8) {
        u32 max_entries = 1u << info_out->bit_count;

        if (info_out->palette_count == 0u || info_out->palette_count > max_entries) {
            info_out->palette_count = max_entries;
        }
    } else if (info_out->palette_count > ICON_PALETTE_MAX_ENTRIES) {
        return 0;
    }

    return icon_load_dib_masks(data, size, info_out);
}

static u64 icon_dib_stride(i32 width, u16 bit_count)
{
    u64 row_bits = (u64)(u32)width * (u64)bit_count;
    return ((row_bits + (ICON_DIB_ALIGN_BITS - 1u)) / ICON_DIB_ALIGN_BITS) * ICON_DIB_ALIGN_BYTES;
}

static u32 icon_decode_dib_pixel(const u8 *row_ptr, i32 x, const DibHeaderInfo *info,
                                 const u32 palette[ICON_PALETTE_MAX_ENTRIES], int *any_alpha_io)
{
    if (info->bit_count == BITMAP_BPP_32) {
        u32 packed_pixel = 0u;
        memcpy(&packed_pixel, row_ptr + (u64)(u32)x * sizeof(u32), sizeof packed_pixel);

        if (info->compression == BI_BITFIELDS) {
            u32 red = icon_channel_from_mask(packed_pixel, info->masks.red);
            u32 green = icon_channel_from_mask(packed_pixel, info->masks.green);
            u32 blue = icon_channel_from_mask(packed_pixel, info->masks.blue);
            u32 alpha =
                info->masks.alpha ? icon_channel_from_mask(packed_pixel, info->masks.alpha) : 0u;

            if (alpha != 0u) {
                *any_alpha_io = 1;
            }

            return (alpha << BITMAP_ALPHA_SHIFT) | bitmap_pack_rgb(red, green, blue);
        }

        if ((packed_pixel >> BITMAP_ALPHA_SHIFT) != 0u) {
            *any_alpha_io = 1;
        }

        return packed_pixel;
    }

    if (info->bit_count == BITMAP_BPP_24) {
        return bitmap_read_bgr24(row_ptr + (u64)(u32)x * ICON_RGBTRIPLE_BYTES);
    }

    if (info->bit_count == BITMAP_BPP_16) {
        u16 packed_pixel = 0u;
        memcpy(&packed_pixel, row_ptr + (u64)(u32)x * sizeof(u16), sizeof packed_pixel);
        u32 red = icon_channel_from_mask(packed_pixel, info->masks.red);
        u32 green = icon_channel_from_mask(packed_pixel, info->masks.green);
        u32 blue = icon_channel_from_mask(packed_pixel, info->masks.blue);
        return bitmap_pack_rgb(red, green, blue);
    }

    if (info->bit_count == BITMAP_BPP_8) {
        u8 index = row_ptr[x];
        return (index < info->palette_count) ? palette[index] : 0u;
    }

    if (info->bit_count == BITMAP_BPP_4) {
        u8 packed_indexes = row_ptr[x >> 1];
        u8 index = (x & 1) ? (packed_indexes & BITMAP_NIBBLE_MASK)
                           : ((packed_indexes >> BITMAP_NIBBLE_SHIFT) & BITMAP_NIBBLE_MASK);
        return (index < info->palette_count) ? palette[index] : 0u;
    }

    u8 bit = bitmap_read_bit(row_ptr, x);
    return (bit < info->palette_count) ? palette[bit] : 0u;
}

static int icon_decode_dib_pixels(const u8 *data, u32 size, const DibHeaderInfo *info,
                                  Surface *color_out, int *has_alpha_out, u64 *pixel_end_out)
{
    u64 palette_bytes = (u64)info->palette_count * (u64)info->palette_entry_bytes;
    u64 pixels_offset = (u64)info->header_size + palette_bytes;
    u64 stride = icon_dib_stride(info->width, info->bit_count);
    u64 pixel_bytes = stride * (u64)(u32)info->height;

    if (pixels_offset > size || pixel_bytes > (u64)size - pixels_offset) {
        return 0;
    }

    u32 palette[ICON_PALETTE_MAX_ENTRIES];
    memset(palette, 0, sizeof palette);
    const u8 *palette_src = data + info->header_size;

    for (u32 i = 0; i < info->palette_count; i++) {
        const u8 *entry = palette_src + (u64)i * info->palette_entry_bytes;
        palette[i] = bitmap_read_bgr24(entry);
    }

    if (!gfx_alloc(color_out, info->width, info->height)) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    int any_alpha = 0;
    const u8 *pixel_base = data + pixels_offset;

    for (i32 y = 0; y < info->height; y++) {
        i32 src_row = info->top_down ? y : (info->height - 1 - y);
        const u8 *row_ptr = pixel_base + (u64)(u32)src_row * stride;
        u32 *dest_row = color_out->px + (u64)(u32)y * (u64)(u32)color_out->pitch;

        for (i32 x = 0; x < info->width; x++) {
            dest_row[x] = icon_decode_dib_pixel(row_ptr, x, info, palette, &any_alpha);
        }
    }

    if (has_alpha_out) {
        *has_alpha_out = any_alpha;
    }

    if (pixel_end_out) {
        *pixel_end_out = pixels_offset + pixel_bytes;
    }

    return 1;
}

static int icon_decode_and_mask(const u8 *data, u32 size, u64 mask_offset, i32 width, i32 height,
                                Surface *mask_out)
{
    if (!gfx_alloc(mask_out, width, height)) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    u64 mask_stride = icon_dib_stride(width, BITMAP_BPP_1);
    u64 mask_bytes = mask_stride * (u64)(u32)height;

    if (mask_offset > size || mask_bytes > (u64)size - mask_offset) {
        gfx_fill(mask_out, NULL, rect(0, 0, width, height), BITMAP_MASK_OPAQUE);
        return 1;
    }

    const u8 *mask_base = data + mask_offset;

    for (i32 y = 0; y < height; y++) {
        i32 src_row = height - 1 - y;
        const u8 *row_ptr = mask_base + (u64)(u32)src_row * mask_stride;
        u32 *dest_row = mask_out->px + (u64)(u32)y * (u64)(u32)mask_out->pitch;
        bitmap_decode_word_row(row_ptr, BITMAP_BPP_1, width, dest_row);
    }

    return 1;
}

static int icon_scale_surface(const Surface *src, i32 dest_width, i32 dest_height,
                              Surface *dest_out)
{
    if (!src || !src->px || src->w <= 0 || src->h <= 0 || dest_width <= 0 || dest_height <= 0 ||
        dest_width > MAX_BITMAP || dest_height > MAX_BITMAP) {
        return 0;
    }

    if (!gfx_alloc(dest_out, dest_width, dest_height)) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    for (i32 y = 0; y < dest_height; y++) {
        i32 src_y = (i32)((i64)y * src->h / dest_height);
        const u32 *src_row = src->px + (u64)(u32)src_y * (u64)(u32)src->pitch;
        u32 *dest_row = dest_out->px + (u64)(u32)y * (u64)(u32)dest_out->pitch;

        for (i32 x = 0; x < dest_width; x++) {
            i32 src_x = (i32)((i64)x * src->w / dest_width);
            dest_row[x] = src_row[src_x];
        }
    }

    return 1;
}

static int icon_resize_in_place(IconObj *icon, i32 target_width, i32 target_height)
{
    if (target_width <= 0 || target_height <= 0 ||
        (target_width == icon->width && target_height == icon->height)) {
        return 1;
    }

    Surface scaled_color = {0};
    Surface scaled_mask = {0};

    if (!icon_scale_surface(&icon->color, target_width, target_height, &scaled_color)) {
        return 0;
    }

    if (!icon_scale_surface(&icon->mask, target_width, target_height, &scaled_mask)) {
        gfx_free(&scaled_color);
        return 0;
    }

    gfx_free(&icon->color);
    gfx_free(&icon->mask);
    icon->color = scaled_color;
    icon->mask = scaled_mask;
    icon->hotspot_x = (i32)((i64)icon->hotspot_x * target_width / icon->width);
    icon->hotspot_y = (i32)((i64)icon->hotspot_y * target_height / icon->height);
    icon->width = target_width;
    icon->height = target_height;
    return 1;
}

static void icon_apply_bitmap_load_flags(Surface *surface, u32 load_flags)
{
    if (!surface || !surface->px || surface->w <= 0 || surface->h <= 0) {
        return;
    }

    u32 face_color = g_syscolor[COLOR_BTNFACE];
    u32 shadow_color = g_syscolor[COLOR_BTNSHADOW];
    u32 light_color = g_syscolor[COLOR_3DLIGHT];
    u32 transparent_key = surface->px[0] & BITMAP_RGB_MASK;
    u32 transparent_fill =
        (load_flags & LR_LOADMAP3DCOLORS) ? face_color : g_syscolor[COLOR_WINDOW];

    for (i32 y = 0; y < surface->h; y++) {
        u32 *row = surface->px + (u64)(u32)y * (u64)(u32)surface->pitch;

        for (i32 x = 0; x < surface->w; x++) {
            u32 color = row[x] & BITMAP_RGB_MASK;
            u32 alpha = row[x] & BITMAP_ALPHA_OPAQUE;

            if ((load_flags & LR_LOADTRANSPARENT) && color == transparent_key) {
                row[x] = alpha | transparent_fill;
                continue;
            }

            if (load_flags & LR_LOADMAP3DCOLORS) {
                if (color == ICON_3D_DKSHADOW_SRC) {
                    row[x] = alpha | shadow_color;
                } else if (color == ICON_3D_FACE_SRC) {
                    row[x] = alpha | face_color;
                } else if (color == ICON_3D_LIGHT_SRC) {
                    row[x] = alpha | light_color;
                }
            }
        }
    }
}

/* ------------------------------------------- Stock and resource icon loading */

static int icon_build_stock_surfaces(u32 stock_id, i32 width, i32 height, Surface *color_out,
                                     Surface *mask_out)
{
    if (width <= 0) {
        width = ICON_DEFAULT_SIZE;
    }

    if (height <= 0) {
        height = ICON_DEFAULT_SIZE;
    }

    if (!gfx_alloc(color_out, width, height)) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    if (!gfx_alloc(mask_out, width, height)) {
        gfx_free(color_out);
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    gfx_fill(color_out, NULL, rect(0, 0, width, height), 0u);
    gfx_fill(mask_out, NULL, rect(0, 0, width, height), BITMAP_MASK_TRANSPARENT);

    u32 fill_color = ICON_STOCK_BG_COLOR;

    if (stock_id == IDI_HAND) {
        fill_color = ICON_STOCK_ERR_COLOR;
    } else if (stock_id == IDI_EXCLAMATION) {
        fill_color = ICON_STOCK_WARN_COLOR;
    }

    i32 margin = width >= ICON_DEFAULT_SIZE ? ICON_STOCK_MARGIN_LARGE : ICON_STOCK_MARGIN_SMALL;
    Rect box = rect(margin, margin, width - margin, height - margin);

    if (box.x1 > box.x0 && box.y1 > box.y0) {
        gfx_fill(color_out, NULL, box, fill_color);
        gfx_frame(color_out, NULL, box, (u32)ICON_STOCK_BORDER_COLOR);
        gfx_fill(mask_out, NULL, box, (u32)BITMAP_MASK_OPAQUE);

        i32 center_x = width / 2;
        i32 bar_width = width >= ICON_DEFAULT_SIZE ? ICON_STOCK_BAR_LARGE : ICON_STOCK_BAR_SMALL;
        Rect glyph =
            rect(center_x - bar_width / 2, box.y0 + margin + ICON_STOCK_GLYPH_INSET,
                 center_x - bar_width / 2 + bar_width, box.y1 - margin - ICON_STOCK_GLYPH_INSET);

        if (glyph.x1 > glyph.x0 && glyph.y1 > glyph.y0) {
            gfx_fill(color_out, NULL, glyph, (u32)ICON_STOCK_GLYPH_COLOR);
        }
    }

    return 1;
}

static void icon_convert_surface_monochrome(Surface *surface)
{
    if (!surface || !surface->px) {
        return;
    }

    for (i32 y = 0; y < surface->h; y++) {
        u32 *row = surface->px + (u64)(u32)y * (u64)(u32)surface->pitch;

        for (i32 x = 0; x < surface->w; x++) {
            u32 alpha = row[x] & (u32)BITMAP_ALPHA_OPAQUE;
            u32 monochrome_rgb = (rgb_luma(row[x]) >= ICON_MONOCHROME_LUMA_THRESHOLD)
                                     ? (u32)BITMAP_COLOR_WHITE
                                     : (u32)BITMAP_COLOR_BLACK;
            row[x] = alpha | monochrome_rgb;
        }
    }
}

static u64 icon_create_stock(GuiProc *gui_process, u32 stock_id, i32 width, i32 height, int shared,
                             int monochrome)
{
    if (shared) {
        u64 cached = icon_find_shared_resource(gui_process, 0u, 0, NULL, stock_id, 1, monochrome,
                                               width, height);

        if (cached) {
            return cached;
        }
    }

    u64 handle = 0u;
    IconObj *icon = icon_alloc_slot(gui_process, &handle);

    if (!icon) {
        return 0u;
    }

    if (!icon_build_stock_surfaces(stock_id, width, height, &icon->color, &icon->mask)) {
        icon_free_slot(icon);
        return 0u;
    }

    if (monochrome) {
        icon_convert_surface_monochrome(&icon->color);
    }

    icon->is_icon = 1;
    icon->shared = shared;
    icon->has_alpha = 0;
    icon->monochrome = monochrome;
    icon->width = icon->color.w;
    icon->height = icon->color.h;
    icon->resource_id = stock_id;
    icon->hinst = 0u;
    return handle;
}

static int icon_attach_dib_section(Obj *bitmap_obj, const Surface *source_surface,
                                   u8 original_bit_count)
{
    i32 stride = source_surface->w * (i32)sizeof(u32);
    u64 bytes = (u64)(u32)stride * (u64)(u32)source_surface->h;
    u64 user_va = w32_valloc(bytes);

    if (!user_va) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    int pin = vm_pin(user_va, (bytes + PAGE_SIZE - 1u) / PAGE_SIZE, 1);

    if (pin <= 0) {
        w32_vfree(user_va);
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    u32 *dest_pixels = (u32 *)user_va;
    int clear_alpha = (original_bit_count != 0u && original_bit_count < BITMAP_BPP_32);

    for (i32 y = 0; y < source_surface->h; y++) {
        const u32 *src_row = source_surface->px + (u64)(u32)y * (u64)(u32)source_surface->pitch;
        u32 *dest_row = dest_pixels + (u64)(u32)y * (u64)(u32)source_surface->w;

        if (clear_alpha) {
            for (i32 x = 0; x < source_surface->w; x++) {
                dest_row[x] = src_row[x] & BITMAP_RGB_MASK;
            }
        } else {
            memcpy(dest_row, src_row, (usize)(u32)source_surface->w * sizeof(u32));
        }
    }

    bitmap_obj->surf.px = dest_pixels;
    bitmap_obj->surf.w = source_surface->w;
    bitmap_obj->surf.h = source_surface->h;
    bitmap_obj->surf.pitch = source_surface->w;
    bitmap_obj->dib_uva = user_va;
    bitmap_obj->dib_bytes = bytes;
    bitmap_obj->dib_stride = stride;
    bitmap_obj->dib_bpp = BITMAP_BPP_32;
    bitmap_obj->source_bit_count = original_bit_count ? original_bit_count : (u8)BITMAP_BPP_32;
    bitmap_obj->dib_top_down = 1;
    bitmap_obj->dib_pin = pin;
    return 1;
}

static u64 icon_create_bitmap_object(Surface *surface, u8 original_bit_count, u32 load_flags)
{
    u64 handle = 0u;
    Obj *bitmap_obj = obj_alloc(GOBJ_BITMAP, &handle);

    if (!bitmap_obj) {
        gfx_free(surface);
        return 0u;
    }

    if (load_flags & LR_CREATEDIBSECTION) {
        if (!icon_attach_dib_section(bitmap_obj, surface, original_bit_count)) {
            bitmap_obj->type = GOBJ_FREE;
            gfx_free(surface);
            return 0u;
        }

        gfx_free(surface);
        return handle;
    }

    bitmap_obj->surf = *surface;
    bitmap_obj->source_bit_count = original_bit_count;
    return handle;
}

typedef struct IconSource {
    u64 hinst;
    int is_name;
    const char *resource_name;
    u32 resource_id;
    u32 shared_data_size;
    u64 shared_hash_low;
    u64 shared_hash_high;
    i32 hotspot_x;
    i32 hotspot_y;
} IconSource;

static void icon_set_source(IconObj *icon, const IconSource *source)
{
    icon->hinst = source->hinst;
    icon->resource_id = source->is_name ? 0u : source->resource_id;
    icon->shared_data_size = source->shared_data_size;
    icon->shared_hash_low = source->shared_hash_low;
    icon->shared_hash_high = source->shared_hash_high;

    if (source->is_name && source->resource_name && source->resource_name[0] != '\0') {
        usize length = kstrlen(source->resource_name);

        if (length >= ICON_RESOURCE_NAME_CAPACITY) {
            length = ICON_RESOURCE_NAME_CAPACITY - 1u;
        }

        memcpy(icon->resource_name, source->resource_name, length);
        icon->resource_name[length] = '\0';
    }
}

static u64 icon_create_from_dib(GuiProc *gui_process, const u8 *data, u32 size, int is_icon,
                                i32 desired_width, i32 desired_height, u32 load_flags,
                                const IconSource *source)
{
    if (icon_is_png_data(data, size)) {
        return fail(ERROR_INVALID_DATA);
    }

    DibHeaderInfo info;

    if (!icon_parse_dib_header(data, size, 1, &info)) {
        return fail(ERROR_INVALID_DATA);
    }

    u64 handle = 0u;
    IconObj *icon = icon_alloc_slot(gui_process, &handle);

    if (!icon) {
        return 0u;
    }

    u64 mask_offset = 0u;
    int has_alpha = 0;

    if (!icon_decode_dib_pixels(data, size, &info, &icon->color, &has_alpha, &mask_offset) ||
        !icon_decode_and_mask(data, size, mask_offset, info.width, info.height, &icon->mask)) {
        icon_free_slot(icon);
        return 0u;
    }

    int monochrome = (load_flags & LR_MONOCHROME) != 0u;

    if (monochrome) {
        icon_convert_surface_monochrome(&icon->color);
    }

    icon->is_icon = is_icon;
    icon->shared = (load_flags & LR_SHARED) != 0u;
    icon->has_alpha = has_alpha;
    icon->monochrome = monochrome;
    icon->width = info.width;
    icon->height = info.height;
    icon->hotspot_x = is_icon ? (info.width / 2) : source->hotspot_x;
    icon->hotspot_y = is_icon ? (info.height / 2) : source->hotspot_y;
    icon_set_source(icon, source);

    if (desired_width > 0 || desired_height > 0) {
        i32 target_width = desired_width > 0 ? desired_width : icon->width;
        i32 target_height = desired_height > 0 ? desired_height : icon->height;

        if (!icon_resize_in_place(icon, target_width, target_height)) {
            icon_free_slot(icon);
            return 0u;
        }
    }

    return handle;
}

static i32 icon_entry_dimension(u8 raw_dimension)
{
    return raw_dimension == 0u ? ICON_MAX_DIMENSION : (i32)raw_dimension;
}

static int icon_pick_best_group_entry(u64 hinst, u64 group_va, u32 group_size, i32 preferred_width,
                                      i32 preferred_height, u64 *best_va_out, u32 *best_size_out,
                                      int *saw_png_out)
{
    WinGrpIconDir dir;
    memcpy(&dir, (const void *)group_va, sizeof dir);
    *saw_png_out = 0;

    if (dir.count == 0u) {
        return 0;
    }

    u32 entry_count = dir.count;

    if (entry_count > ICON_MAX_GROUP_ENTRIES) {
        entry_count = ICON_MAX_GROUP_ENTRIES;
    }

    u64 best_data_va = 0u;
    u32 best_data_size = 0u;
    i64 best_score = 0x7FFFFFFFFFFFFFFFll;

    for (u32 i = 0; i < entry_count; i++) {
        u64 entry_off = sizeof(WinGrpIconDir) + (u64)i * sizeof(WinGrpIconDirEntry);

        if (entry_off + sizeof(WinGrpIconDirEntry) > group_size) {
            break;
        }

        WinGrpIconDirEntry entry;
        memcpy(&entry, (const u8 *)group_va + entry_off, sizeof entry);

        u64 icon_va = 0u;
        u32 icon_size = 0u;

        if (!pe_find_rsrc(hinst, RT_ICON, 0, NULL, entry.id, &icon_va, &icon_size) ||
            icon_size < sizeof(WinBitmapCoreHeader) || !uok(icon_va, icon_size, 0)) {
            continue;
        }

        if (icon_is_png_data((const u8 *)icon_va, icon_size)) {
            *saw_png_out = 1;
            continue;
        }

        i32 entry_width = icon_entry_dimension(entry.width);
        i32 entry_height = icon_entry_dimension(entry.height);
        i32 diff_width = entry_width - preferred_width;
        i32 diff_height = entry_height - preferred_height;
        i64 distance = (i64)(diff_width < 0 ? -diff_width : diff_width) +
                       (i64)(diff_height < 0 ? -diff_height : diff_height);
        i64 bit_penalty =
            (entry.bit_count >= BITMAP_BPP_32) ? 0 : (BITMAP_BPP_32 - entry.bit_count);
        i64 score = distance * ICON_SCORE_DISTANCE_WEIGHT + bit_penalty;

        if (score < best_score) {
            best_score = score;
            best_data_va = icon_va;
            best_data_size = icon_size;
        }
    }

    if (best_data_va == 0u) {
        return 0;
    }

    *best_va_out = best_data_va;
    *best_size_out = best_data_size;
    return 1;
}

static u64 icon_load_from_resource_parsed(GuiProc *gui_process, u64 hinst, int is_name,
                                          const char *name_buf, u32 resource_id, i32 desired_width,
                                          i32 desired_height, u32 load_flags)
{
    int monochrome = (load_flags & LR_MONOCHROME) != 0u;

    if (hinst == 0u) {
        if (!is_name && resource_id >= IDI_APPLICATION && resource_id <= IDI_SHIELD) {
            i32 width = desired_width > 0 ? desired_width : ICON_DEFAULT_SIZE;
            i32 height = desired_height > 0 ? desired_height : ICON_DEFAULT_SIZE;
            return icon_create_stock(gui_process, resource_id, width, height,
                                     (load_flags & LR_SHARED) != 0u, monochrome);
        }

        return fail(ERROR_RESOURCE_NAME_NOT_FOUND);
    }

    i32 target_width = desired_width;
    i32 target_height = desired_height;
    icon_apply_default_size(load_flags, &target_width, &target_height);

    if (load_flags & LR_SHARED) {
        u64 cached = icon_find_shared_resource(gui_process, hinst, is_name, name_buf, resource_id,
                                               1, monochrome, target_width, target_height);

        if (cached) {
            return cached;
        }
    }

    u64 group_va = 0u;
    u32 group_size = 0u;

    if (!pe_find_rsrc(hinst, RT_GROUP_ICON, is_name, name_buf, resource_id, &group_va,
                      &group_size) ||
        group_size < sizeof(WinGrpIconDir) || !uok(group_va, group_size, 0)) {
        return fail(ERROR_RESOURCE_NAME_NOT_FOUND);
    }

    i32 preferred_width = target_width > 0 ? target_width : ICON_DEFAULT_SIZE;
    i32 preferred_height = target_height > 0 ? target_height : ICON_DEFAULT_SIZE;
    u64 best_data_va = 0u;
    u32 best_data_size = 0u;
    int saw_png = 0;

    if (!icon_pick_best_group_entry(hinst, group_va, group_size, preferred_width, preferred_height,
                                    &best_data_va, &best_data_size, &saw_png)) {
        return fail(saw_png ? ERROR_INVALID_DATA : ERROR_RESOURCE_NAME_NOT_FOUND);
    }

    IconSource source;
    memset(&source, 0, sizeof source);
    source.hinst = hinst;
    source.is_name = is_name;
    source.resource_name = name_buf;
    source.resource_id = resource_id;
    return icon_create_from_dib(gui_process, (const u8 *)best_data_va, best_data_size, 1,
                                target_width, target_height, load_flags, &source);
}

static u64 icon_load_from_resource(GuiProc *gui_process, u64 hinst, u64 name_arg, int wide,
                                   i32 desired_width, i32 desired_height, u32 load_flags)
{
    int is_name = 0;
    u32 resource_id = 0u;
    char name_buf[ICON_RESOURCE_NAME_CAPACITY];

    if (!icon_parse_resource_name(name_arg, wide, &is_name, name_buf, &resource_id)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    return icon_load_from_resource_parsed(gui_process, hinst, is_name, name_buf, resource_id,
                                          desired_width, desired_height, load_flags);
}

static u64 bitmap_load_from_resource(u64 hinst, u64 name_arg, int wide, i32 desired_width,
                                     i32 desired_height, u32 load_flags)
{
    int is_name = 0;
    u32 resource_id = 0u;
    char name_buf[ICON_RESOURCE_NAME_CAPACITY];

    if (!hinst || !icon_parse_resource_name(name_arg, wide, &is_name, name_buf, &resource_id)) {
        return fail(ERROR_RESOURCE_NAME_NOT_FOUND);
    }

    u64 dib_va = 0u;
    u32 dib_size = 0u;

    if (!pe_find_rsrc(hinst, RT_BITMAP, is_name, name_buf, resource_id, &dib_va, &dib_size) ||
        dib_size < sizeof(WinBitmapCoreHeader) || !uok(dib_va, dib_size, 0)) {
        return fail(ERROR_RESOURCE_NAME_NOT_FOUND);
    }

    DibHeaderInfo info;

    if (!icon_parse_dib_header((const u8 *)dib_va, dib_size, 0, &info)) {
        return fail(ERROR_INVALID_DATA);
    }

    Surface decoded = {0};

    if (!icon_decode_dib_pixels((const u8 *)dib_va, dib_size, &info, &decoded, NULL, NULL)) {
        return 0u;
    }

    if (load_flags & (LR_LOADMAP3DCOLORS | LR_LOADTRANSPARENT)) {
        icon_apply_bitmap_load_flags(&decoded, load_flags);
    }

    if (load_flags & LR_MONOCHROME) {
        icon_convert_surface_monochrome(&decoded);
    }

    if (desired_width > 0 || desired_height > 0) {
        i32 target_width = desired_width > 0 ? desired_width : decoded.w;
        i32 target_height = desired_height > 0 ? desired_height : decoded.h;

        if (target_width != decoded.w || target_height != decoded.h) {
            Surface scaled = {0};

            if (!icon_scale_surface(&decoded, target_width, target_height, &scaled)) {
                gfx_free(&decoded);
                return 0u;
            }

            gfx_free(&decoded);
            decoded = scaled;
        }
    }

    return icon_create_bitmap_object(&decoded, (u8)info.bit_count, load_flags);
}

/* ------------------------------------------- Bitmap copy, stock resolution, drawing */

u32 icon_read_bitmap_pixel(const Obj *bitmap_obj, i32 x, i32 y)
{
    if (!bitmap_obj || !bitmap_obj->surf.px || x < 0 || y < 0 || x >= bitmap_obj->surf.w ||
        y >= bitmap_obj->surf.h) {
        return 0u;
    }

    i32 src_y =
        (bitmap_obj->dib_uva && !bitmap_obj->dib_top_down) ? (bitmap_obj->surf.h - 1 - y) : y;

    if (bitmap_obj->dib_uva && bitmap_obj->dib_bpp == BITMAP_BPP_8) {
        i32 stride = bitmap_obj->dib_stride ? bitmap_obj->dib_stride : bitmap_obj->surf.w;
        u8 gray = ((const u8 *)bitmap_obj->surf.px)[(u64)(u32)src_y * (u64)(u32)stride + (u32)x];
        return bitmap_pack_rgb((u32)gray, (u32)gray, (u32)gray);
    }

    return bitmap_obj->surf.px[(u64)(u32)src_y * (u64)(u32)bitmap_obj->surf.pitch + (u32)x];
}

int icon_bitmap_readable(const Obj *bitmap_obj)
{
    if (!bitmap_obj || !bitmap_obj->surf.px || bitmap_obj->surf.w <= 0 || bitmap_obj->surf.h <= 0) {
        return 0;
    }

    if (bitmap_obj->dib_uva && bitmap_obj->dib_pin <= 0) {
        u64 need = bitmap_obj->dib_bytes
                       ? bitmap_obj->dib_bytes
                       : (u64)(u32)bitmap_obj->surf.w * (u64)(u32)bitmap_obj->surf.h * sizeof(u32);

        if (!uok(bitmap_obj->dib_uva, need, 0)) {
            return 0;
        }
    }

    return 1;
}

static int icon_alloc_bitmap_copy(const Surface *src, u8 source_bit_count, u64 *handle_out)
{
    u64 handle = 0u;
    Obj *bitmap_obj = obj_alloc(GOBJ_BITMAP, &handle);

    if (!bitmap_obj) {
        return 0;
    }

    if (!gfx_alloc(&bitmap_obj->surf, src->w, src->h)) {
        bitmap_obj->type = GOBJ_FREE;
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    for (i32 y = 0; y < src->h; y++) {
        memcpy(bitmap_obj->surf.px + (u64)(u32)y * (u64)(u32)bitmap_obj->surf.pitch,
               src->px + (u64)(u32)y * (u64)(u32)src->pitch, (usize)(u32)src->w * sizeof(u32));
    }

    bitmap_obj->source_bit_count = source_bit_count;
    *handle_out = handle;
    return 1;
}

static int icon_copy_bitmap_pair(const IconObj *icon, u64 *mask_handle_out, u64 *color_handle_out)
{
    u64 mask_handle = 0u;
    u64 color_handle = 0u;
    u8 color_bit_count = icon->has_alpha ? (u8)BITMAP_BPP_32 : (u8)BITMAP_BPP_24;

    if (!icon_alloc_bitmap_copy(&icon->mask, (u8)BITMAP_BPP_1, &mask_handle)) {
        return 0;
    }

    if (!icon_alloc_bitmap_copy(&icon->color, color_bit_count, &color_handle)) {
        u64 delete_args[1] = {mask_handle};
        DeleteObject(delete_args);
        return 0;
    }

    *mask_handle_out = mask_handle;
    *color_handle_out = color_handle;
    return 1;
}

static IconObj *icon_resolve_or_stock(GuiProc *gui_process, u64 handle, IconObj *stock_icon)
{
    IconObj *icon = icon_lookup(gui_process, handle);

    if (icon) {
        return icon;
    }

    if (handle == H_ICON || handle == H_CURSOR) {
        memset(stock_icon, 0, sizeof *stock_icon);

        if (!icon_build_stock_surfaces(IDI_APPLICATION, ICON_DEFAULT_SIZE, ICON_DEFAULT_SIZE,
                                       &stock_icon->color, &stock_icon->mask)) {
            return NULL;
        }

        stock_icon->used = 1;
        stock_icon->is_icon = (handle == H_ICON);
        stock_icon->width = stock_icon->color.w;
        stock_icon->height = stock_icon->color.h;
        return stock_icon;
    }

    w32_set_err(ERROR_INVALID_CURSOR_HANDLE);
    return NULL;
}

static u32 icon_blend_pixel(u32 dest_pixel, u32 src_pixel)
{
    u32 alpha = (src_pixel >> BITMAP_ALPHA_SHIFT) & BITMAP_CHANNEL_MAX;

    if (alpha == 0u) {
        return dest_pixel;
    }

    if (alpha == BITMAP_CHANNEL_MAX) {
        return src_pixel;
    }

    u32 inverse_alpha = BITMAP_CHANNEL_MAX - alpha;
    u32 dest_alpha = (dest_pixel >> BITMAP_ALPHA_SHIFT) & BITMAP_CHANNEL_MAX;
    u32 src_red = (src_pixel >> BITMAP_RED_SHIFT) & BITMAP_CHANNEL_MAX;
    u32 src_green = (src_pixel >> BITMAP_GREEN_SHIFT) & BITMAP_CHANNEL_MAX;
    u32 src_blue = src_pixel & BITMAP_CHANNEL_MAX;
    u32 dest_red = (dest_pixel >> BITMAP_RED_SHIFT) & BITMAP_CHANNEL_MAX;
    u32 dest_green = (dest_pixel >> BITMAP_GREEN_SHIFT) & BITMAP_CHANNEL_MAX;
    u32 dest_blue = dest_pixel & BITMAP_CHANNEL_MAX;
    u32 out_alpha =
        alpha + (dest_alpha * inverse_alpha + BITMAP_BLEND_ROUND_HALF) / BITMAP_CHANNEL_MAX;
    u32 out_red =
        (src_red * alpha + dest_red * inverse_alpha + BITMAP_BLEND_ROUND_HALF) / BITMAP_CHANNEL_MAX;
    u32 out_green = (src_green * alpha + dest_green * inverse_alpha + BITMAP_BLEND_ROUND_HALF) /
                    BITMAP_CHANNEL_MAX;
    u32 out_blue = (src_blue * alpha + dest_blue * inverse_alpha + BITMAP_BLEND_ROUND_HALF) /
                   BITMAP_CHANNEL_MAX;
    return (out_alpha << BITMAP_ALPHA_SHIFT) | bitmap_pack_rgb(out_red, out_green, out_blue);
}

static void icon_resolve_draw_size(const IconObj *icon, i32 requested_width, i32 requested_height,
                                   u32 draw_flags, i32 *draw_width_out, i32 *draw_height_out)
{
    i32 draw_width = requested_width;
    i32 draw_height = requested_height;

    if (draw_width <= 0) {
        draw_width = (draw_flags & DI_DEFAULTSIZE) ? ICON_DEFAULT_SIZE : icon->width;
    }

    if (draw_height <= 0) {
        draw_height = (draw_flags & DI_DEFAULTSIZE) ? ICON_DEFAULT_SIZE : icon->height;
    }

    if (draw_width > MAX_BITMAP) {
        draw_width = MAX_BITMAP;
    }

    if (draw_height > MAX_BITMAP) {
        draw_height = MAX_BITMAP;
    }

    *draw_width_out = draw_width;
    *draw_height_out = draw_height;
}

static void icon_blit_to_target(const IconObj *icon, Target *target_surface, i32 dest_x0,
                                i32 dest_y0, i32 draw_width, i32 draw_height, Rect clipped,
                                u32 effective_flags)
{
    for (i32 y = clipped.y0; y < clipped.y1; y++) {
        i32 src_y = (i32)((i64)(y - dest_y0) * icon->height / draw_height);
        i32 surface_y = target_surface->bottom_up ? (target_surface->s.h - 1 - y) : y;
        u32 *dest_row =
            target_surface->s.px + (u64)(u32)surface_y * (u64)(u32)target_surface->s.pitch;
        const u32 *color_row = icon->color.px + (u64)(u32)src_y * (u64)(u32)icon->color.pitch;
        const u32 *mask_row = icon->mask.px + (u64)(u32)src_y * (u64)(u32)icon->mask.pitch;

        for (i32 x = clipped.x0; x < clipped.x1; x++) {
            i32 src_x = (i32)((i64)(x - dest_x0) * icon->width / draw_width);
            u32 src_color = color_row[src_x];
            u32 src_mask = mask_row[src_x] & BITMAP_RGB_MASK;

            if (effective_flags == DI_NORMAL) {
                if (icon->has_alpha) {
                    dest_row[x] = icon_blend_pixel(dest_row[x], src_color);
                } else if (src_mask == BITMAP_MASK_OPAQUE) {
                    dest_row[x] = src_color & BITMAP_RGB_MASK;
                } else if ((src_color & BITMAP_RGB_MASK) != 0u) {
                    dest_row[x] = (dest_row[x] ^ src_color) & BITMAP_RGB_MASK;
                }
            } else if (effective_flags == DI_MASK) {
                dest_row[x] = src_mask;
            } else {
                dest_row[x] = src_color & BITMAP_RGB_MASK;
            }
        }
    }
}

static u64 icon_draw_impl(u64 hdc, i32 logical_x, i32 logical_y, u64 icon_handle,
                          i32 requested_width, i32 requested_height, u64 background_brush,
                          u32 draw_flags)
{
    GuiProc *gui_process = gp_get();

    if (!gui_process) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    Target target_surface;
    DC *dc = draw_dc(hdc, &target_surface);

    if (!dc) {
        return fail(ERROR_INVALID_HANDLE);
    }

    IconObj stock_icon = {0};
    IconObj *icon = icon_resolve_or_stock(gui_process, icon_handle, &stock_icon);

    if (!icon) {
        return 0u;
    }

    i32 draw_width = 0;
    i32 draw_height = 0;
    icon_resolve_draw_size(icon, requested_width, requested_height, draw_flags, &draw_width,
                           &draw_height);

    if (target_surface.bpp != BITMAP_BPP_32) {
        icon_release_stock(icon, &stock_icon);
        return fail(ERROR_NOT_SUPPORTED);
    }

    i32 dest_x0 = tx_of(dc, &target_surface, logical_x);
    i32 dest_y0 = ty_of(dc, &target_surface, logical_y);
    Rect dest_rect = rect(dest_x0, dest_y0, dest_x0 + draw_width, dest_y0 + draw_height);
    Rect clipped = rect_and(dest_rect, target_surface.clip);

    if (background_brush) {
        gdi_fill_brush_rect(dc, &target_surface, dest_rect, background_brush, 0u);
    }

    u32 effective_flags = draw_flags & DI_NORMAL;

    if (effective_flags == 0u) {
        effective_flags = DI_NORMAL;
    }

    if (!rect_empty(clipped) && target_surface.s.px) {
        icon_blit_to_target(icon, &target_surface, dest_x0, dest_y0, draw_width, draw_height,
                            clipped, effective_flags);
        damage(&target_surface, clipped);
    }

    icon_release_stock(icon, &stock_icon);
    return 1u;
}

/* ------------------------------------------- Exported user32 APIs */

u64 LoadBitmapA(u64 *a) { return bitmap_load_from_resource(a[0], a[1], 0, 0, 0, 0u); }

u64 LoadBitmapW(u64 *a) { return bitmap_load_from_resource(a[0], a[1], 1, 0, 0, 0u); }

static u64 load_icon_impl(u64 *a, int wide)
{
    GuiProc *gui_process = gp_get();

    if (!gui_process) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    return icon_load_from_resource(gui_process, a[0], a[1], wide, 0, 0, LR_DEFAULTSIZE | LR_SHARED);
}

u64 LoadIconA(u64 *a) { return load_icon_impl(a, 0); }

u64 LoadIconW(u64 *a) { return load_icon_impl(a, 1); }

static u64 load_image_impl(u64 *a, int wide)
{
    u64 hinst = a[0];
    u64 name_arg = a[1];
    u32 image_type = (u32)a[2];
    i32 desired_width = (i32)a[3];
    i32 desired_height = (i32)a[4];
    u32 load_flags = (u32)a[5];

    if (load_flags & LR_LOADFROMFILE) {
        return fail(ERROR_CALL_NOT_IMPLEMENTED);
    }

    if (desired_width < 0 || desired_height < 0 || desired_width > MAX_BITMAP ||
        desired_height > MAX_BITMAP) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (image_type == IMAGE_BITMAP) {
        return bitmap_load_from_resource(hinst, name_arg, wide, desired_width, desired_height,
                                         load_flags);
    }

    if (image_type == IMAGE_ICON) {
        GuiProc *gui_process = gp_get();

        if (!gui_process) {
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }

        return icon_load_from_resource(gui_process, hinst, name_arg, wide, desired_width,
                                       desired_height, load_flags);
    }

    if (image_type == IMAGE_CURSOR) {
        return H_CURSOR;
    }

    return fail(ERROR_INVALID_PARAMETER);
}

u64 LoadImageA(u64 *a) { return load_image_impl(a, 0); }

u64 LoadImageW(u64 *a) { return load_image_impl(a, 1); }

static int icon_fill_indirect_pixels(IconObj *icon, const Obj *mask_obj, const Obj *color_obj,
                                     i32 width, i32 height)
{
    int any_alpha = 0;
    int color_has_alpha_channel =
        color_obj && (color_obj->source_bit_count == BITMAP_BPP_32 ||
                      (color_obj->source_bit_count == 0u && color_obj->dib_bpp == BITMAP_BPP_32));

    for (i32 y = 0; y < height; y++) {
        u32 *color_dest = icon->color.px + (u64)(u32)y * (u64)(u32)icon->color.pitch;
        u32 *mask_dest = icon->mask.px + (u64)(u32)y * (u64)(u32)icon->mask.pitch;

        for (i32 x = 0; x < width; x++) {
            u32 mask_pixel = icon_read_bitmap_pixel(mask_obj, x, y) & BITMAP_RGB_MASK;
            mask_dest[x] = (mask_pixel != 0u) ? BITMAP_MASK_TRANSPARENT : BITMAP_MASK_OPAQUE;

            if (color_obj) {
                u32 color_pixel = icon_read_bitmap_pixel(color_obj, x, y);

                if (color_has_alpha_channel) {
                    color_dest[x] = color_pixel;

                    if ((color_pixel >> BITMAP_ALPHA_SHIFT) != 0u) {
                        any_alpha = 1;
                    }
                } else {
                    color_dest[x] = color_pixel & BITMAP_RGB_MASK;
                }
            } else {
                u32 xor_pixel = icon_read_bitmap_pixel(mask_obj, x, height + y) & BITMAP_RGB_MASK;
                color_dest[x] = xor_pixel;
            }
        }
    }

    return any_alpha;
}

u64 CreateIconIndirect(u64 *a)
{
    GuiProc *gui_process = gp_get();

    if (!gui_process) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if (!uok(a[0], sizeof(WinIconInfo), 0)) {
        return fail(ERROR_NOACCESS);
    }

    WinIconInfo info;
    memcpy(&info, (const void *)a[0], sizeof info);

    Obj *mask_obj = obj_get(info.mask_bmp, GOBJ_BITMAP);

    if (!icon_bitmap_readable(mask_obj)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    Obj *color_obj = info.color_bmp ? obj_get(info.color_bmp, GOBJ_BITMAP) : NULL;

    if (info.color_bmp && !icon_bitmap_readable(color_obj)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    i32 width = 0;
    i32 height = 0;

    if (color_obj) {
        width = color_obj->surf.w;
        height = color_obj->surf.h;
    } else {
        if ((mask_obj->surf.h & 1) != 0 || mask_obj->surf.h < 2) {
            return fail(ERROR_INVALID_PARAMETER);
        }

        width = mask_obj->surf.w;
        height = mask_obj->surf.h / 2;
    }

    if (width <= 0 || height <= 0 || width > MAX_BITMAP || height > MAX_BITMAP) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 handle = 0u;
    IconObj *icon = icon_alloc_slot(gui_process, &handle);

    if (!icon) {
        return 0u;
    }

    if (!gfx_alloc(&icon->color, width, height) || !gfx_alloc(&icon->mask, width, height)) {
        icon_free_slot(icon);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    icon->is_icon = info.is_icon ? 1 : 0;
    icon->shared = 0;
    icon->has_alpha = icon_fill_indirect_pixels(icon, mask_obj, color_obj, width, height);
    icon->width = width;
    icon->height = height;
    icon->hotspot_x = info.is_icon ? (width / 2) : (i32)info.x_hotspot;
    icon->hotspot_y = info.is_icon ? (height / 2) : (i32)info.y_hotspot;
    return handle;
}

static int icon_fill_raw_bits(IconObj *icon, const u8 *and_src, const u8 *xor_src, u64 and_stride,
                              u64 xor_stride, u32 bit_count, i32 width, i32 height)
{
    int any_alpha = 0;

    for (i32 y = 0; y < height; y++) {
        const u8 *and_row = and_src + (u64)(u32)y * and_stride;
        const u8 *xor_row = xor_src + (u64)(u32)y * xor_stride;
        u32 *color_dest = icon->color.px + (u64)(u32)y * (u64)(u32)icon->color.pitch;
        u32 *mask_dest = icon->mask.px + (u64)(u32)y * (u64)(u32)icon->mask.pitch;

        (void)bitmap_decode_word_row(and_row, BITMAP_BPP_1, width, mask_dest);

        if (bitmap_decode_word_row(xor_row, bit_count, width, color_dest)) {
            any_alpha = 1;
        }
    }

    return any_alpha;
}

u64 CreateIcon(u64 *a)
{
    GuiProc *gui_process = gp_get();
    i32 width = (i32)a[1];
    i32 height = (i32)a[2];
    u32 bit_count = (u32)(u8)a[4];
    u64 and_bits_va = a[5];
    u64 xor_bits_va = a[6];

    if (!gui_process) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if (width <= 0 || height <= 0 || width > ICON_MAX_DIMENSION || height > ICON_MAX_DIMENSION ||
        (bit_count != BITMAP_BPP_1 && bit_count != BITMAP_BPP_16 && bit_count != BITMAP_BPP_24 &&
         bit_count != BITMAP_BPP_32)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 and_stride = bitmap_word_stride(width, BITMAP_BPP_1);
    u64 xor_stride = bitmap_word_stride(width, bit_count);

    if (!uok(and_bits_va, and_stride * (u64)(u32)height, 0) ||
        !uok(xor_bits_va, xor_stride * (u64)(u32)height, 0)) {
        return fail(ERROR_NOACCESS);
    }

    u64 handle = 0u;
    IconObj *icon = icon_alloc_slot(gui_process, &handle);

    if (!icon) {
        return 0u;
    }

    if (!gfx_alloc(&icon->color, width, height) || !gfx_alloc(&icon->mask, width, height)) {
        icon_free_slot(icon);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    icon->is_icon = 1;
    icon->shared = 0;
    icon->has_alpha = icon_fill_raw_bits(icon, (const u8 *)and_bits_va, (const u8 *)xor_bits_va,
                                         and_stride, xor_stride, bit_count, width, height);
    icon->width = width;
    icon->height = height;
    icon->hotspot_x = width / 2;
    icon->hotspot_y = height / 2;
    return handle;
}

static u32 icon_dib_used_bytes(const u8 *dib_data, u32 dib_size)
{
    if (icon_is_png_data(dib_data, dib_size)) {
        return 0u;
    }

    DibHeaderInfo info;

    if (!icon_parse_dib_header(dib_data, dib_size, 1, &info)) {
        return 0u;
    }

    u64 palette_bytes = (u64)info.palette_count * (u64)info.palette_entry_bytes;
    u64 pixel_bytes = icon_dib_stride(info.width, info.bit_count) * (u64)(u32)info.height;
    u64 mask_bytes = icon_dib_stride(info.width, BITMAP_BPP_1) * (u64)(u32)info.height;
    u64 required_bytes = (u64)info.header_size + palette_bytes + pixel_bytes;

    if (required_bytes > (u64)dib_size) {
        return 0u;
    }

    u64 total_bytes = required_bytes + mask_bytes;

    if (total_bytes > (u64)dib_size) {
        total_bytes = (u64)dib_size;
    }

    return (u32)total_bytes;
}

static void icon_read_cursor_hotspot(u64 data_va, int is_icon, i32 *hotspot_x_out,
                                     i32 *hotspot_y_out)
{
    *hotspot_x_out = 0;
    *hotspot_y_out = 0;

    if (!is_icon) {
        WinCursorHotspot hotspot;
        memcpy(&hotspot, (const void *)data_va, sizeof hotspot);
        *hotspot_x_out = (i32)hotspot.hotspot_x;
        *hotspot_y_out = (i32)hotspot.hotspot_y;
    }
}

static u64 icon_find_cached_data(const GuiProc *gui_process, const u8 *raw_data, u32 data_size,
                                 int is_icon, int monochrome, i32 target_width, i32 target_height,
                                 IconSource *source)
{
    u64 content_hash_low = 0u;
    u64 content_hash_high = 0u;
    icon_hash_bytes(raw_data, data_size, &content_hash_low, &content_hash_high);
    source->shared_data_size = data_size;
    source->shared_hash_low = content_hash_low;
    source->shared_hash_high = content_hash_high;
    return icon_find_shared_data(gui_process, data_size, content_hash_low, content_hash_high,
                                 is_icon, monochrome, target_width, target_height);
}

u64 CreateIconFromResourceEx(u64 *a)
{
    GuiProc *gui_process = gp_get();
    u64 data_va = a[0];
    u32 data_size = (u32)a[1];
    int is_icon = (u32)a[2] != 0u;
    i32 desired_width = (i32)a[4];
    i32 desired_height = (i32)a[5];
    u32 flags = (u32)a[6];

    if (!gui_process) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    u32 prefix_size = is_icon ? 0u : (u32)sizeof(WinCursorHotspot);
    u32 min_size = (u32)sizeof(WinBitmapCoreHeader) + prefix_size;

    if (data_size < min_size || !uok(data_va, data_size, 0)) {
        return fail(ERROR_INVALID_DATA);
    }

    if (desired_width < 0 || desired_height < 0 || desired_width > MAX_BITMAP ||
        desired_height > MAX_BITMAP) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    const u8 *dib_data = (const u8 *)data_va + prefix_size;
    u32 dib_size = data_size - prefix_size;
    u32 used_dib_bytes = icon_dib_used_bytes(dib_data, dib_size);

    if (used_dib_bytes == 0u) {
        return fail(ERROR_INVALID_DATA);
    }

    IconSource source;
    memset(&source, 0, sizeof source);
    icon_read_cursor_hotspot(data_va, is_icon, &source.hotspot_x, &source.hotspot_y);

    i32 target_width = desired_width;
    i32 target_height = desired_height;
    icon_apply_default_size(flags, &target_width, &target_height);

    if (flags & LR_SHARED) {
        u64 cached = icon_find_cached_data(
            gui_process, (const u8 *)data_va, prefix_size + used_dib_bytes, is_icon,
            (flags & LR_MONOCHROME) != 0u, target_width, target_height, &source);

        if (cached) {
            return cached;
        }
    }

    return icon_create_from_dib(gui_process, dib_data, dib_size, is_icon, target_width,
                                target_height, flags, &source);
}

u64 CreateIconFromResource(u64 *a)
{
    u64 forward_args[7] = {a[0], a[1], a[2], a[3], 0u, 0u, 0u};
    return CreateIconFromResourceEx(forward_args);
}

static u64 destroy_icon_or_cursor(u64 handle)
{
    if (handle == H_ICON || handle == H_CURSOR) {
        return 1u;
    }

    GuiProc *gui_process = gp_cur();
    IconObj *icon = icon_lookup(gui_process, handle);

    if (!icon) {
        return fail(ERROR_INVALID_CURSOR_HANDLE);
    }

    if (!icon->shared) {
        icon_free_slot(icon);
    }

    return 1u;
}

u64 DestroyIcon(u64 *a) { return destroy_icon_or_cursor(a[0]); }

u64 DestroyCursor(u64 *a) { return destroy_icon_or_cursor(a[0]); }

static int icon_fill_base_info(u64 icon_handle, WinIconInfo *base_out, IconObj *stock_icon,
                               IconObj **resolved_out)
{
    GuiProc *gui_process = gp_get();

    if (!gui_process) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    IconObj *icon = icon_resolve_or_stock(gui_process, icon_handle, stock_icon);

    if (!icon) {
        return 0;
    }

    u64 mask_handle = 0u;
    u64 color_handle = 0u;

    if (!icon_copy_bitmap_pair(icon, &mask_handle, &color_handle)) {
        icon_release_stock(icon, stock_icon);
        return 0;
    }

    memset(base_out, 0, sizeof *base_out);
    base_out->is_icon = icon->is_icon;
    base_out->x_hotspot = (u32)icon->hotspot_x;
    base_out->y_hotspot = (u32)icon->hotspot_y;
    base_out->mask_bmp = mask_handle;
    base_out->color_bmp = color_handle;
    *resolved_out = icon;
    return 1;
}

u64 GetIconInfo(u64 *a)
{
    if (!uok(a[1], sizeof(WinIconInfo), 1)) {
        return fail(ERROR_NOACCESS);
    }

    IconObj stock_icon = {0};
    IconObj *icon = NULL;
    WinIconInfo out;

    if (!icon_fill_base_info(a[0], &out, &stock_icon, &icon)) {
        return 0u;
    }

    memcpy((void *)a[1], &out, sizeof out);
    icon_release_stock(icon, &stock_icon);
    return 1u;
}

int icon_get_info_ex_kernel(u64 icon_handle, WinIconInfoExW *out_info)
{
    IconObj stock_icon = {0};
    IconObj *icon = NULL;
    WinIconInfo base;

    if (!icon_fill_base_info(icon_handle, &base, &stock_icon, &icon)) {
        return 0;
    }

    memset(out_info, 0, sizeof *out_info);
    out_info->cb_size = (u32)sizeof(WinIconInfoExW);
    out_info->is_icon = base.is_icon;
    out_info->x_hotspot = base.x_hotspot;
    out_info->y_hotspot = base.y_hotspot;
    out_info->mask_bmp = base.mask_bmp;
    out_info->color_bmp = base.color_bmp;
    out_info->res_id = (u16)icon->resource_id;

    if (icon->resource_name[0] != '\0') {
        win_copy_ascii_to_u16(icon->resource_name, out_info->res_name,
                              sizeof(out_info->res_name) / sizeof(out_info->res_name[0]));
    }

    if (icon->hinst != 0u) {
        const Module *module = pe_mod_by_base(icon->hinst);

        if (module) {
            const char *module_path = module->path[0] ? module->path : module->name;
            win_copy_ascii_to_u16(module_path, out_info->mod_name,
                                  sizeof(out_info->mod_name) / sizeof(out_info->mod_name[0]));
        }
    }

    icon_release_stock(icon, &stock_icon);
    return 1;
}

static u64 get_icon_info_ex_impl(u64 *args, int wide)
{
    u32 min_size = wide ? (u32)sizeof(WinIconInfoExW) : (u32)sizeof(WinIconInfoExA);

    if (!uok(args[1], sizeof(u32), 0)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cb_size = 0u;
    memcpy(&cb_size, (const void *)args[1], sizeof cb_size);

    if (cb_size < min_size || cb_size > ICON_INFO_EX_MAX_BYTES) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!uok(args[1], cb_size, 1)) {
        return fail(ERROR_NOACCESS);
    }

    WinIconInfoExW info;

    if (!icon_get_info_ex_kernel(args[0], &info)) {
        return 0u;
    }

    u8 *dest = (u8 *)args[1];
    memset(dest + sizeof(u32), 0, cb_size - sizeof(u32));

    if (wide) {
        info.cb_size = cb_size;
        memcpy(dest, &info, sizeof info);
    } else {
        WinIconInfoExA narrow;
        memset(&narrow, 0, sizeof narrow);
        narrow.cb_size = cb_size;
        narrow.is_icon = info.is_icon;
        narrow.x_hotspot = info.x_hotspot;
        narrow.y_hotspot = info.y_hotspot;
        narrow.mask_bmp = info.mask_bmp;
        narrow.color_bmp = info.color_bmp;
        narrow.res_id = info.res_id;
        win_copy_u16_to_ascii(info.mod_name, narrow.mod_name, sizeof narrow.mod_name);
        win_copy_u16_to_ascii(info.res_name, narrow.res_name, sizeof narrow.res_name);
        memcpy(dest, &narrow, sizeof narrow);
    }

    return 1u;
}

u64 GetIconInfoExA(u64 *a) { return get_icon_info_ex_impl(a, 0); }

u64 GetIconInfoExW(u64 *a) { return get_icon_info_ex_impl(a, 1); }

static u64 copy_bitmap_image(u64 src_handle, i32 desired_width, i32 desired_height, u32 copy_flags)
{
    if (copy_flags & LR_COPYFROMRESOURCE) {
        return fail(ERROR_CALL_NOT_IMPLEMENTED);
    }

    Obj *src = obj_get(src_handle, GOBJ_BITMAP);

    if (!icon_bitmap_readable(src)) {
        return fail(ERROR_INVALID_HANDLE);
    }

    i32 target_width = desired_width > 0 ? desired_width : src->surf.w;
    i32 target_height = desired_height > 0 ? desired_height : src->surf.h;

    if ((copy_flags & LR_COPYRETURNORG) && !(copy_flags & (LR_MONOCHROME | LR_CREATEDIBSECTION)) &&
        target_width == src->surf.w && target_height == src->surf.h) {
        return src_handle;
    }

    Surface copied = {0};

    if (!gfx_alloc(&copied, target_width, target_height)) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    for (i32 y = 0; y < target_height; y++) {
        i32 src_y = (i32)((i64)y * src->surf.h / target_height);
        u32 *dest_row = copied.px + (u64)(u32)y * (u64)(u32)copied.pitch;

        for (i32 x = 0; x < target_width; x++) {
            i32 src_x = (i32)((i64)x * src->surf.w / target_width);
            dest_row[x] = icon_read_bitmap_pixel(src, src_x, src_y);
        }
    }

    if (copy_flags & LR_MONOCHROME) {
        icon_convert_surface_monochrome(&copied);
    }

    u8 original_bit_count = src->source_bit_count ? src->source_bit_count : src->dib_bpp;
    u64 dest_handle = icon_create_bitmap_object(&copied, original_bit_count, copy_flags);

    if (!dest_handle) {
        return 0u;
    }

    if (copy_flags & LR_COPYDELETEORG) {
        u64 delete_args[1] = {src_handle};
        DeleteObject(delete_args);
    }

    return dest_handle;
}

static u64 icon_reload_from_resource(GuiProc *gui_process, u64 src_handle, const IconObj *src,
                                     i32 target_width, i32 target_height, u32 copy_flags)
{
    if (src->hinst == 0u || (src->resource_id == 0u && src->resource_name[0] == '\0')) {
        return 0u;
    }

    u64 reloaded = icon_load_from_resource_parsed(
        gui_process, src->hinst, src->resource_name[0] != '\0', src->resource_name,
        src->resource_id, target_width, target_height, copy_flags & LR_MONOCHROME);

    if (reloaded && (copy_flags & LR_COPYDELETEORG)) {
        destroy_icon_or_cursor(src_handle);
    }

    return reloaded;
}

static u64 copy_icon_image(u64 src_handle, u32 image_type, i32 desired_width, i32 desired_height,
                           u32 copy_flags)
{
    GuiProc *gui_process = gp_get();

    if (!gui_process) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    IconObj stock_icon = {0};
    IconObj *src = icon_resolve_or_stock(gui_process, src_handle, &stock_icon);

    if (!src) {
        return 0u;
    }

    i32 target_width = desired_width;
    i32 target_height = desired_height;
    icon_apply_default_size(copy_flags, &target_width, &target_height);

    if (target_width == 0) {
        target_width = src->width;
    }

    if (target_height == 0) {
        target_height = src->height;
    }

    if ((copy_flags & LR_COPYRETURNORG) && !(copy_flags & LR_MONOCHROME) &&
        target_width == src->width && target_height == src->height) {
        icon_release_stock(src, &stock_icon);
        return src_handle;
    }

    if ((copy_flags & LR_COPYFROMRESOURCE) && src != &stock_icon) {
        u64 reloaded = icon_reload_from_resource(gui_process, src_handle, src, target_width,
                                                 target_height, copy_flags);

        if (reloaded) {
            return reloaded;
        }
    }

    u64 dest_handle = 0u;
    IconObj *dest = icon_alloc_slot(gui_process, &dest_handle);

    if (!dest) {
        icon_release_stock(src, &stock_icon);
        return 0u;
    }

    if (!icon_scale_surface(&src->color, target_width, target_height, &dest->color) ||
        !icon_scale_surface(&src->mask, target_width, target_height, &dest->mask)) {
        icon_free_slot(dest);
        icon_release_stock(src, &stock_icon);
        return 0u;
    }

    if (copy_flags & LR_MONOCHROME) {
        icon_convert_surface_monochrome(&dest->color);
    }

    dest->is_icon = (image_type == IMAGE_ICON) ? 1 : 0;
    dest->shared = 0;
    dest->has_alpha = src->has_alpha;
    dest->width = target_width;
    dest->height = target_height;
    dest->hotspot_x = (i32)((i64)src->hotspot_x * target_width / src->width);
    dest->hotspot_y = (i32)((i64)src->hotspot_y * target_height / src->height);

    if (src != &stock_icon && (copy_flags & LR_COPYDELETEORG)) {
        destroy_icon_or_cursor(src_handle);
    }

    icon_release_stock(src, &stock_icon);
    return dest_handle;
}

u64 CopyImage(u64 *a)
{
    u64 src_handle = a[0];
    u32 image_type = (u32)a[1];
    i32 desired_width = (i32)a[2];
    i32 desired_height = (i32)a[3];
    u32 copy_flags = (u32)a[4];

    if (!src_handle || desired_width < 0 || desired_height < 0 || desired_width > MAX_BITMAP ||
        desired_height > MAX_BITMAP) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (image_type == IMAGE_BITMAP) {
        return copy_bitmap_image(src_handle, desired_width, desired_height, copy_flags);
    }

    if (image_type == IMAGE_ICON || image_type == IMAGE_CURSOR) {
        return copy_icon_image(src_handle, image_type, desired_width, desired_height, copy_flags);
    }

    return fail(ERROR_INVALID_PARAMETER);
}

u64 DrawIcon(u64 *a)
{
    return icon_draw_impl(a[0], (i32)a[1], (i32)a[2], a[3], 0, 0, 0u, DI_NORMAL);
}

u64 DrawIconEx(u64 *a)
{
    return icon_draw_impl(a[0], (i32)a[1], (i32)a[2], a[3], (i32)a[4], (i32)a[5], a[7], (u32)a[8]);
}
