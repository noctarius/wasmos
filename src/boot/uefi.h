/* uefi.h - Minimal UEFI type and protocol definitions for the WASMOS bootloader.
 * Only the subset needed to load kernel.elf and initfs.img from the ESP is declared.
 * Every firmware function pointer is EFIAPI: the Microsoft x64 convention on x86_64
 * (UEFI spec 2.3.4), forced with ms_abi whatever the toolchain's default; AAPCS64,
 * the platform default, on aarch64 (UEFI spec 2.3.6). */
#ifndef WASMOS_UEFI_H
#define WASMOS_UEFI_H

#include <stdint.h>

/* EFI_STATUS values.  A UEFI status is an error when its top bit is set, which
 * is what EFI_ERROR(x) approximates here: it treats every non-EFI_SUCCESS value
 * as a failure, so the spec's warning codes (top bit clear, value non-zero, e.g.
 * EFI_WARN_DELETE_FAILURE) are reported as errors too.  No call site in the
 * loader distinguishes warnings, so the approximation is exact in practice. */
#define EFI_SUCCESS 0
#define EFI_LOAD_ERROR ((EFI_STATUS)0x8000000000000001ULL)
#define EFI_NOT_FOUND ((EFI_STATUS)0x800000000000000EULL)
#define EFI_ERROR(x) ((x) != EFI_SUCCESS)
#define EFI_INVALID_PARAMETER ((EFI_STATUS)0x8000000000000002ULL)
#define EFI_BUFFER_TOO_SMALL ((EFI_STATUS)0x8000000000000005ULL)

/* AllocatePages Type values: ANY_PAGES lets the firmware choose, MAX_ADDRESS
 * lets it choose any run that ends at or below the address in *Memory, ADDRESS
 * demands the exact base in *Memory and fails if it is taken. */
#define EFI_ALLOCATE_ANY_PAGES 0
#define EFI_ALLOCATE_MAX_ADDRESS 1
#define EFI_ALLOCATE_ADDRESS 2
/* The EFI_MEMORY_TYPEs the loader tags its allocations with, so the kernel can
 * tell its own handoff pages apart from firmware data: EfiLoaderCode for the
 * kernel's executable segments (efi_elf_load.h), EfiLoaderData for everything
 * else. */
#define EFI_LOADER_CODE 1
#define EFI_LOADER_DATA 2

typedef uint64_t EFI_STATUS;
/* Opaque firmware object reference (EFI_HANDLE).  Never dereferenced by the
 * loader; only passed back to boot services. */
typedef void* EFI_HANDLE;

/* UEFI strings are UCS-2, not UTF-8: every path literal handed to
 * EFI_FILE_PROTOCOL.Open must be an L"..." wide string. */
typedef uint16_t CHAR16;
/* Spec scalar names.  UINTN/INTN are the spec's native-width integers and are
 * fixed at 64 bits here because the loader only targets 64-bit UEFI (x86_64,
 * aarch64); a 32-bit target would change their width and every struct that
 * embeds them. */
typedef uint64_t UINTN;
typedef uint64_t UINT64;
typedef uint32_t UINT32;
typedef uint16_t UINT16;
typedef uint8_t UINT8;
typedef int64_t INTN;
typedef uint8_t BOOLEAN;
#define TRUE 1
#define FALSE 0

#if defined(__x86_64__)
#define EFIAPI __attribute__((ms_abi))
#elif defined(__aarch64__)
#define EFIAPI
#else
#error "unsupported UEFI target architecture"
#endif

/* EFI_GUID.  Data1..Data3 are stored little-endian (so a GUID literal is written
 * in the spec's textual field order and needs no byte swapping), Data4 is a byte
 * array in printed order.  Compared field-wise by guid_eq() in boot.c. */
typedef struct {
    UINT32 Data1;
    UINT16 Data2;
    UINT16 Data3;
    UINT8 Data4[8];
} EFI_GUID;

/* SearchType argument of LocateHandle/LocateHandleBuffer.  The loader only ever
 * passes BY_PROTOCOL, which searches for handles supporting a given GUID. */
typedef enum {
    EFI_LOCATE_SEARCH_TYPE_BY_HANDLE,
    EFI_LOCATE_SEARCH_TYPE_BY_REGISTER_NOTIFY,
    EFI_LOCATE_SEARCH_TYPE_BY_PROTOCOL
} EFI_LOCATE_SEARCH_TYPE;

/* Call-through types for the four boot services the loader reaches by way of a
 * void* slot in EFI_BOOT_SERVICES rather than a typed member.  All four return
 * EFI_SUCCESS (0) on success and an EFI_ERROR status otherwise.
 *
 * EFI_LOCATE_HANDLE_BUFFER allocates *Buffer from the boot-services pool and
 * transfers it to the caller, who must FreePool it; *NoHandles is the element
 * count.  Nothing is allocated on failure.
 *
 * EFI_LOCATE_PROTOCOL / EFI_HANDLE_PROTOCOL return a borrowed *Interface owned
 * by the firmware; it stays valid until ExitBootServices.
 *
 * EFI_CONNECT_CONTROLLER binds drivers to a controller handle; Recursive=TRUE
 * walks the child handles it creates.  The loader uses it to force GOP-producing
 * drivers to attach before the framebuffer snapshot is taken. */
typedef EFI_STATUS(EFIAPI* EFI_LOCATE_HANDLE_BUFFER)(EFI_LOCATE_SEARCH_TYPE SearchType,
                                                     const EFI_GUID* Protocol, void* SearchKey,
                                                     UINTN* NoHandles, EFI_HANDLE** Buffer);

typedef EFI_STATUS(EFIAPI* EFI_LOCATE_PROTOCOL)(const EFI_GUID* Protocol, void* Registration,
                                                void** Interface);

typedef EFI_STATUS(EFIAPI* EFI_HANDLE_PROTOCOL)(EFI_HANDLE Handle, const EFI_GUID* Protocol,
                                                void** Interface);

typedef EFI_STATUS(EFIAPI* EFI_CONNECT_CONTROLLER)(EFI_HANDLE ControllerHandle,
                                                   EFI_HANDLE* DriverImageHandle,
                                                   void* RemainingDevicePath, BOOLEAN Recursive);

/* Common header of every UEFI table (EFI_TABLE_HEADER).  The loader reads none
 * of these fields; the struct exists so the members after it land at the
 * spec-mandated offsets. */
typedef struct {
    UINT64 Signature;
    UINT32 Revision;
    UINT32 HeaderSize;
    UINT32 CRC32;
    UINT32 Reserved;
} EFI_TABLE_HEADER;

/* EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL.  Only OutputString is typed; the remaining
 * members are void* placeholders that exist to preserve the spec's member order,
 * and calling one through this declaration is not possible.  OutputString takes
 * a NUL-terminated CHAR16 string and does not translate '\n', so the caller
 * emits "\r\n" itself (uefi_log() in boot.c does). */
typedef struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;

struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
    void* Reset;
    EFI_STATUS(EFIAPI* OutputString)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL* This, CHAR16* String);
    void* TestString;
    void* QueryMode;
    void* SetMode;
    void* SetAttribute;
    void* ClearScreen;
    void* SetCursorPosition;
    void* EnableCursor;
};

/* EFI_SYSTEM_TABLE, the root object handed to efi_main.  Only ConOut,
 * ConsoleOutHandle/StandardErrorHandle (used to force controller connects),
 * BootServices and the configuration table (searched for the ACPI RSDP) are
 * consumed, and RuntimeServices when the loader hands the runtime services
 * over (EFI_RUNTIME_SERVICES); ConIn and StdErr are void* placeholders holding
 * spec offsets.  NumberOfTableEntries counts EFI_CONFIGURATION_TABLE elements at
 * ConfigurationTable.  Every pointer in the table is firmware-owned and becomes
 * invalid for boot-services members once ExitBootServices succeeds. */
typedef struct {
    EFI_TABLE_HEADER Hdr;
    CHAR16* FirmwareVendor;
    UINT32 FirmwareRevision;
    EFI_HANDLE ConsoleInHandle;
    void* ConIn;
    EFI_HANDLE ConsoleOutHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL* ConOut;
    EFI_HANDLE StandardErrorHandle;
    void* StdErr;
    struct _EFI_RUNTIME_SERVICES* RuntimeServices;
    struct _EFI_BOOT_SERVICES* BootServices;
    UINTN NumberOfTableEntries;
    void* ConfigurationTable;
} EFI_SYSTEM_TABLE;

/* EFI_BOOT_SERVICES.  Members the loader calls are typed; the rest are void*
 * placeholders that only hold the spec's offsets, and a few of those (notably
 * ConnectController, LocateHandleBuffer) are cast to the matching typedef above
 * at the call site.  Contracts of the typed members, all returning EFI_SUCCESS
 * (0) on success:
 *
 *   AllocatePages(Type, MemoryType, Pages, Memory) - Pages counts 4 KiB pages.
 *     *Memory is in/out: an input address for EFI_ALLOCATE_ADDRESS (fails if the
 *     range is already allocated) and output-only for EFI_ALLOCATE_ANY_PAGES.
 *   GetMemoryMap(Size, Map, Key, DescSize, DescVersion) - *Size is in/out; with
 *     Map=0 or a short *Size it returns EFI_BUFFER_TOO_SMALL and writes the
 *     needed byte count.  Descriptors are DescSize bytes apart, which is NOT
 *     necessarily sizeof(EFI_MEMORY_DESCRIPTOR).  *Key is the map key that
 *     ExitBootServices validates; ANY subsequent allocation invalidates it.
 *   AllocatePool/FreePool - byte-granular pool; the buffer is transferred to the
 *     caller and must be freed before ExitBootServices or it stays allocated as
 *     its MemoryType and the kernel never reclaims it.
 *   HandleProtocol/LocateProtocol - see the typedefs above; *Interface is
 *     borrowed from the firmware.
 *   ExitBootServices(ImageHandle, MapKey) - returns EFI_INVALID_PARAMETER when
 *     MapKey is stale, which is a retryable condition, not a fatal one.  After
 *     it succeeds no boot service may be called again. */
typedef struct _EFI_BOOT_SERVICES {
    EFI_TABLE_HEADER Hdr;
    void* RaiseTPL;
    void* RestoreTPL;
    EFI_STATUS(EFIAPI* AllocatePages)(UINTN Type, UINTN MemoryType, UINTN Pages, UINT64* Memory);
    EFI_STATUS(EFIAPI* FreePages)(UINT64 Memory, UINTN Pages);
    EFI_STATUS(EFIAPI* GetMemoryMap)(UINTN* MemoryMapSize, void* MemoryMap, UINTN* MapKey,
                                     UINTN* DescriptorSize, UINT32* DescriptorVersion);
    EFI_STATUS(EFIAPI* AllocatePool)(UINTN PoolType, UINTN Size, void** Buffer);
    EFI_STATUS(EFIAPI* FreePool)(void* Buffer);
    void* CreateEvent;
    void* SetTimer;
    void* WaitForEvent;
    void* SignalEvent;
    void* CloseEvent;
    void* CheckEvent;
    void* InstallProtocolInterface;
    void* ReinstallProtocolInterface;
    void* UninstallProtocolInterface;
    EFI_STATUS(EFIAPI* HandleProtocol)(EFI_HANDLE Handle, const EFI_GUID* Protocol,
                                       void** Interface);
    void* Reserved;
    void* RegisterProtocolNotify;
    void* LocateHandle;
    void* LocateDevicePath;
    void* InstallConfigurationTable;
    void* LoadImage;
    void* StartImage;
    void* Exit;
    void* UnloadImage;
    EFI_STATUS(EFIAPI* ExitBootServices)(EFI_HANDLE ImageHandle, UINTN MapKey);
    void* GetNextMonotonicCount;
    void* Stall;
    void* SetWatchdogTimer;
    void* ConnectController;
    void* DisconnectController;
    void* OpenProtocol;
    void* CloseProtocol;
    void* OpenProtocolInformation;
    void* ProtocolsPerHandle;
    void* LocateHandleBuffer;
    EFI_STATUS(EFIAPI* LocateProtocol)(const EFI_GUID* Protocol, void* Registration,
                                       void** Interface);
    void* InstallMultipleProtocolInterfaces;
    void* UninstallMultipleProtocolInterfaces;
    void* CalculateCrc32;
    void* CopyMem;
    void* SetMem;
    void* CreateEventEx;
} EFI_BOOT_SERVICES;

/* EFI_MEMORY_DESCRIPTOR, one entry of the GetMemoryMap array.  Type is an
 * EFI_MEMORY_TYPE (EFI_LOADER_CODE = 1 and EFI_LOADER_DATA = 2 are what this
 * loader allocates with),
 * NumberOfPages counts 4 KiB pages from PhysicalStart, and Attribute carries the
 * EFI_MEMORY_* cacheability/protection bits.  VirtualStart stays 0 unless the
 * OS calls SetVirtualAddressMap, which this loader does only for the firmware
 * clock (WASMOS_EFI_RUNTIME).  Array elements are spaced by the DescriptorSize
 * GetMemoryMap reports, not by this sizeof. */
typedef struct {
    UINT32 Type;
    UINT64 PhysicalStart;
    UINT64 VirtualStart;
    UINT64 NumberOfPages;
    UINT64 Attribute;
} EFI_MEMORY_DESCRIPTOR;

/* EFI_MEMORY_TYPE values a runtime region can carry (UEFI 2.10, 7.2.1):
 * firmware code and data in RAM, and device registers the runtime services
 * reach (EDK2 on QEMU virt marks the PL031 and the variable-store flash). */
#define EFI_RUNTIME_SERVICES_CODE 5u
#define EFI_RUNTIME_SERVICES_DATA 6u
#define EFI_MEMORY_MAPPED_IO 11u
#define EFI_MEMORY_MAPPED_IO_PORT_SPACE 12u

/* Attribute bit of a region the runtime services use after ExitBootServices
 * (UEFI 2.10, 7.2.3): SetVirtualAddressMap must be given its virtual address. */
#define EFI_MEMORY_RUNTIME 0x8000000000000000ULL

/* EFI_RUNTIME_SERVICES (UEFI 2.10, 4.5).  Only SetVirtualAddressMap is called
 * by the loader; the kernel calls GetTime and SetTime through its own
 * declaration (src/kernel/efi_rtc.c), at the virtual address this map names. */
typedef struct _EFI_RUNTIME_SERVICES {
    EFI_TABLE_HEADER Hdr;
    void* GetTime;
    void* SetTime;
    void* GetWakeupTime;
    void* SetWakeupTime;
    EFI_STATUS(EFIAPI* SetVirtualAddressMap)(UINTN MemoryMapSize, UINTN DescriptorSize,
                                             UINT32 DescriptorVersion,
                                             EFI_MEMORY_DESCRIPTOR* VirtualMap);
} EFI_RUNTIME_SERVICES;

/* EFI_CONFIGURATION_TABLE entry.  The array at EFI_SYSTEM_TABLE.ConfigurationTable
 * maps a vendor GUID to an unstructured table pointer; the loader scans it for
 * the ACPI 2.0 and ACPI 1.0 GUIDs to recover the RSDP. */
typedef struct {
    EFI_GUID VendorGuid;
    void* VendorTable;
} EFI_CONFIGURATION_TABLE;

/* EFI_LOADED_IMAGE_PROTOCOL, obtained by HandleProtocol on the loader's own
 * image handle.  DeviceHandle is the only field read: it identifies the volume
 * the image was loaded from, i.e. the ESP whose filesystem protocol holds
 * kernel.elf and initfs.img. */
typedef struct {
    UINT32 Revision;
    EFI_HANDLE ParentHandle;
    EFI_SYSTEM_TABLE* SystemTable;
    EFI_HANDLE DeviceHandle;
    void* FilePath;
    void* Reserved;
    UINT32 LoadOptionsSize;
    void* LoadOptions;
    void* ImageBase;
    UINT64 ImageSize;
    UINT32 ImageCodeType;
    UINT32 ImageDataType;
    EFI_STATUS(EFIAPI* Unload)(EFI_HANDLE ImageHandle);
} EFI_LOADED_IMAGE_PROTOCOL;

typedef struct _EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;

/* EFI_FILE_INFO, the structure GetInfo returns for EFI_FILE_INFO_GUID.  Size is
 * the byte size of this variable-length record including the FileName tail;
 * FileSize is the logical file length the loader allocates a buffer for, and
 * PhysicalSize the space occupied on the medium.  The three timestamps are
 * EFI_TIME records, declared here as opaque 16-byte pairs because the loader
 * does not read them.  FileName is a NUL-terminated CHAR16 string that extends
 * past the declared [1] element. */
typedef struct {
    UINT64 Size;
    UINT64 FileSize;
    UINT64 PhysicalSize;
    struct {
        UINT64 CreateTime[2];
    } CreateTime;
    struct {
        UINT64 LastAccessTime[2];
    } LastAccessTime;
    struct {
        UINT64 ModificationTime[2];
    } ModificationTime;
    UINT64 Attribute;
    CHAR16 FileName[1];
} EFI_FILE_INFO;

/* EFI_FILE_PROTOCOL, a handle to one open file or directory.  Typed members:
 *
 *   Open(This, NewHandle, FileName, OpenMode, Attributes) - FileName is a CHAR16
 *     path relative to This, using '\' separators; OpenMode is a bitmask such as
 *     EFI_FILE_MODE_READ.  *NewHandle is transferred to the caller and released
 *     with Close.
 *   Read(This, BufferSize, Buffer) - *BufferSize is in/out: bytes requested in,
 *     bytes actually read out.  A short read is reported that way, not as an
 *     error, so the caller must check the returned count.
 *   GetInfo(This, InformationType, BufferSize, Buffer) - with a *BufferSize too
 *     small it returns EFI_BUFFER_TOO_SMALL and writes the required size, which
 *     is the two-call pattern read_file_alloc() in boot.c relies on.
 *
 * Delete/Write/GetPosition/SetPosition are void* placeholders holding offsets. */
struct _EFI_FILE_PROTOCOL {
    UINT64 Revision;
    EFI_STATUS(EFIAPI* Open)(EFI_FILE_PROTOCOL* This, EFI_FILE_PROTOCOL** NewHandle,
                             CHAR16* FileName, UINT64 OpenMode, UINT64 Attributes);
    EFI_STATUS(EFIAPI* Close)(EFI_FILE_PROTOCOL* This);
    void* Delete;
    EFI_STATUS(EFIAPI* Read)(EFI_FILE_PROTOCOL* This, UINTN* BufferSize, void* Buffer);
    void* Write;
    void* GetPosition;
    void* SetPosition;
    EFI_STATUS(EFIAPI* GetInfo)(EFI_FILE_PROTOCOL* This, const EFI_GUID* InformationType,
                                UINTN* BufferSize, void* Buffer);
};

/* EFI_SIMPLE_FILE_SYSTEM_PROTOCOL.  OpenVolume returns the volume's root
 * directory in *Root; the handle is transferred to the caller and is the base
 * every subsequent Open() path is resolved against. */
typedef struct {
    UINT64 Revision;
    EFI_STATUS(EFIAPI* OpenVolume)(void* This, EFI_FILE_PROTOCOL** Root);
} EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;

/* EFI_PCI_IO_PROTOCOL_WIDTH: access width for the PCI I/O accessors.  The plain
 * Uint8..Uint64 widths advance the address per element, the Fifo* widths repeat
 * at a fixed address, and the Fill* widths repeat one buffer value across the
 * address range. */
typedef enum {
    EfiPciIoWidthUint8,
    EfiPciIoWidthUint16,
    EfiPciIoWidthUint32,
    EfiPciIoWidthUint64,
    EfiPciIoWidthFifoUint8,
    EfiPciIoWidthFifoUint16,
    EfiPciIoWidthFifoUint32,
    EfiPciIoWidthFifoUint64,
    EfiPciIoWidthFillUint8,
    EfiPciIoWidthFillUint16,
    EfiPciIoWidthFillUint32,
    EfiPciIoWidthFillUint64
} EFI_PCI_IO_PROTOCOL_WIDTH;

/* EFI_PCI_IO_PROTOCOL and its helper types mirror the spec's per-device PCI
 * accessor.  Nothing in the loader calls through them: the only PCI use is
 * efi_connect_graphics_controllers(), which needs the protocol GUID and not the
 * interface, and the framebuffer fallback reads config space directly through
 * ports 0xCF8/0xCFC.  They are declared so a future user has the layout. */
typedef struct _EFI_PCI_IO_PROTOCOL EFI_PCI_IO_PROTOCOL;

/* Config-space accessor: Offset is a byte offset into the device's config space,
 * Count the number of Width-sized elements to transfer through Buffer. */
typedef EFI_STATUS(EFIAPI* EFI_PCI_IO_PROTOCOL_PCI)(EFI_PCI_IO_PROTOCOL* This,
                                                    EFI_PCI_IO_PROTOCOL_WIDTH Width, UINT32 Offset,
                                                    UINTN Count, void* Buffer);

/* Read/Write pair embedded as the Pci member of EFI_PCI_IO_PROTOCOL. */
typedef struct {
    EFI_PCI_IO_PROTOCOL_PCI Read;
    EFI_PCI_IO_PROTOCOL_PCI Write;
} EFI_PCI_IO_PROTOCOL_CONFIG_ACCESS;

/* GetBarAttributes: *BarAttribute is an ACPI 2.0 QWORD Address Space Descriptor
 * chain (EFI_ADDRESS_SPACE_DESCRIPTOR below) allocated from the boot-services
 * pool and transferred to the caller, who must FreePool it. */
typedef EFI_STATUS(EFIAPI* EFI_PCI_IO_PROTOCOL_GET_BAR_ATTRIBUTES)(EFI_PCI_IO_PROTOCOL* This,
                                                                   UINT8 BarIndex,
                                                                   void* ResourceType,
                                                                   void** BarAttribute);

/* ACPI 2.0 QWORD Address Space Descriptor as returned by GetBarAttributes, with
 * the trailing end tag folded in.  QWORD_ASD is the descriptor tag byte (0x8A)
 * and Length the descriptor body length; AddressMin/AddressMax/AddressLength
 * describe the decoded window and AddressTransOffset the CPU-to-bus translation.
 * FIXME: the declaration is not packed, so the compiler inserts padding after
 * QWORD_ASD and before the 8-byte fields and the layout does not match the ACPI
 * byte stream.  Harmless today only because nothing reads it. */
typedef struct {
    uint8_t QWORD_ASD;
    uint16_t Length;
    uint8_t ResourceType;
    uint8_t GeneralFlags;
    uint8_t TypeSpecificFlags;
    uint64_t AddressSpaceGranularity;
    uint64_t AddressMin;
    uint64_t AddressMax;
    uint64_t AddressTransOffset;
    uint64_t AddressLength;
    uint8_t EndTag;
    uint8_t Checksum;
} EFI_ADDRESS_SPACE_DESCRIPTOR;

struct _EFI_PCI_IO_PROTOCOL {
    void* PollMem;
    void* PollIo;
    void* Mem;
    void* Io;
    EFI_PCI_IO_PROTOCOL_CONFIG_ACCESS Pci;
    void* CopyMem;
    void* Map;
    void* Unmap;
    void* AllocateBuffer;
    void* FreeBuffer;
    void* Flush;
    void* GetLocation;
    void* Attributes;
    EFI_PCI_IO_PROTOCOL_GET_BAR_ATTRIBUTES GetBarAttributes;
    void* SetBarAttributes;
    void* RomSize;
    void* RomImage;
};

/* Initialisers for the protocol GUIDs the connect passes in efi_connect.h look
 * up (UEFI 2.10 §12.4 Simple Text Output, §14.4 PCI I/O, §14.2 PCI Root Bridge
 * I/O). */
#define EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL_GUID                                                       \
    {0x387477c2, 0x69c7, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}}
#define EFI_PCI_IO_PROTOCOL_GUID                                                                   \
    {0x4cf5b200, 0x68b8, 0x4ca5, {0x9e, 0xec, 0xb2, 0x3e, 0x3f, 0x50, 0x02, 0x9a}}
#define EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL_GUID                                                       \
    {0x2f707ebb, 0x4a1a, 0x11d4, {0x9a, 0x38, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}}

/* The root bridge accessors use the same width encoding as the per-device PCI
 * I/O protocol. */
typedef EFI_PCI_IO_PROTOCOL_WIDTH EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL_WIDTH;

/* EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL: the host-bridge-wide counterpart of
 * EFI_PCI_IO_PROTOCOL, addressing config space by a packed
 * bus/device/function/register Address instead of a per-device offset.  Declared
 * for completeness; the loader never calls through it, and only the members up
 * to Pci are declared. */
typedef struct _EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL;

typedef EFI_STATUS(EFIAPI* EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL_PCI)(
    EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL* This, EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL_WIDTH Width,
    UINT64 Address, UINTN Count, void* Buffer);

typedef struct {
    EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL_PCI Read;
    EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL_PCI Write;
} EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL_CONFIG_ACCESS;

struct _EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL {
    void* PollMem;
    void* PollIo;
    void* Mem;
    void* Io;
    EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL_CONFIG_ACCESS Pci;
};

/* EFI_GUID initialisers, each named after its spec identifier and matching the
 * spec value.  They are macros rather than objects because EFI_GUID is passed by
 * address: every use copies the initialiser into a local or static EFI_GUID.
 *
 *   EFI_LOADED_IMAGE_PROTOCOL_GUID       - HandleProtocol on the loader's own
 *                                          image handle; yields DeviceHandle.
 *   EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID - HandleProtocol on that DeviceHandle;
 *                                          yields the ESP volume.
 *   EFI_FILE_INFO_GUID                   - InformationType for
 *                                          EFI_FILE_PROTOCOL.GetInfo, selecting
 *                                          the EFI_FILE_INFO record.
 *   EFI_DEVICE_PATH_PROTOCOL_GUID        - HandleProtocol on DeviceHandle;
 *                                          yields the path whose HARDDRIVE node
 *                                          identifies the partition booted from. */
#define EFI_LOADED_IMAGE_PROTOCOL_GUID                                                             \
    {0x5B1B31A1, 0x9562, 0x11d2, {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}}

#define EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID                                                       \
    {0x964e5b22, 0x6459, 0x11d2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}}

#define EFI_FILE_INFO_GUID                                                                         \
    {0x09576e92, 0x6d3f, 0x11d2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}}

#define EFI_DEVICE_PATH_PROTOCOL_GUID                                                              \
    {0x09576e91, 0x6d3f, 0x11d2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}}

/* OpenMode bit for a read-only open; the loader never opens for write. */
#define EFI_FILE_MODE_READ 0x0000000000000001ULL

/* A device-path node header.  A path is a packed sequence of these, each
 * `Length` bytes INCLUDING the header, walked until the END node (Type 0x7F).
 * Length is a two-byte little-endian field rather than a UINT16 because a node
 * is not guaranteed to be aligned. */
typedef struct {
    UINT8 Type;
    UINT8 SubType;
    UINT8 Length[2];
} EFI_DEVICE_PATH_PROTOCOL;

#define EFI_DEVICE_PATH_TYPE_MEDIA 0x04
#define EFI_DEVICE_PATH_SUBTYPE_HARDDRIVE 0x01
#define EFI_DEVICE_PATH_TYPE_END 0x7F

/* MEDIA/HARDDRIVE node: which partition of which disk, in the terms the
 * firmware used to find it.  PartitionStart and PartitionSize are in LBAs on the
 * WHOLE disk, so they are directly comparable with what a partition-table reader
 * publishes.
 *
 * SignatureType selects how Signature is read: 1 is a 32-bit MBR disk signature
 * in the first four bytes, 2 a 16-byte GPT partition GUID.  0 means the firmware
 * offered neither, and then only the LBA range identifies the partition.
 *
 * Declared packed: the node sits at whatever offset the preceding nodes leave
 * it at, so no field can be assumed aligned. */
typedef struct __attribute__((packed)) {
    UINT8 Type;
    UINT8 SubType;
    UINT8 Length[2];
    UINT32 PartitionNumber;
    UINT64 PartitionStart;
    UINT64 PartitionSize;
    UINT8 Signature[16];
    UINT8 MBRType;
    UINT8 SignatureType;
} EFI_HARDDRIVE_DEVICE_PATH;

#define EFI_HARDDRIVE_SIGNATURE_NONE 0x00
#define EFI_HARDDRIVE_SIGNATURE_MBR 0x01
#define EFI_HARDDRIVE_SIGNATURE_GUID 0x02

#endif
