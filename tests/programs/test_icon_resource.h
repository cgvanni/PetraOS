/* Shared icon resource structures and test helpers for compattest and wow64gui. */
#pragma once

#include <windows.h>

enum {
    TEST_ICON_DIB_HEIGHT_FACTOR = 2,
};

#pragma pack(push, 1)
typedef struct TestGroupIconDirectory {
    WORD reserved;
    WORD type;
    WORD count;
} TestGroupIconDirectory;

typedef struct TestGroupIconDirectoryEntry {
    BYTE width;
    BYTE height;
    BYTE color_count;
    BYTE reserved;
    WORD planes;
    WORD bit_count;
    DWORD resource_bytes;
    WORD icon_id;
} TestGroupIconDirectoryEntry;
#pragma pack(pop)

typedef char check_test_group_directory_size[(sizeof(TestGroupIconDirectory) == 6) ? 1 : -1];
typedef char
    check_test_group_directory_entry_size[(sizeof(TestGroupIconDirectoryEntry) == 14) ? 1 : -1];

static __inline void write_single_entry_resource_directory(BYTE *resource_base,
                                                           DWORD directory_offset, DWORD entry_id,
                                                           DWORD child_offset)
{
    IMAGE_RESOURCE_DIRECTORY *directory =
        (IMAGE_RESOURCE_DIRECTORY *)(resource_base + directory_offset);
    directory->NumberOfIdEntries = 1;

    IMAGE_RESOURCE_DIRECTORY_ENTRY *entry = (IMAGE_RESOURCE_DIRECTORY_ENTRY *)(directory + 1);
    entry->Name = entry_id;
    entry->OffsetToData = child_offset;
}

static __inline void delete_bitmap_pair(HBITMAP first_bitmap, HBITMAP second_bitmap)
{
    if (first_bitmap) {
        DeleteObject(first_bitmap);
    }

    if (second_bitmap) {
        DeleteObject(second_bitmap);
    }
}
