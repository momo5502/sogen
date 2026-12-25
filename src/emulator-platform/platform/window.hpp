#pragma once

#include "kernel_mapped.hpp"
#include "gdi.hpp"

// NOLINTBEGIN(modernize-use-using,cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays,cppcoreguidelines-use-enum-class)

namespace sogen
{

    using pointer = uint64_t;

#ifndef OS_WINDOWS
    typedef DWORD COLORREF;
    typedef ULONG FLONG;

    typedef struct tagPOINT
    {
        LONG x;
        LONG y;
    } POINT;

    typedef struct _POINTL
    {
        LONG x;
        LONG y;
    } POINTL;

    typedef struct tagSIZE
    {
        LONG cx;
        LONG cy;
    } SIZE;

    struct STYLESTRUCT
    {
        DWORD styleOld;
        DWORD styleNew;
    };
#endif

    using wparam = pointer;
    using lparam = pointer;
    using lresult = pointer;

    typedef struct _LARGE_STRING
    {
        ULONG Length;
        ULONG MaximumLength : 31;
        ULONG bAnsi : 1;
        pointer Buffer;
    } LARGE_STRING;

    using hdc = pointer;
    using hwnd = pointer;
    using hdesk = pointer;
    using hmenu = pointer;
    using hinstance = pointer;
    using hicon = pointer;
    using hcursor = pointer;
    using hbrush = pointer;
    using hbitmap = pointer;

    struct msg
    {
        hwnd window;
        UINT message;
        wparam wParam;
        lparam lParam;
        DWORD time{};
        POINT pt{};
#ifdef _MAC
        DWORD lPrivate{};
#endif
    };

    struct qmsg
    {
        UINT message;
        wparam wParam;
        lparam lParam;
    };

    struct EMU_WNDCLASSEX
    {
        uint32_t cbSize;
        uint32_t style;
        pointer lpfnWndProc;
        int cbClsExtra;
        int cbWndExtra;
        hinstance hInstance;
        hicon hIcon;
        hcursor hCursor;
        hbrush hbrBackground;
        pointer lpszMenuName;
        pointer lpszClassName;
        hicon hIconSm;
    };

    struct EMU_ICONINFO
    {
        BOOL fIcon;
        DWORD xHotspot;
        DWORD yHotspot;
        hbitmap hbmMask;
        hbitmap hbmColor;
    };

    struct EMU_CURSORDATA
    {
        pointer lpName;
        pointer lpModName;
        uint16_t rt;
        uint16_t reserved_12[3];
        DWORD flags;
        int16_t xHotspot;
        int16_t yHotspot;
        hbitmap hbmMask;
        hbitmap hbmColor;
        uint8_t reserved_30[0x20];
        DWORD bpp;
        DWORD cx;
        DWORD cy;
    };

    static_assert(offsetof(EMU_CURSORDATA, rt) == 0x10);
    static_assert(offsetof(EMU_CURSORDATA, flags) == 0x18);
    static_assert(offsetof(EMU_CURSORDATA, xHotspot) == 0x1C);
    static_assert(offsetof(EMU_CURSORDATA, hbmMask) == 0x20);
    static_assert(offsetof(EMU_CURSORDATA, hbmColor) == 0x28);
    static_assert(offsetof(EMU_CURSORDATA, bpp) == 0x50);
    static_assert(offsetof(EMU_CURSORDATA, cy) == 0x58);

    struct EMU_CURSORFIND
    {
        hicon hcur;
        DWORD rt;
        DWORD cx;
        DWORD cy;
        DWORD bpp;
    };

    struct EMU_CURSORINFO
    {
        DWORD cbSize;
        DWORD flags;
        hcursor hCursor;
        POINT ptScreenPos;
    };

    struct EMU_MINMAXINFO
    {
        POINT ptReserved;
        POINT ptMaxSize;
        POINT ptMaxPosition;
        POINT ptMinTrackSize;
        POINT ptMaxTrackSize;
    };

    struct EMU_WINDOWPOS
    {
        pointer hwnd;
        pointer hwndInsertAfter;
        int x;
        int y;
        int cx;
        int cy;
        uint32_t flags;
    };

    struct EMU_WINDOWPOS32
    {
        uint32_t hwnd;
        uint32_t hwndInsertAfter;
        int x;
        int y;
        int cx;
        int cy;
        uint32_t flags;
    };

    struct EMU_CREATESTRUCT
    {
        pointer lpCreateParams;
        hinstance hInstance;
        hmenu hMenu;
        hwnd hwndParent;
        int cy;
        int cx;
        int y;
        int x;
        LONG style;
        pointer lpszName;
        pointer lpszClass;
        DWORD dwExStyle;
    };

    struct EMU_PAINTSTRUCT
    {
        hdc paint_hdc;
        BOOL fErase;
        RECT rcPaint;
        BOOL fRestore;
        BOOL fIncUpdate;
        uint8_t rgbReserved[32];
    };

    struct EMU_NONCLIENTMETRICS
    {
        DWORD cbSize;
        LONG iBorderWidth;
        LONG iScrollWidth;
        LONG iScrollHeight;
        LONG iCaptionWidth;
        LONG iCaptionHeight;
        EMU_LOGFONTW lfCaptionFont;
        LONG iSmCaptionWidth;
        LONG iSmCaptionHeight;
        EMU_LOGFONTW lfSmCaptionFont;
        LONG iMenuWidth;
        LONG iMenuHeight;
        EMU_LOGFONTW lfMenuFont;
        EMU_LOGFONTW lfStatusFont;
        EMU_LOGFONTW lfMessageFont;
        LONG iPaddedBorderWidth;
    };

    static_assert(sizeof(EMU_NONCLIENTMETRICS) == 0x1F8);

    struct EMU_ICONMETRICS
    {
        UINT cbSize;
        LONG iHorzSpacing;
        LONG iVertSpacing;
        LONG iTitleWrap;
        EMU_LOGFONTW lfFont;
    };

    static_assert(sizeof(EMU_ICONMETRICS) == 0x6C);

    struct EMU_ANIMATIONINFO
    {
        UINT cbSize;
        LONG iMinAnimate;
    };

    static_assert(sizeof(EMU_ANIMATIONINFO) == 8);

    struct EMU_HIGHCONTRAST
    {
        UINT cbSize;
        DWORD dwFlags;
        pointer lpszDefaultScheme;
    };

    static_assert(sizeof(EMU_HIGHCONTRAST) == 16);

    struct EMU_FILTERKEYS
    {
        UINT cbSize;
        DWORD dwFlags;
        DWORD iWaitMSec;
        DWORD iDelayMSec;
        DWORD iRepeatMSec;
        DWORD iBounceMSec;
    };

    static_assert(sizeof(EMU_FILTERKEYS) == 24);

    struct EMU_TOGGLEKEYS
    {
        UINT cbSize;
        DWORD dwFlags;
    };

    static_assert(sizeof(EMU_TOGGLEKEYS) == 8);

    struct EMU_STICKYKEYS
    {
        UINT cbSize;
        DWORD dwFlags;
    };

    static_assert(sizeof(EMU_STICKYKEYS) == 8);

    struct EMU_MOUSEKEYS
    {
        UINT cbSize;
        DWORD dwFlags;
        DWORD iMaxSpeed;
        DWORD iTimeToMaxSpeed;
        DWORD iCtrlSpeed;
        DWORD dwReserved1;
        DWORD dwReserved2;
    };

    static_assert(sizeof(EMU_MOUSEKEYS) == 28);

    struct EMU_ACCESSTIMEOUT
    {
        UINT cbSize;
        DWORD dwFlags;
        DWORD iTimeOutMSec;
    };

    static_assert(sizeof(EMU_ACCESSTIMEOUT) == 12);

    struct EMU_SOUNDSENTRY
    {
        UINT cbSize;
        DWORD dwFlags;
        DWORD iFSTextEffect;
        DWORD iFSTextEffectMSec;
        DWORD iFSTextEffectColorBits;
        DWORD iFSGrafEffect;
        DWORD iFSGrafEffectMSec;
        DWORD iFSGrafEffectColor;
        DWORD iWindowsEffect;
        DWORD iWindowsEffectMSec;
        pointer lpszWindowsEffectDLL;
        DWORD iWindowsEffectOrdinal;
    };

    static_assert(sizeof(EMU_SOUNDSENTRY) == 56);

    struct EMU_AUDIODESCRIPTION
    {
        UINT cbSize;
        BOOL Enabled;
        DWORD Locale;
    };

    static_assert(sizeof(EMU_AUDIODESCRIPTION) == 12);

    struct EMU_MENUITEMINFO
    {
        UINT cbSize;
        UINT fMask;
        UINT fType;
        UINT fState;
        UINT wID;
        hmenu hSubMenu;
        hbitmap hbmpChecked;
        hbitmap hbmpUnchecked;
        uint64_t dwItemData;
        uint64_t dwTypeData;
        UINT cch;
        hbitmap hbmpItem;
    };

    struct EMU_WINDOWPLACEMENT
    {
        DWORD length;
        DWORD flags;
        DWORD showCmd;
        POINT ptMinPosition;
        POINT ptMaxPosition;
        RECT rcNormalPosition;
    };

    struct EMU_TITLEBARINFO
    {
        DWORD cbSize;
        RECT rcTitleBar;
        DWORD rgstate[6];
    };

#define EMU_HWND_MESSAGE ((hwnd) - 3)

#define SWP_NOCLIENTSIZE 0x0800
#define SWP_NOCLIENTMOVE 0x1000

#ifndef OS_WINDOWS
#define MAXINTATOM                  0xC000

#define CS_PARENTDC                 0x0080

#define WS_OVERLAPPED               0x00000000L
#define WS_POPUP                    0x80000000L
#define WS_CHILD                    0x40000000L
#define WS_VISIBLE                  0x10000000L
#define WS_MINIMIZE                 0x20000000L
#define WS_DISABLED                 0x08000000L
#define WS_CLIPSIBLINGS             0x04000000L
#define WS_CLIPCHILDREN             0x02000000L
#define WS_MAXIMIZE                 0x01000000L
#define WS_CAPTION                  0x00C00000L
#define WS_VSCROLL                  0x00200000L
#define WS_HSCROLL                  0x00100000L
#define WS_BORDER                   0x00800000L
#define WS_DLGFRAME                 0x00400000L
#define WS_SYSMENU                  0x00080000L
#define WS_THICKFRAME               0x00040000L
#define WS_MINIMIZEBOX              0x00020000L
#define WS_MAXIMIZEBOX              0x00010000L

#define WS_EX_DLGMODALFRAME         0x00000001L
#define WS_EX_NOPARENTNOTIFY        0x00000004L
#define WS_EX_TRANSPARENT           0x00000020L
#define WS_EX_TOOLWINDOW            0x00000080L
#define WS_EX_WINDOWEDGE            0x00000100L
#define WS_EX_STATICEDGE            0x00020000L
#define WS_EX_CONTEXTHELP           0x00000400L
#define WS_EX_LAYERED               0x00080000L
#define WS_EX_CLIENTEDGE            0x00000200L
#define WS_EX_NOACTIVATE            0x08000000L

#define SIZE_RESTORED               0
#define SIZE_MAXIMIZED              2

#define SWP_NOSIZE                  0x0001
#define SWP_NOMOVE                  0x0002
#define SWP_NOZORDER                0x0004
#define SWP_NOREDRAW                0x0008
#define SWP_NOACTIVATE              0x0010
#define SWP_FRAMECHANGED            0x0020
#define SWP_SHOWWINDOW              0x0040
#define SWP_HIDEWINDOW              0x0080
#define SWP_NOSENDCHANGING          0x0400

#define SW_HIDE                     0
#define SW_SHOWNORMAL               1
#define SW_SHOWMINIMIZED            2
#define SW_SHOWMAXIMIZED            3
#define SW_SHOWNOACTIVATE           4
#define SW_SHOW                     5
#define SW_MINIMIZE                 6
#define SW_SHOWMINNOACTIVE          7
#define SW_SHOWNA                   8
#define SW_RESTORE                  9
#define SW_SHOWDEFAULT              10
#define SW_FORCEMINIMIZE            11

#define CS_SAVEBITS                 0x0800

#define WM_CREATE                   0x0001
#define WM_DESTROY                  0x0002
#define WM_MOVE                     0x0003
#define WM_SIZE                     0x0005
#define WM_ACTIVATE                 0x0006
#define WM_ACTIVATEAPP              0x001C
#define WM_SETFOCUS                 0x0007
#define WM_KILLFOCUS                0x0008
#define WM_QUIT                     0x0012
#define WM_SHOWWINDOW               0x0018
#define WM_SETTEXT                  0x000C
#define WM_GETTEXT                  0x000D
#define WM_GETTEXTLENGTH            0x000E
#define WM_PAINT                    0x000F
#define WM_CLOSE                    0x0010
#define WM_ERASEBKGND               0x0014
#define WM_NCHITTEST                0x0084
#define WM_CHILDACTIVATE            0x0022
#define WM_GETMINMAXINFO            0x0024
#define WM_ICONERASEBKGND           0x0027
#define WM_KEYDOWN                  0x0100
#define WM_KEYUP                    0x0101
#define WM_CHAR                     0x0102
#define WM_DEADCHAR                 0x0103
#define WM_SYSKEYDOWN               0x0104
#define WM_SYSKEYUP                 0x0105
#define WM_SYSCHAR                  0x0106
#define WM_SYSDEADCHAR              0x0107
#define WM_UNICHAR                  0x0109
#define WM_MOUSEMOVE                0x0200
#define WM_PARENTNOTIFY             0x0210
#define WM_LBUTTONDOWN              0x0201
#define WM_LBUTTONUP                0x0202
#define WM_LBUTTONDBLCLK            0x0203
#define WM_RBUTTONDOWN              0x0204
#define WM_RBUTTONUP                0x0205
#define WM_RBUTTONDBLCLK            0x0206
#define WM_MBUTTONDOWN              0x0207
#define WM_MBUTTONUP                0x0208
#define WM_MBUTTONDBLCLK            0x0209
#define WM_MOUSEWHEEL               0x020A
#define WM_XBUTTONDOWN              0x020B
#define WM_XBUTTONUP                0x020C
#define WM_XBUTTONDBLCLK            0x020D
#define WM_MOUSEHWHEEL              0x020E
#define WM_COMMAND                  0x0111
#define WM_SYSCOMMAND               0x0112
#define WM_CAPTURECHANGED           0x0215
#define WM_ENTERSIZEMOVE            0x0231
#define WM_EXITSIZEMOVE             0x0232
#define WM_TIMER                    0x0113
#define WM_RENDERFORMAT             0x0305
#define WM_RENDERALLFORMATS         0x0306
#define WM_DESTROYCLIPBOARD         0x0307
#define WM_DRAWCLIPBOARD            0x0308
#define WM_HOTKEY                   0x0312
#define WM_CLIPBOARDUPDATE          0x031D
#define WM_DWMNCRENDERINGCHANGED    0x031F
#define WM_WINDOWPOSCHANGING        0x0046
#define WM_WINDOWPOSCHANGED         0x0047
#define WM_STYLECHANGING            0x007C
#define WM_STYLECHANGED             0x007D
#define WM_NCCREATE                 0x0081
#define WM_NCDESTROY                0x0082
#define WM_NCCALCSIZE               0x0083
#define WM_NCPAINT                  0x0085
#define WM_NCACTIVATE               0x0086
#define WM_NCMOUSEMOVE              0x00A0
#define WM_NCLBUTTONDOWN            0x00A1
#define WM_NCLBUTTONUP              0x00A2
#define WM_NCLBUTTONDBLCLK          0x00A3
#define WM_NCRBUTTONDOWN            0x00A4
#define WM_NCRBUTTONUP              0x00A5
#define WM_NCRBUTTONDBLCLK          0x00A6
#define WM_NCMBUTTONDOWN            0x00A7
#define WM_NCMBUTTONUP              0x00A8
#define WM_NCMBUTTONDBLCLK          0x00A9
#define WM_NCXBUTTONDOWN            0x00AB
#define WM_NCXBUTTONUP              0x00AC
#define WM_NCXBUTTONDBLCLK          0x00AD
#define WM_INPUT_DEVICE_CHANGE      0x00FE
#define WM_INPUT                    0x00FF

#define HTTRANSPARENT               (-1)
#define HTCLIENT                    1
#define HTCAPTION                   2
#define SC_MOVE                     0xF010

#define RID_INPUT                   0x10000003
#define RID_HEADER                  0x10000005

#define RIM_TYPEMOUSE               0
#define RIM_TYPEKEYBOARD            1
#define RIM_TYPEHID                 2

#define RIM_INPUT                   0
#define RIM_INPUTSINK               1

#define RI_KEY_MAKE                 0x0000
#define RI_KEY_BREAK                0x0001
#define RI_KEY_E0                   0x0002
#define RI_KEY_E1                   0x0004

#define RIDEV_REMOVE                0x00000001
#define RIDEV_EXCLUDE               0x00000010
#define RIDEV_EXMODEMASK            0x000000F0
#define RIDEV_INPUTSINK             0x00000100

#define MOUSE_MOVE_RELATIVE         0x0000
#define MOUSE_MOVE_ABSOLUTE         0x0001

#define RI_MOUSE_LEFT_BUTTON_DOWN   0x0001
#define RI_MOUSE_LEFT_BUTTON_UP     0x0002
#define RI_MOUSE_RIGHT_BUTTON_DOWN  0x0004
#define RI_MOUSE_RIGHT_BUTTON_UP    0x0008
#define RI_MOUSE_MIDDLE_BUTTON_DOWN 0x0010
#define RI_MOUSE_MIDDLE_BUTTON_UP   0x0020
#define RI_MOUSE_BUTTON_4_DOWN      0x0040
#define RI_MOUSE_BUTTON_4_UP        0x0080
#define RI_MOUSE_BUTTON_5_DOWN      0x0100
#define RI_MOUSE_BUTTON_5_UP        0x0200
#define RI_MOUSE_WHEEL              0x0400
#define RI_MOUSE_HWHEEL             0x0800

#define WA_INACTIVE                 0
#define WA_ACTIVE                   1
#define WA_CLICKACTIVE              2

#define BN_CLICKED                  0

#define MK_LBUTTON                  0x0001
#define MK_RBUTTON                  0x0002
#define MK_SHIFT                    0x0004
#define MK_CONTROL                  0x0008
#define MK_MBUTTON                  0x0010
#define MK_XBUTTON1                 0x0020
#define MK_XBUTTON2                 0x0040

#define XBUTTON1                    0x0001
#define XBUTTON2                    0x0002

#define WHEEL_DELTA                 120

#define VK_LBUTTON                  0x01
#define VK_RBUTTON                  0x02
#define VK_MBUTTON                  0x04
#define VK_XBUTTON1                 0x05
#define VK_XBUTTON2                 0x06

#define VK_ESCAPE                   0x1B
#define VK_RETURN                   0x0D
#define VK_BACK                     0x08
#define VK_TAB                      0x09
#define VK_SHIFT                    0x10
#define VK_CONTROL                  0x11
#define VK_MENU                     0x12
#define VK_PAUSE                    0x13
#define VK_CAPITAL                  0x14
#define VK_SPACE                    0x20
#define VK_PRIOR                    0x21
#define VK_NEXT                     0x22
#define VK_END                      0x23
#define VK_HOME                     0x24
#define VK_LEFT                     0x25
#define VK_UP                       0x26
#define VK_RIGHT                    0x27
#define VK_DOWN                     0x28
#define VK_INSERT                   0x2D
#define VK_DELETE                   0x2E
#define VK_LWIN                     0x5B
#define VK_RWIN                     0x5C
#define VK_APPS                     0x5D
#define VK_NUMPAD0                  0x60
#define VK_NUMPAD1                  0x61
#define VK_NUMPAD2                  0x62
#define VK_NUMPAD3                  0x63
#define VK_NUMPAD4                  0x64
#define VK_NUMPAD5                  0x65
#define VK_NUMPAD6                  0x66
#define VK_NUMPAD7                  0x67
#define VK_NUMPAD8                  0x68
#define VK_NUMPAD9                  0x69
#define VK_MULTIPLY                 0x6A
#define VK_ADD                      0x6B
#define VK_SEPARATOR                0x6C
#define VK_SUBTRACT                 0x6D
#define VK_DECIMAL                  0x6E
#define VK_DIVIDE                   0x6F
#define VK_F1                       0x70
#define VK_F2                       0x71
#define VK_F3                       0x72
#define VK_F4                       0x73
#define VK_F5                       0x74
#define VK_F6                       0x75
#define VK_F7                       0x76
#define VK_F8                       0x77
#define VK_F9                       0x78
#define VK_F10                      0x79
#define VK_F11                      0x7A
#define VK_F12                      0x7B
#define VK_NUMLOCK                  0x90
#define VK_SCROLL                   0x91
#define VK_LSHIFT                   0xA0
#define VK_RSHIFT                   0xA1
#define VK_LCONTROL                 0xA2
#define VK_RCONTROL                 0xA3
#define VK_LMENU                    0xA4
#define VK_RMENU                    0xA5
#define VK_OEM_1                    0xBA
#define VK_OEM_PLUS                 0xBB
#define VK_OEM_COMMA                0xBC
#define VK_OEM_MINUS                0xBD
#define VK_OEM_PERIOD               0xBE
#define VK_OEM_2                    0xBF
#define VK_OEM_3                    0xC0
#define VK_OEM_4                    0xDB
#define VK_OEM_5                    0xDC
#define VK_OEM_6                    0xDD
#define VK_OEM_7                    0xDE
#define VK_OEM_102                  0xE2
#define VK_PACKET                   0xE7

#define IDOK                        1
#define IDCANCEL                    2
#define IDABORT                     3
#define IDRETRY                     4
#define IDIGNORE                    5
#define IDYES                       6
#define IDNO                        7

#define PM_NOREMOVE                 0x0000
#define PM_REMOVE                   0x0001
#define PM_NOYIELD                  0x0002

#define QS_KEY                      0x0001
#define QS_MOUSEMOVE                0x0002
#define QS_MOUSEBUTTON              0x0004
#define QS_POSTMESSAGE              0x0008
#define QS_TIMER                    0x0010
#define QS_PAINT                    0x0020
#define QS_SENDMESSAGE              0x0040
#define QS_HOTKEY                   0x0080
#define QS_ALLPOSTMESSAGE           0x0100
#define QS_RAWINPUT                 0x0400
#define QS_TOUCH                    0x0800
#define QS_POINTER                  0x1000
#define QS_MOUSE                    (QS_MOUSEMOVE | QS_MOUSEBUTTON)
#define QS_INPUT                    (QS_MOUSE | QS_KEY | QS_RAWINPUT | QS_TOUCH | QS_POINTER)
#define QS_ALLEVENTS                (QS_INPUT | QS_POSTMESSAGE | QS_TIMER | QS_PAINT | QS_HOTKEY)
#define QS_ALLINPUT                 (QS_INPUT | QS_POSTMESSAGE | QS_TIMER | QS_PAINT | QS_HOTKEY | QS_SENDMESSAGE)

#define RDW_INVALIDATE              0x0001
#define RDW_INTERNALPAINT           0x0002
#define RDW_ERASE                   0x0004
#define RDW_VALIDATE                0x0008
#define RDW_NOINTERNALPAINT         0x0010
#define RDW_NOERASE                 0x0020
#define RDW_NOCHILDREN              0x0040
#define RDW_ALLCHILDREN             0x0080
#define RDW_UPDATENOW               0x0100
#define RDW_ERASENOW                0x0200

#define ETO_OPAQUE                  0x0002
#define ETO_CLIPPED                 0x0004

#define GWLP_WNDPROC                (-4)
#define GWLP_HINSTANCE              (-6)
#define GWLP_HWNDPARENT             (-8)
#define GWL_STYLE                   (-16)
#define GWL_EXSTYLE                 (-20)
#define GWLP_USERDATA               (-21)
#define GWLP_ID                     (-12)

#define MIIM_STATE                  0x0001
#define MIIM_ID                     0x0002
#define MIIM_SUBMENU                0x0004
#define MIIM_CHECKMARKS             0x0008
#define MIIM_TYPE                   0x0010
#define MIIM_DATA                   0x0020
#define MIIM_STRING                 0x0040
#define MIIM_BITMAP                 0x0080
#define MIIM_FTYPE                  0x0100

#define MF_INSERT                   0x0000
#define MF_CHANGE                   0x0080
#define MF_APPEND                   0x0100
#define MF_DELETE                   0x0200
#define MF_REMOVE                   0x1000

#define MF_BYCOMMAND                0x0000
#define MF_BYPOSITION               0x0400

#define MF_UNCHECKED                0x00000000L
#define MF_CHECKED                  0x00000008L
#define MF_ENABLED                  0x00000000L
#define MF_GRAYED                   0x00000001L
#define MF_DISABLED                 0x00000002L
#endif

#define WM_UAHDESTROYWINDOW 0x0090
#define WM_SYSTIMER         0x0118

    struct EMU_DISPLAY_DEVICEW
    {
        DWORD cb;
        char16_t DeviceName[32];
        char16_t DeviceString[128];
        DWORD StateFlags;
        char16_t DeviceID[128];
        char16_t DeviceKey[128];
    };

#ifndef ENUM_CURRENT_SETTINGS
#define ENUM_CURRENT_SETTINGS ((DWORD) - 1)
#endif

#ifndef ENUM_REGISTRY_SETTINGS
#define ENUM_REGISTRY_SETTINGS ((DWORD) - 2)
#endif

    struct EMU_DEVMODEW
    {
        char16_t dmDeviceName[32];
        WORD dmSpecVersion;
        WORD dmDriverVersion;
        WORD dmSize;
        WORD dmDriverExtra;
        DWORD dmFields;

        union
        {
            struct
            {
                int16_t dmOrientation;
                int16_t dmPaperSize;
                int16_t dmPaperLength;
                int16_t dmPaperWidth;
                int16_t dmScale;
                int16_t dmCopies;
                int16_t dmDefaultSource;
                int16_t dmPrintQuality;
            } s;

            POINT dmPosition;

            struct
            {
                POINT dmPosition;
                DWORD dmDisplayOrientation;
                DWORD dmDisplayFixedOutput;
            } s2;
        } u;

        int16_t dmColor;
        int16_t dmDuplex;
        int16_t dmYResolution;
        int16_t dmTTOption;
        int16_t dmCollate;
        char16_t dmFormName[32];
        WORD dmLogPixels;
        DWORD dmBitsPerPel;
        DWORD dmPelsWidth;
        DWORD dmPelsHeight;

        union
        {
            DWORD dmDisplayFlags;
            DWORD dmNup;
        } u2;

        DWORD dmDisplayFrequency;
        DWORD dmICMMethod;
        DWORD dmICMIntent;
        DWORD dmMediaType;
        DWORD dmDitherType;
        DWORD dmReserved1;
        DWORD dmReserved2;
        DWORD dmPanningWidth;
        DWORD dmPanningHeight;
    };

    static_assert(offsetof(EMU_DEVMODEW, dmFields) == 0x48);
    static_assert(offsetof(EMU_DEVMODEW, dmBitsPerPel) == 0xA8);
    static_assert(offsetof(EMU_DEVMODEW, dmPelsWidth) == 0xAC);
    static_assert(offsetof(EMU_DEVMODEW, dmPelsHeight) == 0xB0);
    static_assert(offsetof(EMU_DEVMODEW, dmDisplayFrequency) == 0xB8);

#ifndef OS_WINDOWS
    struct RECTL
    {
        LONG left;
        LONG top;
        LONG right;
        LONG bottom;
    };

    struct DISPLAYCONFIG_PATH_SOURCE_INFO
    {
        LUID adapterId;
        UINT32 id;

        union
        {
            UINT32 modeInfoIdx;

            struct
            {
                UINT32 cloneGroupId : 16;
                UINT32 sourceModeInfoIdx : 16;
            } s;
        } u;

        UINT32 statusFlags;
    };

    struct DISPLAYCONFIG_RATIONAL
    {
        UINT32 Numerator;
        UINT32 Denominator;
    };

    struct DISPLAYCONFIG_2DREGION
    {
        UINT32 cx;
        UINT32 cy;
    };

    struct DISPLAYCONFIG_DESKTOP_IMAGE_INFO
    {
        POINTL PathSourceSize;
        RECTL DesktopImageRegion;
        RECTL DesktopImageClip;
    };
#endif

    struct EMU_DISPLAYCONFIG_PATH_TARGET_INFO
    {
        LUID adapterId;
        UINT32 id;

        union
        {
            UINT32 modeInfoIdx;

            struct
            {
                UINT32 desktopModeInfoIdx : 16;
                UINT32 targetModeInfoIdx : 16;
            } s;
        } u;

        EMULATOR_CAST(uint32_t, DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY) outputTechnology;
        EMULATOR_CAST(uint32_t, DISPLAYCONFIG_ROTATION) rotation;
        EMULATOR_CAST(uint32_t, DISPLAYCONFIG_SCALING) scaling;
        DISPLAYCONFIG_RATIONAL refreshRate;
        EMULATOR_CAST(uint32_t, DISPLAYCONFIG_SCANLINE_ORDERING) scanLineOrdering;
        BOOL targetAvailable;
        UINT32 statusFlags;
    };

    struct EMU_DISPLAYCONFIG_PATH_INFO
    {
        DISPLAYCONFIG_PATH_SOURCE_INFO sourceInfo;
        EMU_DISPLAYCONFIG_PATH_TARGET_INFO targetInfo;
        UINT32 flags;
    };

    struct EMU_DISPLAYCONFIG_VIDEO_SIGNAL_INFO
    {
        UINT64 pixelRate;
        DISPLAYCONFIG_RATIONAL hSyncFreq;
        DISPLAYCONFIG_RATIONAL vSyncFreq;
        DISPLAYCONFIG_2DREGION activeSize;
        DISPLAYCONFIG_2DREGION totalSize;

        union
        {
            struct
            {
                UINT32 videoStandard : 16;
                UINT32 vSyncFreqDivider : 6;
                UINT32 reserved : 10;
            } AdditionalSignalInfo;

            UINT32 videoStandard;
        } u;

        uint32_t scanLineOrdering;
    };

    struct EMU_DISPLAYCONFIG_TARGET_MODE
    {
        EMU_DISPLAYCONFIG_VIDEO_SIGNAL_INFO targetVideoSignalInfo;
    };

    struct EMU_DISPLAYCONFIG_SOURCE_MODE
    {
        UINT32 width;
        UINT32 height;
        uint32_t pixelFormat;
        POINTL position;
    };

    struct EMU_DISPLAYCONFIG_MODE_INFO
    {
        uint32_t infoType;
        UINT32 id;
        LUID adapterId;

        union
        {
            EMU_DISPLAYCONFIG_TARGET_MODE targetMode;
            EMU_DISPLAYCONFIG_SOURCE_MODE sourceMode;
            DISPLAYCONFIG_DESKTOP_IMAGE_INFO desktopImageInfo;
        } u;
    };

    enum class EMU_DISPLAYCONFIG_DEVICE_INFO_TYPE : UINT32
    {
        GET_SOURCE_NAME = 1,
        GET_TARGET_NAME = 2,
        GET_TARGET_PREFERRED_MODE = 3,
        GET_ADAPTER_NAME = 4,
        SET_TARGET_PERSISTENCE = 5,
        GET_TARGET_BASE_TYPE = 6,
        GET_SUPPORT_VIRTUAL_RESOLUTION = 7,
        SET_SUPPORT_VIRTUAL_RESOLUTION = 8,
        GET_ADVANCED_COLOR_INFO = 9,
        SET_ADVANCED_COLOR_STATE = 10,
        GET_SDR_WHITE_LEVEL = 11,
        GET_MONITOR_SPECIALIZATION = 12,
        SET_MONITOR_SPECIALIZATION = 13,
        SET_RESERVED1 = 14,
        GET_ADVANCED_COLOR_INFO_2 = 15,
        SET_HDR_STATE = 16,
        SET_WCG_STATE = 17,

        GET_DISPLAY_INFO = static_cast<uint32_t>(-2),
        GET_SOURCE_FROM_HASH = static_cast<uint32_t>(-14),
        GET_DISPLAY_INFO_EX = static_cast<uint32_t>(-21),
    };

    struct EMU_DISPLAYCONFIG_DEVICE_INFO_HEADER
    {
        EMU_DISPLAYCONFIG_DEVICE_INFO_TYPE type;
        UINT32 size;
        LUID adapterId;
        UINT32 id;
    };

    struct EMU_DISPLAYCONFIG_SOURCE_DEVICE_NAME
    {
        EMU_DISPLAYCONFIG_DEVICE_INFO_HEADER header;
        char16_t viewGdiDeviceName[32];
    };

    struct EMU_DISPLAYCONFIG_TARGET_DEVICE_NAME
    {
        EMU_DISPLAYCONFIG_DEVICE_INFO_HEADER header;
        EMULATOR_CAST(uint32_t, DISPLAYCONFIG_TARGET_DEVICE_NAME_FLAGS) flags;
        EMULATOR_CAST(uint32_t, DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY) outputTechnology;
        UINT16 edidManufactureId;
        UINT16 edidProductCodeId;
        UINT32 connectorInstance;
        char16_t monitorFriendlyDeviceName[64];
        char16_t monitorDevicePath[128];
    };

    struct EMU_DISPLAYCONFIG_ADAPTER_NAME
    {
        EMU_DISPLAYCONFIG_DEVICE_INFO_HEADER header;
        char16_t adapterDevicePath[128];
    };

    struct EMU_DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO
    {
        EMU_DISPLAYCONFIG_DEVICE_INFO_HEADER header;

        union
        {
            struct
            {
                UINT32 advancedColorSupported : 1;     // A type of advanced color is supported
                UINT32 advancedColorEnabled : 1;       // A type of advanced color is enabled
                UINT32 wideColorEnforced : 1;          // Wide color gamut is enabled
                UINT32 advancedColorForceDisabled : 1; // Advanced color is force disabled due to system/OS policy
                UINT32 reserved : 28;
            } s;

            UINT32 value;
        } u;

        EMULATOR_CAST(uint32_t, DISPLAYCONFIG_COLOR_ENCODING) colorEncoding;
        UINT32 bitsPerColorChannel;
    };

    struct EMU_DISPLAYCONFIG_GET_SOURCE_FROM_HASH
    {
        UINT32 type;
        UINT32 size;
        LUID adapterId;
        UINT32 sourceId;
        UINT32 hash;
        UINT32 reserved[4];
    };

    struct EMU_DISPLAY_INFO_DEVICE_BLOCK
    {
        UINT32 Valid;
        UINT32 VendorID;
        UINT32 DeviceID;
        UINT32 SubSystemVendorID;
        UINT32 SubSystemID;
        UINT32 RevisionID;
        UINT32 WddmVersion;
        char16_t AdapterDesc[128];
        char16_t AdapterDevicePath[260];
    };

    struct EMU_GET_DISPLAY_INFO
    {
        UINT32 type;
        UINT32 size;
        LUID adapterId;
        UINT32 id;
        EMU_DISPLAY_INFO_DEVICE_BLOCK DisplayAdapter;
        UINT8 padding_0338[0x340 - 0x338];
        EMU_DISPLAY_INFO_DEVICE_BLOCK RenderAdapter;
        UINT8 padding_0664[2056 - 0x664];
    };

    static_assert(sizeof(EMU_DISPLAY_INFO_DEVICE_BLOCK) == 0x324);
    static_assert(sizeof(EMU_GET_DISPLAY_INFO) == 2056);
    static_assert(offsetof(EMU_GET_DISPLAY_INFO, adapterId) == 8);
    static_assert(offsetof(EMU_GET_DISPLAY_INFO, id) == 16);
    static_assert(offsetof(EMU_GET_DISPLAY_INFO, DisplayAdapter) == 0x14);
    static_assert(offsetof(EMU_GET_DISPLAY_INFO, RenderAdapter) == 0x340);

    struct EMU_GET_DISPLAY_INFO_EX
    {
        UINT32 type;
        UINT32 size;
        LUID adapterId;
        UINT32 sourceId;

        EMU_DISPLAY_INFO_DEVICE_BLOCK DisplayAdapter;
        uint8_t padding_0338[0x340 - 0x338];
        EMU_DISPLAY_INFO_DEVICE_BLOCK RenderAdapter;
        uint8_t padding_0664[1644 - 0x664];

        INT32 DisplayLeft;
        INT32 DisplayTop;
        INT32 DisplayWidth;
        INT32 DisplayHeight;
        char16_t DeviceName[32];

        uint8_t padding_06BC[2024 - 1724];

        UINT32 FailurePoint;

        uint8_t padding_07EC[2044 - 2028];

        UINT32 ReservedQwordLow;
        UINT32 ReservedQwordHigh;

        uint8_t padding_0804[2056 - 2052];
    };

    static_assert(sizeof(EMU_GET_DISPLAY_INFO_EX) == 2056);
    static_assert(offsetof(EMU_GET_DISPLAY_INFO_EX, adapterId) == 8);
    static_assert(offsetof(EMU_GET_DISPLAY_INFO_EX, sourceId) == 16);
    static_assert(offsetof(EMU_GET_DISPLAY_INFO_EX, DisplayAdapter) == 20);
    static_assert(offsetof(EMU_GET_DISPLAY_INFO_EX, RenderAdapter) == 832);
    static_assert(offsetof(EMU_GET_DISPLAY_INFO_EX, DisplayLeft) == 1644);
    static_assert(offsetof(EMU_GET_DISPLAY_INFO_EX, DeviceName) == 1660);
    static_assert(offsetof(EMU_GET_DISPLAY_INFO_EX, FailurePoint) == 2024);
    static_assert(offsetof(EMU_GET_DISPLAY_INFO_EX, ReservedQwordLow) == 2044);

    // NOLINTEND(modernize-use-using,cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays,cppcoreguidelines-use-enum-class)
} // namespace sogen
