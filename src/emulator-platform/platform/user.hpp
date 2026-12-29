#pragma once

#include "gdi.hpp"

#include <cstddef>
#include <cstdint>

// NOLINTBEGIN(modernize-use-using,cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays,cppcoreguidelines-use-enum-class)

#define FNID_START                0x29A
#define FNID_ARRAY_SIZE           24
#define CLIENT_WORKER_PFN_COUNT   11
#define ICLS_MAX                  25

#define FNID_SCROLLBAR            0x29A
#define FNID_ICONTITLE            0x29B
#define FNID_MENU                 0x29C
#define FNID_DESKTOP              0x29D
#define FNID_DEFWINDOW            0x29E
#define FNID_MESSAGE              0x29F
#define FNID_SWITCH               0x2A0
#define FNID_BUTTON               0x2A1
#define FNID_COMBOBOX             0x2A2
#define FNID_COMBOLBOX            0x2A3
#define FNID_DIALOG               0x2A4
#define FNID_EDIT                 0x2A5
#define FNID_LISTBOX              0x2A6
#define FNID_MDICLIENT            0x2A7
#define FNID_STATIC               0x2A8
#define FNID_IME                  0x2A9
#define FNID_GHOST                0x2AA
#define FNID_SENDMESSAGE          0x2B1
#define FNID_SENDMESSAGEFF        0x2B2
#define FNID_SENDMESSAGEWTOOPTION 0x2B3
#define FNID_SENDMESSAGECALLBACK  0x2B8

#define CSF_ANSIPROC              0x0002

namespace sogen
{

    constexpr size_t USER_NUM_SYSCOLORS = 31;
    constexpr size_t USER_SERVERINFO_BRUSH_SLOT_COUNT = 32;
    constexpr size_t USER_SERVERINFO_BRUSH_TRAILING_BYTES = 0x78;
    constexpr uint32_t USER_DEFAULT_DPI_CONTEXT = 18;
    constexpr uint16_t USER_DEFAULT_WINDOW_DPI = 96;

    struct USER_SERVERINFO
    {
        DWORD dwSRVIFlags;
        uint64_t cHandleEntries;
        uint8_t pad_10[0x178];
        uint64_t apfnClientA[FNID_ARRAY_SIZE];
        uint64_t apfnClientW[FNID_ARRAY_SIZE];
        uint64_t apfnClientWorker[CLIENT_WORKER_PFN_COUNT];
        uint32_t cbHandleTable;
        uint16_t atomSysClass[ICLS_MAX];
        uint8_t pad_396[0x1CE];
        uint8_t oemToAnsi[256];
        uint8_t ansiToOem[256];
        uint8_t pad_764[0x4];
        int32_t systemMetrics[0x61];
        int32_t dpiDependentSystemMetrics[0x1E];
        uint8_t pad_964[0x874];
        uint32_t systemColors[USER_NUM_SYSCOLORS];
        uint8_t pad_1254[0x4];
        uint64_t ahbrSystem[USER_SERVERINFO_BRUSH_SLOT_COUNT];
        uint8_t pad_1358[0x34];
        EMU_LOGFONTW messageFont;
        uint8_t pad_13e8[0x20];
        uint32_t dpi96DialogBaseUnitWidth;
        uint32_t dpi96DialogBaseUnitHeight;
        uint8_t pad_1410[0x738];
        // user32's GetKeyState answers keys below 0x20 from the thread's CLIENTINFO cache while the cache carries
        // this generation. win32k stamps the cache in NtUserGetKeyState and advances this on every key change.
        uint32_t keyStateGeneration;
        uint32_t asyncKeyStateGeneration;
        // user32's GetCapture only asks win32k for the capture window while this is nonzero.
        uint32_t captureCount;
        uint8_t pad_1b54[0x2];
        uint16_t systemDpi;
        uint8_t pad_1b58[0x1F8];
        uint64_t clientWorkerNtDll[18];
        uint64_t foregroundWindow;
    };

    static_assert(offsetof(USER_SERVERINFO, apfnClientA) == 0x188);
    static_assert(offsetof(USER_SERVERINFO, atomSysClass) == 0x364);
    static_assert(offsetof(USER_SERVERINFO, oemToAnsi) == 0x564);
    static_assert(offsetof(USER_SERVERINFO, ansiToOem) == 0x664);
    static_assert(offsetof(USER_SERVERINFO, systemMetrics) == 0x768);
    static_assert(offsetof(USER_SERVERINFO, dpiDependentSystemMetrics) == 0x8EC);
    static_assert(offsetof(USER_SERVERINFO, systemColors) == 0x11D8);
    static_assert(offsetof(USER_SERVERINFO, ahbrSystem) == 0x1258);
    static_assert(offsetof(USER_SERVERINFO, messageFont) == 0x138C);
    static_assert(offsetof(USER_SERVERINFO, dpi96DialogBaseUnitWidth) == 0x1408);
    static_assert(offsetof(USER_SERVERINFO, captureCount) == 0x1B50);
    static_assert(offsetof(USER_SERVERINFO, dpi96DialogBaseUnitHeight) == 0x140C);
    static_assert(offsetof(USER_SERVERINFO, keyStateGeneration) == 0x1B48);
    static_assert(offsetof(USER_SERVERINFO, asyncKeyStateGeneration) == 0x1B4C);
    static_assert(offsetof(USER_SERVERINFO, systemDpi) == 0x1B56);
    static_assert(offsetof(USER_SERVERINFO, clientWorkerNtDll) == 0x1D50);
    static_assert(offsetof(USER_SERVERINFO, foregroundWindow) == 0x1DE0);
    static_assert(sizeof(USER_SERVERINFO) == 0x1de8);

    struct USER_DISPINFO
    {
        DWORD dwMonitorCount;
        EMULATOR_CAST(uint64_t, USER_MONITOR*) pPrimaryMonitor;
        uint8_t pad_10[0x8];
        RECT rcScreen;
        uint8_t unknown[0xFF];
    };

    static_assert(offsetof(USER_DISPINFO, rcScreen) == 0x18);

    struct USER_HANDLEENTRY
    {
        uint64_t pHead;
        uint64_t pOwner;
        uint64_t unknown;
        EMULATOR_CAST(uint8_t, USER_HANDLETYPE) bType;
        uint8_t bFlags;
        uint16_t wUniq;
    };

    static_assert(offsetof(USER_HANDLEENTRY, unknown) == 0x10);
    static_assert(offsetof(USER_HANDLEENTRY, bType) == 0x18);
    static_assert(sizeof(USER_HANDLEENTRY) == 0x20);

    struct USER_WNDMSG
    {
        DWORD maxMsgs;
        uint64_t abMsgs;
    };

    static_assert(offsetof(USER_WNDMSG, abMsgs) == 0x8);
    static_assert(sizeof(USER_WNDMSG) == 0x10);

    struct USER_SHAREDINFO
    {
        EMULATOR_CAST(uint64_t, USER_SERVERINFO*) psi;
        EMULATOR_CAST(uint64_t, USER_HANDLEENTRY*) aheList;
        uint32_t HeEntrySize;
        uint32_t pad_014;
        EMULATOR_CAST(uint64_t, USER_DISPINFO*) pDispInfo;
        uint8_t pad_020[0x78];
        USER_WNDMSG awmControl[FNID_ARRAY_SIZE];
        USER_WNDMSG DefWindowMsgs;
        USER_WNDMSG DefWindowSpecMsgs;
    };

    static_assert(offsetof(USER_SHAREDINFO, pDispInfo) == 0x18);
    static_assert(offsetof(USER_SHAREDINFO, awmControl) == 0x98);
    static_assert(offsetof(USER_SHAREDINFO, DefWindowMsgs) == 0x218);
    static_assert(offsetof(USER_SHAREDINFO, DefWindowSpecMsgs) == 0x228);
    static_assert(sizeof(USER_SHAREDINFO) == 0x238);

    // WoW64 (32-bit) raw-input structures, as the guest's user32/win32u marshal them.
    struct RAWINPUTDEVICE32
    {
        uint16_t usUsagePage;
        uint16_t usUsage;
        uint32_t dwFlags;
        uint32_t hwndTarget;
    };

    static_assert(sizeof(RAWINPUTDEVICE32) == 0x0C);

    struct RAWINPUTDEVICE64
    {
        uint16_t usUsagePage;
        uint16_t usUsage;
        uint32_t dwFlags;
        uint64_t hwndTarget;
    };

    static_assert(sizeof(RAWINPUTDEVICE64) == 0x10);

    struct RAWINPUTHEADER32
    {
        uint32_t dwType;
        uint32_t dwSize;
        uint32_t hDevice;
        uint32_t wParam;
    };

    static_assert(sizeof(RAWINPUTHEADER32) == 0x10);

    struct RAWINPUTHEADER64
    {
        uint32_t dwType;
        uint32_t dwSize;
        uint64_t hDevice;
        uint64_t wParam;
    };

    static_assert(sizeof(RAWINPUTHEADER64) == 0x18);

    // The mouse body has no pointer fields, so its layout is identical for 32- and 64-bit guests.
    struct RAWMOUSE32
    {
        uint16_t usFlags;
        uint16_t reserved;
        uint32_t ulButtons;
        uint32_t ulRawButtons;
        int32_t lLastX;
        int32_t lLastY;
        uint32_t ulExtraInformation;
    };

    static_assert(sizeof(RAWMOUSE32) == 0x18);

    struct RAWKEYBOARD32
    {
        uint16_t MakeCode;
        uint16_t Flags;
        uint16_t Reserved;
        uint16_t VKey;
        uint32_t Message;
        uint32_t ExtraInformation;
    };

    static_assert(sizeof(RAWKEYBOARD32) == 0x10);

    enum USER_HANDLETYPE : uint8_t
    {
        TYPE_FREE = 0,
        TYPE_WINDOW = 1,
        TYPE_MENU = 2,
        TYPE_CURSOR = 3,
        TYPE_SETWINDOWPOS = 4,
        TYPE_HOOK = 5,
        TYPE_CLIPDATA = 6,
        TYPE_CALLPROC = 7,
        TYPE_ACCELTABLE = 8,
        TYPE_DDEACCESS = 9,
        TYPE_DDECONV = 10,
        TYPE_DDEXACT = 11,
        TYPE_MONITOR = 12,
        TYPE_KBDLAYOUT = 13,
        TYPE_KBDFILE = 14,
        TYPE_WINEVENTHOOK = 15,
        TYPE_TIMER = 16,
        TYPE_INPUTCONTEXT = 17,
        TYPE_HIDDATA = 18,
        TYPE_DEVICEINFO = 19,
        TYPE_TOUCHINPUTINFO = 20,
        TYPE_GESTUREINFOOBJ = 21,
        TYPE_CTYPES = 22,
        TYPE_GENERIC = 255
    };

    // Undocumented win32k DPI_INFORMATION; the layout follows shcore's CImmersiveOrPrimaryMonitor::InitImpl.
    struct EMU_DPI_INFORMATION
    {
        uint32_t Reserved0[2];
        uint32_t ScaleFactor;
        uint32_t ScaleFactorY;
        uint32_t Reserved1[2];
        uint32_t MonitorWidth;
        uint32_t MonitorHeight;
        uint32_t PhysicalHeight;
        uint32_t PhysicalWidth;
        uint32_t DpiX;
        uint32_t DpiY;
        uint32_t Reserved2[12];
    };

    static_assert(sizeof(EMU_DPI_INFORMATION) == 96);

    struct USER_MONITOR
    {
        EMULATOR_CAST(uint64_t, HMONITOR) hmon;
        uint8_t unknown1[0x14];
        RECT rcMonitor;
        RECT rcWork;

        union
        {
            struct
            {
                uint16_t monitorDpi;
                uint16_t nativeDpi;
            } b26;

            struct
            {
                uint32_t unknown1;
                uint16_t monitorDpi;
                uint16_t nativeDpi;
                uint16_t cachedDpi;
                uint16_t unknown2;
                RECT rcMonitorDpiAware;
            } b20;
        };

        uint8_t unknown4[0xFF];
    };

    template <typename Traits>
    struct CLSMENUNAME
    {
        EMULATOR_CAST(typename Traits::PVOID, char*) pszClientAnsiMenuName;
        EMULATOR_CAST(typename Traits::PVOID, char16_t*) pwszClientUnicodeMenuName;
        EMULATOR_CAST(typename Traits::PVOID, UNICODE_STRING*) pusMenuName;
    };

    // The client view of tagCLS that user32's _GetClassData reads (offsets from its 19041 index tables).
    struct USER_CLASS
    {
        uint8_t pad_000[2];
        uint16_t atom;
        uint16_t fnid;
        uint16_t CSF_flags;
        uint32_t style;
        uint32_t cbclsExtra;
        uint64_t lpszClientAnsiMenuName;
        uint64_t lpszClientUnicodeMenuName;
        uint64_t lpfnWndProc;
        uint64_t lpszMenuName;
        uint64_t lpszAnsiClassName;
        uint64_t hIconSm;
        uint64_t hModule;
        uint64_t hbrBackground;
        uint32_t cbwndExtra;
        uint8_t pad_054[0xAC];
    };

    static_assert(offsetof(USER_CLASS, atom) == 0x02);
    static_assert(offsetof(USER_CLASS, fnid) == 0x04);
    static_assert(offsetof(USER_CLASS, CSF_flags) == 0x06);
    static_assert(offsetof(USER_CLASS, style) == 0x08);
    static_assert(offsetof(USER_CLASS, cbclsExtra) == 0x0C);
    static_assert(offsetof(USER_CLASS, lpszClientAnsiMenuName) == 0x10);
    static_assert(offsetof(USER_CLASS, lpszClientUnicodeMenuName) == 0x18);
    static_assert(offsetof(USER_CLASS, lpfnWndProc) == 0x20);
    static_assert(offsetof(USER_CLASS, lpszMenuName) == 0x28);
    static_assert(offsetof(USER_CLASS, lpszAnsiClassName) == 0x30);
    static_assert(offsetof(USER_CLASS, hIconSm) == 0x38);
    static_assert(offsetof(USER_CLASS, hModule) == 0x40);
    static_assert(offsetof(USER_CLASS, hbrBackground) == 0x48);
    static_assert(offsetof(USER_CLASS, cbwndExtra) == 0x50);
    static_assert(sizeof(USER_CLASS) == 0x100);

    // USER_WINDOW::bFlags is byte 2 of tagWND::state, so WNDS_ANSIWINDOWPROC (0x00080000) is bit 3 there.
    constexpr uint8_t USER_WINDOW_ANSI_WINDOW_PROC = 0x08;

    struct USER_WINDOW
    {
        uint64_t hWnd;
        uint64_t ptrBase;
        uint8_t pad_010[2];
        uint8_t bFlags;
        uint8_t pad_013[5];
        uint32_t dwExStyle;
        uint32_t dwStyle;
        uint64_t hInstance;
        uint8_t pad_028[2];
        uint16_t fnid;
        uint8_t pad_02C[4];
        uint64_t spwndParent;
        uint64_t spwndChild;
        uint64_t spwndOwner;
        uint64_t spwndNext;
        uint64_t spwndPrev;
        RECT rcWindow;
        RECT rcClient;
        uint64_t lpfnWndProc;
        uint64_t pcls;
        uint64_t hrgnUpdate;
        uint8_t pad_090[8];
        uint64_t spmenu;
        uint8_t pad_0A0[24];
        uint32_t dwTextLengthBytes;
        uint8_t pad_0BC[4];
        uint64_t strText;
        uint32_t cbWndExtra;
        uint8_t pad_0CC[12];
        uint64_t userData;
        uint64_t pActCtx;
        uint8_t pad_0E8[4];
        uint32_t windowBand;
        uint8_t pad_0F0[8];
        uint32_t wndExtraOffset;
        uint8_t pad_0FC[0x20];
        uint16_t dpi;
        uint16_t dpiOverride;
        uint32_t dpiContext;
        uint8_t pad_124[0x4];
        uint64_t pExtraBytes;
        uint8_t pad_130[16];
        uint64_t wID;
        uint32_t threadId;
        uint32_t processId;
    };

    static_assert(offsetof(USER_WINDOW, dpi) == 0x11C);
    static_assert(offsetof(USER_WINDOW, dpiContext) == 0x120);
    static_assert(offsetof(USER_WINDOW, threadId) == 0x148);
    static_assert(offsetof(USER_WINDOW, processId) == 0x14C);
    static_assert(sizeof(USER_WINDOW) == 0x150);

    struct USER_MENU
    {
        uint64_t hMenu;
        uint64_t ptrBase;
        uint8_t pad_10[0x10];
        uint64_t rgItems;
        uint32_t flags;
        uint32_t cItems;
    };

    static_assert(offsetof(USER_MENU, hMenu) == 0x0);
    static_assert(offsetof(USER_MENU, ptrBase) == 0x8);
    static_assert(offsetof(USER_MENU, rgItems) == 0x20);
    static_assert(offsetof(USER_MENU, flags) == 0x28);
    static_assert(offsetof(USER_MENU, cItems) == 0x2C);

    struct USER_ACCELERATOR_TABLE
    {
        uint8_t padding[0xFF]{};
    };

    struct USER_CURSOR
    {
        uint8_t padding[0xFF]{};
    };

    struct USER_MENU_ITEM
    {
        uint32_t type;
        uint32_t state;
        uint32_t id;
        uint8_t pad_0C[4]{};
        uint64_t submenu;
        uint64_t hbmpChecked;
        uint64_t hbmpUnchecked;
        uint64_t text;
        uint32_t cch;
        uint8_t pad_34[4]{};
        uint64_t data;
        uint8_t pad_40[0x20]{};
        uint64_t hbmpItem;
        uint8_t pad_68[8]{};
    };

    static_assert(offsetof(USER_MENU_ITEM, state) == 0x4);
    static_assert(offsetof(USER_MENU_ITEM, id) == 0x8);
    static_assert(offsetof(USER_MENU_ITEM, submenu) == 0x10);
    static_assert(offsetof(USER_MENU_ITEM, hbmpChecked) == 0x18);
    static_assert(offsetof(USER_MENU_ITEM, hbmpUnchecked) == 0x20);
    static_assert(offsetof(USER_MENU_ITEM, text) == 0x28);
    static_assert(offsetof(USER_MENU_ITEM, cch) == 0x30);
    static_assert(offsetof(USER_MENU_ITEM, data) == 0x38);
    static_assert(offsetof(USER_MENU_ITEM, hbmpItem) == 0x60);
    static_assert(sizeof(USER_MENU_ITEM) == 0x70);

    enum USER_WINDOWCOMPOSITIONATTRIB : uint32_t
    {
        WCA_NCRENDERING_ENABLED = 1,
        WCA_NCRENDERING_POLICY = 2,
        WCA_EXTENDED_FRAME_BOUNDS = 8,
        WCA_CLOAKED = 18,
    };

    struct USER_WINDOWCOMPOSITIONATTRIBDATA
    {
        uint32_t Attrib;
        uint64_t pvData;
        uint64_t cbData;
    };

    static_assert(sizeof(USER_WINDOWCOMPOSITIONATTRIBDATA) == 0x18);

    struct USER_DESKTOPINFO
    {
        uint8_t unknown0[0x8];
        uint64_t spwndDesktop;
        uint8_t unknown10[0x30];
        uint32_t flags;
        uint8_t unknown44[0xFF];
    };

    // Referenced from CLIENTINFO (Win32ClientInfo[12]). user32 reads it directly instead of making a syscall,
    // e.g. GetActiveWindow, GetFocus and GetInputState. 32-bit user32 shares the 64-bit layout.
    struct USER_CLIENTTHREADINFO
    {
        uint32_t flags;
        uint32_t change_bits;
        uint32_t wake_bits;
        uint8_t unknown0c[0x8];
        uint32_t last_message_read;
        uint8_t unknown18[0x8];
        uint64_t focus_window;
        uint64_t active_window;
    };

    static_assert(offsetof(USER_CLIENTTHREADINFO, change_bits) == 0x4);
    static_assert(offsetof(USER_CLIENTTHREADINFO, wake_bits) == 0x8);
    static_assert(offsetof(USER_CLIENTTHREADINFO, last_message_read) == 0x14);
    static_assert(offsetof(USER_CLIENTTHREADINFO, focus_window) == 0x20);
    static_assert(offsetof(USER_CLIENTTHREADINFO, active_window) == 0x28);

    // NOLINTEND(modernize-use-using,cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays,cppcoreguidelines-use-enum-class)
} // namespace sogen
