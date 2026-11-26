#ifndef MUOS_EFI_H
#define MUOS_EFI_H

typedef unsigned char  u8;
typedef unsigned short u16;
typedef unsigned int   u32;
typedef unsigned long long u64;

typedef u32 efi_status_t;
typedef void* efi_handle_t;

#define EFI_SUCCESS 0u
#define EFI_ERROR(s) (((s) & 0x80000000u) != 0)

typedef struct {
    u32 a;
    u16 b;
    u16 c;
    u8  d[8];
} __attribute__((packed)) efi_guid_t;

typedef struct {
    u64 Signature;
    u32 Revision;
    u32 HeaderSize;
    u32 CRC32;
    u32 Reserved;
} efi_table_header_t;

struct efi_simple_text_output;
struct efi_boot_services;

typedef struct {
    efi_guid_t  VendorGuid;
    void*       VendorTable;
} __attribute__((packed)) efi_config_table_t;

typedef struct {
    efi_table_header_t          Hdr;
    u16*                        FirmwareVendor;
    u32                         FirmwareRevision;
    efi_handle_t                ConsoleInHandle;
    void*                       ConIn;
    efi_handle_t                ConsoleOutHandle;
    struct efi_simple_text_output* ConOut;
    efi_handle_t                StandardErrorHandle;
    struct efi_simple_text_output* StdErr;
    void*                       RuntimeServices;
    struct efi_boot_services*   BootServices;
    u32                         NumberOfTableEntries;   /* UINTN = 32-bit */
    efi_config_table_t*         ConfigurationTable;
} __attribute__((packed)) efi_system_table_t;

typedef struct efi_boot_services {
    efi_table_header_t Hdr;
    void* RaiseTPL;
    void* RestoreTPL;
    efi_status_t (*AllocatePages)(u32 type, u32 memtype, u32 pages, u64* memory);
    efi_status_t (*FreePages)(u64 memory, u32 pages);
    efi_status_t (*GetMemoryMap)(u32* size, void* map, u32* key,
                                 u32* desc_size, u32* desc_ver);
    efi_status_t (*AllocatePool)(u32 type, u32 size, void** buf);
    efi_status_t (*FreePool)(void* buf);
    void* CreateEvent;
    void* SetTimer;
    void* WaitForEvent;
    void* SignalEvent;
    void* CloseEvent;
    void* CheckEvent;
    void* InstallProtocolInterface;
    void* ReinstallProtocolInterface;
    void* UninstallProtocolInterface;
    efi_status_t (*HandleProtocol)(efi_handle_t, efi_guid_t*, void**);
    void* Reserved;
    void* RegisterProtocolNotify;
    void* LocateHandle;
    void* LocateDevicePath;
    void* InstallConfigurationTable;
    void* LoadImage;
    void* StartImage;
    void* Exit;
    void* UnloadImage;
    efi_status_t (*ExitBootServices)(efi_handle_t, u32 map_key);
    void* GetNextMonotonicCount;
    efi_status_t (*Stall)(u32);
    efi_status_t (*SetWatchdogTimer)(u32, u64, u32, u16*);
    void* ConnectController;
    void* DisconnectController;
    void* OpenProtocol;
    void* CloseProtocol;
    void* OpenProtocolInformation;
    void* ProtocolsPerHandle;
    void* LocateHandleBuffer;
    efi_status_t (*LocateProtocol)(efi_guid_t*, void*, void**);
} __attribute__((packed)) efi_boot_services_t;

typedef struct {
    u32 Version;
    u32 HorizontalResolution;
    u32 VerticalResolution;
    u32 PixelFormat;
    struct { u32 Red, Green, Blue, Reserved; } PixelInformation;
    u32 PixelsPerScanLine;
} efi_gop_mode_info_t;

typedef struct {
    u32 MaxMode;
    u32 Mode;
    efi_gop_mode_info_t* Info;
    u32 SizeOfInfo;
    u64 FrameBufferBase;
    u32 FrameBufferSize;
} efi_gop_mode_t;

struct efi_gop;
typedef struct efi_gop {
    void* QueryMode;
    efi_status_t (*SetMode)(struct efi_gop* self, u32 mode);
    void* Blt;
    efi_gop_mode_t* Mode;
} efi_gop_t;

typedef struct {
    u32 Type;
    u32 Pad;
    u64 PhysicalStart;
    u64 VirtualStart;
    u64 NumberOfPages;
    u64 Attribute;
} __attribute__((packed)) efi_mem_desc_t;

#endif
