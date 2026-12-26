#pragma once

// NOLINTBEGIN(modernize-use-using,cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays,cppcoreguidelines-use-enum-class)

namespace sogen
{
#ifndef OS_WINDOWS
#define ANSI_CHARSET        0
#define DEFAULT_CHARSET     1
#define SHIFTJIS_CHARSET    128
#define SYMBOL_CHARSET      2
#define HANGEUL_CHARSET     129
#define JOHAB_CHARSET       130
#define GB2312_CHARSET      134
#define CHINESEBIG5_CHARSET 136
#define THAI_CHARSET        222
#define GREEK_CHARSET       161
#define TURKISH_CHARSET     162
#define VIETNAMESE_CHARSET  163
#define HEBREW_CHARSET      177
#define ARABIC_CHARSET      178
#define BALTIC_CHARSET      186
#define RUSSIAN_CHARSET     204
#define EASTEUROPE_CHARSET  238
#define OEM_CHARSET         255

#define DEFAULT_PITCH       0
#define FIXED_PITCH         1
#define VARIABLE_PITCH      2
#define FF_DONTCARE         0
#define FF_SWISS            0x20
#define FF_MODERN           0x30
#define OUT_DEFAULT_PRECIS  0
#define OUT_STRING_PRECIS   1
#define CLIP_STROKE_PRECIS  2
#define PROOF_QUALITY       2
#define FW_NORMAL           400
#define FW_BOLD             700
#define NTM_ITALIC          0x00000001
#define NTM_BOLD            0x00000020
#define NTM_REGULAR         0x00000040
#define TRUETYPE_FONTTYPE   0x00000004
#define RDH_RECTANGLES      1
#define RGN_ERROR           0
#define NULLREGION          1
#define SIMPLEREGION        2
#define COMPLEXREGION       3
#define RGN_AND             1
#define RGN_OR              2
#define RGN_XOR             3
#define RGN_DIFF            4
#define RGN_COPY            5

    struct ABC
    {
        int abcA;
        UINT abcB;
        int abcC;
    };

    struct ABCFLOAT
    {
        float abcfA;
        float abcfB;
        float abcfC;
    };

    struct RGNDATAHEADER
    {
        DWORD dwSize;
        DWORD iType;
        DWORD nCount;
        DWORD nRgnSize;
        RECT rcBound;
    };
#endif

    struct EMU_LOGFONTW
    {
        LONG lfHeight;
        LONG lfWidth;
        LONG lfEscapement;
        LONG lfOrientation;
        LONG lfWeight;
        BYTE lfItalic;
        BYTE lfUnderline;
        BYTE lfStrikeOut;
        BYTE lfCharSet;
        BYTE lfOutPrecision;
        BYTE lfClipPrecision;
        BYTE lfQuality;
        BYTE lfPitchAndFamily;
        char16_t lfFaceName[32];
    };

    static_assert(sizeof(EMU_LOGFONTW) == 0x5C);

    struct EMU_ENUMLOGFONTEXW
    {
        EMU_LOGFONTW elfLogFont;
        char16_t elfFullName[64];
        char16_t elfStyle[32];
        char16_t elfScript[32];
    };

    static_assert(sizeof(EMU_ENUMLOGFONTEXW) == 0x15C);

    struct EMU_NEWTEXTMETRICW
    {
        LONG tmHeight;
        LONG tmAscent;
        LONG tmDescent;
        LONG tmInternalLeading;
        LONG tmExternalLeading;
        LONG tmAveCharWidth;
        LONG tmMaxCharWidth;
        LONG tmWeight;
        LONG tmOverhang;
        LONG tmDigitizedAspectX;
        LONG tmDigitizedAspectY;
        char16_t tmFirstChar;
        char16_t tmLastChar;
        char16_t tmDefaultChar;
        char16_t tmBreakChar;
        BYTE tmItalic;
        BYTE tmUnderlined;
        BYTE tmStruckOut;
        BYTE tmPitchAndFamily;
        BYTE tmCharSet;
        DWORD ntmFlags;
        UINT ntmSizeEM;
        UINT ntmCellHeight;
        UINT ntmAvgWidth;
    };

    static_assert(sizeof(EMU_NEWTEXTMETRICW) == 0x4C);

    struct EMU_NEWTEXTMETRICEXW
    {
        EMU_NEWTEXTMETRICW ntmTm;
        DWORD fsUsb[4];
        DWORD fsCsb[2];
    };

    static_assert(sizeof(EMU_NEWTEXTMETRICEXW) == 0x64);

    struct FIXED
    {
        uint16_t fract;
        int16_t value;
    };

    static_assert(sizeof(FIXED) == 0x04);

    struct POINTFX
    {
        FIXED x;
        FIXED y;
    };

    static_assert(sizeof(POINTFX) == 0x08);

    struct EMU_TTPOLYGONHEADER
    {
        uint32_t cb{};
        uint32_t dwType{};
        POINTFX pfxStart{};
    };

    static_assert(sizeof(EMU_TTPOLYGONHEADER) == 0x10);

    struct EMU_TTPOLYCURVE_HEADER
    {
        uint16_t wType{};
        uint16_t cpfx{};
    };

    static_assert(sizeof(EMU_TTPOLYCURVE_HEADER) == 0x04);

    struct EMU_PALETTEENTRY
    {
        BYTE peRed;
        BYTE peGreen;
        BYTE peBlue;
        BYTE peFlags;
    };

    static_assert(sizeof(EMU_PALETTEENTRY) == 0x04);

    struct EMU_BITMAPINFOHEADER
    {
        DWORD biSize;
        LONG biWidth;
        LONG biHeight;
        WORD biPlanes;
        WORD biBitCount;
        DWORD biCompression;
        DWORD biSizeImage;
        LONG biXPelsPerMeter;
        LONG biYPelsPerMeter;
        DWORD biClrUsed;
        DWORD biClrImportant;
    };

    static_assert(sizeof(EMU_BITMAPINFOHEADER) == 0x28);

    struct GDI_HANDLE_ENTRY64
    {
        union
        {
            EmulatorTraits<Emu64>::PVOID Object;
            EmulatorTraits<Emu64>::PVOID NextFree;
        };

        // The owning process id, with the entry lock in bit 0. gdi32 compares it with the whole 32-bit process id.
        ULONG Owner;

        USHORT Unique;
        UCHAR Type;
        UCHAR Flags;
        EmulatorTraits<Emu64>::PVOID UserPointer;
    };

    struct GDI_HANDLE_ENTRY32
    {
        uint32_t Object;
        uint32_t OwnerValue;
        USHORT Unique;
        UCHAR Type;
        UCHAR Flags;
        uint32_t UserPointer;
    };

    static_assert(sizeof(GDI_HANDLE_ENTRY32) == 0x10);

#define GDI_MAX_HANDLE_COUNT    0x10000
#define GDI_STOCK_OBJECTS_COUNT 22
#define GDI_DEFDPI_FONTS_COUNT  16

    // What NtUserGetGuiResources takes. These describe the guest's ABI, so they have names of their own rather than
    // the SDK's GR_*: WinUser.h spells GR_GLOBAL as a HANDLE and defines it only for WINVER >= 0x0601.
    constexpr uint32_t gui_resources_gdiobjects = 0;
    constexpr uint32_t gui_resources_userobjects = 1;
    constexpr uint32_t gui_resources_gdiobjects_peak = 2;
    constexpr uint32_t gui_resources_userobjects_peak = 4;
    constexpr uint64_t gui_resources_global_process = static_cast<uint64_t>(-2);

#ifndef CBM_INIT
#define CBM_INIT 0x04
#endif

    struct DEVCAPS
    {
        ULONG ulVersion;
        ULONG ulTechnology;
        ULONG ulHorzSizeM;
        ULONG ulVertSizeM;
        ULONG ulHorzSize;
        ULONG ulVertSize;
        ULONG ulHorzRes;
        ULONG ulVertRes;
        ULONG ulBitsPixel;
        ULONG ulPlanes;
        ULONG ulNumPens;
        ULONG ulNumFonts;
        ULONG ulNumColors;
        ULONG ulRasterCaps;
        ULONG ulAspectX;
        ULONG ulAspectY;
        ULONG ulAspectXY;
        ULONG ulLogPixelsX;
        ULONG ulLogPixelsY;
        ULONG ulSizePalette;
        ULONG ulColorRes;
        ULONG ulPhysicalWidth;
        ULONG ulPhysicalHeight;
        ULONG ulPhysicalOffsetX;
        ULONG ulPhysicalOffsetY;
        ULONG ulTextCaps;
        ULONG ulVRefresh;
        ULONG ulDesktopHorzRes;
        ULONG ulDesktopVertRes;
        ULONG ulBltAlignment;
        ULONG ulPanningHorzRes;
        ULONG ulPanningVertRes;
        ULONG xPanningAlignment;
        ULONG yPanningAlignment;
        ULONG ulShadeBlend;
        ULONG ulColorMgmtCaps;
    };

    struct GDI_SHARED_MEMORY64
    {
        GDI_HANDLE_ENTRY64 Handles[GDI_MAX_HANDLE_COUNT];
        DEVCAPS GdiDevCaps;
        uint64_t Unknown1[4];
        uint64_t StockObjects[GDI_STOCK_OBJECTS_COUNT];   // for system dpi
        uint64_t StockObjects96[GDI_STOCK_OBJECTS_COUNT]; // for standard dpi = 96
        // DpiDepDefaultGuiFonts is for DEFAULT_GUI_FONT stock object, but for dpi values
        // other than the system or standard; the index depends on the dpi value:
        // dpi = 120 + 24 * index, 0 <= index < 16
        uint64_t DpiDepDefaultGuiFonts[GDI_DEFDPI_FONTS_COUNT];
        uint64_t Unknown2;
    };

    static_assert(offsetof(GDI_SHARED_MEMORY64, StockObjects) == 0x1800B0);

    struct EMU_D3DKMT_ADAPTERINFO
    {
        UINT32 hAdapter;
        LUID AdapterLuid;
        UINT32 NumOfSources;
        BOOL bPrecisePresentRegionsPreferred;
    };

    constexpr UINT32 D3DKMT_MAX_ENUM_ADAPTERS = 16;

    struct EMU_D3DKMT_ENUMADAPTERS
    {
        UINT32 NumAdapters;
        EMU_D3DKMT_ADAPTERINFO Adapters[D3DKMT_MAX_ENUM_ADAPTERS];
    };

    static_assert(sizeof(EMU_D3DKMT_ENUMADAPTERS) == 0x144);

    struct EMU_D3DKMT_ENUMADAPTERS2
    {
        UINT32 NumAdapters;
        UINT64 pAdapters;
    };

    struct EMU_D3DKMT_ENUMADAPTERS_FILTER
    {
        UINT64 Value;
    };

    struct EMU_D3DKMT_ENUMADAPTERS3
    {
        EMU_D3DKMT_ENUMADAPTERS_FILTER Filter;
        UINT32 NumAdapters;
        UINT32 Padding;
        UINT64 pAdapters;
    };

    static_assert(sizeof(EMU_D3DKMT_ENUMADAPTERS3) == 0x18);

    struct EMU_D3DKMT_QUERYSTATISTICS_ADAPTER_INFORMATION
    {
        UINT32 NbSegments;
        UINT32 NodeCount;
        UINT32 VidPnSourceCount;
        UINT32 VSyncEnabled;
        UINT32 TdrDetectedCount;
        UINT32 Padding;
        int64_t ZeroLengthDmaBuffers;
        UINT64 RestartedPeriod;
        UINT8 Counters[672];
        UINT64 Flags;
        UINT64 Reserved[7];
    };

    static_assert(sizeof(EMU_D3DKMT_QUERYSTATISTICS_ADAPTER_INFORMATION) == 0x308);
    static_assert(offsetof(EMU_D3DKMT_QUERYSTATISTICS_ADAPTER_INFORMATION, Flags) == 0x2C8);

    struct EMU_D3DKMT_QUERYSTATISTICS_SEGMENT_INFORMATION
    {
        UINT64 CommitLimit;
        UINT64 BytesCommitted;
        UINT64 BytesResident;
        UINT64 TotalBytesEvicted;
        UINT32 AllocsCommitted;
        UINT32 AllocsResident;
        UINT32 Aperture;
        UINT32 Padding;
        UINT64 TotalBytesEvictedByPriority[5];
        UINT64 SystemMemoryEndAddress;
        UINT64 PowerFlags;
        UINT64 SegmentProperties;
        UINT64 Reserved[5];
    };

    static_assert(sizeof(EMU_D3DKMT_QUERYSTATISTICS_SEGMENT_INFORMATION) == 0x98);

    enum class EMU_D3DKMT_QUERYSTATISTICS_TYPE : UINT32
    {
        Adapter2 = 11,
        Segment2 = 12,
    };

    struct EMU_D3DKMT_QUERYSTATISTICS
    {
        EMU_D3DKMT_QUERYSTATISTICS_TYPE Type;
        LUID AdapterLuid;
        UINT64 hProcess;

        union
        {
            UINT8 QueryResult[0x308];
            EMU_D3DKMT_QUERYSTATISTICS_ADAPTER_INFORMATION AdapterInformation;
            EMU_D3DKMT_QUERYSTATISTICS_SEGMENT_INFORMATION SegmentInformation;
        };

        union
        {
            struct
            {
                UINT16 PhysicalAdapterIndex;
            } QueryAdapter2;

            struct
            {
                UINT16 PhysicalAdapterIndex;
                UINT16 SegmentId;
            } QuerySegment2;
        };
    };

    static_assert(offsetof(EMU_D3DKMT_QUERYSTATISTICS, QueryResult) == 0x18);
    static_assert(offsetof(EMU_D3DKMT_QUERYSTATISTICS, QueryAdapter2) == 0x320);
    static_assert(sizeof(EMU_D3DKMT_QUERYSTATISTICS) == 0x328);

    struct EMU_D3DKMT_GET_PROPERTIES
    {
        UINT32 PropertyId;
        UINT32 Size;
        UINT64 Reserved;
        UINT64 pBuffer;
        UINT64 Reserved2[2];
    };

    struct EMU_DXGK_PREFERRED_ADAPTER_INFO
    {
        UINT32 LuidLow;
        UINT32 LuidHigh;
        UINT32 SourceId;
        UINT32 Flags;
    };

    static_assert(sizeof(EMU_DXGK_PREFERRED_ADAPTER_INFO) == 0x10);

    enum class KMTQAITYPE : UINT32
    {
        KMTQAITYPE_UMDRIVERPRIVATE = 0,
        KMTQAITYPE_UMDRIVERNAME = 1,
        KMTQAITYPE_UMOPENGLINFO = 2,
        KMTQAITYPE_GETSEGMENTSIZE = 3,
        KMTQAITYPE_ADAPTERGUID = 4,
        KMTQAITYPE_FLIPQUEUEINFO = 5,
        KMTQAITYPE_ADAPTERADDRESS = 6,
        KMTQAITYPE_SETWORKINGSETINFO = 7,
        KMTQAITYPE_ADAPTERREGISTRYINFO = 8,
        KMTQAITYPE_CURRENTDISPLAYMODE = 9,
        KMTQAITYPE_MODELIST = 10,
        KMTQAITYPE_CHECKDRIVERUPDATESTATUS = 11,
        KMTQAITYPE_VIRTUALADDRESSINFO = 12,
        KMTQAITYPE_DRIVERVERSION = 13,
        KMTQAITYPE_ADAPTERTYPE = 15,
        KMTQAITYPE_OUTPUTDUPLCONTEXTSCOUNT = 16,
        KMTQAITYPE_WDDM_1_2_CAPS = 17,
        KMTQAITYPE_UMD_DRIVER_VERSION = 18,
        KMTQAITYPE_DIRECTFLIP_SUPPORT = 19,
        KMTQAITYPE_MULTIPLANEOVERLAY_SUPPORT = 20,
        KMTQAITYPE_DLIST_DRIVER_NAME = 21,
        KMTQAITYPE_WDDM_1_3_CAPS = 22,
        KMTQAITYPE_MULTIPLANEOVERLAY_HUD_SUPPORT = 23,
        KMTQAITYPE_WDDM_2_0_CAPS = 24,
        KMTQAITYPE_NODEMETADATA = 25,
        KMTQAITYPE_CPDRIVERNAME = 26,
        KMTQAITYPE_XBOX = 27,
        KMTQAITYPE_INDEPENDENTFLIP_SUPPORT = 28,
        KMTQAITYPE_MIRACASTCOMPANIONDRIVERNAME = 29,
        KMTQAITYPE_PHYSICALADAPTERCOUNT = 30,
        KMTQAITYPE_PHYSICALADAPTERDEVICEIDS = 31,
        KMTQAITYPE_DRIVERCAPS_EXT = 32,
        KMTQAITYPE_QUERY_MIRACAST_DRIVER_TYPE = 33,
        KMTQAITYPE_QUERY_GPUMMU_CAPS = 34,
        KMTQAITYPE_QUERY_MULTIPLANEOVERLAY_DECODE_SUPPORT = 35,
        KMTQAITYPE_QUERY_HW_PROTECTION_TEARDOWN_COUNT = 36,
        KMTQAITYPE_QUERY_ISBADDRIVERFORHWPROTECTIONDISABLED = 37,
        KMTQAITYPE_MULTIPLANEOVERLAY_SECONDARY_SUPPORT = 38,
        KMTQAITYPE_INDEPENDENTFLIP_SECONDARY_SUPPORT = 39,
        KMTQAITYPE_PANELFITTER_SUPPORT = 40,
        KMTQAITYPE_PHYSICALADAPTERPNPKEY = 41,
        KMTQAITYPE_GETSEGMENTGROUPSIZE = 42,
        KMTQAITYPE_MPO3DDI_SUPPORT = 43,
        KMTQAITYPE_HWDRM_SUPPORT = 44,
        KMTQAITYPE_MPOKERNELCAPS_SUPPORT = 45,
        KMTQAITYPE_MULTIPLANEOVERLAY_STRETCH_SUPPORT = 46,
        KMTQAITYPE_GET_DEVICE_VIDPN_OWNERSHIP_INFO = 47,
        KMTQAITYPE_QUERYREGISTRY = 48,
        KMTQAITYPE_KMD_DRIVER_VERSION = 49,
        KMTQAITYPE_BLOCKLIST_KERNEL = 50,
        KMTQAITYPE_BLOCKLIST_RUNTIME = 51,
        KMTQAITYPE_ADAPTERGUID_RENDER = 52,
        KMTQAITYPE_ADAPTERADDRESS_RENDER = 53,
        KMTQAITYPE_ADAPTERREGISTRYINFO_RENDER = 54,
        KMTQAITYPE_CHECKDRIVERUPDATESTATUS_RENDER = 55,
        KMTQAITYPE_DRIVERVERSION_RENDER = 56,
        KMTQAITYPE_ADAPTERTYPE_RENDER = 57,
        KMTQAITYPE_WDDM_1_2_CAPS_RENDER = 58,
        KMTQAITYPE_WDDM_1_3_CAPS_RENDER = 59,
        KMTQAITYPE_QUERY_ADAPTER_UNIQUE_GUID = 60,
        KMTQAITYPE_NODEPERFDATA = 61,
        KMTQAITYPE_ADAPTERPERFDATA = 62,
        KMTQAITYPE_ADAPTERPERFDATA_CAPS = 63,
        KMTQUITYPE_GPUVERSION = 64,
        KMTQAITYPE_DRIVER_DESCRIPTION = 65,
        KMTQAITYPE_DRIVER_DESCRIPTION_RENDER = 66,
        KMTQAITYPE_SCANOUT_CAPS = 67,
        KMTQAITYPE_PARAVIRTUALIZATION_RENDER = 68,
        KMTQAITYPE_SERVICENAME = 69,
        KMTQAITYPE_WDDM_2_7_CAPS = 70,
        KMTQAITYPE_DISPLAY_UMDRIVERNAME = 71,
        KMTQAITYPE_TRACKEDWORKLOAD_SUPPORT = 72,
        KMTQAITYPE_HYBRID_DLIST_DLL_SUPPORT = 73,
        KMTQAITYPE_DISPLAY_CAPS = 74,
        KMTQAITYPE_WDDM_2_9_CAPS = 75,
        KMTQAITYPE_CROSSADAPTERRESOURCE_SUPPORT = 76,
        KMTQAITYPE_WDDM_3_0_CAPS = 77,
    };

    struct EMU_D3DKMT_QUERYADAPTERINFO
    {
        UINT32 hAdapter;
        KMTQAITYPE Type;
        UINT64 pPrivateDriverData;
        UINT32 PrivateDriverDataSize;
    };

    struct EMU_DXGK_ISFEATUREENABLED_RESULT
    {
        UINT16 Version;
        UINT16 Value;
    };

    struct EMU_D3DKMT_ISFEATUREENABLED
    {
        UINT32 hAdapter;
        UINT32 FeatureId;
        EMU_DXGK_ISFEATUREENABLED_RESULT Result;
    };

    static_assert(sizeof(EMU_D3DKMT_ISFEATUREENABLED) == 0xC);

    struct EMU_D3DKMT_CREATEDEVICE
    {
        union
        {
            UINT32 hAdapter;
            UINT64 pAdapter;
        };

        UINT32 Flags;
        UINT32 hDevice;
        UINT64 pCommandBuffer;
        UINT32 CommandBufferSize;
        UINT64 pAllocationList;
        UINT32 AllocationListSize;
        UINT64 pPatchLocationList;
        UINT32 PatchLocationListSize;
    };

    static_assert(sizeof(EMU_D3DKMT_CREATEDEVICE) == 0x40);
    static_assert(offsetof(EMU_D3DKMT_CREATEDEVICE, Flags) == 0x8);
    static_assert(offsetof(EMU_D3DKMT_CREATEDEVICE, hDevice) == 0xC);

    struct EMU_D3DKMT_CREATEPAGINGQUEUE
    {
        UINT32 hDevice;
        UINT32 Priority;
        UINT32 hPagingQueue;
        UINT32 hSyncObject;
        UINT64 FenceValueCPUVirtualAddress;
        UINT32 PhysicalAdapterIndex;
    };

    static_assert(sizeof(EMU_D3DKMT_CREATEPAGINGQUEUE) == 0x20);

    struct EMU_D3DKMT_CREATECONTEXTVIRTUAL
    {
        UINT32 hDevice;
        UINT32 NodeOrdinal;
        UINT32 EngineAffinity;
        UINT32 Flags;
        UINT64 pPrivateDriverData;
        UINT32 PrivateDriverDataSize;
        UINT32 ClientHint;
        UINT32 hContext;
    };

    static_assert(sizeof(EMU_D3DKMT_CREATECONTEXTVIRTUAL) == 0x28);

    struct EMU_D3DKMT_SETCONTEXTINPROCESSSCHEDULINGPRIORITY
    {
        UINT32 hContext;
        INT32 Priority;
    };

    static_assert(sizeof(EMU_D3DKMT_SETCONTEXTINPROCESSSCHEDULINGPRIORITY) == 0x8);

    struct EMU_D3DKMT_SETQUEUEDLIMIT
    {
        UINT32 hDevice;
        UINT32 Type;

        union
        {
            UINT32 QueuedPresentLimit;

            struct
            {
                UINT32 VidPnSourceId;
                UINT32 QueuedPendingFlipLimit;
            } PendingFlip;
        };
    };

    static_assert(sizeof(EMU_D3DKMT_SETQUEUEDLIMIT) == 0x10);

    struct EMU_D3DDDI_MAKERESIDENT
    {
        UINT32 hPagingQueue;
        UINT32 NumAllocations;
        UINT64 AllocationList;
        UINT64 PriorityList;
        UINT32 Flags;
        UINT64 PagingFenceValue;
        UINT64 NumBytesToTrim;
    };

    static_assert(sizeof(EMU_D3DDDI_MAKERESIDENT) == 0x30);
    static_assert(offsetof(EMU_D3DDDI_MAKERESIDENT, PagingFenceValue) == 0x20);

    struct EMU_D3DDDI_SYNCHRONIZATIONOBJECTINFO2
    {
        UINT32 Type;
        UINT32 Flags;

        union
        {
            struct
            {
                UINT64 InitialFenceValue;
                UINT64 FenceValueCPUVirtualAddress;
                UINT64 FenceValueGPUVirtualAddress;
                UINT32 EngineAffinity;
                UINT32 Padding;
            } MonitoredFence;

            UINT64 Reserved[8];
        } Value;

        UINT32 SharedHandle;
    };

    static_assert(sizeof(EMU_D3DDDI_SYNCHRONIZATIONOBJECTINFO2) == 0x50);
    static_assert(offsetof(EMU_D3DDDI_SYNCHRONIZATIONOBJECTINFO2, Value) == 0x8);
    static_assert(offsetof(EMU_D3DDDI_SYNCHRONIZATIONOBJECTINFO2, SharedHandle) == 0x48);

    struct EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2
    {
        UINT32 hDevice;
        UINT32 padding;
        EMU_D3DDDI_SYNCHRONIZATIONOBJECTINFO2 Info;
        UINT32 hSyncObject;
    };

    static_assert(sizeof(EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2) == 0x60);
    static_assert(offsetof(EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2, Info) == 0x8);
    static_assert(offsetof(EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2, hSyncObject) == 0x58);

    struct EMU_D3DKMT_DESTROYSYNCHRONIZATIONOBJECT
    {
        UINT32 hSyncObject;
    };

    static_assert(sizeof(EMU_D3DKMT_DESTROYSYNCHRONIZATIONOBJECT) == 0x4);

    struct EMU_D3DKMT_ESCAPE
    {
        UINT32 hAdapter;
        UINT32 hDevice;
        UINT32 Type;
        UINT32 Flags;
        UINT64 pPrivateDriverData;
        UINT32 PrivateDriverDataSize;
        UINT32 hContext;
    };

    struct EMU_D3DKMT_CREATECONTEXT
    {
        UINT32 hDevice;
        UINT32 NodeOrdinal;
        UINT32 EngineAffinity;
        UINT32 Flags;
        UINT64 pPrivateDriverData;
        UINT32 PrivateDriverDataSize;
        UINT32 ClientHint;
        UINT32 hContext;
        UINT64 pCommandBuffer;
        UINT32 CommandBufferSize;
        UINT64 pAllocationList;
        UINT32 AllocationListSize;
        UINT64 pPatchLocationList;
        UINT32 PatchLocationListSize;
        UINT64 CommandBuffer;
    };

    struct EMU_D3DKMT_RENDER
    {
        UINT32 hContext;
        UINT32 CommandOffset;
        UINT32 CommandLength;
        UINT32 AllocationCount;
        UINT32 PatchLocationCount;
        UINT64 pNewCommandBuffer;
        UINT32 NewCommandBufferSize;
        UINT64 pNewAllocationList;
        UINT32 NewAllocationListSize;
        UINT64 pNewPatchLocationList;
        UINT32 NewPatchLocationListSize;
        UINT32 Flags;
        UINT64 PresentHistoryToken;
        UINT32 BroadcastContextCount;
        UINT32 BroadcastContext[64];
        UINT32 QueuedBufferCount;
        UINT64 NewCommandBuffer;
        UINT64 pPrivateDriverData;
        UINT32 PrivateDriverDataSize;
    };

    static_assert(sizeof(EMU_D3DKMT_RENDER) == 368);

    struct EMU_D3DKMT_SUBMITCOMMAND
    {
        UINT64 Commands;
        UINT32 CommandLength;
        UINT32 Flags;
        UINT64 PresentHistoryToken;
        UINT32 BroadcastContextCount;
        UINT32 BroadcastContext[64];
        UINT64 pPrivateDriverData;
        UINT32 PrivateDriverDataSize;
        UINT32 NumPrimaries;
        UINT32 WrittenPrimaries[16];
        UINT32 NumHistoryBuffers;
        UINT64 HistoryBufferArray;
    };

    static_assert(sizeof(EMU_D3DKMT_SUBMITCOMMAND) == 0x180);
    static_assert(offsetof(EMU_D3DKMT_SUBMITCOMMAND, CommandLength) == 0x8);
    static_assert(offsetof(EMU_D3DKMT_SUBMITCOMMAND, BroadcastContext) == 0x1C);
    static_assert(offsetof(EMU_D3DKMT_SUBMITCOMMAND, pPrivateDriverData) == 0x120);
    static_assert(offsetof(EMU_D3DKMT_SUBMITCOMMAND, HistoryBufferArray) == 0x178);

    inline constexpr uint32_t d3dkmt_present_redirected_flip = 0x8000;

    struct EMU_D3DKMT_PRESENT
    {
        UINT32 hContext;
        UINT32 Padding0;
        UINT64 hWindow;
        UINT32 VidPnSourceId;
        UINT32 hSource;
        UINT32 hDestination;
        UINT32 Color;
        RECT DstRect;
        RECT SrcRect;
        UINT32 SubRectCnt;
        UINT32 Padding1;
        UINT64 pSrcSubRects;
        UINT32 PresentCount;
        UINT32 FlipInterval;
        UINT32 Flags;
        UINT32 BroadcastContextCount;
    };

    struct EMU_D3DKMT_CONFIGURE_SHARED_RESOURCE
    {
        uint32_t device;
        uint32_t resource;
        BOOLEAN is_dwm;
        uint64_t process;
        BOOLEAN allow_access;
    };

    static_assert(sizeof(EMU_D3DKMT_CONFIGURE_SHARED_RESOURCE) == 0x20);
    static_assert(offsetof(EMU_D3DKMT_CONFIGURE_SHARED_RESOURCE, process) == 0x10);
    static_assert(offsetof(EMU_D3DKMT_CONFIGURE_SHARED_RESOURCE, allow_access) == 0x18);

    static_assert(sizeof(EMU_D3DKMT_PRESENT) == 0x60);
    static_assert(offsetof(EMU_D3DKMT_PRESENT, hWindow) == 0x8);
    static_assert(offsetof(EMU_D3DKMT_PRESENT, hSource) == 0x14);
    static_assert(offsetof(EMU_D3DKMT_PRESENT, Flags) == 0x58);
    static_assert(offsetof(EMU_D3DKMT_PRESENT, BroadcastContextCount) == 0x5C);

    struct EMU_D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN_PREFIX
    {
        UINT64 FenceValue;
        UINT64 hLogicalSurface;
        UINT64 dxgContext;
        UINT32 VidPnSourceId;
        UINT32 SwapChainIndex;
        UINT64 PresentLimitSemaphoreId;
        UINT32 FlipInterval;
        UINT32 Flags;
        int64_t hCompSurf;
        LUID compSurfLuid;
        UINT64 confirmationCookie;
        UINT64 CompositionSyncKey;
        RECT ScrollRect;
        LONG ScrollOffsetX;
        LONG ScrollOffsetY;
        UINT32 PresentCount;
        float RevealColor[4];
        UINT32 Rotation;
        UINT64 hSyncObject;
        UINT64 hLayoutSyncObject;
    };

    struct EMU_D3DKMT_PRESENTHISTORYTOKEN_PREFIX
    {
        UINT32 Model;
        UINT32 TokenSize;
        UINT64 CompositionBindingId;
        EMU_D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN_PREFIX Flip;
    };

    struct EMU_D3DKMT_PRESENT_WITH_FLIP_TOKEN
    {
        EMU_D3DKMT_PRESENT Present;
        UINT32 BroadcastContext[64];
        UINT64 PresentLimitSemaphore;
        EMU_D3DKMT_PRESENTHISTORYTOKEN_PREFIX PresentHistoryToken;
    };

    static_assert(offsetof(EMU_D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN_PREFIX, PresentLimitSemaphoreId) == 0x20);
    static_assert(offsetof(EMU_D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN_PREFIX, hCompSurf) == 0x30);
    static_assert(offsetof(EMU_D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN_PREFIX, Rotation) == 0x7C);
    static_assert(offsetof(EMU_D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN_PREFIX, hSyncObject) == 0x80);
    static_assert(offsetof(EMU_D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN_PREFIX, hLayoutSyncObject) == 0x88);
    static_assert(offsetof(EMU_D3DKMT_PRESENTHISTORYTOKEN_PREFIX, Flip) == 0x10);
    static_assert(offsetof(EMU_D3DKMT_PRESENT_WITH_FLIP_TOKEN, PresentHistoryToken) == 0x168);

    struct EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU
    {
        UINT32 hContext;
        UINT32 ObjectCount;
        UINT64 ObjectHandleArray;

        union
        {
            UINT64 MonitoredFenceValueArray;
            UINT64 FenceValue;
            UINT64 Reserved[8];
        } Value;
    };

    static_assert(sizeof(EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU) == 0x50);
    static_assert(offsetof(EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU, Value) == 0x10);

    struct EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU
    {
        UINT32 hDevice;
        UINT32 ObjectCount;
        UINT64 ObjectHandleArray;
        UINT64 FenceValueArray;
        UINT64 hAsyncEvent;
        UINT32 Flags;
        UINT32 Padding;
    };

    static_assert(sizeof(EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU) == 40);

    struct EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU
    {
        UINT32 hDevice;
        UINT32 ObjectCount;
        UINT64 ObjectHandleArray;
        UINT64 FenceValueArray;
        UINT32 Flags;
        UINT32 Padding;
    };

    static_assert(sizeof(EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU) == 32);

    struct EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2
    {
        UINT32 ObjectCount;
        UINT32 Padding;
        UINT64 ObjectHandleArray;
        UINT32 Flags;
        UINT32 BroadcastContextCount;
        UINT64 BroadcastContextArray;

        union
        {
            UINT64 FenceValue;
            UINT64 CpuEventHandle;
            UINT64 MonitoredFenceValueArray;
            UINT64 Reserved[8];
        } Value;
    };

    static_assert(sizeof(EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2) == 0x60);
    static_assert(offsetof(EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2, ObjectHandleArray) == 0x8);
    static_assert(offsetof(EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2, BroadcastContextArray) == 0x18);
    static_assert(offsetof(EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2, Value) == 0x20);

    struct EMU_D3DDDI_ALLOCATIONINFO
    {
        UINT32 hAllocation;
        UINT64 pSystemMem;
        UINT64 pPrivateDriverData;
        UINT32 PrivateDriverDataSize;
        UINT32 VidPnSourceId;
        UINT32 Flags;
    };

    struct EMU_D3DKMT_CREATEALLOCATION
    {
        UINT32 hDevice;
        UINT32 hResource;
        UINT32 hGlobalShare;
        UINT64 pPrivateRuntimeData;
        UINT32 PrivateRuntimeDataSize;
        UINT64 pPrivateDriverData;
        UINT32 PrivateDriverDataSize;
        UINT32 NumAllocations;
        UINT64 pAllocationInfo;
        UINT32 Flags;
        UINT64 hPrivateRuntimeResourceHandle;
    };

    struct EMU_D3DKMT_QUERYRESOURCEINFO
    {
        UINT32 hDevice;
        UINT32 hGlobalShare;
        UINT64 pPrivateRuntimeData;
        UINT32 PrivateRuntimeDataSize;
        UINT32 TotalPrivateDriverDataSize;
        UINT32 ResourcePrivateDriverDataSize;
        UINT32 NumAllocations;
    };

    struct EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE
    {
        UINT32 hDevice;
        UINT64 hNtHandle;
        UINT64 pPrivateRuntimeData;
        UINT32 PrivateRuntimeDataSize;
        UINT32 TotalPrivateDriverDataSize;
        UINT32 ResourcePrivateDriverDataSize;
        UINT32 NumAllocations;
    };

    static_assert(sizeof(EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE) == 40);
    static_assert(offsetof(EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE, hNtHandle) == 8);

    struct EMU_D3DDDI_OPENALLOCATIONINFO2
    {
        UINT32 hAllocation;
        UINT32 Padding0;
        UINT64 pPrivateDriverData;
        UINT32 PrivateDriverDataSize;
        UINT32 Padding1;
        UINT64 GpuVirtualAddress;
        UINT64 Reserved[6];
    };

    static_assert(sizeof(EMU_D3DDDI_OPENALLOCATIONINFO2) == 80);

    struct EMU_D3DKMT_OPENRESOURCE
    {
        UINT32 hDevice;
        UINT32 hGlobalShare;
        UINT32 NumAllocations;
        UINT64 pOpenAllocationInfo;
        UINT64 pPrivateRuntimeData;
        UINT32 PrivateRuntimeDataSize;
        UINT64 pResourcePrivateDriverData;
        UINT32 ResourcePrivateDriverDataSize;
        UINT64 pTotalPrivateDriverDataBuffer;
        UINT32 TotalPrivateDriverDataBufferSize;
        UINT32 hResource;
    };

    struct EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE
    {
        UINT32 hDevice;
        UINT64 hNtHandle;
        UINT32 NumAllocations;
        UINT64 pOpenAllocationInfo2;
        UINT32 PrivateRuntimeDataSize;
        UINT64 pPrivateRuntimeData;
        UINT32 ResourcePrivateDriverDataSize;
        UINT64 pResourcePrivateDriverData;
        UINT32 TotalPrivateDriverDataBufferSize;
        UINT64 pTotalPrivateDriverDataBuffer;
        UINT32 hResource;
        UINT32 hKeyedMutex;
        UINT64 pKeyedMutexPrivateRuntimeData;
        UINT32 KeyedMutexPrivateRuntimeDataSize;
        UINT32 hSyncObject;
    };

    static_assert(sizeof(EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE) == 0x68);
    static_assert(offsetof(EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE, hNtHandle) == 0x08);
    static_assert(offsetof(EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE, pOpenAllocationInfo2) == 0x18);
    static_assert(offsetof(EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE, pPrivateRuntimeData) == 0x28);
    static_assert(offsetof(EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE, pResourcePrivateDriverData) == 0x38);
    static_assert(offsetof(EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE, pTotalPrivateDriverDataBuffer) == 0x48);
    static_assert(offsetof(EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE, hResource) == 0x50);
    static_assert(offsetof(EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE, hSyncObject) == 0x64);

    struct EMU_D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2
    {
        UINT64 hNtHandle;
        UINT32 hDevice;
        UINT32 Flags;
        UINT32 hSyncObject;
        UINT32 Padding;

        union
        {
            struct
            {
                UINT64 FenceValueCPUVirtualAddress;
                UINT64 FenceValueGPUVirtualAddress;
                UINT32 EngineAffinity;
                UINT32 Padding;
            } MonitoredFence;

            UINT64 Reserved[8];
        } Value;
    };

    static_assert(sizeof(EMU_D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2) == 0x58);
    static_assert(offsetof(EMU_D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2, hSyncObject) == 0x10);
    static_assert(offsetof(EMU_D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2, Value) == 0x18);

    struct EMU_D3DKMT_LOCK
    {
        UINT32 hDevice;
        UINT32 hAllocation;
        UINT32 PrivateDriverData;
        UINT32 NumPages;
        UINT64 pPages;
        UINT64 pData;
        UINT32 Flags;
        UINT64 GpuVirtualAddress;
    };

    struct EMU_D3DKMT_GETDEVICESTATE
    {
        UINT32 hDevice;
        UINT32 StateType;

        union
        {
            UINT32 State;
            UINT32 ExecutionState;
            UINT32 PresentState;
            UINT32 ResetState;
        };
    };

    struct EMU_D3DKMT_MARKDEVICEASERROR
    {
        UINT32 hDevice;
        UINT32 Reason;
    };

    struct EMU_D3DKMT_QUERYVIDEOMEMORYINFO
    {
        UINT64 hProcess;
        UINT32 hAdapter;
        UINT32 MemorySegmentGroup;
        UINT64 Budget;
        UINT64 CurrentUsage;
        UINT64 CurrentReservation;
        UINT64 AvailableForReservation;
        UINT32 PhysicalAdapterIndex;
        UINT32 Reserved;
    };

    static_assert(sizeof(EMU_D3DKMT_QUERYVIDEOMEMORYINFO) == 0x38);

    struct EMU_D3DKMT_MIRACAST_DISPLAY_DEVICE_CAPS
    {
        BOOLEAN HdcpSupported;
        ULONG DefaultControlPort;
        BOOLEAN UsesIhvSolution;
    };

    static_assert(sizeof(EMU_D3DKMT_MIRACAST_DISPLAY_DEVICE_CAPS) == 0xC);

    struct EMU_D3DKMT_DESTROYALLOCATION
    {
        UINT32 hDevice;
        UINT32 hResource;
        UINT64 phAllocationList;
        UINT32 AllocationCount;
    };

    struct EMU_D3DDDICB_DESTROYALLOCATION2FLAGS
    {
        union
        {
            struct
            {
                UINT32 AssumeNotInUse : 1;
                UINT32 SynchronousDestroy : 1;
                UINT32 Reserved : 29;
                UINT32 SystemUseOnly : 1;
            };

            UINT32 Value;
        };
    };

    struct EMU_D3DKMT_DESTROYALLOCATION2
    {
        UINT32 hDevice;
        UINT32 hResource;
        UINT64 phAllocationList;
        UINT32 AllocationCount;
        EMU_D3DDDICB_DESTROYALLOCATION2FLAGS Flags;
    };

    struct EMU_D3DDDI_RATIONAL
    {
        UINT32 Numerator;
        UINT32 Denominator;
    };

    struct EMU_D3DKMT_DISPLAYMODE
    {
        UINT32 Width;
        UINT32 Height;
        UINT32 Format;
        UINT32 IntegerRefreshRate;
        EMU_D3DDDI_RATIONAL RefreshRate;
        UINT32 ScanLineOrdering;
        UINT32 DisplayOrientation;
        UINT32 DisplayFixedOutput;
        // WDDM 1.2 and later store the display mode flags in two DWORDs.
        UINT32 Flags[2];
    };

    static_assert(sizeof(EMU_D3DKMT_DISPLAYMODE) == 44);

    struct EMU_D3DKMT_GETDISPLAYMODELIST
    {
        UINT32 hAdapter;
        UINT32 VidPnSourceId;
        UINT64 pModeList;
        UINT32 ModeCount;
    };

    struct EMU_D3DKMT_GETSHAREDPRIMARYHANDLE
    {
        UINT32 hAdapter;
        UINT32 VidPnSourceId;
        UINT32 hSharedPrimary;
    };

    struct EMU_D3DKMT_OPENADAPTERFROMHDC
    {
        UINT64 hDc;
        UINT32 hAdapter;
        LUID AdapterLuid;
        UINT VidPnSourceId;
    };

    struct EMU_D3DKMT_OPENADAPTERFROMLUID
    {
        LUID AdapterLuid;
        UINT32 hAdapter;
    };

    struct EMU_D3DKMT_CREATEDCFROMMEMORY
    {
        UINT64 pMemory;
        UINT32 Format;
        UINT32 Width;
        UINT32 Height;
        UINT32 Pitch;
        UINT64 hDeviceDc;
        UINT64 pColorTable;
        UINT64 hDc;
        UINT64 hBitmap;
    };

    struct EMU_D3DKMT_DESTROYDCFROMMEMORY
    {
        UINT64 hDc;
        UINT64 hBitmap;
    };
} // namespace sogen

// NOLINTEND(modernize-use-using,cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays,cppcoreguidelines-use-enum-class)
