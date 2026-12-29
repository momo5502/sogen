#pragma once

#include "kernel_mapped.hpp"

// NOLINTBEGIN(modernize-use-using,cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays,cppcoreguidelines-use-enum-class)

#define ACCESS_MASK              DWORD
#define DEVICE_TYPE              DWORD

#define FILE_DEVICE_DISK         0x00000007
#define FILE_DEVICE_NAMED_PIPE   0x00000011
#define FILE_DEVICE_NULL         0x00000015
#define FILE_DEVICE_CONSOLE      0x00000050

#define FILE_DEVICE_SECURE_OPEN  0x00000100

#define OBJ_PROTECT_CLOSE        0x00000001
#define OBJ_INHERIT              0x00000002

#define FILE_SUPERSEDE           0x00000000
#define FILE_OPEN                0x00000001
#define FILE_CREATE              0x00000002
#define FILE_OPEN_IF             0x00000003
#define FILE_OVERWRITE           0x00000004
#define FILE_OVERWRITE_IF        0x00000005
#define FILE_MAXIMUM_DISPOSITION 0x00000005

#ifndef OS_WINDOWS
#define GENERIC_READ    0x80000000
#define GENERIC_WRITE   0x40000000
#define GENERIC_EXECUTE 0x20000000
#define GENERIC_ALL     0x10000000

#undef DELETE
#define DELETE                    0x00010000
#define READ_CONTROL              0x00020000
#define WRITE_DAC                 0x00040000
#define WRITE_OWNER               0x00080000
#define SYNCHRONIZE               0x00100000
#define STANDARD_RIGHTS_REQUIRED  0x000f0000

#define FILE_READ_DATA            0x0001 /* file & pipe */
#define FILE_LIST_DIRECTORY       0x0001 /* directory */
#define FILE_WRITE_DATA           0x0002 /* file & pipe */
#define FILE_ADD_FILE             0x0002 /* directory */
#define FILE_APPEND_DATA          0x0004 /* file */
#define FILE_ADD_SUBDIRECTORY     0x0004 /* directory */
#define FILE_CREATE_PIPE_INSTANCE 0x0004 /* named pipe */
#define FILE_READ_EA              0x0008 /* file & directory */
#define FILE_READ_PROPERTIES      FILE_READ_EA
#define FILE_WRITE_EA             0x0010 /* file & directory */
#define FILE_WRITE_PROPERTIES     FILE_WRITE_EA
#define FILE_EXECUTE              0x0020 /* file */
#define FILE_TRAVERSE             0x0020 /* directory */
#define FILE_DELETE_CHILD         0x0040 /* directory */
#define FILE_READ_ATTRIBUTES      0x0080 /* all */
#define FILE_WRITE_ATTRIBUTES     0x0100 /* all */
#define FILE_ALL_ACCESS           (STANDARD_RIGHTS_REQUIRED | SYNCHRONIZE | 0x1ff)

#endif

#define FILE_DIRECTORY_FILE            0x00000001
#define FILE_WRITE_THROUGH             0x00000002
#define FILE_SEQUENTIAL_ONLY           0x00000004
#define FILE_NO_INTERMEDIATE_BUFFERING 0x00000008

#define FILE_SYNCHRONOUS_IO_ALERT      0x00000010
#define FILE_SYNCHRONOUS_IO_NONALERT   0x00000020
#define FILE_NON_DIRECTORY_FILE        0x00000040
#define FILE_CREATE_TREE_CONNECTION    0x00000080
#define FILE_DELETE_ON_CLOSE           0x00001000
#define FILE_OPEN_BY_FILE_ID           0x00002000

#define FILE_USE_FILE_POINTER_POSITION 0xfffffffe
#define FILE_WRITE_TO_END_OF_FILE      0xffffffff

#define FILE_BYTE_ALIGNMENT            ((1 << (1 - 1)) - 1)
#define FILE_WORD_ALIGNMENT            ((1 << (2 - 1)) - 1)
#define FILE_LONG_ALIGNMENT            ((1 << (3 - 1)) - 1)
#define FILE_QUAD_ALIGNMENT            ((1 << (4 - 1)) - 1)
#define FILE_OCTA_ALIGNMENT            ((1 << (5 - 1)) - 1)
#define FILE_32_BYTE_ALIGNMENT         ((1 << (6 - 1)) - 1)
#define FILE_64_BYTE_ALIGNMENT         ((1 << (7 - 1)) - 1)
#define FILE_128_BYTE_ALIGNMENT        ((1 << (8 - 1)) - 1)
#define FILE_256_BYTE_ALIGNMENT        ((1 << (9 - 1)) - 1)
#define FILE_512_BYTE_ALIGNMENT        ((1 << (10 - 1)) - 1)

#define FILE_MODE_MASK                                                                                        \
    (FILE_WRITE_THROUGH | FILE_SEQUENTIAL_ONLY | FILE_NO_INTERMEDIATE_BUFFERING | FILE_SYNCHRONOUS_IO_ALERT | \
     FILE_SYNCHRONOUS_IO_NONALERT | FILE_DELETE_ON_CLOSE)

namespace sogen
{

#define FILE_ATTRIBUTE_ARCHIVE                     0x00000020
#define FILE_ATTRIBUTE_NORMAL                      0x00000080
#define FILE_ATTRIBUTE_DIRECTORY                   0x00000010

#define FILE_DISPOSITION_DO_NOT_DELETE             (0x00000000)
#define FILE_DISPOSITION_DELETE                    (0x00000001)
#define FILE_DISPOSITION_POSIX_SEMANTICS           (0x00000002)
#define FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK (0x00000004)
#define FILE_DISPOSITION_ON_CLOSE                  (0x00000008)
#define FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE (0x00000010)

#define PS_ATTRIBUTE_NUMBER_MASK                   0x0000ffff
#define PS_ATTRIBUTE_THREAD                        0x00010000 // may be used with thread creation
#define PS_ATTRIBUTE_INPUT                         0x00020000 // input only
#define PS_ATTRIBUTE_ADDITIVE                      0x00040000 // "accumulated" e.g. bitmasks, counters, etc.

#define SL_RESTART_SCAN                            0x01
#define SL_RETURN_SINGLE_ENTRY                     0x02
#define SL_NO_CURSOR_UPDATE                        0x10

#ifndef SEC_IMAGE
#define SEC_HUGE_PAGES             0x00020000
#define SEC_PARTITION_OWNER_HANDLE 0x00040000
#define SEC_64K_PAGES              0x00080000
#define SEC_FILE                   0x00800000
#define SEC_IMAGE                  0x01000000
#define SEC_PROTECTED_IMAGE        0x02000000
#define SEC_RESERVE                0x04000000
#define SEC_COMMIT                 0x08000000
#define SEC_NOCACHE                0x10000000
#define SEC_WRITECOMBINE           0x40000000
#define SEC_LARGE_PAGES            0x80000000
#define SEC_IMAGE_NO_EXECUTE       (SEC_IMAGE | SEC_NOCACHE)
#endif

#ifndef CTL_CODE
#define CTL_CODE(DeviceType, Function, Method, Access) (((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
#endif

#define METHOD_BUFFERED 0

#ifndef FILE_ANY_ACCESS
#define FILE_ANY_ACCESS 0
#endif

#ifndef FILE_READ_ACCESS
#define FILE_READ_ACCESS (0x0001) // file & pipe
#endif

#ifndef FILE_WRITE_ACCESS
#define FILE_WRITE_ACCESS (0x0002) // file & pipe
#endif

    typedef enum _FSINFOCLASS
    {
        FileFsVolumeInformation = 1, // q: FILE_FS_VOLUME_INFORMATION
        FileFsLabelInformation,      // s: FILE_FS_LABEL_INFORMATION (requires FILE_WRITE_DATA to volume)
        FileFsSizeInformation,       // q: FILE_FS_SIZE_INFORMATION
        FileFsDeviceInformation,     // q: FILE_FS_DEVICE_INFORMATION
        FileFsAttributeInformation,  // q: FILE_FS_ATTRIBUTE_INFORMATION
        FileFsControlInformation,
        // q, s: FILE_FS_CONTROL_INFORMATION  (q: requires FILE_READ_DATA; s: requires FILE_WRITE_DATA to volume)
        FileFsFullSizeInformation,   // q: FILE_FS_FULL_SIZE_INFORMATION
        FileFsObjectIdInformation,   // q; s: FILE_FS_OBJECTID_INFORMATION (s: requires FILE_WRITE_DATA to volume)
        FileFsDriverPathInformation, // q: FILE_FS_DRIVER_PATH_INFORMATION
        FileFsVolumeFlagsInformation,
        // q; s: FILE_FS_VOLUME_FLAGS_INFORMATION (q: requires FILE_READ_ATTRIBUTES; s: requires FILE_WRITE_ATTRIBUTES to
        // volume) // 10
        FileFsSectorSizeInformation,   // q: FILE_FS_SECTOR_SIZE_INFORMATION // since WIN8
        FileFsDataCopyInformation,     // q: FILE_FS_DATA_COPY_INFORMATION
        FileFsMetadataSizeInformation, // q: FILE_FS_METADATA_SIZE_INFORMATION // since THRESHOLD
        FileFsFullSizeInformationEx,   // q: FILE_FS_FULL_SIZE_INFORMATION_EX // since REDSTONE5
        FileFsGuidInformation,         // q: FILE_FS_GUID_INFORMATION // since 23H2
        FileFsMaximumInformation
    } FSINFOCLASS, *PFSINFOCLASS;

    using FS_INFORMATION_CLASS = enum _FSINFOCLASS;

    typedef enum _STORAGE_RESERVE_ID
    {
        StorageReserveIdNone = 0,
        StorageReserveIdHard,
        StorageReserveIdSoft,
        StorageReserveIdUpdateScratch,
        StorageReserveIdMax
    } STORAGE_RESERVE_ID, *PSTORAGE_RESERVE_ID;

    typedef struct _FILE_STORAGE_RESERVE_ID_INFORMATION
    {
        STORAGE_RESERVE_ID StorageReserveId;
    } FILE_STORAGE_RESERVE_ID_INFORMATION, *PFILE_STORAGE_RESERVE_ID_INFORMATION;

    typedef enum _FILE_INFORMATION_CLASS
    {
        FileDirectoryInformation = 1,
        // q: FILE_DIRECTORY_INFORMATION (requires FILE_LIST_DIRECTORY) (NtQueryDirectoryFile[Ex])
        FileFullDirectoryInformation,
        // q: FILE_FULL_DIR_INFORMATION (requires FILE_LIST_DIRECTORY) (NtQueryDirectoryFile[Ex])
        FileBothDirectoryInformation,
        // q: FILE_BOTH_DIR_INFORMATION (requires FILE_LIST_DIRECTORY) (NtQueryDirectoryFile[Ex])
        FileBasicInformation,
        // q; s: FILE_BASIC_INFORMATION (q: requires FILE_READ_ATTRIBUTES; s: requires FILE_WRITE_ATTRIBUTES)
        FileStandardInformation,      // q: FILE_STANDARD_INFORMATION, FILE_STANDARD_INFORMATION_EX
        FileInternalInformation,      // q: FILE_INTERNAL_INFORMATION
        FileEaInformation,            // q: FILE_EA_INFORMATION
        FileAccessInformation,        // q: FILE_ACCESS_INFORMATION
        FileNameInformation,          // q: FILE_NAME_INFORMATION
        FileRenameInformation,        // s: FILE_RENAME_INFORMATION (requires DELETE) // 10
        FileLinkInformation,          // s: FILE_LINK_INFORMATION
        FileNamesInformation,         // q: FILE_NAMES_INFORMATION (requires FILE_LIST_DIRECTORY) (NtQueryDirectoryFile[Ex])
        FileDispositionInformation,   // s: FILE_DISPOSITION_INFORMATION (requires DELETE)
        FilePositionInformation,      // q; s: FILE_POSITION_INFORMATION
        FileFullEaInformation,        // FILE_FULL_EA_INFORMATION
        FileModeInformation,          // q; s: FILE_MODE_INFORMATION
        FileAlignmentInformation,     // q: FILE_ALIGNMENT_INFORMATION
        FileAllInformation,           // q: FILE_ALL_INFORMATION (requires FILE_READ_ATTRIBUTES)
        FileAllocationInformation,    // s: FILE_ALLOCATION_INFORMATION (requires FILE_WRITE_DATA)
        FileEndOfFileInformation,     // s: FILE_END_OF_FILE_INFORMATION (requires FILE_WRITE_DATA) // 20
        FileAlternateNameInformation, // q: FILE_NAME_INFORMATION
        FileStreamInformation,        // q: FILE_STREAM_INFORMATION
        FilePipeInformation,
        // q; s: FILE_PIPE_INFORMATION (q: requires FILE_READ_ATTRIBUTES; s: requires FILE_WRITE_ATTRIBUTES)
        FilePipeLocalInformation, // q: FILE_PIPE_LOCAL_INFORMATION (requires FILE_READ_ATTRIBUTES)
        FilePipeRemoteInformation,
        // q; s: FILE_PIPE_REMOTE_INFORMATION (q: requires FILE_READ_ATTRIBUTES; s: requires FILE_WRITE_ATTRIBUTES)
        FileMailslotQueryInformation, // q: FILE_MAILSLOT_QUERY_INFORMATION
        FileMailslotSetInformation,   // s: FILE_MAILSLOT_SET_INFORMATION
        FileCompressionInformation,   // q: FILE_COMPRESSION_INFORMATION
        FileObjectIdInformation,      // q: FILE_OBJECTID_INFORMATION (requires FILE_LIST_DIRECTORY) (NtQueryDirectoryFile[Ex])
        FileCompletionInformation,    // s: FILE_COMPLETION_INFORMATION // 30
        FileMoveClusterInformation,   // s: FILE_MOVE_CLUSTER_INFORMATION (requires FILE_WRITE_DATA)
        FileQuotaInformation,         // q: FILE_QUOTA_INFORMATION (requires FILE_LIST_DIRECTORY) (NtQueryDirectoryFile[Ex])
        FileReparsePointInformation,
        // q: FILE_REPARSE_POINT_INFORMATION (requires FILE_LIST_DIRECTORY) (NtQueryDirectoryFile[Ex])
        FileNetworkOpenInformation,  // q: FILE_NETWORK_OPEN_INFORMATION (requires FILE_READ_ATTRIBUTES)
        FileAttributeTagInformation, // q: FILE_ATTRIBUTE_TAG_INFORMATION (requires FILE_READ_ATTRIBUTES)
        FileTrackingInformation,     // s: FILE_TRACKING_INFORMATION (requires FILE_WRITE_DATA)
        FileIdBothDirectoryInformation,
        // q: FILE_ID_BOTH_DIR_INFORMATION (requires FILE_LIST_DIRECTORY) (NtQueryDirectoryFile[Ex])
        FileIdFullDirectoryInformation,
        // q: FILE_ID_FULL_DIR_INFORMATION (requires FILE_LIST_DIRECTORY) (NtQueryDirectoryFile[Ex])
        FileValidDataLengthInformation,
        // s: FILE_VALID_DATA_LENGTH_INFORMATION (requires FILE_WRITE_DATA and/or SeManageVolumePrivilege)
        FileShortNameInformation, // s: FILE_NAME_INFORMATION (requires DELETE) // 40
        FileIoCompletionNotificationInformation,
        // q; s: FILE_IO_COMPLETION_NOTIFICATION_INFORMATION (q: requires FILE_READ_ATTRIBUTES) // since VISTA
        FileIoStatusBlockRangeInformation, // s: FILE_IOSTATUSBLOCK_RANGE_INFORMATION (requires SeLockMemoryPrivilege)
        FileIoPriorityHintInformation,
        // q; s: FILE_IO_PRIORITY_HINT_INFORMATION, FILE_IO_PRIORITY_HINT_INFORMATION_EX (q: requires FILE_READ_DATA)
        FileSfioReserveInformation,         // q; s: FILE_SFIO_RESERVE_INFORMATION (q: requires FILE_READ_DATA)
        FileSfioVolumeInformation,          // q: FILE_SFIO_VOLUME_INFORMATION (requires FILE_READ_ATTRIBUTES)
        FileHardLinkInformation,            // q: FILE_LINKS_INFORMATION
        FileProcessIdsUsingFileInformation, // q: FILE_PROCESS_IDS_USING_FILE_INFORMATION (requires FILE_READ_ATTRIBUTES)
        FileNormalizedNameInformation,      // q: FILE_NAME_INFORMATION
        FileNetworkPhysicalNameInformation, // q: FILE_NETWORK_PHYSICAL_NAME_INFORMATION
        FileIdGlobalTxDirectoryInformation,
        // q: FILE_ID_GLOBAL_TX_DIR_INFORMATION (requires FILE_LIST_DIRECTORY) (NtQueryDirectoryFile[Ex]) // since WIN7 //
        // 50
        FileIsRemoteDeviceInformation, // q: FILE_IS_REMOTE_DEVICE_INFORMATION (requires FILE_READ_ATTRIBUTES)
        FileUnusedInformation,
        FileNumaNodeInformation,                // q: FILE_NUMA_NODE_INFORMATION
        FileStandardLinkInformation,            // q: FILE_STANDARD_LINK_INFORMATION
        FileRemoteProtocolInformation,          // q: FILE_REMOTE_PROTOCOL_INFORMATION
        FileRenameInformationBypassAccessCheck, // (kernel-mode only); s: FILE_RENAME_INFORMATION // since WIN8
        FileLinkInformationBypassAccessCheck,   // (kernel-mode only); s: FILE_LINK_INFORMATION
        FileVolumeNameInformation,              // q: FILE_VOLUME_NAME_INFORMATION
        FileIdInformation,                      // q: FILE_ID_INFORMATION
        FileIdExtdDirectoryInformation,
        // q: FILE_ID_EXTD_DIR_INFORMATION (requires FILE_LIST_DIRECTORY) (NtQueryDirectoryFile[Ex]) // 60
        FileReplaceCompletionInformation, // s: FILE_COMPLETION_INFORMATION // since WINBLUE
        FileHardLinkFullIdInformation,    // q: FILE_LINK_ENTRY_FULL_ID_INFORMATION // FILE_LINKS_FULL_ID_INFORMATION
        FileIdExtdBothDirectoryInformation,
        // q: FILE_ID_EXTD_BOTH_DIR_INFORMATION (requires FILE_LIST_DIRECTORY) (NtQueryDirectoryFile[Ex]) // since THRESHOLD
        FileDispositionInformationEx,             // s: FILE_DISPOSITION_INFO_EX (requires DELETE) // since REDSTONE
        FileRenameInformationEx,                  // s: FILE_RENAME_INFORMATION_EX
        FileRenameInformationExBypassAccessCheck, // (kernel-mode only); s: FILE_RENAME_INFORMATION_EX
        FileDesiredStorageClassInformation,
        // q; s: FILE_DESIRED_STORAGE_CLASS_INFORMATION (q: requires FILE_READ_ATTRIBUTES; s: requires
        // FILE_WRITE_ATTRIBUTES) // since REDSTONE2
        FileStatInformation,            // q: FILE_STAT_INFORMATION (requires FILE_READ_ATTRIBUTES)
        FileMemoryPartitionInformation, // s: FILE_MEMORY_PARTITION_INFORMATION // since REDSTONE3
        FileStatLxInformation,
        // q: FILE_STAT_LX_INFORMATION (requires FILE_READ_ATTRIBUTES and FILE_READ_EA) // since REDSTONE4 // 70
        FileCaseSensitiveInformation,
        // q; s: FILE_CASE_SENSITIVE_INFORMATION (q: requires FILE_READ_ATTRIBUTES; s: requires FILE_WRITE_ATTRIBUTES)
        FileLinkInformationEx,                  // s: FILE_LINK_INFORMATION_EX // since REDSTONE5
        FileLinkInformationExBypassAccessCheck, // (kernel-mode only); s: FILE_LINK_INFORMATION_EX
        FileStorageReserveIdInformation,
        // q; s: FILE_STORAGE_RESERVE_ID_INFORMATION (q: requires FILE_READ_ATTRIBUTES; s: requires FILE_WRITE_ATTRIBUTES)
        FileCaseSensitiveInformationForceAccessCheck, // q; s: FILE_CASE_SENSITIVE_INFORMATION
        FileKnownFolderInformation,
        // q; s: FILE_KNOWN_FOLDER_INFORMATION (q: requires FILE_READ_ATTRIBUTES; s: requires FILE_WRITE_ATTRIBUTES) //
        // since WIN11
        FileStatBasicInformation,              // since 23H2
        FileId64ExtdDirectoryInformation,      // FILE_ID_64_EXTD_DIR_INFORMATION
        FileId64ExtdBothDirectoryInformation,  // FILE_ID_64_EXTD_BOTH_DIR_INFORMATION
        FileIdAllExtdDirectoryInformation,     // FILE_ID_ALL_EXTD_DIR_INFORMATION
        FileIdAllExtdBothDirectoryInformation, // FILE_ID_ALL_EXTD_BOTH_DIR_INFORMATION
        FileStreamReservationInformation,      // FILE_STREAM_RESERVATION_INFORMATION // since 24H2
        FileMupProviderInfo,                   // MUP_PROVIDER_INFORMATION
        FileMaximumInformation
    } FILE_INFORMATION_CLASS, *PFILE_INFORMATION_CLASS;

    using OBJECT_INFORMATION_CLASS = enum _OBJECT_INFORMATION_CLASS
    {
        ObjectBasicInformation,         // q: OBJECT_BASIC_INFORMATION
        ObjectNameInformation,          // q: OBJECT_NAME_INFORMATION
        ObjectTypeInformation,          // q: OBJECT_TYPE_INFORMATION
        ObjectTypesInformation,         // q: OBJECT_TYPES_INFORMATION
        ObjectHandleFlagInformation,    // qs: OBJECT_HANDLE_FLAG_INFORMATION
        ObjectSessionInformation,       // s: void // change object session // (requires SeTcbPrivilege)
        ObjectSessionObjectInformation, // s: void // change object session // (requires SeTcbPrivilege)
        MaxObjectInfoClass
    };

    using WORKERFACTORYINFOCLASS = enum _WORKERFACTORYINFOCLASS
    {
        WorkerFactoryTimeout = 0,
        WorkerFactoryRetryTimeout,
        WorkerFactoryIdleTimeout,
        WorkerFactoryBindingCount,
        WorkerFactoryThreadMinimum,
        WorkerFactoryThreadMaximum,
        WorkerFactoryPaused,
        WorkerFactoryBasicInformation,
        WorkerFactoryAdjustThreadGoal,
        WorkerFactoryCallbackType,
        WorkerFactoryStackInformation,
        WorkerFactoryThreadBasePriority,
        WorkerFactoryTimeoutWaiters,
        WorkerFactoryFlags,
        WorkerFactoryThreadSoftMaximum,
        WorkerFactoryThreadCpuSets,
        MaxWorkerFactoryInfoClass
    };

    template <typename Traits>
    struct WORKER_FACTORY_BASIC_INFORMATION
    {
        LARGE_INTEGER Timeout;
        LARGE_INTEGER RetryTimeout;
        LARGE_INTEGER IdleTimeout;
        BOOLEAN Paused;
        BOOLEAN TimerSet;
        BOOLEAN QueuedToExWorker;
        BOOLEAN MayCreate;
        BOOLEAN CreateInProgress;
        BOOLEAN InsertedIntoQueue;
        BOOLEAN Shutdown;
        ULONG BindingCount;
        ULONG ThreadMinimum;
        ULONG ThreadMaximum;
        ULONG PendingWorkerCount;
        ULONG WaitingWorkerCount;
        ULONG TotalWorkerCount;
        ULONG ReleaseCount;
        LONGLONG InfiniteWaitGoal;
        Traits::PVOID StartRoutine;
        Traits::PVOID StartParameter;
        Traits::HANDLE ProcessId;
        Traits::SIZE_T StackReserve;
        Traits::SIZE_T StackCommit;
        NTSTATUS LastThreadCreationStatus;
    };

    static_assert(sizeof(WORKER_FACTORY_BASIC_INFORMATION<EmulatorTraits<Emu64>>) == 120);

    constexpr auto WORKER_FACTORY_FLAG_LOADER_POOL = 0x1; // real name is unknown

    constexpr auto MAXIMUM_HARDERROR_PARAMETERS = 5;

    using HARDERROR_RESPONSE_OPTION = enum _HARDERROR_RESPONSE_OPTION
    {
        OptionAbortRetryIgnore,
        OptionOk,
        OptionOkCancel,
        OptionRetryCancel,
        OptionYesNo,
        OptionYesNoCancel,
        OptionShutdownSystem,
        OptionOkNoWait,
        OptionCancelTryContinue
    };

    using HARDERROR_RESPONSE = enum _HARDERROR_RESPONSE
    {
        ResponseReturnToCaller,
        ResponseNotHandled,
        ResponseAbort,
        ResponseCancel,
        ResponseIgnore,
        ResponseNo,
        ResponseOk,
        ResponseRetry,
        ResponseYes,
        ResponseTryAgain,
        ResponseContinue
    };

    using RTL_ATOM = USHORT;

    template <typename Traits>
    struct IO_STATUS_BLOCK
    {
        union
        {
            NTSTATUS Status;
            Traits::PVOID Pointer;
        };

        Traits::ULONG_PTR Information;
    };

    template <typename Traits>
    struct FILE_IO_COMPLETION_INFORMATION
    {
        Traits::PVOID KeyContext;
        Traits::PVOID ApcContext;
        IO_STATUS_BLOCK<Traits> IoStatusBlock;
    };

    template <typename Traits>
    struct OBJECT_ATTRIBUTES
    {
        ULONG Length;
        Traits::HANDLE RootDirectory;
        EMULATOR_CAST(Traits::PVOID, UNICODE_STRING*) ObjectName;
        ULONG Attributes;
        Traits::PVOID SecurityDescriptor;       // PSECURITY_DESCRIPTOR;
        Traits::PVOID SecurityQualityOfService; // PSECURITY_QUALITY_OF_SERVICE
    };

    typedef struct _FILE_FS_SIZE_INFORMATION
    {
        LARGE_INTEGER TotalAllocationUnits;
        LARGE_INTEGER AvailableAllocationUnits;
        ULONG SectorsPerAllocationUnit;
        ULONG BytesPerSector;
    } FILE_FS_SIZE_INFORMATION, *PFILE_FS_SIZE_INFORMATION;

    typedef struct _FILE_FS_FULL_SIZE_INFORMATION
    {
        LARGE_INTEGER TotalAllocationUnits;
        LARGE_INTEGER CallerAvailableAllocationUnits;
        LARGE_INTEGER ActualAvailableAllocationUnits;
        ULONG SectorsPerAllocationUnit;
        ULONG BytesPerSector;
    } FILE_FS_FULL_SIZE_INFORMATION, *PFILE_FS_FULL_SIZE_INFORMATION;

    typedef struct _FILE_FS_VOLUME_INFORMATION
    {
        LARGE_INTEGER VolumeCreationTime;
        ULONG VolumeSerialNumber;
        ULONG VolumeLabelLength;
        BOOLEAN SupportsObjects;
        char16_t VolumeLabel[1];
    } FILE_FS_VOLUME_INFORMATION, *PFILE_FS_VOLUME_INFORMATION;

    typedef struct _FILE_FS_DEVICE_INFORMATION
    {
        DEVICE_TYPE DeviceType;
        ULONG Characteristics;
    } FILE_FS_DEVICE_INFORMATION, *PFILE_FS_DEVICE_INFORMATION;

    typedef struct _FILE_FS_ATTRIBUTE_INFORMATION
    {
        ULONG FileSystemAttributes;
        LONG MaximumComponentNameLength;
        ULONG FileSystemNameLength;
        char16_t FileSystemName[10];
    } FILE_FS_ATTRIBUTE_INFORMATION, *PFILE_FS_ATTRIBUTE_INFORMATION;

    typedef struct _FILE_FS_SECTOR_SIZE_INFORMATION
    {
        ULONG LogicalBytesPerSector;
        ULONG PhysicalBytesPerSectorForAtomicity;
        ULONG PhysicalBytesPerSectorForPerformance;
        ULONG FileSystemEffectivePhysicalBytesPerSectorForAtomicity;
        ULONG Flags;
        ULONG ByteOffsetForSectorAlignment;
        ULONG ByteOffsetForPartitionAlignment;
    } FILE_FS_SECTOR_SIZE_INFORMATION;

    typedef struct _FILE_POSITION_INFORMATION
    {
        LARGE_INTEGER CurrentByteOffset;
    } FILE_POSITION_INFORMATION, *PFILE_POSITION_INFORMATION;

    typedef struct _FILE_END_OF_FILE_INFORMATION
    {
        LARGE_INTEGER EndOfFile;
    } FILE_END_OF_FILE_INFORMATION, *PFILE_END_OF_FILE_INFORMATION;

    typedef struct _FILE_ATTRIBUTE_TAG_INFORMATION
    {
        ULONG FileAttributes;
        ULONG ReparseTag;
    } FILE_ATTRIBUTE_TAG_INFORMATION, *PFILE_ATTRIBUTE_TAG_INFORMATION;

    typedef struct _FILE_IS_REMOTE_DEVICE_INFORMATION
    {
        BOOLEAN IsRemote;
    } FILE_IS_REMOTE_DEVICE_INFORMATION, *PFILE_IS_REMOTE_DEVICE_INFORMATION;

    typedef struct _FILE_CASE_SENSITIVE_INFORMATION
    {
        ULONG Flags;
    } FILE_CASE_SENSITIVE_INFORMATION, *PFILE_CASE_SENSITIVE_INFORMATION;

#ifndef OS_WINDOWS
    typedef struct _FILE_ID_128
    {
        BYTE Identifier[16];
    } FILE_ID_128, *PFILE_ID_128;
#endif

    typedef struct _FILE_ID_INFORMATION
    {
        ULONGLONG VolumeSerialNumber;
        FILE_ID_128 FileId;
    } FILE_ID_INFORMATION, *PFILE_ID_INFORMATION;

    typedef struct _FILE_STANDARD_INFORMATION
    {
        LARGE_INTEGER AllocationSize;
        LARGE_INTEGER EndOfFile;
        ULONG NumberOfLinks;
        BOOLEAN DeletePending;
        BOOLEAN Directory;
    } FILE_STANDARD_INFORMATION, *PFILE_STANDARD_INFORMATION;

    typedef struct _FILE_COMPRESSION_INFORMATION
    {
        LARGE_INTEGER CompressedFileSize;
        USHORT CompressionFormat;
        UCHAR CompressionUnitShift;
        UCHAR ChunkShift;
        UCHAR ClusterShift;
        UCHAR Reserved[3];
    } FILE_COMPRESSION_INFORMATION, *PFILE_COMPRESSION_INFORMATION;

    typedef struct _FILE_NAME_INFORMATION
    {
        ULONG FileNameLength;
        char16_t FileName[1];
    } FILE_NAME_INFORMATION, *PFILE_NAME_INFORMATION;

    typedef struct _FILE_BASIC_INFORMATION
    {
        LARGE_INTEGER CreationTime;   // Specifies the time that the file was created.
        LARGE_INTEGER LastAccessTime; // Specifies the time that the file was last accessed.
        LARGE_INTEGER LastWriteTime;  // Specifies the time that the file was last written to.
        LARGE_INTEGER ChangeTime;     // Specifies the last time the file was changed.
        ULONG FileAttributes;         // Specifies one or more FILE_ATTRIBUTE_XXX flags.
    } FILE_BASIC_INFORMATION, *PFILE_BASIC_INFORMATION;

    typedef struct _FILE_NETWORK_OPEN_INFORMATION
    {
        LARGE_INTEGER CreationTime;
        LARGE_INTEGER LastAccessTime;
        LARGE_INTEGER LastWriteTime;
        LARGE_INTEGER ChangeTime;
        LARGE_INTEGER AllocationSize;
        LARGE_INTEGER EndOfFile;
        ULONG FileAttributes;
    } FILE_NETWORK_OPEN_INFORMATION, *PFILE_NETWORK_OPEN_INFORMATION;

    typedef struct _FILE_DIRECTORY_INFORMATION
    {
        ULONG NextEntryOffset;
        ULONG FileIndex;
        LARGE_INTEGER CreationTime;
        LARGE_INTEGER LastAccessTime;
        LARGE_INTEGER LastWriteTime;
        LARGE_INTEGER ChangeTime;
        LARGE_INTEGER EndOfFile;
        LARGE_INTEGER AllocationSize;
        ULONG FileAttributes;
        ULONG FileNameLength;
        char16_t FileName[1];
    } FILE_DIRECTORY_INFORMATION, *PFILE_DIRECTORY_INFORMATION;

    typedef struct _FILE_FULL_DIR_INFORMATION
    {
        ULONG NextEntryOffset;
        ULONG FileIndex;
        LARGE_INTEGER CreationTime;
        LARGE_INTEGER LastAccessTime;
        LARGE_INTEGER LastWriteTime;
        LARGE_INTEGER ChangeTime;
        LARGE_INTEGER EndOfFile;
        LARGE_INTEGER AllocationSize;
        ULONG FileAttributes;
        ULONG FileNameLength;
        ULONG EaSize;
        char16_t FileName[1];
    } FILE_FULL_DIR_INFORMATION, *PFILE_FULL_DIR_INFORMATION;

    typedef struct _FILE_BOTH_DIR_INFORMATION
    {
        ULONG NextEntryOffset;
        ULONG FileIndex;
        LARGE_INTEGER CreationTime;
        LARGE_INTEGER LastAccessTime;
        LARGE_INTEGER LastWriteTime;
        LARGE_INTEGER ChangeTime;
        LARGE_INTEGER EndOfFile;
        LARGE_INTEGER AllocationSize;
        ULONG FileAttributes;
        ULONG FileNameLength;
        ULONG EaSize;
        char ShortNameLength;
        char16_t ShortName[12];
        char16_t FileName[1];
    } FILE_BOTH_DIR_INFORMATION, *PFILE_BOTH_DIR_INFORMATION;

    typedef struct _FILE_ID_BOTH_DIR_INFORMATION
    {
        ULONG NextEntryOffset;
        ULONG FileIndex;
        LARGE_INTEGER CreationTime;
        LARGE_INTEGER LastAccessTime;
        LARGE_INTEGER LastWriteTime;
        LARGE_INTEGER ChangeTime;
        LARGE_INTEGER EndOfFile;
        LARGE_INTEGER AllocationSize;
        ULONG FileAttributes;
        ULONG FileNameLength;
        ULONG EaSize;
        char ShortNameLength;
        char16_t ShortName[12];
        LARGE_INTEGER FileId;
        char16_t FileName[1];
    } FILE_ID_BOTH_DIR_INFORMATION, *PFILE_ID_BOTH_DIR_INFORMATION;

    typedef struct _FILE_RENAME_INFORMATION
    {
        BOOLEAN ReplaceIfExists;
        EMULATOR_CAST(uint64_t, HANDLE) RootDirectory;
        ULONG FileNameLength;
        char16_t FileName[1];
    } FILE_RENAME_INFORMATION, *PFILE_RENAME_INFORMATION;

    typedef struct _FILE_DISPOSITION_INFORMATION
    {
        BOOLEAN DeleteFile;
    } FILE_DISPOSITION_INFORMATION, *PFILE_DISPOSITION_INFORMATION;

    struct FILE_DISPOSITION_INFORMATION_EX
    {
        ULONG Flags;
    };

    typedef struct _FILE_STREAM_INFORMATION
    {
        ULONG NextEntryOffset;
        ULONG StreamNameLength;
        LARGE_INTEGER StreamSize;
        LARGE_INTEGER StreamAllocationSize;
        char16_t StreamName[1];
    } FILE_STREAM_INFORMATION, *PFILE_STREAM_INFORMATION;

    typedef struct _FILE_INTERNAL_INFORMATION
    {
        LARGE_INTEGER IndexNumber;
    } FILE_INTERNAL_INFORMATION, *PFILE_INTERNAL_INFORMATION;

    typedef struct _FILE_EA_INFORMATION
    {
        ULONG EaSize;
    } FILE_EA_INFORMATION, *PFILE_EA_INFORMATION;

    typedef struct _FILE_ACCESS_INFORMATION
    {
        ACCESS_MASK AccessFlags;
    } FILE_ACCESS_INFORMATION, *PFILE_ACCESS_INFORMATION;

    typedef struct _FILE_MODE_INFORMATION
    {
        ULONG Mode;
    } FILE_MODE_INFORMATION, *PFILE_MODE_INFORMATION;

    typedef struct _FILE_ALIGNMENT_INFORMATION
    {
        ULONG AlignmentRequirement;
    } FILE_ALIGNMENT_INFORMATION, *PFILE_ALIGNMENT_INFORMATION;

    typedef struct _FILE_ALL_INFORMATION
    {
        FILE_BASIC_INFORMATION BasicInformation;
        FILE_STANDARD_INFORMATION StandardInformation;
        FILE_INTERNAL_INFORMATION InternalInformation;
        FILE_EA_INFORMATION EaInformation;
        FILE_ACCESS_INFORMATION AccessInformation;
        FILE_POSITION_INFORMATION PositionInformation;
        FILE_MODE_INFORMATION ModeInformation;
        FILE_ALIGNMENT_INFORMATION AlignmentInformation;
        FILE_NAME_INFORMATION NameInformation;
    } FILE_ALL_INFORMATION, *PFILE_ALL_INFORMATION;

    typedef struct _FILE_VOLUME_NAME_INFORMATION
    {
        ULONG DeviceNameLength;
        char16_t DeviceName[1];
    } FILE_VOLUME_NAME_INFORMATION, *PFILE_VOLUME_NAME_INFORMATION;

#ifndef OS_WINDOWS
    typedef BOOLEAN SECURITY_CONTEXT_TRACKING_MODE, *PSECURITY_CONTEXT_TRACKING_MODE;

    typedef struct _SECURITY_QUALITY_OF_SERVICE
    {
        DWORD Length;
        SECURITY_IMPERSONATION_LEVEL ImpersonationLevel;
        SECURITY_CONTEXT_TRACKING_MODE ContextTrackingMode;
        BOOLEAN EffectiveOnly;
    } SECURITY_QUALITY_OF_SERVICE, *P_SECURITY_QUALITY_OF_SERVICE;

#endif

    struct EMU_FILE_STAT_BASIC_INFORMATION
    {
        LARGE_INTEGER FileId;
        LARGE_INTEGER CreationTime;
        LARGE_INTEGER LastAccessTime;
        LARGE_INTEGER LastWriteTime;
        LARGE_INTEGER ChangeTime;
        LARGE_INTEGER AllocationSize;
        LARGE_INTEGER EndOfFile;
        ULONG FileAttributes;
        ULONG ReparseTag;
        ULONG NumberOfLinks;
        ULONG DeviceType;
        ULONG DeviceCharacteristics;
        ULONG Reserved;
        LARGE_INTEGER VolumeSerialNumber;
        FILE_ID_128 FileId128;
    };

    typedef struct _PORT_VIEW64
    {
        ULONG Length;
        EMULATOR_CAST(std::uint64_t, HANDLE) SectionHandle;
        ULONG SectionOffset;
        EMULATOR_CAST(std::int64_t, SIZE_T) ViewSize;
        EmulatorTraits<Emu64>::PVOID ViewBase;
        EmulatorTraits<Emu64>::PVOID ViewRemoteBase;
    } PORT_VIEW64, *PPORT_VIEW64;

    typedef struct _REMOTE_PORT_VIEW64
    {
        ULONG Length;
        EMULATOR_CAST(std::int64_t, SIZE_T) ViewSize;
        EmulatorTraits<Emu64>::PVOID ViewBase;
    } REMOTE_PORT_VIEW64, *PREMOTE_PORT_VIEW64;

    typedef struct _OBJECT_BASIC_INFORMATION
    {
        ULONG Attributes{};
        ACCESS_MASK GrantedAccess{};
        ULONG HandleCount{};
        ULONG PointerCount{};
        ULONG Reserved[10]{};
    } OBJECT_BASIC_INFORMATION, *POBJECT_BASIC_INFORMATION;

    typedef struct _OBJECT_HANDLE_FLAG_INFORMATION
    {
        BOOLEAN Inherit;
        BOOLEAN ProtectFromClose;
    } OBJECT_HANDLE_FLAG_INFORMATION, *POBJECT_HANDLE_FLAG_INFORMATION;

    // NOLINTEND(modernize-use-using,cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays,cppcoreguidelines-use-enum-class)
} // namespace sogen
