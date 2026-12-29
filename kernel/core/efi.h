/*
 * efi.h -- the minimal subset of UEFI 2.x definitions used by boot.c.
 *
 * Only what boot.c needs is typed; every other function slot is a void*
 * placeholder, but all tables keep the exact slot ORDER and COUNT of the
 * specification. Offsets of the members boot.c relies on are verified at
 * compile time at the end of this file (x64: pointers and UINTN are 8 bytes).
 * EFIAPI on x64 is the Microsoft x64 calling convention, MSVC's default.
 */
#pragma once

typedef unsigned char      UINT8;
typedef unsigned short     UINT16;
typedef unsigned int       UINT32;
typedef unsigned long long UINT64;
typedef UINT64             UINTN;
typedef unsigned short     CHAR16;          /* UCS-2; MSVC L"..." matches */
typedef UINTN              EFI_STATUS;
typedef void              *EFI_HANDLE;
typedef UINT64             EFI_PHYSICAL_ADDRESS;

/* ---- status codes ---------------------------------------------------- */
#define EFI_SUCCESS            0
#define EFI_ERROR_BIT          0x8000000000000000ull
#define EFI_ERROR(s)           (((EFI_STATUS)(s) & EFI_ERROR_BIT) != 0)
#define EFI_LOAD_ERROR         (EFI_ERROR_BIT | 1)
#define EFI_UNSUPPORTED        (EFI_ERROR_BIT | 3)
#define EFI_BUFFER_TOO_SMALL   (EFI_ERROR_BIT | 5)
#define EFI_DEVICE_ERROR       (EFI_ERROR_BIT | 7)

typedef struct EFI_GUID {
    UINT32 Data1;
    UINT16 Data2;
    UINT16 Data3;
    UINT8  Data4[8];
} EFI_GUID;

#define EFI_LOADED_IMAGE_PROTOCOL_GUID \
    { 0x5B1B31A1, 0x9562, 0x11D2, { 0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } }
#define EFI_DEVICE_PATH_PROTOCOL_GUID \
    { 0x09576E91, 0x6D3F, 0x11D2, { 0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } }
#define EFI_BLOCK_IO_PROTOCOL_GUID \
    { 0x964E5B21, 0x6459, 0x11D2, { 0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } }
#define EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID \
    { 0x964E5B22, 0x6459, 0x11D2, { 0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } }
#define EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID \
    { 0x9042A9DE, 0x23DC, 0x4A38, { 0x96, 0xFB, 0x7A, 0xDE, 0xD0, 0x80, 0x51, 0x6A } }

typedef struct EFI_TABLE_HEADER {
    UINT64 Signature;
    UINT32 Revision;
    UINT32 HeaderSize;
    UINT32 CRC32;
    UINT32 Reserved;
} EFI_TABLE_HEADER;

/* ---- memory ----------------------------------------------------------- */
typedef UINT32 EFI_ALLOCATE_TYPE;           /* C enum = 32 bits */
#define AllocateAnyPages       0
#define AllocateMaxAddress     1
#define AllocateAddress        2

typedef UINT32 EFI_MEMORY_TYPE;             /* C enum = 32 bits */
#define EfiLoaderCode          1
#define EfiLoaderData          2
#define EfiConventionalMemory  7

typedef struct EFI_MEMORY_DESCRIPTOR {      /* same layout as EfiMemDesc */
    UINT32               Type;
    UINT32               Pad;
    EFI_PHYSICAL_ADDRESS PhysicalStart;
    UINT64               VirtualStart;
    UINT64               NumberOfPages;
    UINT64               Attribute;
} EFI_MEMORY_DESCRIPTOR;

/* ---- Simple Text Output protocol --------------------------------------- */
typedef struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;
struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
    void *Reset;
    EFI_STATUS (*OutputString)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, const CHAR16 *String);
    void *TestString;
    void *QueryMode;
    void *SetMode;
    void *SetAttribute;
    void *ClearScreen;
    void *SetCursorPosition;
    void *EnableCursor;
    void *Mode;
};

/* ---- Simple Text Input protocol ----------------------------------------- */
#define SCAN_ESC  0x17

typedef struct EFI_INPUT_KEY {
    UINT16 ScanCode;
    CHAR16 UnicodeChar;
} EFI_INPUT_KEY;

typedef struct EFI_SIMPLE_TEXT_INPUT_PROTOCOL EFI_SIMPLE_TEXT_INPUT_PROTOCOL;
struct EFI_SIMPLE_TEXT_INPUT_PROTOCOL {
    void *Reset;
    /* Does not wait: an error status if no key was pressed. */
    EFI_STATUS (*ReadKeyStroke)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, EFI_INPUT_KEY *Key);
    void *WaitForKey;
};

/* ---- Boot Services (44 function slots) ---------------------------------- */
#define ByProtocol 2u
typedef struct EFI_DEVICE_PATH_PROTOCOL EFI_DEVICE_PATH_PROTOCOL;

typedef struct EFI_BOOT_SERVICES {
    EFI_TABLE_HEADER Hdr;
    /* Task priority */
    void *RaiseTPL;                                                /*  1 */
    void *RestoreTPL;                                              /*  2 */
    /* Memory */
    EFI_STATUS (*AllocatePages)(EFI_ALLOCATE_TYPE Type, EFI_MEMORY_TYPE MemoryType,
                                UINTN Pages, EFI_PHYSICAL_ADDRESS *Memory);  /*  3 */
    EFI_STATUS (*FreePages)(EFI_PHYSICAL_ADDRESS Memory, UINTN Pages);      /*  4 */
    EFI_STATUS (*GetMemoryMap)(UINTN *MemoryMapSize, EFI_MEMORY_DESCRIPTOR *MemoryMap,
                               UINTN *MapKey, UINTN *DescriptorSize,
                               UINT32 *DescriptorVersion);                  /*  5 */
    EFI_STATUS (*AllocatePool)(EFI_MEMORY_TYPE PoolType, UINTN Size,
                               void **Buffer);                     /*  6 */
    EFI_STATUS (*FreePool)(void *Buffer);                          /*  7 */
    /* Events and timers */
    void *CreateEvent;                                             /*  8 */
    void *SetTimer;                                                /*  9 */
    void *WaitForEvent;                                            /* 10 */
    void *SignalEvent;                                             /* 11 */
    void *CloseEvent;                                              /* 12 */
    void *CheckEvent;                                              /* 13 */
    /* Protocol handlers */
    void *InstallProtocolInterface;                                /* 14 */
    void *ReinstallProtocolInterface;                              /* 15 */
    void *UninstallProtocolInterface;                              /* 16 */
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE Handle, const EFI_GUID *Protocol,
                                 void **Interface);                /* 17 */
    void *Reserved;                                                /* 18 */
    void *RegisterProtocolNotify;                                  /* 19 */
    void *LocateHandle;                                            /* 20 */
    void *LocateDevicePath;                                        /* 21 */
    void *InstallConfigurationTable;                               /* 22 */
    /* Images */
    EFI_STATUS (*LoadImage)(UINT8 BootPolicy, EFI_HANDLE ParentImageHandle,
                            EFI_DEVICE_PATH_PROTOCOL *DevicePath, void *SourceBuffer,
                            UINTN SourceSize, EFI_HANDLE *ImageHandle);     /* 23 */
    EFI_STATUS (*StartImage)(EFI_HANDLE ImageHandle, UINTN *ExitDataSize,
                             CHAR16 **ExitData);                            /* 24 */
    void *Exit;                                                    /* 25 */
    EFI_STATUS (*UnloadImage)(EFI_HANDLE ImageHandle);             /* 26 */
    EFI_STATUS (*ExitBootServices)(EFI_HANDLE ImageHandle, UINTN MapKey);   /* 27 */
    /* Miscellaneous */
    void *GetNextMonotonicCount;                                   /* 28 */
    EFI_STATUS (*Stall)(UINTN Microseconds);                       /* 29 */
    EFI_STATUS (*SetWatchdogTimer)(UINTN Timeout, UINT64 WatchdogCode,
                                   UINTN DataSize, CHAR16 *WatchdogData);   /* 30 */
    /* Driver support (EFI 1.1+) */
    EFI_STATUS (*ConnectController)(EFI_HANDLE ControllerHandle,
                                    EFI_HANDLE *DriverImageHandle,
                                    EFI_DEVICE_PATH_PROTOCOL *RemainingDevicePath,
                                    UINT8 Recursive);              /* 31 */
    void *DisconnectController;                                    /* 32 */
    /* Open and close protocol (EFI 1.1+) */
    void *OpenProtocol;                                            /* 33 */
    void *CloseProtocol;                                           /* 34 */
    void *OpenProtocolInformation;                                 /* 35 */
    /* Library (EFI 1.1+) */
    void *ProtocolsPerHandle;                                      /* 36 */
    EFI_STATUS (*LocateHandleBuffer)(UINT32 SearchType, const EFI_GUID *Protocol,
                                     void *SearchKey, UINTN *NoHandles,
                                     EFI_HANDLE **Buffer);         /* 37 */
    EFI_STATUS (*LocateProtocol)(const EFI_GUID *Protocol, void *Registration,
                                 void **Interface);                /* 38 */
    void *InstallMultipleProtocolInterfaces;                       /* 39 */
    void *UninstallMultipleProtocolInterfaces;                     /* 40 */
    /* 32-bit CRC (EFI 1.1+) */
    void *CalculateCrc32;                                          /* 41 */
    /* Miscellaneous (EFI 1.1+ / UEFI 2.0+) */
    void *CopyMem;                                                 /* 42 */
    void *SetMem;                                                  /* 43 */
    void *CreateEventEx;                                           /* 44 */
} EFI_BOOT_SERVICES;

/* ---- Runtime Services (the slots up to ResetSystem) ----------------------- */
#define EfiResetCold           0

typedef struct EFI_RUNTIME_SERVICES {
    EFI_TABLE_HEADER Hdr;
    void *GetTime;
    void *SetTime;
    void *GetWakeupTime;
    void *SetWakeupTime;
    void *SetVirtualAddressMap;
    void *ConvertPointer;
    void *GetVariable;
    void *GetNextVariableName;
    void *SetVariable;
    void *GetNextHighMonotonicCount;
    void (*ResetSystem)(UINT32 ResetType, EFI_STATUS ResetStatus, UINTN DataSize, void *ResetData);
} EFI_RUNTIME_SERVICES;

/* ---- System table -------------------------------------------------------- */
typedef struct EFI_SYSTEM_TABLE {
    EFI_TABLE_HEADER                 Hdr;
    CHAR16                          *FirmwareVendor;
    UINT32                           FirmwareRevision;
    EFI_HANDLE                       ConsoleInHandle;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *ConIn;
    EFI_HANDLE                       ConsoleOutHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *ConOut;
    EFI_HANDLE                       StandardErrorHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *StdErr;
    EFI_RUNTIME_SERVICES            *RuntimeServices;
    EFI_BOOT_SERVICES               *BootServices;
    UINTN                            NumberOfTableEntries;
    void                            *ConfigurationTable;
} EFI_SYSTEM_TABLE;

/* ---- Device Path protocol ------------------------------------------------ */
#define EFI_DP_TYPE_MEDIA          0x04u
#define EFI_DP_SUBTYPE_HARDDRIVE   0x01u
#define EFI_DP_SUBTYPE_FILEPATH    0x04u
#define EFI_DP_TYPE_END            0x7Fu
#define EFI_DP_SUBTYPE_END_ENTIRE  0xFFu
#define EFI_HD_SIG_MBR             0x01u
#define EFI_HD_SIG_GUID            0x02u

#pragma pack(push, 1)
struct EFI_DEVICE_PATH_PROTOCOL {
    UINT8 Type;
    UINT8 SubType;
    UINT8 Length[2];
};

typedef struct EFI_HARDDRIVE_DEVICE_PATH {
    EFI_DEVICE_PATH_PROTOCOL Header;
    UINT32 PartitionNumber;
    UINT64 PartitionStart;
    UINT64 PartitionSize;
    UINT8  Signature[16];
    UINT8  MBRType;
    UINT8  SignatureType;
} EFI_HARDDRIVE_DEVICE_PATH;
#pragma pack(pop)

/* ---- Block I/O protocol -------------------------------------------------- */
typedef struct EFI_BLOCK_IO_MEDIA {
    UINT32 MediaId;
    UINT8  RemovableMedia;
    UINT8  MediaPresent;
    UINT8  LogicalPartition;
    UINT8  ReadOnly;
    UINT8  WriteCaching;
    UINT8  Pad1[3];
    UINT32 BlockSize;
    UINT32 IoAlign;
    UINT32 Pad2;
    UINT64 LastBlock;
} EFI_BLOCK_IO_MEDIA;

typedef struct EFI_BLOCK_IO_PROTOCOL EFI_BLOCK_IO_PROTOCOL;
struct EFI_BLOCK_IO_PROTOCOL {
    UINT64              Revision;
    EFI_BLOCK_IO_MEDIA *Media;
    EFI_STATUS (*Reset)(EFI_BLOCK_IO_PROTOCOL *This, UINT8 ExtendedVerification);
    EFI_STATUS (*ReadBlocks)(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, UINT64 Lba,
                             UINTN BufferSize, void *Buffer);
    EFI_STATUS (*WriteBlocks)(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, UINT64 Lba,
                              UINTN BufferSize, void *Buffer);
    EFI_STATUS (*FlushBlocks)(EFI_BLOCK_IO_PROTOCOL *This);
};

/* ---- Loaded Image protocol ------------------------------------------------ */
typedef struct EFI_LOADED_IMAGE_PROTOCOL {
    UINT32            Revision;
    EFI_HANDLE        ParentHandle;
    EFI_SYSTEM_TABLE *SystemTable;
    EFI_HANDLE        DeviceHandle;        /* device the image was loaded from */
    void             *FilePath;
    void             *Reserved;
    UINT32            LoadOptionsSize;
    void             *LoadOptions;
    void             *ImageBase;
    UINT64            ImageSize;
    EFI_MEMORY_TYPE   ImageCodeType;
    EFI_MEMORY_TYPE   ImageDataType;
    void             *Unload;
} EFI_LOADED_IMAGE_PROTOCOL;

/* ---- File protocol ---------------------------------------------------------- */
#define EFI_FILE_MODE_READ  0x0000000000000001ull
#define EFI_FILE_DIRECTORY  0x0000000000000010ull

typedef struct EFI_TIME {
    UINT16 Year;
    UINT8  Month, Day, Hour, Minute, Second, Pad1;
    UINT32 Nanosecond;
    UINT16 TimeZone;                        /* INT16 in the spec */
    UINT8  Daylight, Pad2;
} EFI_TIME;

/* What Read() on a directory returns: one entry per call. */
typedef struct EFI_FILE_INFO {
    UINT64   Size;                          /* of this structure incl. name */
    UINT64   FileSize;
    UINT64   PhysicalSize;
    EFI_TIME CreateTime;
    EFI_TIME LastAccessTime;
    EFI_TIME ModificationTime;
    UINT64   Attribute;
    CHAR16   FileName[1];                   /* NUL terminated, variable length */
} EFI_FILE_INFO;

typedef struct EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
struct EFI_FILE_PROTOCOL {
    UINT64 Revision;
    EFI_STATUS (*Open)(EFI_FILE_PROTOCOL *This, EFI_FILE_PROTOCOL **NewHandle,
                       CHAR16 *FileName, UINT64 OpenMode, UINT64 Attributes);
    EFI_STATUS (*Close)(EFI_FILE_PROTOCOL *This);
    void *Delete;
    EFI_STATUS (*Read)(EFI_FILE_PROTOCOL *This, UINTN *BufferSize, void *Buffer);
    void *Write;
    void *GetPosition;
    void *SetPosition;
    void *GetInfo;
    void *SetInfo;
    void *Flush;
    /* Revision 2 adds OpenEx, ReadEx, WriteEx, FlushEx -- not used. */
};

typedef struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
    UINT64 Revision;
    EFI_STATUS (*OpenVolume)(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *This, EFI_FILE_PROTOCOL **Root);
};

/* ---- Graphics Output protocol ----------------------------------------------- */
typedef UINT32 EFI_GRAPHICS_PIXEL_FORMAT;   /* C enum = 32 bits */
#define PixelRedGreenBlueReserved8BitPerColor  0
#define PixelBlueGreenRedReserved8BitPerColor  1
#define PixelBitMask                           2
#define PixelBltOnly                           3

typedef struct EFI_PIXEL_BITMASK {
    UINT32 RedMask, GreenMask, BlueMask, ReservedMask;
} EFI_PIXEL_BITMASK;

typedef struct EFI_GRAPHICS_OUTPUT_MODE_INFORMATION {
    UINT32                    Version;
    UINT32                    HorizontalResolution;
    UINT32                    VerticalResolution;
    EFI_GRAPHICS_PIXEL_FORMAT PixelFormat;
    EFI_PIXEL_BITMASK         PixelInformation;
    UINT32                    PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE {
    UINT32                                MaxMode;
    UINT32                                Mode;          /* current mode number */
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;          /* of the current mode */
    UINTN                                 SizeOfInfo;
    EFI_PHYSICAL_ADDRESS                  FrameBufferBase;
    UINTN                                 FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct EFI_GRAPHICS_OUTPUT_PROTOCOL EFI_GRAPHICS_OUTPUT_PROTOCOL;
struct EFI_GRAPHICS_OUTPUT_PROTOCOL {
    /* *Info is allocated from pool by the firmware; free it with FreePool. */
    EFI_STATUS (*QueryMode)(EFI_GRAPHICS_OUTPUT_PROTOCOL *This, UINT32 ModeNumber,
                            UINTN *SizeOfInfo, EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **Info);
    EFI_STATUS (*SetMode)(EFI_GRAPHICS_OUTPUT_PROTOCOL *This, UINT32 ModeNumber);
    void *Blt;
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *Mode;
};

/* ---- compile-time layout checks (offsets per the UEFI 2.x spec, x64) ------- */
#define EFI_OFFSETOF(T, m)       ((UINTN)&((T *)0)->m)
#define EFI_CHECK(name, cond)    typedef char efi_check_##name[(cond) ? 1 : -1]

EFI_CHECK(hdr_size,      sizeof(EFI_TABLE_HEADER) == 0x18);
EFI_CHECK(st_conin,      EFI_OFFSETOF(EFI_SYSTEM_TABLE, ConIn) == 0x30);
EFI_CHECK(st_conout,     EFI_OFFSETOF(EFI_SYSTEM_TABLE, ConOut) == 0x40);
EFI_CHECK(st_rs,         EFI_OFFSETOF(EFI_SYSTEM_TABLE, RuntimeServices) == 0x58);
EFI_CHECK(st_bs,         EFI_OFFSETOF(EFI_SYSTEM_TABLE, BootServices) == 0x60);
EFI_CHECK(st_size,       sizeof(EFI_SYSTEM_TABLE) == 0x78);
EFI_CHECK(bs_allocpages, EFI_OFFSETOF(EFI_BOOT_SERVICES, AllocatePages) == 0x28);
EFI_CHECK(bs_getmmap,    EFI_OFFSETOF(EFI_BOOT_SERVICES, GetMemoryMap) == 0x38);
EFI_CHECK(bs_freepool,   EFI_OFFSETOF(EFI_BOOT_SERVICES, FreePool) == 0x48);
EFI_CHECK(bs_handleprot, EFI_OFFSETOF(EFI_BOOT_SERVICES, HandleProtocol) == 0x98);
EFI_CHECK(bs_loadimage,  EFI_OFFSETOF(EFI_BOOT_SERVICES, LoadImage) == 0xC8);
EFI_CHECK(bs_startimage, EFI_OFFSETOF(EFI_BOOT_SERVICES, StartImage) == 0xD0);
EFI_CHECK(bs_unloadimg,  EFI_OFFSETOF(EFI_BOOT_SERVICES, UnloadImage) == 0xE0);
EFI_CHECK(bs_exitbs,     EFI_OFFSETOF(EFI_BOOT_SERVICES, ExitBootServices) == 0xE8);
EFI_CHECK(bs_stall,      EFI_OFFSETOF(EFI_BOOT_SERVICES, Stall) == 0xF8);
EFI_CHECK(bs_watchdog,   EFI_OFFSETOF(EFI_BOOT_SERVICES, SetWatchdogTimer) == 0x100);
EFI_CHECK(bs_connect,    EFI_OFFSETOF(EFI_BOOT_SERVICES, ConnectController) == 0x108);
EFI_CHECK(bs_lochandles, EFI_OFFSETOF(EFI_BOOT_SERVICES, LocateHandleBuffer) == 0x138);
EFI_CHECK(bs_locateprot, EFI_OFFSETOF(EFI_BOOT_SERVICES, LocateProtocol) == 0x140);
EFI_CHECK(bs_size,       sizeof(EFI_BOOT_SERVICES) == 0x178);
EFI_CHECK(rs_reset,      EFI_OFFSETOF(EFI_RUNTIME_SERVICES, ResetSystem) == 0x68);
EFI_CHECK(li_device,     EFI_OFFSETOF(EFI_LOADED_IMAGE_PROTOCOL, DeviceHandle) == 0x18);
EFI_CHECK(li_imagebase,  EFI_OFFSETOF(EFI_LOADED_IMAGE_PROTOCOL, ImageBase) == 0x40);
EFI_CHECK(li_imagesize,  EFI_OFFSETOF(EFI_LOADED_IMAGE_PROTOCOL, ImageSize) == 0x48);
EFI_CHECK(md_size,       sizeof(EFI_MEMORY_DESCRIPTOR) == 0x28);
EFI_CHECK(time_size,     sizeof(EFI_TIME) == 0x10);
EFI_CHECK(fi_attr,       EFI_OFFSETOF(EFI_FILE_INFO, Attribute) == 0x48);
EFI_CHECK(fi_name,       EFI_OFFSETOF(EFI_FILE_INFO, FileName) == 0x50);
EFI_CHECK(file_read,     EFI_OFFSETOF(EFI_FILE_PROTOCOL, Read) == 0x20);
EFI_CHECK(gop_mode,      EFI_OFFSETOF(EFI_GRAPHICS_OUTPUT_PROTOCOL, Mode) == 0x18);
EFI_CHECK(gopm_fbbase,   EFI_OFFSETOF(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE, FrameBufferBase) == 0x18);
EFI_CHECK(gopi_pitch,    EFI_OFFSETOF(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION, PixelsPerScanLine) == 0x20);
EFI_CHECK(dp_hdr_size,   sizeof(EFI_DEVICE_PATH_PROTOCOL) == 4);
EFI_CHECK(hd_dp_size,    sizeof(EFI_HARDDRIVE_DEVICE_PATH) == 42);
EFI_CHECK(bio_bs,        EFI_OFFSETOF(EFI_BLOCK_IO_MEDIA, BlockSize) == 0x0C);
EFI_CHECK(bio_lastblk,   EFI_OFFSETOF(EFI_BLOCK_IO_MEDIA, LastBlock) == 0x18);
EFI_CHECK(bio_read,      EFI_OFFSETOF(EFI_BLOCK_IO_PROTOCOL, ReadBlocks) == 0x18);
EFI_CHECK(bio_write,     EFI_OFFSETOF(EFI_BLOCK_IO_PROTOCOL, WriteBlocks) == 0x20);
EFI_CHECK(bio_flush,     EFI_OFFSETOF(EFI_BLOCK_IO_PROTOCOL, FlushBlocks) == 0x28);
