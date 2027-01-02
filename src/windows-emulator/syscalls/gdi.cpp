#include "../std_include.hpp"
#include "../debug_font.hpp"
#include "../emulated_display_adapter.hpp"
#include "../emulator_utils.hpp"
#include "../gdi_clip.hpp"
#include "../gdi_charset.hpp"
#include "../gdi_font_signature.hpp"
#include "../gdi_text.hpp"
#include "../gdi_mapping.hpp"
#include "../syscall_utils.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <utils/buffer_accessor.hpp>
#include <utils/finally.hpp>

// #define ENABLE_DXGK_LOGGING

namespace sogen
{

    namespace gdi
    {
        const window* resolve_surface_root(const process_context& proc, const window& target, POINT& origin)
        {
            origin = {};
            const auto* win = &target;
            for (size_t depth = 0; win && depth < proc.windows.size(); ++depth)
            {
                if (proc.is_surface_root(*win))
                {
                    return win->host_surface_window ? win : nullptr;
                }

                origin.x += win->client_x();
                origin.y += win->client_y();
                win = proc.windows.get(win->parent_handle);
            }
            return nullptr;
        }

        namespace
        {
            // Visits the children front to back: the guest's child list runs from the top of the Z order down.
            template <typename Visitor>
            void for_each_child_in_z_order(windows_emulator& emu, const window& parent, Visitor&& visit)
            {
                uint64_t next = 0;
                parent.guest.access([&](const USER_WINDOW& guest_parent) { next = guest_parent.spwndChild; });
                for (size_t guard = 0; next != 0 && guard < emu.process.windows.size(); ++guard)
                {
                    USER_WINDOW guest_child{};
                    emu.memory.read_memory(next, &guest_child, sizeof(guest_child));
                    next = guest_child.spwndNext;
                    const auto* child = emu.process.windows.get(guest_child.hWnd);
                    if (child && !visit(*child))
                    {
                        return;
                    }
                }
            }

            RECT window_rect_in_parent(const window& win, const POINT parent_client_origin)
            {
                return {.left = parent_client_origin.x + win.x,
                        .top = parent_client_origin.y + win.y,
                        .right = parent_client_origin.x + win.x + win.width,
                        .bottom = parent_client_origin.y + win.y + win.height};
            }

            void subtract_siblings_in_front(windows_emulator& emu, clip_region& visible, const window& win, const window& parent,
                                            const POINT parent_client_origin)
            {
                for_each_child_in_z_order(emu, parent, [&](const window& sibling) {
                    if (&sibling == &win)
                    {
                        return false;
                    }
                    if ((sibling.style & WS_VISIBLE) != 0)
                    {
                        visible.subtract(window_rect_in_parent(sibling, parent_client_origin));
                    }
                    return true;
                });
            }
        }

        clip_region window_clip(windows_emulator& emu, const window& target, POINT origin, const window_clip_mode mode)
        {
            const auto& proc = emu.process;
            auto visible = clip_region{RECT{
                .left = origin.x, .top = origin.y, .right = origin.x + target.client_width(), .bottom = origin.y + target.client_height()}};
            if ((target.style & WS_CLIPCHILDREN) != 0)
            {
                for_each_child_in_z_order(emu, target, [&](const window& child) {
                    if ((child.style & WS_VISIBLE) != 0)
                    {
                        visible.subtract(window_rect_in_parent(child, origin));
                    }
                    return true;
                });
            }

            const auto* win = &target;
            while (!visible.rects().empty())
            {
                if (mode == window_clip_mode::child_present && (win->style & WS_VISIBLE) == 0)
                {
                    return {};
                }
                if (proc.is_surface_root(*win))
                {
                    break;
                }

                const auto* parent = proc.windows.get(win->parent_handle);
                origin.x -= win->client_x();
                origin.y -= win->client_y();
                visible.intersect({.left = origin.x,
                                   .top = origin.y,
                                   .right = origin.x + parent->client_width(),
                                   .bottom = origin.y + parent->client_height()});
                if (mode == window_clip_mode::child_present || (win->style & WS_CLIPSIBLINGS) != 0)
                {
                    subtract_siblings_in_front(emu, visible, *win, *parent, origin);
                }
                win = parent;
            }
            return visible;
        }
    }

    namespace syscalls
    {

        NTSTATUS handle_NtWaitForSingleObject(const syscall_context& c, handle h, BOOLEAN alertable,
                                              emulator_object<LARGE_INTEGER> timeout);
        uint32_t handle_NtGdiDeleteObjectApp(const syscall_context& c, uint32_t handle_value);

        namespace
        {
            constexpr uint8_t k_gdi_dc_type = 0x01;
            constexpr uint8_t k_gdi_region_type = 0x04;
            constexpr uint8_t k_gdi_bitmap_type = 0x05;
            constexpr uint8_t k_gdi_palette_type = 0x08;
            constexpr uint8_t k_gdi_font_type = 0x0A;
            constexpr uint8_t k_gdi_brush_type = 0x10;
            constexpr uint8_t k_gdi_pen_type = 0x30;
            constexpr int32_t k_gdi_dc_object_bitmap = 0x50000;
            constexpr int32_t k_gdi_dc_object_font = 0xA0000;
            constexpr int32_t k_gdi_dc_object_brush = 0x100000;
            constexpr int32_t k_gdi_dc_object_pen = 0x300000;

            constexpr uint32_t k_gdi_dc_attr_charset_offset = 0x04;
            constexpr uint32_t k_gdi_dc_attr_dirty_offset = 0x98;
            constexpr uint32_t k_gdi_dirty_charset = 0x10;
            constexpr uint32_t k_gdi_dc_attr_size = 0x1C0;
            constexpr uint32_t k_gdi_brush_attr_size = 0x20;
            constexpr uint32_t k_gdi_pen_attr_size = 0x20;
            constexpr uint32_t k_gdi_bitmap_attr_size = 0x20;
            constexpr uint32_t k_gdi_palette_attr_size = 0x20;
            constexpr uint32_t k_gdi_font_attr_size = 0x40;
            constexpr uint32_t k_gdi_region_attr_size = 0x20;

            constexpr uint32_t k_max_palette_entries = 0xFFFF;
            constexpr uint64_t k_log_palette_entries_offset = 0x04;
            constexpr uint32_t k_palette_object_size = sizeof(uint16_t);
            constexpr uint8_t k_palette_entry_reserved = 0x01;
            constexpr uint32_t k_clr_invalid = 0xFFFFFFFF;

            constexpr uint32_t k_gdi_pal_animate = 0;
            constexpr uint32_t k_gdi_pal_set_entries = 1;
            constexpr uint32_t k_gdi_pal_get_entries = 2;

            constexpr uint32_t k_gdi_dc_attr_hbrush_offset = 0xA0;
            constexpr uint32_t k_gdi_dc_attr_hpen_offset = 0xA8;
            constexpr uint32_t k_gdi_dc_attr_dpi_scale_value_offset = 0x88;
            constexpr uint32_t k_gdi_dc_attr_graphics_mode_offset = 0xD0;
            constexpr uint32_t k_gdi_dc_attr_background_mode_byte_offset = 0xD5;
            constexpr uint32_t k_gdi_dc_attr_fill_mode_byte_offset = 0xD6;
            constexpr uint32_t k_gdi_dc_attr_stretch_mode_byte_offset = 0xD7;
            constexpr uint32_t k_gdi_dc_attr_fill_mode_offset = 0xE4;
            constexpr uint32_t k_gdi_dc_attr_stretch_mode_offset = 0xE8;
            constexpr uint32_t k_gdi_dc_attr_dc_brush_color_offset = 0xC4; // SetDCBrushColor
            constexpr uint32_t k_gdi_dc_attr_dc_pen_color_offset = 0xCC;   // SetDCPenColor
            constexpr uint32_t k_gdi_dc_attr_realized_background_color_offset = 0xB0;
            constexpr uint32_t k_gdi_dc_attr_background_color_offset = 0xB4; // SetBkColor/GetBkColor
            constexpr uint32_t k_gdi_dc_attr_text_color_offset = 0xBC;       // SetTextColor/GetTextColor
            constexpr uint32_t k_gdi_dc_attr_rop2_offset = 0xD4;             // DC_ATTR.jROP2 (SetROP2)
            constexpr uint32_t k_gdi_dc_attr_pt_current_offset = 0xD8;
            constexpr uint32_t k_gdi_dc_attr_text_align_offset = 0x110; // DC_ATTR.lTextAlign (SetTextAlign)
            constexpr uint32_t k_gdi_dc_attr_font_offset = 0x128;
            // gdi32's GetBkMode reads the mode from DC_ATTR+0xE0 without a syscall.
            constexpr uint32_t k_gdi_dc_attr_bk_mode_offset = 0xE0;

            constexpr uint32_t k_eto_glyph_index = 0x10;
            constexpr uint32_t k_eto_pdy = 0x2000;

            constexpr uint32_t k_ta_updatecp = 0x1;
            constexpr uint32_t k_ta_right = 0x2;
            constexpr uint32_t k_ta_center = 0x6;
            constexpr uint32_t k_ta_bottom = 0x8;
            constexpr uint32_t k_ta_baseline = 0x18;

            constexpr uint32_t k_gcw_indices = 0x08;
            constexpr uint32_t k_gcw_int = 0x02;
            constexpr uint32_t k_gcabcw_indices = 0x02;
            constexpr uint32_t k_gcabcw_int = 0x01;
            constexpr uint32_t k_ggi_mark_nonexisting_glyphs = 0x01;
            constexpr uint32_t k_gte_ex_indices = 0x01;
            constexpr uint32_t k_gte_indices = 0x02;
            constexpr int32_t k_bk_mode_opaque = 2;
            constexpr size_t k_maximum_text_out_chars = 0x10000;

            constexpr uint32_t k_gdi_dc_attr_world_to_device_offset = 0x20;
            constexpr uint32_t k_gdi_dc_attr_device_to_world_offset = 0x44;
            constexpr uint32_t k_gdi_dc_attr_map_mode_offset = 0x68;
            constexpr uint32_t k_gdi_dc_attr_window_org_x_offset = 0x130;
            constexpr uint32_t k_gdi_dc_attr_window_org_y_offset = 0x138;
            constexpr uint32_t k_gdi_dc_attr_window_ext_offset = 0x13C;
            constexpr uint32_t k_gdi_dc_attr_viewport_org_offset = 0x144;
            constexpr uint32_t k_gdi_dc_attr_viewport_ext_offset = 0x14C;
            constexpr uint32_t k_gdi_dc_attr_xform_flags_offset = 0x154;
            constexpr uint32_t k_gdi_xform_page_translation_changed = 0x2000;

            constexpr uint32_t k_error_invalid_handle = 6;
            constexpr uint8_t k_r2_copypen = 13;

            constexpr uint32_t k_stock_white_brush_index = 0x00;
            constexpr uint32_t k_stock_ltgray_brush_index = 0x01;
            constexpr uint32_t k_stock_gray_brush_index = 0x02;
            constexpr uint32_t k_stock_dkgray_brush_index = 0x03;
            constexpr uint32_t k_stock_black_brush_index = 0x04;
            constexpr uint32_t k_stock_null_brush_index = 0x05;
            constexpr uint32_t k_stock_white_pen_index = 0x06;
            constexpr uint32_t k_stock_black_pen_index = 0x07;
            constexpr uint32_t k_stock_null_pen_index = 0x08;
            constexpr uint32_t k_stock_oem_fixed_font_index = 0x0A;
            constexpr uint32_t k_stock_ansi_fixed_font_index = 0x0B;
            constexpr uint32_t k_stock_ansi_var_font_index = 0x0C;
            constexpr uint32_t k_stock_system_font_index = 0x0D;
            constexpr uint32_t k_stock_device_default_font_index = 0x0E;
            constexpr uint32_t k_stock_default_palette = 0x0F;
            constexpr uint32_t k_stock_system_fixed_font_index = 0x10;
            constexpr uint32_t k_stock_default_gui_font_index = 0x11;
            constexpr uint32_t k_stock_dc_brush_index = 0x12;
            constexpr uint32_t k_stock_dc_pen_index = 0x13;
            constexpr uint32_t k_stock_bitmap_index = 0x15;
            constexpr uint32_t k_user_client_drawing_brush_index = USER_NUM_SYSCOLORS;
            static_assert(k_user_client_drawing_brush_index < USER_SERVERINFO_BRUSH_SLOT_COUNT,
                          "client drawing brush index must be inside server info brush table");

            constexpr uint32_t k_logfontw_size = 0x5C;
            constexpr uint32_t k_logbrush_size = 0x10;
            constexpr uint32_t k_logpen_size = 0x10;
            constexpr uint32_t k_extlogpen_size = 0x20;
            constexpr uint32_t k_bitmap64_size = 0x20;
            constexpr uint32_t k_dibsection64_size = 0x68;
            constexpr uint32_t k_bi_rgb = 0;
            constexpr uint32_t k_bi_bitfields = 3;

            constexpr uint32_t k_textmetric_size = 0x3C;
            constexpr uint32_t k_default_font_height = 16;
            constexpr uint32_t k_default_font_ascent = 12;
            constexpr uint32_t k_default_font_descent = 4;
            constexpr uint32_t k_default_font_width = 8;
            constexpr uint32_t k_default_font_weight = 400;
            constexpr int k_text_cell_width = static_cast<int>(k_default_font_width);
            constexpr int k_text_cell_height = static_cast<int>(k_default_font_height);
            constexpr int k_text_glyph_y_offset = (k_text_cell_height - debug_font::glyph_height) / 2;

            struct font_enum_record
            {
                uint32_t size;
                uint32_t text_metric_offset;
                uint32_t type;
                EMU_ENUMLOGFONTEXW log_font;
                std::array<uint32_t, 2> log_font_design_vector{0x08007664, 0};
                std::array<uint32_t, 2> text_metric_header{};
                EMU_NEWTEXTMETRICEXW text_metric;
                std::array<uint32_t, 2> text_metric_design_vector{0x08006C61, 0};
            };

            static_assert(offsetof(font_enum_record, log_font) == 0x0C);
            static_assert(offsetof(font_enum_record, log_font_design_vector) == 0x168);
            static_assert(offsetof(font_enum_record, text_metric_header) == 0x170);
            static_assert(offsetof(font_enum_record, text_metric) == 0x178);
            static_assert(offsetof(font_enum_record, text_metric_design_vector) == 0x1DC);
            static_assert(sizeof(font_enum_record) == 0x1E4);

            constexpr uint32_t k_default_dpi = 96;
            constexpr uint32_t k_default_bitmap_fill = 0xFFF5F5F5u;

            constexpr uint32_t k_gdi_first_dynamic_handle = 0x2000;
            constexpr uint32_t k_gdi_default_cookie = STATUS_WAIT_1;

            constexpr int16_t k_gdi_batch_cmd_text_out = 2;
            constexpr int16_t k_gdi_batch_cmd_text_out_rect = 3;
            constexpr int16_t k_gdi_batch_cmd_poly_pat_blt = 1;
            constexpr int16_t k_gdi_batch_cmd_select_clip_region = 5;
            constexpr int16_t k_gdi_batch_cmd_select_font = 6;
            constexpr int16_t k_gdi_batch_cmd_delete_object = 7;
            constexpr int16_t k_gdi_batch_cmd_delete_region = 8;
            constexpr uint32_t k_gdi_batch_clip_null_region = 0x08000000u;
            constexpr uint32_t k_gdibs_no_rect = 0x80000000u;
            constexpr uint32_t k_ps_solid = 0;
            constexpr uint32_t k_ps_null = 5;
            constexpr uint32_t k_bs_solid = 0;
            constexpr uint32_t k_bs_null = 1;
            constexpr uint32_t k_bs_pattern = 3;
            constexpr uint64_t k_gdi_brush_attr_style_offset = 0x08;
            constexpr uint64_t k_gdi_brush_attr_hatch_offset = 0x10;
            constexpr uint64_t k_gdi_pen_attr_style_offset = 0x08;
            constexpr uint64_t k_gdi_pen_attr_width_offset = 0x0C;
            constexpr size_t k_gdi_poly_pat_blt_rect_offset = 0x30;
            constexpr size_t k_gdi_pat_rect_size = 0x18;

            constexpr std::array<uint32_t, USER_NUM_SYSCOLORS> k_default_system_colors = {
                0x00C8D0D4u, // COLOR_SCROLLBAR
                0x00000000u, // COLOR_BACKGROUND
                0x00D1B499u, // COLOR_ACTIVECAPTION
                0x00DBCDBFu, // COLOR_INACTIVECAPTION
                0x00F0F0F0u, // COLOR_MENU
                0x00FFFFFFu, // COLOR_WINDOW
                0x00000000u, // COLOR_WINDOWFRAME
                0x00000000u, // COLOR_MENUTEXT
                0x00000000u, // COLOR_WINDOWTEXT
                0x00FFFFFFu, // COLOR_CAPTIONTEXT
                0x00B9D1EAu, // COLOR_ACTIVEBORDER
                0x00F2E4D7u, // COLOR_INACTIVEBORDER
                0x00F0F0F0u, // COLOR_APPWORKSPACE
                0x00D77800u, // COLOR_HIGHLIGHT
                0x00FFFFFFu, // COLOR_HIGHLIGHTTEXT
                0x00F0F0F0u, // COLOR_BTNFACE
                0x00A0A0A0u, // COLOR_BTNSHADOW
                0x006D6D6Du, // COLOR_GRAYTEXT
                0x00000000u, // COLOR_BTNTEXT
                0x00000000u, // COLOR_INACTIVECAPTIONTEXT
                0x00FFFFFFu, // COLOR_BTNHIGHLIGHT
                0x00696969u, // COLOR_3DDKSHADOW
                0x00E3E3E3u, // COLOR_3DLIGHT
                0x00000000u, // COLOR_INFOTEXT
                0x00E1FFFFu, // COLOR_INFOBK
                0x00000000u, // reserved
                0x00000000u, // COLOR_HOTLIGHT
                0x00CC6600u, // COLOR_GRADIENTACTIVECAPTION
                0x00F2E4D7u, // COLOR_GRADIENTINACTIVECAPTION
                0x00F0F0F0u, // COLOR_MENUHILIGHT
                0x00F0F0F0u, // COLOR_MENUBAR
            };

            EMU_LOGFONTW stock_font_logfont(const uint32_t index)
            {
                struct stock_font_spec
                {
                    uint32_t index;
                    LONG height;
                    LONG width;
                    LONG weight;
                    BYTE charset;
                    BYTE out_precision;
                    BYTE pitch_and_family;
                    std::u16string_view face_name;
                };

                static constexpr std::array<stock_font_spec, 6> raster_fonts = {
                    stock_font_spec{.index = k_stock_oem_fixed_font_index,
                                    .height = 12,
                                    .width = 8,
                                    .weight = FW_NORMAL,
                                    .charset = OEM_CHARSET,
                                    .out_precision = OUT_STRING_PRECIS,
                                    .pitch_and_family = FIXED_PITCH | FF_MODERN,
                                    .face_name = u"Terminal"},
                    stock_font_spec{.index = k_stock_ansi_fixed_font_index,
                                    .height = 12,
                                    .width = 9,
                                    .weight = FW_NORMAL,
                                    .charset = ANSI_CHARSET,
                                    .out_precision = OUT_DEFAULT_PRECIS,
                                    .pitch_and_family = FIXED_PITCH | FF_DONTCARE,
                                    .face_name = u"Courier"},
                    stock_font_spec{.index = k_stock_ansi_var_font_index,
                                    .height = 12,
                                    .width = 9,
                                    .weight = FW_NORMAL,
                                    .charset = ANSI_CHARSET,
                                    .out_precision = OUT_DEFAULT_PRECIS,
                                    .pitch_and_family = VARIABLE_PITCH | FF_DONTCARE,
                                    .face_name = u"MS Sans Serif"},
                    stock_font_spec{.index = k_stock_system_font_index,
                                    .height = 16,
                                    .width = 7,
                                    .weight = FW_BOLD,
                                    .charset = ANSI_CHARSET,
                                    .out_precision = OUT_STRING_PRECIS,
                                    .pitch_and_family = VARIABLE_PITCH | FF_SWISS,
                                    .face_name = u"System"},
                    stock_font_spec{.index = k_stock_device_default_font_index,
                                    .height = 16,
                                    .width = 7,
                                    .weight = FW_BOLD,
                                    .charset = ANSI_CHARSET,
                                    .out_precision = OUT_STRING_PRECIS,
                                    .pitch_and_family = VARIABLE_PITCH | FF_SWISS,
                                    .face_name = u"System"},
                    stock_font_spec{.index = k_stock_system_fixed_font_index,
                                    .height = 15,
                                    .width = 8,
                                    .weight = FW_NORMAL,
                                    .charset = ANSI_CHARSET,
                                    .out_precision = OUT_STRING_PRECIS,
                                    .pitch_and_family = FIXED_PITCH | FF_MODERN,
                                    .face_name = u"Fixedsys"},
                };

                EMU_LOGFONTW font{};
                const stock_font_spec* spec = nullptr;
                for (const auto& candidate : raster_fonts)
                {
                    if (candidate.index == index)
                    {
                        spec = &candidate;
                        break;
                    }
                }

                if (spec)
                {
                    font.lfHeight = spec->height;
                    font.lfWidth = spec->width;
                    font.lfWeight = spec->weight;
                    font.lfCharSet = spec->charset;
                    font.lfOutPrecision = spec->out_precision;
                    font.lfClipPrecision = CLIP_STROKE_PRECIS;
                    font.lfQuality = PROOF_QUALITY;
                    font.lfPitchAndFamily = spec->pitch_and_family;
                    std::ranges::copy(spec->face_name, font.lfFaceName);
                }
                else
                {
                    font.lfHeight = -11;
                    font.lfWeight = FW_NORMAL;
                    std::ranges::copy(u"MS Shell Dlg", font.lfFaceName);
                }
                return font;
            }

            struct gdi_batch_header
            {
                int16_t size{};
                int16_t cmd{};
            };

            struct gdi_batch_select_clip_region
            {
                gdi_batch_header header{};
                uint32_t mode{};
                RECT rect{};
            };

            static_assert(sizeof(gdi_batch_select_clip_region) == 0x18);

            struct gdi_batch_select_font
            {
                gdi_batch_header header{};
                uint64_t font{};
            };

            static_assert(offsetof(gdi_batch_select_font, font) == 8);
            static_assert(sizeof(gdi_batch_select_font) == 16);

            struct gdi_batch_text_out
            {
                gdi_batch_header header{};
                COLORREF foreground{};
                COLORREF background{};
                LONG bk_mode{};
                ULONG foreground_ul{};
                ULONG background_ul{};
                int32_t x{};
                int32_t y{};
                UINT options{};
                RECT rect{};
                DWORD code_page{};
                UINT count{};
                UINT dx_offset{};
                uint64_t font{};
                FLONG text_align{};
                POINTL viewport_org{};

                union
                {
                    std::array<WCHAR, 2> string;
                    std::array<ULONG, 1> buffer;
                };
            };

            struct gdi_batch_text_out_rect
            {
                gdi_batch_header header{};
                COLORREF background{};
                UINT options{};
                RECT rect{};
                POINTL viewport_org{};
                ULONG background_ul{};
            };

            static_assert(offsetof(gdi_batch_text_out_rect, rect) == 0x0C);
            static_assert(sizeof(gdi_batch_text_out_rect) == 0x28);

            struct gdi_batch_pat_rect
            {
                LONG x{};
                LONG y{};
                LONG width{};
                LONG height{};
                uint64_t brush{};
            };

            struct gdi_batch_poly_pat_blt
            {
                gdi_batch_header header{};
                DWORD rop{};
                DWORD mode{};
                DWORD count{};
                COLORREF foreground{};
                COLORREF background{};
                COLORREF brush_color{};
                ULONG foreground_ul{};
                ULONG background_ul{};
                ULONG brush_ul{};
                POINTL viewport_org{};
                std::array<gdi_batch_pat_rect, 1> rects{};
            };

            // gdi32's DeleteObject queues brushes and pens that have a user attribute as command 7 and regions as command 8.
            struct gdi_batch_delete_object
            {
                gdi_batch_header header{};
                uint32_t reserved{};
                uint64_t handle{};
            };

            static_assert(sizeof(gdi_batch_delete_object) == 0x10);

            uint64_t ensure_gdi_shared_table(const syscall_context& c)
            {
                auto table = c.proc.peb64.field<std::uint64_t>(offsetof(PEB64, GdiSharedHandleTable)).read();

                if (table != 0)
                {
                    return table;
                }

                const auto shared = c.proc.base_allocator.reserve<GDI_SHARED_MEMORY64>();
                shared.write(*std::make_unique<GDI_SHARED_MEMORY64>());
                table = shared.value();

                c.proc.peb64.field<std::uint64_t>(offsetof(PEB64, GdiSharedHandleTable)).write(table);

                if (c.proc.peb32 && table <= std::numeric_limits<uint32_t>::max())
                {
                    c.proc.peb32->field<std::uint32_t>(offsetof(PEB32, GdiSharedHandleTable)).write(static_cast<uint32_t>(table));
                }

                return table;
            }

            uint64_t ensure_gdi_cookie(const syscall_context& c)
            {
                const auto cookie64 = c.proc.peb64.field<ULONG>(offsetof(PEB64, GdiDCAttributeList));
                uint64_t cookie = cookie64.read();
                if (cookie == 0)
                {
                    cookie = k_gdi_default_cookie;
                    cookie64.write(static_cast<ULONG>(cookie));
                }

                if (c.proc.peb32)
                {
                    const auto cookie32 = c.proc.peb32->field<ULONG>(offsetof(PEB32, GdiDCAttributeList));
                    if (cookie32.read() == 0)
                    {
                        cookie32.write(static_cast<ULONG>(cookie));
                    }
                }

                return cookie;
            }

            uint64_t encode_gdi_user_pointer(const syscall_context& c, const uint64_t pointer, const uint64_t cookie)
            {
                if (pointer == 0)
                {
                    return 0;
                }

                if (c.proc.is_wow64_process && pointer > std::numeric_limits<uint32_t>::max())
                {
                    return 0;
                }

                // Windows 10 2004-22H2 stores UserPointer as it is: gdi32's GdiGetEntry copies the entry (x64 and WoW64)
                // and gdi32full uses the pointer directly (SelectObjectImpl reads the DC_ATTR through it).
                if (c.win_emu.version.is_build_within(19041, 19046))
                {
                    return pointer;
                }

                if (c.proc.is_wow64_process)
                {
                    // wow64 gdi32full decodes low 32 bits: ror.d(encoded, 32 - (cookie & 0x1f)) ^ cookie
                    const auto pointer32 = static_cast<uint32_t>(pointer);
                    const auto cookie32 = static_cast<uint32_t>(cookie);
                    const uint32_t decoded = pointer32 ^ cookie32;
                    const auto rotate = static_cast<int>(32 - (cookie32 & 0x1F));
                    return std::rotl(decoded, rotate);
                }

                // x64 gdi32full decodes UserPointer: ror.q(encoded, 64 - (cookie & 0x3f)) ^ cookie
                const uint64_t decoded = pointer ^ cookie;
                const auto rotate = static_cast<int>(64 - (cookie & 0x3F));
                return std::rotl(decoded, rotate);
            }

            uint64_t read_gdi_shared_value(const syscall_context& c, const uint64_t offset)
            {
                const auto table = ensure_gdi_shared_table(c);
                if (table == 0)
                {
                    return 0;
                }

                uint64_t value = 0;
                c.emu.read_memory(table + offset, &value, sizeof(value));
                return value;
            }

            uint64_t read_gdi_object_slot(const syscall_context& c, const uint32_t index)
            {
                if (index >= std::extent_v<decltype(GDI_SHARED_MEMORY64::StockObjects)>)
                {
                    return 0;
                }

                return read_gdi_shared_value(c, offsetof(GDI_SHARED_MEMORY64, StockObjects) + (sizeof(uint64_t) * index));
            }

            uint64_t read_gdi_object96_slot(const syscall_context& c, const uint32_t index)
            {
                if (index >= std::extent_v<decltype(GDI_SHARED_MEMORY64::StockObjects96)>)
                {
                    return 0;
                }

                return read_gdi_shared_value(c, offsetof(GDI_SHARED_MEMORY64, StockObjects96) + (sizeof(uint64_t) * index));
            }

            uint64_t read_gdi_dpi_fonts_slot(const syscall_context& c, const uint32_t index)
            {
                if (index >= std::extent_v<decltype(GDI_SHARED_MEMORY64::DpiDepDefaultGuiFonts)>)
                {
                    return 0;
                }

                return read_gdi_shared_value(c, offsetof(GDI_SHARED_MEMORY64, DpiDepDefaultGuiFonts) + (sizeof(uint64_t) * index));
            }

            // The stock objects, the memory DC default bitmap among them, and the system color brushes belong to the
            // system on Windows: they are neither charged to the process nor deleted by DeleteObject.
            template <typename Predicate>
            bool any_system_gdi_object(const syscall_context& c, const Predicate& predicate)
            {
                if (predicate(c.proc.gdi_memory_dc_default_bitmap_handle))
                {
                    return true;
                }

                for (uint32_t index = 0; index < std::extent_v<decltype(GDI_SHARED_MEMORY64::StockObjects)>; ++index)
                {
                    if (predicate(static_cast<uint32_t>(read_gdi_object_slot(c, index))))
                    {
                        return true;
                    }
                }

                for (uint32_t index = 0; index < std::extent_v<decltype(GDI_SHARED_MEMORY64::StockObjects96)>; ++index)
                {
                    if (predicate(static_cast<uint32_t>(read_gdi_object96_slot(c, index))))
                    {
                        return true;
                    }
                }

                for (uint32_t index = 0; index < std::extent_v<decltype(GDI_SHARED_MEMORY64::DpiDepDefaultGuiFonts)>; ++index)
                {
                    if (predicate(static_cast<uint32_t>(read_gdi_dpi_fonts_slot(c, index))))
                    {
                        return true;
                    }
                }

                const auto server_info = c.proc.user_handles.get_server_info().read();
                return std::ranges::any_of(server_info.ahbrSystem,
                                           [&](const auto brush) { return predicate(static_cast<uint32_t>(brush)); });
            }

            bool is_system_gdi_object(const syscall_context& c, const uint32_t handle_value)
            {
                return any_system_gdi_object(c, [&](const uint32_t object) { return object == handle_value; });
            }

            bool write_gdi_object_slot(const syscall_context& c, const uint32_t index, const uint64_t value)
            {
                if (index >= std::extent_v<decltype(GDI_SHARED_MEMORY64::StockObjects)>)
                {
                    return false;
                }

                const auto table = ensure_gdi_shared_table(c);
                if (table == 0)
                {
                    return false;
                }

                const auto slot = table + offsetof(GDI_SHARED_MEMORY64, StockObjects) + (sizeof(uint64_t) * index);
                c.emu.write_memory(slot, &value, sizeof(value));
                return true;
            }

            bool write_gdi_object96_slot(const syscall_context& c, const uint32_t index, const uint64_t value)
            {
                if (index >= std::extent_v<decltype(GDI_SHARED_MEMORY64::StockObjects96)>)
                {
                    return false;
                }

                const auto table = ensure_gdi_shared_table(c);
                if (table == 0)
                {
                    return false;
                }

                const auto slot = table + offsetof(GDI_SHARED_MEMORY64, StockObjects96) + (sizeof(uint64_t) * index);
                c.emu.write_memory(slot, &value, sizeof(value));
                return true;
            }

            // Native processes get these above 4 GiB even where an older executable moves its own default allocation address
            // down. Backends sharing the address space with the guest can only hand memory above it to a new process.
            uint64_t gdi_allocation_start(const syscall_context& c)
            {
                return c.proc.is_wow64_process ? DEFAULT_ALLOCATION_ADDRESS_32BIT : DEFAULT_ALLOCATION_ADDRESS_64BIT;
            }

            uint64_t allocate_gdi_user_block(const syscall_context& c, const uint32_t size)
            {
                const auto aligned_size = static_cast<size_t>(page_align_up(size));
                const uint64_t base =
                    c.win_emu.memory.allocate_memory(aligned_size, memory_permission::read_write, false, gdi_allocation_start(c));
                if (base == 0)
                {
                    return 0;
                }

                if (c.proc.is_wow64_process && base > std::numeric_limits<uint32_t>::max())
                {
                    c.win_emu.memory.release_memory(base, 0);
                    return 0;
                }

                std::vector<uint8_t> zeroed(size, 0);
                c.emu.write_memory(base, zeroed.data(), zeroed.size());
                return base;
            }

            // The handle table entry holds only the base type, which gdi32's SelectObject checks against the low five
            // bits of the handle's type byte: pens and extended pens are brushes there. The full type stays in Unique.
            uint8_t gdi_base_type(const uint8_t type)
            {
                return static_cast<uint8_t>(type & 0x1Fu);
            }

            uint8_t gdi_object_type(const GDI_HANDLE_ENTRY64& entry)
            {
                return static_cast<uint8_t>(entry.Unique & 0x7Fu);
            }

            uint32_t allocate_gdi_handle(const syscall_context& c, const uint8_t type, const uint64_t user_ptr, const uint64_t object_ptr)
            {
                const auto table = ensure_gdi_shared_table(c);
                if (table == 0)
                {
                    return 0;
                }

                const uint64_t cookie = ensure_gdi_cookie(c);
                const uint64_t encoded_user_ptr = encode_gdi_user_pointer(c, user_ptr, cookie);

                for (uint32_t index = k_gdi_first_dynamic_handle; index < GDI_MAX_HANDLE_COUNT; ++index)
                {
                    const uint64_t entry_addr = table + (static_cast<uint64_t>(index) * sizeof(GDI_HANDLE_ENTRY64));
                    const emulator_object<GDI_HANDLE_ENTRY64> entry_obj{c.emu, entry_addr};
                    const auto current = entry_obj.read();

                    if (current.Type != 0)
                    {
                        continue;
                    }

                    auto generation = static_cast<uint16_t>((current.Unique + 0x100u) & 0xFF00u);
                    if (generation == 0)
                    {
                        generation = 0x100;
                    }

                    const auto unique = static_cast<uint16_t>(generation | (type & 0x7Fu));
                    const uint32_t handle_value = (static_cast<uint32_t>(unique) << 16) | index;

                    entry_obj.access([&](GDI_HANDLE_ENTRY64& writable) {
                        writable = {};
                        writable.Object = object_ptr;
                        writable.Owner = c.proc.process_id;
                        writable.Unique = unique;
                        writable.Type = gdi_base_type(type);
                        writable.Flags = 0;
                        writable.UserPointer = encoded_user_ptr;
                    });

                    return handle_value;
                }

                return 0;
            }

            bool read_gdi_entry_for_handle(const syscall_context& c, uint32_t handle_value, GDI_HANDLE_ENTRY64& entry,
                                           uint64_t& entry_addr);

            uint32_t ensure_memory_dc_default_bitmap(const syscall_context& c);

            uint32_t allocate_gdi_object(const syscall_context& c, const uint8_t type, const uint32_t attr_size,
                                         const bool has_user_attribute)
            {
                const uint64_t attr = allocate_gdi_user_block(c, attr_size);
                if (attr == 0)
                {
                    return 0;
                }

                const uint64_t user_ptr = has_user_attribute ? attr : 0;
                const auto handle_value = allocate_gdi_handle(c, type, user_ptr, attr);
                if (handle_value == 0)
                {
                    c.win_emu.memory.release_memory(attr, 0);
                }
                return handle_value;
            }

            uint32_t allocate_gdi_object(const syscall_context& c, const uint8_t type, const uint32_t attr_size)
            {
                return allocate_gdi_object(c, type, attr_size, type != k_gdi_font_type);
            }

            bool get_gdi_object_address(const syscall_context& c, const uint32_t handle_value, const uint8_t expected_type, uint64_t& addr)
            {
                GDI_HANDLE_ENTRY64 entry{};
                uint64_t entry_addr = 0;
                if (!read_gdi_entry_for_handle(c, handle_value, entry, entry_addr) || gdi_object_type(entry) != expected_type)
                {
                    return false;
                }

                addr = entry.Object;
                return addr != 0;
            }

            // Both native and WoW64 gdi32 use a 64-bit font slot; WoW64 writes a sign-extended handle.
            void write_dc_font(const syscall_context& c, const uint64_t dc_attr, const uint32_t font)
            {
                const auto value = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(font)));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_font_offset, &value, sizeof(value));
                auto dirty = c.emu.read_memory<uint32_t>(dc_attr + k_gdi_dc_attr_dirty_offset);
                dirty = (dirty & ~0x30u) | k_gdi_dirty_charset;
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_dirty_offset, &dirty, sizeof(dirty));
            }

            std::optional<uint32_t> select_dc_font(const syscall_context& c, const hdc dc, const uint32_t font)
            {
                uint64_t dc_attr = 0;
                uint64_t font_attr = 0;
                const auto state = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
                if (state == c.proc.gdi_dc_states.end() || !get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr) ||
                    !get_gdi_object_address(c, font, k_gdi_font_type, font_attr) || !c.proc.gdi_fonts.contains(font))
                {
                    return std::nullopt;
                }

                const auto previous = state->second.selected_font;
                state->second.selected_font = font;
                write_dc_font(c, dc_attr, font);
                return previous;
            }

            std::optional<gdi::charset_info> get_dc_charset(const syscall_context& c, const hdc dc)
            {
                uint64_t dc_attr = 0;
                if (!get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
                {
                    return std::nullopt;
                }
                uint64_t font = 0;
                if (!c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_font_offset, &font, sizeof(font)))
                {
                    return std::nullopt;
                }
                const auto logfont = c.proc.gdi_fonts.find(static_cast<uint32_t>(font));
                if (logfont == c.proc.gdi_fonts.end())
                {
                    return std::nullopt;
                }

                const auto& oem = c.proc.oem_code_page;
                const auto info =
                    gdi::resolve_charset(logfont->second.lfCharSet, c.proc.ansi_code_page.id(), oem ? oem->id() : uint16_t{437});
                const auto packed = info.packed();
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_charset_offset, &packed, sizeof(packed));
                const auto dirty = c.emu.read_memory<uint32_t>(dc_attr + k_gdi_dc_attr_dirty_offset) & ~k_gdi_dirty_charset;
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_dirty_offset, &dirty, sizeof(dirty));
                return info;
            }

            gdi_text::font_source make_font_source(const syscall_context& c)
            {
                return {.fonts = c.proc.gdi_font_resources,
                        .files = c.win_emu.file_sys,
                        .registry = c.win_emu.registry,
                        .system_root = c.win_emu.version.get_system_root()};
            }

            std::optional<uint32_t> current_dc_font_handle(const syscall_context& c, const hdc dc)
            {
                uint64_t dc_attr = 0;
                uint64_t font = 0;
                if (!get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr) ||
                    !c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_font_offset, &font, sizeof(font)) || font == 0)
                {
                    return std::nullopt;
                }
                return static_cast<uint32_t>(font);
            }

            std::optional<EMU_LOGFONTW> logfont_for_handle(const syscall_context& c, const uint32_t font)
            {
                const auto it = c.proc.gdi_fonts.find(font);
                if (it == c.proc.gdi_fonts.end())
                {
                    return std::nullopt;
                }
                return it->second;
            }

            std::optional<EMU_LOGFONTW> logfont_for_dc(const syscall_context& c, const hdc dc)
            {
                const auto handle = current_dc_font_handle(c, dc);
                return handle ? logfont_for_handle(c, *handle) : std::nullopt;
            }

            int32_t clamp_to_long(const int64_t value)
            {
                return static_cast<int32_t>(
                    std::clamp<int64_t>(value, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()));
            }

            uint32_t clamp_extent(const int64_t value)
            {
                return static_cast<uint32_t>(std::clamp<int64_t>(value, 0, std::numeric_limits<uint32_t>::max()));
            }

            // RGNATTR. gdi32 answers simple and null regions from it in user mode and edits it in place
            // (CreateRectRgn, SetRectRgn, OffsetRgn, simple CombineRgn cases), so it is the authority for
            // those; only complex regions keep their rectangles in process state.
            struct gdi_region_attr
            {
                ULONG attr_flags;
                ULONG complexity;
                RECT bounds;
            };

            static_assert(sizeof(gdi_region_attr) <= k_gdi_region_attr_size);

            using gdi_region_span = std::pair<LONG, LONG>;

            bool is_empty_rect(const RECT& rect)
            {
                return rect.left >= rect.right || rect.top >= rect.bottom;
            }

            std::vector<RECT> rect_region(const RECT& rect)
            {
                return is_empty_rect(rect) ? std::vector<RECT>{} : std::vector<RECT>{rect};
            }

            RECT region_bounds(const std::span<const RECT> rects)
            {
                if (rects.empty())
                {
                    return {};
                }

                auto bounds = rects.front();
                for (const auto& rect : rects)
                {
                    bounds.left = (std::min)(bounds.left, rect.left);
                    bounds.top = (std::min)(bounds.top, rect.top);
                    bounds.right = (std::max)(bounds.right, rect.right);
                    bounds.bottom = (std::max)(bounds.bottom, rect.bottom);
                }

                return bounds;
            }

            ULONG region_complexity(const std::vector<RECT>& rects)
            {
                if (rects.empty())
                {
                    return NULLREGION;
                }

                return rects.size() == 1 ? SIMPLEREGION : COMPLEXREGION;
            }

            std::optional<gdi_region_attr> read_region_attr(const syscall_context& c, const uint32_t region)
            {
                uint64_t attr_address = 0;
                if (!get_gdi_object_address(c, region, k_gdi_region_type, attr_address))
                {
                    return std::nullopt;
                }

                gdi_region_attr attr{};
                if (!c.win_emu.memory.try_read_memory(attr_address, &attr, sizeof(attr)))
                {
                    return std::nullopt;
                }

                return attr;
            }

            std::optional<std::vector<RECT>> read_gdi_region(const syscall_context& c, const uint32_t region)
            {
                const auto metadata = read_region_attr(c, region);
                if (!metadata)
                {
                    return std::nullopt;
                }
                const auto& attr = *metadata;
                switch (attr.complexity)
                {
                case NULLREGION:
                    return std::vector<RECT>{};
                case SIMPLEREGION:
                    return rect_region(attr.bounds);
                case COMPLEXREGION:
                    if (const auto it = c.proc.gdi_regions.find(region); it != c.proc.gdi_regions.end())
                    {
                        return it->second;
                    }
                    break;
                default:
                    break;
                }

                c.win_emu.log.error("Region 0x%X has unsupported complexity %u\n", region, static_cast<uint32_t>(attr.complexity));
                return std::nullopt;
            }

            int32_t store_gdi_region(const syscall_context& c, const uint32_t region, std::vector<RECT> rects)
            {
                uint64_t attr_address = 0;
                if (!get_gdi_object_address(c, region, k_gdi_region_type, attr_address))
                {
                    return RGN_ERROR;
                }

                gdi_region_attr attr{};
                if (!c.win_emu.memory.try_read_memory(attr_address, &attr, sizeof(attr)))
                {
                    return RGN_ERROR;
                }

                attr.complexity = region_complexity(rects);
                attr.bounds = region_bounds(rects);
                if (!c.win_emu.memory.try_write_memory(attr_address, &attr, sizeof(attr)))
                {
                    return RGN_ERROR;
                }

                if (attr.complexity == COMPLEXREGION)
                {
                    c.proc.gdi_regions[region] = std::move(rects);
                }
                else
                {
                    c.proc.gdi_regions.erase(region);
                }

                return static_cast<int32_t>(attr.complexity);
            }

            bool region_mode_includes(const int32_t mode, const bool in_first, const bool in_second)
            {
                switch (mode)
                {
                case RGN_AND:
                    return in_first && in_second;
                case RGN_OR:
                    return in_first || in_second;
                case RGN_XOR:
                    return in_first != in_second;
                case RGN_DIFF:
                    return in_first && !in_second;
                case RGN_COPY:
                    return in_first;
                default:
                    return false;
                }
            }

            struct gdi_region_source_rect
            {
                RECT rect;
                bool from_second;
            };

            struct gdi_region_edge
            {
                LONG x;
                bool from_second;
                int32_t depth_change;
            };

            std::vector<gdi_region_span> combine_region_band(const std::vector<gdi_region_source_rect>& band_rects, const int32_t mode)
            {
                std::vector<gdi_region_edge> edges{};
                edges.reserve(band_rects.size() * 2);
                for (const auto& [rect, from_second] : band_rects)
                {
                    edges.push_back({.x = rect.left, .from_second = from_second, .depth_change = 1});
                    edges.push_back({.x = rect.right, .from_second = from_second, .depth_change = -1});
                }

                std::ranges::sort(edges, {}, &gdi_region_edge::x);

                std::vector<gdi_region_span> spans{};
                int32_t first_depth = 0;
                int32_t second_depth = 0;
                for (size_t i = 0; i < edges.size();)
                {
                    const auto left = edges[i].x;
                    for (; i < edges.size() && edges[i].x == left; ++i)
                    {
                        (edges[i].from_second ? second_depth : first_depth) += edges[i].depth_change;
                    }

                    if (i == edges.size() || !region_mode_includes(mode, first_depth > 0, second_depth > 0))
                    {
                        continue;
                    }

                    const auto right = edges[i].x;
                    if (!spans.empty() && spans.back().second == left)
                    {
                        spans.back().second = right;
                    }
                    else
                    {
                        spans.emplace_back(left, right);
                    }
                }

                return spans;
            }

            // GetRegionData exposes the y-x banded form Windows keeps regions in.
            std::vector<RECT> combine_regions(const std::span<const RECT> first, const std::span<const RECT> second, const int32_t mode)
            {
                std::vector<LONG> band_edges{};
                std::vector<gdi_region_source_rect> pending{};
                const auto add_source = [&](const std::span<const RECT> rects, const bool from_second) {
                    for (const auto& rect : rects)
                    {
                        band_edges.insert(band_edges.end(), {rect.top, rect.bottom});
                        pending.push_back({.rect = rect, .from_second = from_second});
                    }
                };

                add_source(first, false);
                add_source(second, true);

                std::ranges::sort(band_edges);
                band_edges.erase(std::ranges::unique(band_edges).begin(), band_edges.end());
                std::ranges::sort(pending, {}, [](const gdi_region_source_rect& source) { return source.rect.top; });

                std::vector<RECT> result{};
                std::vector<gdi_region_span> previous_spans{};
                size_t previous_band_start = 0;
                std::vector<gdi_region_source_rect> band_rects{};
                size_t next_pending = 0;

                for (size_t i = 0; i + 1 < band_edges.size(); ++i)
                {
                    const auto top = band_edges[i];
                    const auto bottom = band_edges[i + 1];

                    std::erase_if(band_rects, [&](const gdi_region_source_rect& source) { return source.rect.bottom <= top; });
                    for (; next_pending < pending.size() && pending[next_pending].rect.top <= top; ++next_pending)
                    {
                        band_rects.push_back(pending[next_pending]);
                    }

                    auto spans = combine_region_band(band_rects, mode);
                    if (spans.empty())
                    {
                        continue;
                    }

                    if (spans == previous_spans && result.back().bottom == top)
                    {
                        for (auto j = previous_band_start; j < result.size(); ++j)
                        {
                            result[j].bottom = bottom;
                        }
                        continue;
                    }

                    previous_band_start = result.size();
                    for (const auto& [left, right] : spans)
                    {
                        result.push_back(RECT{.left = left, .top = top, .right = right, .bottom = bottom});
                    }
                    previous_spans = std::move(spans);
                }

                return result;
            }

            bool is_memory_dc_bitmap(const gdi_bitmap_surface& surface)
            {
                return surface.is_dib_section && !surface.guest_owns_memory;
            }

            bool is_memory_dc_bitmap(const syscall_context& c, const uint32_t bitmap)
            {
                const auto it = c.proc.gdi_bitmap_surfaces.find(bitmap);
                return it != c.proc.gdi_bitmap_surfaces.end() && is_memory_dc_bitmap(it->second);
            }

            RECT clamped_to_surface(const gdi_bitmap_surface& surface, const int64_t left, const int64_t top, const int64_t right,
                                    const int64_t bottom)
            {
                return {.left = static_cast<LONG>(std::clamp<int64_t>(left, 0, surface.width)),
                        .top = static_cast<LONG>(std::clamp<int64_t>(top, 0, surface.height)),
                        .right = static_cast<LONG>(std::clamp<int64_t>(right, 0, surface.width)),
                        .bottom = static_cast<LONG>(std::clamp<int64_t>(bottom, 0, surface.height))};
            }

            enum class dib_transfer
            {
                load,
                store
            };

            bool transfer_dib(const syscall_context& c, gdi_bitmap_surface& surface, const RECT& area, const dib_transfer direction)
            {
                if (!surface.guest_bits || (surface.guest_bpp != 24 && surface.guest_bpp != 32) || area.left >= area.right ||
                    area.top >= area.bottom)
                {
                    return true;
                }
                const size_t pixel_size = surface.guest_bpp / 8;
                if (surface.guest_stride < surface.width * pixel_size ||
                    surface.pixels.size() < static_cast<size_t>(surface.width) * surface.height)
                {
                    return false;
                }
                const auto width = static_cast<size_t>(area.right - area.left);
                const auto row_bytes = width * pixel_size;
                std::vector<uint8_t> packed(pixel_size == 3 ? row_bytes : 0);
                for (auto y = static_cast<uint32_t>(area.top); y < static_cast<uint32_t>(area.bottom); ++y)
                {
                    const auto guest_row = surface.guest_top_down ? y : surface.height - 1 - y;
                    const auto address = surface.guest_bits + static_cast<uint64_t>(guest_row) * surface.guest_stride +
                                         static_cast<size_t>(area.left) * pixel_size;
                    auto* pixels = surface.pixels.data() + static_cast<size_t>(y) * surface.width + area.left;
                    auto* bytes = pixel_size == 3 ? packed.data() : reinterpret_cast<uint8_t*>(pixels);
                    if (direction == dib_transfer::load && !c.emu.try_read_memory(address, bytes, row_bytes))
                    {
                        return false;
                    }
                    if (pixel_size == 3)
                    {
                        for (size_t x = 0; x < width; ++x)
                        {
                            auto* bgr = bytes + x * 3;
                            if (direction == dib_transfer::load)
                            {
                                pixels[x] =
                                    0xFF000000u | bgr[0] | (static_cast<uint32_t>(bgr[1]) << 8) | (static_cast<uint32_t>(bgr[2]) << 16);
                            }
                            else
                            {
                                std::memcpy(bgr, &pixels[x], 3);
                            }
                        }
                    }
                    if (direction == dib_transfer::store && !c.emu.try_write_memory(address, bytes, row_bytes))
                    {
                        return false;
                    }
                }
                return true;
            }

            bool sync_surface_from_guest_dib(const syscall_context& c, gdi_bitmap_surface& surface)
            {
                return transfer_dib(c, surface, clamped_to_surface(surface, 0, 0, surface.width, surface.height), dib_transfer::load);
            }

            uint32_t window_surface_fill_color(const syscall_context& c, const window& win);

            void resize_window_surface(const syscall_context& c, const window& root, gdi_bitmap_surface& surface)
            {
                const auto width = static_cast<uint32_t>(root.client_width());
                const auto height = static_cast<uint32_t>(root.client_height());
                const auto count = static_cast<size_t>(width) * height;
                if (surface.width == width && surface.height == height && surface.pixels.size() == count)
                {
                    return;
                }

                const auto fill = window_surface_fill_color(c, root);
                if (surface.width == width || surface.pixels.empty())
                {
                    surface.pixels.resize(count, fill);
                }
                else
                {
                    std::vector<uint32_t> pixels;
                    pixels.reserve(count);
                    const auto columns = std::min(width, surface.width);
                    const auto rows = std::min(height, surface.height);
                    for (uint32_t y = 0; y < rows; ++y)
                    {
                        const auto offset = static_cast<size_t>(y) * surface.width;
                        if (offset + columns > surface.pixels.size())
                        {
                            break;
                        }
                        const auto* row = surface.pixels.data() + offset;
                        pixels.insert(pixels.end(), row, row + columns);
                        pixels.insert(pixels.end(), width - columns, fill);
                    }
                    pixels.resize(count, fill);
                    surface.pixels = std::move(pixels);
                }
                surface.width = width;
                surface.height = height;
            }

            // Resolves the bitmap surface a DC draws into, plus the offset from DC-local coordinates to surface
            // coordinates, and the host window handle the surface should be presented to. For a window DC this is
            // the top-level host window's persistent surface; child controls draw into it at their client offset.
            gdi_bitmap_surface* resolve_dc_surface(const syscall_context& c, const hdc dc, int32_t& origin_x, int32_t& origin_y,
                                                   uint32_t& present_handle)
            {
                origin_x = 0;
                origin_y = 0;
                present_handle = 0;

                const auto dc_it = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
                if (dc_it == c.proc.gdi_dc_states.end())
                {
                    return nullptr;
                }

                const auto& dc_state = dc_it->second;
                if (dc_state.selected_bitmap != 0)
                {
                    const auto bmp_it = c.proc.gdi_bitmap_surfaces.find(dc_state.selected_bitmap);
                    if (bmp_it == c.proc.gdi_bitmap_surfaces.end())
                    {
                        return nullptr;
                    }

                    present_handle = static_cast<uint32_t>(dc_state.target_window);
                    return &bmp_it->second;
                }

                if (dc_state.target_window == 0)
                {
                    return nullptr;
                }

                const auto* win = c.proc.windows.get(dc_state.target_window);
                if (!win)
                {
                    return nullptr;
                }

                POINT origin{};
                win = gdi::resolve_surface_root(c.proc, *win, origin);
                if (!win || win->client_width() <= 0 || win->client_height() <= 0)
                {
                    return nullptr;
                }

                const auto top_handle = static_cast<uint32_t>(win->handle);
                auto& surface = c.proc.gdi_window_surfaces[top_handle];
                resize_window_surface(c, *win, surface);

                origin_x = origin.x;
                origin_y = origin.y;
                present_handle = top_handle;
                return &surface;
            }

            bool has_window_surface(const process_context& proc, const gdi_dc_state& state)
            {
                return state.selected_bitmap == 0 && state.target_window != 0 &&
                       state.target_window != proc.default_desktop_window_handle.bits;
            }

            std::optional<RECT> dc_device_bounds(const process_context& proc, const gdi_dc_state& state)
            {
                if (state.selected_bitmap != 0)
                {
                    const auto bitmap = proc.gdi_bitmap_surfaces.find(state.selected_bitmap);
                    if (bitmap == proc.gdi_bitmap_surfaces.end())
                    {
                        return std::nullopt;
                    }
                    return RECT{.left = 0,
                                .top = 0,
                                .right = static_cast<LONG>(bitmap->second.width),
                                .bottom = static_cast<LONG>(bitmap->second.height)};
                }
                if (!has_window_surface(proc, state))
                {
                    return RECT{.left = 0,
                                .top = 0,
                                .right = static_cast<LONG>(proc.display_width),
                                .bottom = static_cast<LONG>(proc.display_height)};
                }

                const auto* target = proc.windows.get(state.target_window);
                POINT origin{};
                const auto* root = target ? gdi::resolve_surface_root(proc, *target, origin) : nullptr;
                if (!root)
                {
                    return std::nullopt;
                }
                return gdi::translate_clip_rect({.left = 0, .top = 0, .right = root->width, .bottom = root->height},
                                                -static_cast<int64_t>(origin.x) - root->client_x_offset(),
                                                -static_cast<int64_t>(origin.y) - root->client_y_offset());
            }

            std::optional<gdi::clip_region> get_system_dc_clip(const syscall_context& c, const gdi_dc_state& state,
                                                               const std::optional<POINT> surface_origin = std::nullopt)
            {
                const auto origin = surface_origin.value_or(POINT{});
                gdi::clip_region visible{};
                if (has_window_surface(c.proc, state))
                {
                    const auto* target = c.proc.windows.get(state.target_window);
                    POINT root_origin{};
                    if (!target || (!surface_origin && !gdi::resolve_surface_root(c.proc, *target, root_origin)))
                    {
                        return std::nullopt;
                    }
                    visible = gdi::window_clip(c.win_emu, *target, origin, gdi::window_clip_mode::dc);
                }
                else
                {
                    const auto bounds = dc_device_bounds(c.proc, state);
                    if (!bounds)
                    {
                        return std::nullopt;
                    }
                    visible = gdi::clip_region{*bounds};
                }
                if (state.paint_update_rect)
                {
                    visible.intersect(gdi::translate_clip_rect(*state.paint_update_rect, origin.x, origin.y));
                }
                return visible;
            }

            std::optional<gdi::clip_region> get_effective_dc_clip(const syscall_context& c, const gdi_dc_state& state,
                                                                  const std::optional<POINT> surface_origin = std::nullopt)
            {
                auto visible = get_system_dc_clip(c, state, surface_origin);
                if (visible && state.application_clip_region)
                {
                    visible->intersect(*state.application_clip_region, surface_origin.value_or(POINT{}));
                }
                return visible;
            }

            int32_t effective_clip_complexity(const std::span<const RECT> rects)
            {
                if (rects.empty())
                {
                    return NULLREGION;
                }

                const auto area = [](const RECT& rect) {
                    const auto width = static_cast<uint64_t>(static_cast<int64_t>(rect.right) - rect.left);
                    const auto height = static_cast<uint64_t>(static_cast<int64_t>(rect.bottom) - rect.top);
                    return width * height;
                };
                uint64_t covered_area = 0;
                for (const auto& rect : rects)
                {
                    covered_area += area(rect);
                }
                return covered_area == area(region_bounds(rects)) ? SIMPLEREGION : COMPLEXREGION;
            }

            int32_t effective_dc_clip_complexity(const syscall_context& c, const gdi_dc_state& state)
            {
                const auto clip = get_effective_dc_clip(c, state);
                return clip ? effective_clip_complexity(clip->rects()) : RGN_ERROR;
            }

            bool select_dc_clip_region(const syscall_context& c, gdi_dc_state& state, std::optional<std::vector<RECT>> clip,
                                       const uint32_t mode)
            {
                if (mode < RGN_AND || mode > RGN_COPY || (!clip && mode != RGN_COPY))
                {
                    return false;
                }

                if (!clip)
                {
                    state.application_clip_region.reset();
                    return true;
                }

                if (mode != RGN_COPY && state.application_clip_region)
                {
                    *clip = combine_regions(*state.application_clip_region, *clip, static_cast<int32_t>(mode));
                }
                else if (mode != RGN_COPY && mode != RGN_AND)
                {
                    const auto bounds = dc_device_bounds(c.proc, state);
                    if (!bounds)
                    {
                        return false;
                    }
                    *clip = combine_regions(rect_region(*bounds), *clip, static_cast<int32_t>(mode));
                }

                state.application_clip_region = std::move(clip);
                return true;
            }

            bool select_batched_clip_region(const syscall_context& c, gdi_dc_state& state, const gdi_batch_select_clip_region& selection)
            {
                const auto mode = selection.mode & ~k_gdi_batch_clip_null_region;
                if ((selection.mode & k_gdi_batch_clip_null_region) != 0)
                {
                    return select_dc_clip_region(c, state, std::nullopt, mode);
                }

                // GreExtSelectClipRgnLocked accepts nonempty rectangles with signed 28-bit coordinates.
                const auto& rect = selection.rect;
                const auto valid_coordinate = [](const LONG coordinate) { return coordinate >= -(1 << 27) && coordinate < (1 << 27); };
                if (is_empty_rect(rect) || !std::ranges::all_of(std::array{rect.left, rect.top, rect.right, rect.bottom}, valid_coordinate))
                {
                    return false;
                }

                return select_dc_clip_region(c, state, rect_region(rect), mode);
            }

            gdi_bitmap_surface* resolve_dc_draw_target(const syscall_context& c, const hdc dc, int32_t& origin_x, int32_t& origin_y,
                                                       uint32_t& present_handle, gdi::clip_region& visible)
            {
                auto* surface = resolve_dc_surface(c, dc, origin_x, origin_y, present_handle);
                if (!surface)
                {
                    return nullptr;
                }

                const auto& dc_state = c.proc.gdi_dc_states.at(static_cast<uint32_t>(dc));
                visible = get_effective_dc_clip(c, dc_state, POINT{.x = origin_x, .y = origin_y}).value_or(gdi::clip_region{});
                return surface;
            }

            bool get_dc_state_and_draw_target(const syscall_context& c, const hdc dc, gdi_dc_state*& dc_state, gdi_bitmap_surface*& surface,
                                              int32_t& origin_x, int32_t& origin_y, gdi::clip_region& visible,
                                              uint32_t* present_handle = nullptr)
            {
                dc_state = nullptr;
                surface = nullptr;
                origin_x = 0;
                origin_y = 0;
                if (present_handle != nullptr)
                {
                    *present_handle = 0;
                }

                const auto dc_it = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
                if (dc_it == c.proc.gdi_dc_states.end())
                {
                    return false;
                }

                dc_state = &dc_it->second;
                uint32_t resolved_present_handle = 0;
                surface = resolve_dc_draw_target(c, dc, origin_x, origin_y, resolved_present_handle, visible);
                if (present_handle != nullptr)
                {
                    *present_handle = resolved_present_handle;
                }
                return surface != nullptr;
            }

            void present_win_surface(const syscall_context& c, uint32_t present_handle, gdi_bitmap_surface* surface)
            {
                if (surface == nullptr)
                {
                    return;
                }

                if (present_handle == 0 || surface->width <= 0 || surface->height <= 0 || surface->pixels.empty())
                {
                    return;
                }

                c.win_emu.ui().present_surface(present_handle, make_window_surface_desc(*surface, c.proc.windows.get(present_handle)));
            }

            void set_surface_pixel(gdi_bitmap_surface& surface, const int x, const int y, const uint32_t color)
            {
                if (x < 0 || y < 0 || x >= static_cast<int>(surface.width) || y >= static_cast<int>(surface.height))
                {
                    return;
                }

                surface.pixels[static_cast<size_t>(y) * surface.width + static_cast<size_t>(x)] = color;
            }

            void set_clipped_pixel(gdi_bitmap_surface& surface, const gdi::clip_region& visible, const int x, const int y,
                                   const uint32_t color)
            {
                if (visible.contains(x, y))
                {
                    set_surface_pixel(surface, x, y, color);
                }
            }

            struct drawing_offset
            {
                int64_t x{};
                int64_t y{};

                RECT translate(const RECT& rect) const
                {
                    return {.left = clamp_to_long(rect.left + x),
                            .top = clamp_to_long(rect.top + y),
                            .right = clamp_to_long(rect.right + x),
                            .bottom = clamp_to_long(rect.bottom + y)};
                }

                drawing_offset shifted(const POINTL& point) const
                {
                    return {.x = x + point.x, .y = y + point.y};
                }
            };

            drawing_offset window_offset(const syscall_context& c, const uint64_t dc_attr)
            {
                std::array<int32_t, 3> origin{};
                if (dc_attr != 0 && c.emu.try_read_memory(dc_attr + k_gdi_dc_attr_window_org_x_offset, &origin, sizeof(origin)))
                {
                    return {.x = -static_cast<int64_t>(origin[0]), .y = -static_cast<int64_t>(origin[2])};
                }
                return {};
            }

            drawing_offset drawing_origin(const syscall_context& c, const uint64_t dc_attr)
            {
                POINTL viewport{};
                if (dc_attr == 0 || !c.emu.try_read_memory(dc_attr + k_gdi_dc_attr_viewport_org_offset, &viewport, sizeof(viewport)))
                {
                    return {};
                }
                return window_offset(c, dc_attr).shifted(viewport);
            }

            uint64_t drawing_dc_attr(const syscall_context& c, const hdc dc)
            {
                uint64_t attr{};
                return get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, attr) ? attr : 0;
            }

            drawing_offset device_position(const syscall_context& c, const hdc dc, const LONG x, const LONG y)
            {
                return drawing_origin(c, drawing_dc_attr(c, dc)).shifted({.x = x, .y = y});
            }

            std::optional<RECT> poly_pat_blt_device_rect(const std::array<int32_t, 4>& entry, const int64_t origin_x,
                                                         const int64_t origin_y)
            {
                // win32kfull forms x + cx and y + cy as wrapping 32-bit sums, orders the edges, then adds the DC origin in 64 bits
                // and skips an entry with an edge outside the 32-bit range without failing the call.
                const auto wrapping_sum = [](const int32_t a, const int32_t b) {
                    return static_cast<int32_t>(static_cast<uint32_t>(a) + static_cast<uint32_t>(b));
                };
                const auto right = wrapping_sum(entry[0], entry[2]);
                const auto bottom = wrapping_sum(entry[1], entry[3]);

                const int64_t left_edge = static_cast<int64_t>((std::min)(entry[0], right)) + origin_x;
                const int64_t top_edge = static_cast<int64_t>((std::min)(entry[1], bottom)) + origin_y;
                const int64_t right_edge = static_cast<int64_t>((std::max)(entry[0], right)) + origin_x;
                const int64_t bottom_edge = static_cast<int64_t>((std::max)(entry[1], bottom)) + origin_y;

                const auto fits_in_int32 = [](const int64_t value) {
                    return value >= std::numeric_limits<int32_t>::min() && value <= std::numeric_limits<int32_t>::max();
                };
                if (!fits_in_int32(left_edge) || !fits_in_int32(top_edge) || !fits_in_int32(right_edge) || !fits_in_int32(bottom_edge))
                {
                    return std::nullopt;
                }

                return RECT{.left = static_cast<LONG>(left_edge),
                            .top = static_cast<LONG>(top_edge),
                            .right = static_cast<LONG>(right_edge),
                            .bottom = static_cast<LONG>(bottom_edge)};
            }

            uint32_t* surface_row(gdi_bitmap_surface& surface, const LONG y)
            {
                return surface.pixels.data() + static_cast<size_t>(y) * surface.width;
            }

            // BITMAPCOREHEADER is only 12 bytes and lays out its fields differently, so the BITMAPINFOHEADER
            // offsets are only valid once biSize says the header is at least that large.
            std::optional<EMU_BITMAPINFOHEADER> read_bitmap_info_header(const syscall_context& c, const emulator_pointer info)
            {
                if (c.emu.read_memory<uint32_t>(info) < sizeof(EMU_BITMAPINFOHEADER))
                {
                    return std::nullopt;
                }

                return c.emu.read_memory<EMU_BITMAPINFOHEADER>(info);
            }

            bool is_supported_dib(const EMU_BITMAPINFOHEADER& header, const uint32_t color_use)
            {
                constexpr uint32_t bi_rgb = 0;
                constexpr uint32_t dib_rgb_colors = 0;
                const auto bit_count = header.biBitCount;
                const bool valid_bit_count =
                    bit_count == 1 || bit_count == 4 || bit_count == 8 || bit_count == 16 || bit_count == 24 || bit_count == 32;
                // DIB_PAL_COLORS colour tables hold 16-bit logical-palette indices, not RGBQUADs.
                const bool valid_color_table = bit_count > 8 || color_use == dib_rgb_colors;
                return valid_bit_count && valid_color_table && header.biCompression == bi_rgb && header.biWidth > 0;
            }

            std::vector<uint32_t> read_dib_palette(const syscall_context& c, const emulator_pointer info,
                                                   const EMU_BITMAPINFOHEADER& header)
            {
                if (header.biBitCount > 8)
                {
                    return {};
                }

                const uint32_t max_colors = 1u << header.biBitCount;
                const uint32_t palette_entries = header.biClrUsed != 0 ? std::min<uint32_t>(header.biClrUsed, max_colors) : max_colors;
                constexpr size_t rgbquad_size = 4;
                const auto color_table = c.emu.read_memory(info + header.biSize, static_cast<size_t>(palette_entries) * rgbquad_size);

                // Pixel data may index past biClrUsed, so size the palette by bit depth rather than by the table.
                std::vector<uint32_t> palette(max_colors, 0xFF000000u);
                for (uint32_t i = 0; i < palette_entries; ++i)
                {
                    const std::byte* bgrx = color_table.data() + static_cast<size_t>(i) * rgbquad_size;
                    palette[i] = 0xFF000000u | (std::to_integer<uint32_t>(bgrx[2]) << 16) | (std::to_integer<uint32_t>(bgrx[1]) << 8) |
                                 std::to_integer<uint32_t>(bgrx[0]);
                }
                return palette;
            }

            size_t dib_stride(const uint64_t width, const uint32_t bit_count)
            {
                return static_cast<size_t>(((width * bit_count + 31u) / 32u) * 4u);
            }

            uint32_t dib_pixel_to_bgra32(const uint8_t* row, const uint32_t x, const uint16_t bpp, const std::vector<uint32_t>& palette)
            {
                switch (bpp)
                {
                case 1:
                    return palette[(row[x / 8u] >> (7u - (x & 7u))) & 1u];
                case 4: {
                    const uint8_t packed = row[x / 2u];
                    const uint8_t index = (x & 1u) == 0u ? packed >> 4u : packed & 0x0Fu;
                    return palette[index];
                }
                case 8:
                    return palette[row[x]];
                case 16: {
                    const uint8_t* p = row + static_cast<size_t>(x) * 2;
                    const uint32_t v = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8);
                    // BI_RGB 16bpp is RGB555, not RGB565.
                    const uint32_t r = ((v >> 10u) & 0x1Fu) * 255u / 31u;
                    const uint32_t g = ((v >> 5u) & 0x1Fu) * 255u / 31u;
                    const uint32_t b = (v & 0x1Fu) * 255u / 31u;
                    return 0xFF000000u | (r << 16) | (g << 8) | b;
                }
                case 24:
                case 32: {
                    const uint8_t* p = row + static_cast<size_t>(x) * (bpp / 8u);
                    return 0xFF000000u | (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[1]) << 8) | p[0];
                }
                default:
                    return 0xFF000000u;
                }
            }

            std::optional<uint32_t> get_surface_pixel(const gdi_bitmap_surface& surface, const int x, const int y)
            {
                if (x < 0 || y < 0 || x >= static_cast<int>(surface.width) || y >= static_cast<int>(surface.height))
                {
                    return std::nullopt;
                }

                return surface.pixels[static_cast<size_t>(y) * surface.width + static_cast<size_t>(x)];
            }

            uint32_t colorref_to_bgra(const uint32_t colorref)
            {
                return 0xFF000000u | ((colorref & 0x000000FFu) << 16) | (colorref & 0x0000FF00u) | ((colorref & 0x00FF0000u) >> 16);
            }

            uint32_t bgra_to_colorref(const uint32_t bgra)
            {
                return ((bgra & 0x00FF0000u) >> 16) | (bgra & 0x0000FF00u) | ((bgra & 0x000000FFu) << 16);
            }

            bool set_gdi_object_color(const syscall_context& c, const uint32_t handle_value, const uint8_t expected_type,
                                      const uint32_t colorref)
            {
                uint64_t attr = 0;
                if (!get_gdi_object_address(c, handle_value, expected_type, attr))
                {
                    return false;
                }

                c.emu.write_memory(attr + sizeof(uint32_t), &colorref, sizeof(colorref));
                return true;
            }

            struct gdi_brush_attr
            {
                uint32_t style{};
                uint32_t color{};
                uint64_t hatch{};
            };

            gdi_brush_attr read_gdi_brush_attr(const syscall_context& c, const uint64_t attr)
            {
                gdi_brush_attr brush{};
                brush.color = c.win_emu.memory.read_memory<uint32_t>(attr + sizeof(uint32_t));
                brush.style = c.win_emu.memory.read_memory<uint32_t>(attr + k_gdi_brush_attr_style_offset);
                brush.hatch = c.win_emu.memory.read_memory<uint64_t>(attr + k_gdi_brush_attr_hatch_offset);
                return brush;
            }

            void write_gdi_brush_attr(const syscall_context& c, const uint64_t attr, const gdi_brush_attr& brush)
            {
                c.win_emu.memory.write_memory(attr + sizeof(uint32_t), brush.color);
                c.win_emu.memory.write_memory(attr + k_gdi_brush_attr_style_offset, brush.style);
                c.win_emu.memory.write_memory(attr + k_gdi_brush_attr_hatch_offset, brush.hatch);
            }

            struct gdi_pen_attr
            {
                uint32_t style{};
                uint32_t width{};
                uint32_t color{};
            };

            gdi_pen_attr read_gdi_pen_attr(const syscall_context& c, const uint64_t attr)
            {
                gdi_pen_attr pen{};
                pen.color = c.win_emu.memory.read_memory<uint32_t>(attr + sizeof(uint32_t));
                pen.style = c.win_emu.memory.read_memory<uint32_t>(attr + k_gdi_pen_attr_style_offset);
                pen.width = c.win_emu.memory.read_memory<uint32_t>(attr + k_gdi_pen_attr_width_offset);
                return pen;
            }

            void write_gdi_pen_attr(const syscall_context& c, const uint64_t attr, const gdi_pen_attr& pen)
            {
                c.win_emu.memory.write_memory(attr + sizeof(uint32_t), pen.color);
                c.win_emu.memory.write_memory(attr + k_gdi_pen_attr_style_offset, pen.style);
                c.win_emu.memory.write_memory(attr + k_gdi_pen_attr_width_offset, pen.width);
            }

            uint32_t read_dc_attr_colorref(const syscall_context& c, const uint64_t address)
            {
                uint32_t colorref = 0;
                c.win_emu.memory.try_read_memory(address, &colorref, sizeof(colorref));
                return colorref_to_bgra(colorref);
            }

            uint32_t get_brush_color(const syscall_context& c, const uint32_t brush_handle)
            {
                uint64_t brush_attr = 0;
                if (!get_gdi_object_address(c, brush_handle, k_gdi_brush_type, brush_attr))
                {
                    return 0xFFFFFFFFu;
                }

                uint32_t colorref = 0;
                c.win_emu.memory.try_read_memory(brush_attr + sizeof(uint32_t), &colorref, sizeof(colorref));
                return colorref_to_bgra(colorref);
            }

            std::optional<uint32_t> get_pen_color(const syscall_context& c, const uint32_t pen_handle)
            {
                uint64_t pen_attr = 0;
                if (!get_gdi_object_address(c, pen_handle, k_gdi_pen_type, pen_attr))
                {
                    return std::nullopt;
                }

                uint32_t colorref = 0;
                c.win_emu.memory.try_read_memory(pen_attr + sizeof(uint32_t), &colorref, sizeof(colorref));
                return colorref_to_bgra(colorref);
            }

            std::optional<uint32_t> get_pen_color_in_dc(const syscall_context& c, const std::optional<uint64_t> dc_attr,
                                                        const uint32_t pen_handle)
            {
                if (dc_attr && pen_handle == static_cast<uint32_t>(read_gdi_object_slot(c, k_stock_dc_pen_index)))
                {
                    return read_dc_attr_colorref(c, *dc_attr + k_gdi_dc_attr_dc_pen_color_offset);
                }

                return get_pen_color(c, pen_handle);
            }

            uint32_t get_dc_pen_color(const syscall_context& c, const hdc dc)
            {
                uint64_t dc_attr = 0;
                if (!get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
                {
                    return 0xFF000000u;
                }

                uint32_t pen_handle = 0;
                c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_hpen_offset, &pen_handle, sizeof(pen_handle));
                if (pen_handle == 0)
                {
                    return 0xFF000000u;
                }

                return get_pen_color_in_dc(c, dc_attr, pen_handle).value_or(0xFF000000u);
            }

            void set_dc_current_point(const syscall_context& c, const hdc dc, const int32_t x, const int32_t y)
            {
                if (auto it = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc)); it != c.proc.gdi_dc_states.end())
                {
                    it->second.current_x = x;
                    it->second.current_y = y;
                }

                uint64_t dc_attr = 0;
                if (get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
                {
                    c.emu.write_memory(dc_attr + k_gdi_dc_attr_pt_current_offset, &x, sizeof(x));
                    c.emu.write_memory(dc_attr + k_gdi_dc_attr_pt_current_offset + sizeof(int32_t), &y, sizeof(y));
                }
            }

            std::optional<uint32_t> get_brush_color_in_dc(const syscall_context& c, const hdc dc, const uint32_t brush_handle)
            {
                if (brush_handle == static_cast<uint32_t>(read_gdi_object_slot(c, k_stock_null_brush_index)))
                {
                    return std::nullopt;
                }

                uint64_t dc_attr = 0;
                if (brush_handle == static_cast<uint32_t>(read_gdi_object_slot(c, k_stock_dc_brush_index)) &&
                    get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
                {
                    return read_dc_attr_colorref(c, dc_attr + k_gdi_dc_attr_dc_brush_color_offset);
                }

                return get_brush_color(c, brush_handle);
            }

            std::optional<uint32_t> get_dc_brush_color(const syscall_context& c, const hdc dc)
            {
                uint64_t dc_attr = 0;
                if (!get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
                {
                    return 0xFFFFFFFFu;
                }

                uint32_t brush_handle = 0;
                c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_hbrush_offset, &brush_handle, sizeof(brush_handle));
                if (brush_handle == 0)
                {
                    return 0xFFFFFFFFu;
                }

                return get_brush_color_in_dc(c, dc, brush_handle);
            }

            std::optional<uint32_t> get_poly_pat_blt_color(const syscall_context& c, const hdc dc, const uint64_t brush_field)
            {
                const auto handle_value = static_cast<uint32_t>(brush_field);
                GDI_HANDLE_ENTRY64 entry{};
                uint64_t entry_addr = 0;
                if (brush_field != 0)
                {
                    if (read_gdi_entry_for_handle(c, handle_value, entry, entry_addr) && gdi_object_type(entry) == k_gdi_brush_type)
                    {
                        return get_brush_color_in_dc(c, dc, handle_value);
                    }

                    if (handle_value == static_cast<uint32_t>(read_gdi_object_slot(c, k_stock_null_pen_index)))
                    {
                        return std::nullopt;
                    }

                    uint64_t dc_attr = 0;
                    const auto dc_resolved = get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr);
                    if (const auto pen_color = get_pen_color_in_dc(c, dc_resolved ? std::optional{dc_attr} : std::nullopt, handle_value))
                    {
                        return pen_color;
                    }
                }

                return get_dc_brush_color(c, dc);
            }

            // Reads a COLORREF directly out of the DC_ATTR (the user-mode block gdi32 updates on
            // SetTextColor / SetBkColor without a syscall), returning `fallback` if the DC is unknown.
            uint32_t get_dc_attr_color(const syscall_context& c, const hdc dc, const uint32_t offset, const uint32_t fallback)
            {
                uint64_t dc_attr = 0;
                if (!get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
                {
                    return fallback;
                }

                uint32_t colorref = 0;
                c.win_emu.memory.try_read_memory(dc_attr + offset, &colorref, sizeof(colorref));
                return colorref_to_bgra(colorref);
            }

            uint32_t get_dc_text_color(const syscall_context& c, const hdc dc)
            {
                return get_dc_attr_color(c, dc, k_gdi_dc_attr_text_color_offset, 0xFF000000u);
            }

            uint32_t get_dc_background_color(const syscall_context& c, const hdc dc)
            {
                return get_dc_attr_color(c, dc, k_gdi_dc_attr_background_color_offset, 0xFFFFFFFFu);
            }

            // The base fill for a freshly (re)created top-level window surface, matching what WM_ERASEBKGND
            // would paint: the window class's background brush. hbrBackground is either a (COLOR_* + 1)
            // system-color encoding (small integer) or a real GDI brush handle. A class brush of 0 means
            // "no background", which we keep white, except for dialogs (#32770) whose face is the gray 3D
            // face (COLOR_BTNFACE) painted by DefDlgProc.
            uint32_t window_surface_fill_color(const syscall_context& c, const window& win)
            {
                constexpr uint32_t white_fill = 0xFFFFFFFFu;
                constexpr uint32_t color_btnface_index = 15; // COLOR_BTNFACE in k_default_system_colors

                uint64_t background = 0;
                if (const auto it = c.proc.classes.find(win.class_key); it != c.proc.classes.end())
                {
                    background = it->second.wnd_class.hbrBackground;
                }

                if (background == 0)
                {
                    if (win.is_dialog())
                    {
                        return colorref_to_bgra(k_default_system_colors[color_btnface_index]);
                    }

                    return white_fill;
                }

                if (background <= USER_NUM_SYSCOLORS)
                {
                    return colorref_to_bgra(k_default_system_colors[static_cast<size_t>(background - 1)]);
                }

                return get_brush_color(c, static_cast<uint32_t>(background));
            }

            void draw_line(const syscall_context& c, gdi_bitmap_surface& surface, const gdi::clip_region& visible, int x0, int y0,
                           const int x1, const int y1, const uint32_t color)
            {
                int dx = std::abs(x1 - x0);
                const int sx = x0 < x1 ? 1 : -1;
                int dy = -std::abs(y1 - y0);
                const int sy = y0 < y1 ? 1 : -1;
                int err = dx + dy;
                bool row_dirty = false;
                int row_min_x = x0;
                int row_max_x = x0;
                int row_y = y0;
                const auto flush_row = [&] {
                    if (row_dirty && surface.guest_bits)
                    {
                        const auto row = clamped_to_surface(surface, row_min_x, row_y, static_cast<int64_t>(row_max_x) + 1,
                                                            static_cast<int64_t>(row_y) + 1);
                        transfer_dib(c, surface, row, dib_transfer::store);
                    }
                    row_dirty = false;
                };

                while (x0 != x1 || y0 != y1)
                {
                    set_clipped_pixel(surface, visible, x0, y0, color);
                    if (row_dirty)
                    {
                        row_min_x = std::min(row_min_x, x0);
                        row_max_x = std::max(row_max_x, x0);
                    }
                    else
                    {
                        row_dirty = true;
                        row_min_x = x0;
                        row_max_x = x0;
                        row_y = y0;
                    }

                    const int e2 = err * 2;
                    if (e2 >= dy)
                    {
                        err += dy;
                        x0 += sx;
                    }
                    if (e2 <= dx)
                    {
                        err += dx;
                        y0 += sy;
                        flush_row();
                    }
                }

                flush_row();
            }

            bool point_in_rect(const int x, const int y, const RECT* clip)
            {
                return clip == nullptr || (x >= clip->left && x < clip->right && y >= clip->top && y < clip->bottom);
            }

            void set_text_pixel(gdi_bitmap_surface& surface, const gdi::clip_region& visible, const int x, const int y,
                                const uint32_t color, const RECT* clip)
            {
                if (point_in_rect(x, y, clip))
                {
                    set_clipped_pixel(surface, visible, x, y, color);
                }
            }

            RECT glyph_area(const gdi_bitmap_surface& surface, const int64_t left, const int64_t top, const int64_t width,
                            const int64_t height, const RECT* clip)
            {
                auto area = clamped_to_surface(surface, left, top, left + width, top + height);
                if (clip)
                {
                    area.left = std::max(area.left, clip->left);
                    area.top = std::max(area.top, clip->top);
                    area.right = std::min(area.right, clip->right);
                    area.bottom = std::min(area.bottom, clip->bottom);
                }
                return area;
            }

            void draw_text_glyph(const syscall_context& c, gdi_bitmap_surface& surface, const gdi::clip_region& visible, const int x,
                                 const int y, char32_t codepoint, const uint32_t color, const RECT* clip)
            {
                if (codepoint < debug_font::first_codepoint || codepoint > debug_font::last_codepoint)
                {
                    codepoint = U'?';
                }

                const auto& glyph = debug_font::glyphs[static_cast<size_t>(codepoint - debug_font::first_codepoint)];
                const auto area = glyph_area(surface, x, static_cast<int64_t>(y) + k_text_glyph_y_offset, debug_font::glyph_width,
                                             debug_font::glyph_height, clip);
                if (!transfer_dib(c, surface, area, dib_transfer::load))
                {
                    return;
                }
                for (int row = 0; row < debug_font::glyph_height; ++row)
                {
                    const uint8_t bits = glyph[static_cast<size_t>(row)];
                    for (int col = 0; col < debug_font::glyph_width; ++col)
                    {
                        if ((bits & (0x01u << col)) != 0)
                        {
                            set_text_pixel(surface, visible, x + col, y + k_text_glyph_y_offset + row, color, clip);
                        }
                    }
                }
                transfer_dib(c, surface, area, dib_transfer::store);
            }

            void fill_rect(const syscall_context& c, gdi_bitmap_surface& surface, const gdi::clip_region& visible, const int64_t left,
                           const int64_t top, const int64_t right, const int64_t bottom, const uint32_t color)
            {
                const auto area = clamped_to_surface(surface, left, top, right, bottom);
                visible.for_each_span(area, [&](const LONG x_begin, const LONG x_end, const LONG y) {
                    auto* row = surface_row(surface, y);
                    std::fill(row + x_begin, row + x_end, color);
                });
                transfer_dib(c, surface, area, dib_transfer::store);
            }

            void draw_text(const syscall_context& c, gdi_bitmap_surface& surface, const gdi::clip_region& visible, const POINT origin,
                           const std::u16string_view text, const uint32_t color, const RECT* clip, const std::span<const int32_t> advances,
                           const bool pdy)
            {
                int64_t pen_x = origin.x;
                int64_t pen_y = origin.y;
                for (size_t i = 0; i < text.size(); ++i)
                {
                    draw_text_glyph(c, surface, visible, clamp_to_long(pen_x), clamp_to_long(pen_y), static_cast<char32_t>(text[i]), color,
                                    clip);
                    pen_x += advances.empty() ? k_text_cell_width : advances[pdy ? 2 * i : i];
                    if (pdy && !advances.empty())
                    {
                        pen_y += advances[2 * i + 1];
                    }
                }
            }

            uint32_t blend_channel(const uint32_t source, const uint32_t destination, const uint32_t coverage)
            {
                return (source * coverage + destination * (255 - coverage) + 127) / 255;
            }

            uint32_t blend_text_color(const uint32_t color, const uint32_t destination, const uint8_t coverage)
            {
                const auto blue = blend_channel(color & 0xFF, destination & 0xFF, coverage);
                const auto green = blend_channel((color >> 8) & 0xFF, (destination >> 8) & 0xFF, coverage);
                const auto red = blend_channel((color >> 16) & 0xFF, (destination >> 16) & 0xFF, coverage);
                return 0xFF000000u | (red << 16) | (green << 8) | blue;
            }

            void blend_glyph_pixel(gdi_bitmap_surface& surface, const gdi::clip_region& visible, const int64_t x, const int64_t y,
                                   const uint32_t color, const uint8_t coverage, const RECT* clip)
            {
                constexpr auto int_min = static_cast<int64_t>(std::numeric_limits<int>::min());
                constexpr auto int_max = static_cast<int64_t>(std::numeric_limits<int>::max());
                if (coverage == 0 || x < int_min || x > int_max || y < int_min || y > int_max ||
                    !point_in_rect(static_cast<int>(x), static_cast<int>(y), clip))
                {
                    return;
                }

                const auto sx = static_cast<int>(x);
                const auto sy = static_cast<int>(y);
                if (!visible.contains(sx, sy) || sx < 0 || sy < 0 || sx >= static_cast<int>(surface.width) ||
                    sy >= static_cast<int>(surface.height))
                {
                    return;
                }

                auto& pixel = surface.pixels[static_cast<size_t>(sy) * surface.width + static_cast<size_t>(sx)];
                pixel = blend_text_color(color, pixel, coverage);
            }

            void draw_layout_cell(const syscall_context& c, gdi_bitmap_surface& surface, const gdi::clip_region& visible,
                                  const gdi_text::run& run, const gdi_text::cell& cell, const POINT origin, const uint32_t color,
                                  const RECT* clip)
            {
                std::shared_ptr<const gdi_glyph_bitmap> bitmap{};
                try
                {
                    bitmap = c.proc.gdi_font_resources.rasterize(cell.font, cell.index);
                }
                catch (...)
                {
                }

                const auto cell_x = static_cast<int64_t>(origin.x) + cell.origin;
                const auto baseline = static_cast<int64_t>(origin.y) + run.ascent + cell.shift_y;
                if (!bitmap || bitmap->coverage.size() < static_cast<size_t>(bitmap->width) * bitmap->height)
                {
                    draw_text_glyph(c, surface, visible, clamp_to_long(cell_x),
                                    clamp_to_long(static_cast<int64_t>(origin.y) + cell.shift_y), U'?', color, clip);
                    return;
                }

                const auto left = cell_x + bitmap->left;
                const auto top = baseline - bitmap->top;
                const auto area = glyph_area(surface, left, top, bitmap->width, bitmap->height, clip);
                if (!transfer_dib(c, surface, area, dib_transfer::load))
                {
                    return;
                }
                for (uint32_t row = 0; row < bitmap->height; ++row)
                {
                    for (uint32_t column = 0; column < bitmap->width; ++column)
                    {
                        const auto coverage = bitmap->coverage[(static_cast<size_t>(row) * bitmap->width) + column];
                        blend_glyph_pixel(surface, visible, left + column, top + row, color, coverage, clip);
                    }
                }
                transfer_dib(c, surface, area, dib_transfer::store);
            }

            // Both the direct ExtTextOutW and the batched text_out land here: `origin` is the top-left of the run's
            // em box, `run` carries the physical font cells (or physical == false, meaning the legacy 8x16 font).
            void draw_text_run(const syscall_context& c, gdi_bitmap_surface& surface, const gdi::clip_region& visible,
                               const gdi_text::run& run, const std::u16string_view text, std::span<const int32_t> advances, const bool pdy,
                               const POINT origin, const uint32_t foreground, const uint32_t background, const bool opaque,
                               const RECT* clip)
            {
                const auto run_height = static_cast<int64_t>(run.ascent) + run.descent;
                if (opaque && run.width > 0 && run_height > 0)
                {
                    const int64_t right = origin.x + run.width;
                    const int64_t bottom = origin.y + run_height;
                    fill_rect(c, surface, visible, clip ? std::max(origin.x, clip->left) : origin.x,
                              clip ? std::max(origin.y, clip->top) : origin.y, clip ? std::min<int64_t>(right, clip->right) : right,
                              clip ? std::min<int64_t>(bottom, clip->bottom) : bottom, background);
                }

                if (!run.physical)
                {
                    draw_text(c, surface, visible, origin, text, foreground, clip, advances, pdy);
                    return;
                }

                for (const auto& cell : run.cells)
                {
                    draw_layout_cell(c, surface, visible, run, cell, origin, foreground, clip);
                }
            }

            // SetTextAlign chooses which point of the text (x, y) names; the returned origin is the top-left corner
            // of the run's em box.
            POINT align_text_origin(const int64_t x, const int64_t y, const uint32_t text_align, const int64_t width, const int32_t ascent,
                                    const int32_t descent)
            {
                auto origin_x = x;
                if ((text_align & k_ta_center) == k_ta_center)
                {
                    origin_x -= width / 2;
                }
                else if ((text_align & k_ta_right) != 0)
                {
                    origin_x -= width;
                }

                auto origin_y = y;
                if ((text_align & k_ta_baseline) == k_ta_baseline)
                {
                    origin_y -= ascent;
                }
                else if ((text_align & k_ta_bottom) != 0)
                {
                    origin_y -= static_cast<int64_t>(ascent) + descent;
                }

                return {.x = clamp_to_long(origin_x), .y = clamp_to_long(origin_y)};
            }

            gdi_text::run layout_for_logfont(const syscall_context& c, const std::optional<EMU_LOGFONTW>& logfont,
                                             const std::u16string_view text, const gdi_text::glyph_input input,
                                             const std::span<const int32_t> advances, const bool advances_have_y)
            {
                gdi_text::run result{};
                if (logfont)
                {
                    try
                    {
                        result = gdi_text::layout(make_font_source(c), *logfont, text, input, advances, advances_have_y, k_text_cell_width);
                    }
                    catch (...)
                    {
                        result = {};
                    }
                }

                if (!result.physical)
                {
                    result.ascent = static_cast<int32_t>(k_default_font_ascent);
                    result.descent = static_cast<int32_t>(k_default_font_descent);
                    result.em_height = static_cast<int32_t>(k_default_font_height);
                    result.width = 0;
                    for (size_t i = 0; i < text.size(); ++i)
                    {
                        result.width += advances.empty() ? k_text_cell_width : advances[advances_have_y ? i * 2 : i];
                    }
                }

                return result;
            }

            struct measured_text
            {
                int64_t width{};
                int32_t height = static_cast<int32_t>(k_default_font_height);
                bool physical{false};
            };

            measured_text measure_text_for_dc(const syscall_context& c, const hdc dc, const std::u16string_view text,
                                              const gdi_text::glyph_input input, const gdi_text::measure_visitor& visit)
            {
                const auto measured =
                    gdi_text::measure(make_font_source(c), logfont_for_dc(c, dc), text, input, {}, false, k_text_cell_width, visit);
                return {.width = measured.width,
                        .height = measured.physical ? measured.ascent + measured.descent : static_cast<int32_t>(k_default_font_height),
                        .physical = measured.physical};
            }

            bool is_stock_object_selected(const syscall_context& c, const hdc dc, const uint32_t attr_offset, const uint32_t stock_index)
            {
                uint64_t dc_attr = 0;
                if (!get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
                {
                    return false;
                }

                uint32_t selected = 0;
                c.win_emu.memory.try_read_memory(dc_attr + attr_offset, &selected, sizeof(selected));
                return selected != 0 && selected == static_cast<uint32_t>(read_gdi_object_slot(c, stock_index));
            }

            uint8_t get_dc_rop2(const syscall_context& c, const hdc dc)
            {
                uint8_t rop2 = k_r2_copypen;
                uint64_t dc_attr = 0;
                if (get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
                {
                    c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_rop2_offset, &rop2, sizeof(rop2));
                }
                return rop2;
            }

            // An R2_* code minus one is the operation's truth table, indexed by (pen bit << 1) | destination bit.
            uint32_t apply_rop2(const uint8_t rop2, const uint32_t pen, const uint32_t destination)
            {
                const auto table = static_cast<uint32_t>(rop2 - 1);
                uint32_t result = 0;
                if ((table & 1) != 0)
                {
                    result |= ~pen & ~destination;
                }
                if ((table & 2) != 0)
                {
                    result |= ~pen & destination;
                }
                if ((table & 4) != 0)
                {
                    result |= pen & ~destination;
                }
                if ((table & 8) != 0)
                {
                    result |= pen & destination;
                }
                return 0xFF000000u | (result & 0x00FFFFFFu);
            }

            void fill_rect_rop2(const syscall_context& c, gdi_bitmap_surface& surface, const gdi::clip_region& visible, const int64_t left,
                                const int64_t top, const int64_t right, const int64_t bottom, const uint32_t color, const uint8_t rop2)
            {
                const auto area = clamped_to_surface(surface, left, top, right, bottom);
                if (!transfer_dib(c, surface, area, dib_transfer::load))
                {
                    return;
                }
                visible.for_each_span(area, [&](const LONG x_begin, const LONG x_end, const LONG y) {
                    auto* row = surface_row(surface, y);
                    for (auto x = x_begin; x < x_end; ++x)
                    {
                        row[x] = apply_rop2(rop2, color, row[x]);
                    }
                });
                transfer_dib(c, surface, area, dib_transfer::store);
            }

            // The outline is the closed polyline through the corners (left, top) and (right - 1, bottom - 1), each
            // segment drawn without its last pixel, so a 1x1 rectangle draws nothing and every pixel is hit once.
            void draw_rectangle_outline(const syscall_context& c, gdi_bitmap_surface& surface, const gdi::clip_region& visible,
                                        const int64_t left, const int64_t top, const int64_t right, const int64_t bottom,
                                        const uint32_t color, const uint8_t rop2)
            {
                const auto right_edge = right - 1;
                const auto bottom_edge = bottom - 1;
                if (right_edge < left || bottom_edge < top || (right_edge == left && bottom_edge == top))
                {
                    return;
                }

                fill_rect_rop2(c, surface, visible, left, top, right, top + 1, color, rop2);
                if (bottom_edge > top)
                {
                    fill_rect_rop2(c, surface, visible, left, bottom_edge, right, bottom, color, rop2);
                }
                fill_rect_rop2(c, surface, visible, left, top + 1, left + 1, bottom_edge, color, rop2);
                if (right_edge > left)
                {
                    fill_rect_rop2(c, surface, visible, right_edge, top + 1, right, bottom_edge, color, rop2);
                }
            }

            void delete_batched_object(const syscall_context& c, const uint32_t handle_value, const uint8_t base_type)
            {
                GDI_HANDLE_ENTRY64 entry{};
                uint64_t entry_addr = 0;
                if (read_gdi_entry_for_handle(c, handle_value, entry, entry_addr) && entry.Type == base_type)
                {
                    handle_NtGdiDeleteObjectApp(c, handle_value);
                }
            }

            constexpr uint32_t k_dcb_reset = 0x1;
            constexpr uint32_t k_dcb_accumulate = 0x2;
            constexpr uint32_t k_dcb_enable = 0x4;
            constexpr uint32_t k_dcb_disable = 0x8;
            constexpr uint32_t k_dcb_windowmgr = 0x8000;

            const gdi_bitmap_surface* memory_dc_surface(const syscall_context& c, const gdi_dc_state& dc_state)
            {
                if (!dc_state.is_memory_dc)
                {
                    return nullptr;
                }

                const auto surface = c.proc.gdi_bitmap_surfaces.find(dc_state.selected_bitmap);
                return surface != c.proc.gdi_bitmap_surfaces.end() ? &surface->second : nullptr;
            }

            void reset_bounds(gdi_dc_bounds& bounds)
            {
                const auto enabled = bounds.enabled;
                bounds = {};
                bounds.emptied = true;
                bounds.enabled = enabled;
            }

            void accumulate_bounds(gdi_dc_bounds& bounds, const int32_t left, const int32_t top, const int32_t right, const int32_t bottom)
            {
                if (bounds.emptied)
                {
                    bounds.left = left;
                    bounds.top = top;
                    bounds.right = right;
                    bounds.bottom = bottom;
                    bounds.emptied = false;
                }
                else
                {
                    bounds.left = (std::min)(bounds.left, left);
                    bounds.top = (std::min)(bounds.top, top);
                    bounds.right = (std::max)(bounds.right, right);
                    bounds.bottom = (std::max)(bounds.bottom, bottom);
                }
            }

            bool bounds_accumulated(const gdi_dc_bounds& bounds)
            {
                return bounds.left < bounds.right && bounds.top < bounds.bottom;
            }

            RECT bounds_rect(const gdi_dc_bounds& bounds, const gdi_bitmap_surface* surface)
            {
                if (!bounds_accumulated(bounds))
                {
                    return {.left = 0, .top = 0, .right = 0, .bottom = 0};
                }

                RECT rect{.left = bounds.left, .top = bounds.top, .right = bounds.right, .bottom = bounds.bottom};
                if (surface)
                {
                    rect.left = (std::max<LONG>)(rect.left, 0);
                    rect.top = (std::max<LONG>)(rect.top, 0);
                    rect.right = (std::min<LONG>)(rect.right, static_cast<LONG>(surface->width));
                    rect.bottom = (std::min<LONG>)(rect.bottom, static_cast<LONG>(surface->height));
                }

                return rect;
            }

            void accumulate_drawing_bounds(const syscall_context& c, const hdc dc, const int64_t left, const int64_t top,
                                           const int64_t right, const int64_t bottom)
            {
                const auto dc_state = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
                if (dc_state == c.proc.gdi_dc_states.end())
                {
                    return;
                }

                const auto* surface = memory_dc_surface(c, dc_state->second);
                if (!surface)
                {
                    return;
                }

                const auto to_int32 = [](const int64_t value) {
                    return static_cast<int32_t>(
                        std::clamp<int64_t>(value, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()));
                };

                const auto left_edge = to_int32((std::min)(left, right));
                const auto top_edge = to_int32((std::min)(top, bottom));
                const auto right_edge = to_int32((std::max)(left, right));
                const auto bottom_edge = to_int32((std::max)(top, bottom));

                auto& application_bounds = dc_state->second.application_bounds;
                if (application_bounds.enabled)
                {
                    accumulate_bounds(application_bounds, left_edge, top_edge, right_edge, bottom_edge);
                }

                auto& window_manager_bounds = dc_state->second.window_manager_bounds;
                if (window_manager_bounds.enabled)
                {
                    accumulate_bounds(window_manager_bounds, left_edge, top_edge, right_edge, bottom_edge);
                }
            }

            template <typename Batch>
            bool flush_gdi_text_batch(const syscall_context& c, const Batch& batch)
            {
                const auto batch_offset = batch.Offset & ~k_gdibs_no_rect;
                if (batch_offset == 0 || batch_offset > sizeof(batch.Buffer))
                {
                    return true;
                }

                const auto dc = static_cast<hdc>(batch.HDC);
                gdi_dc_state* dc_state = nullptr;
                gdi_bitmap_surface* surface = nullptr;
                int32_t origin_x = 0;
                int32_t origin_y = 0;
                uint32_t present_handle = 0;
                gdi::clip_region visible{};
                (void)get_dc_state_and_draw_target(c, dc, dc_state, surface, origin_x, origin_y, visible, &present_handle);
                // GDI flushes before changing the window origin, but each record carries its own viewport origin.
                const auto base = surface ? window_offset(c, drawing_dc_attr(c, dc)) : drawing_offset{};

                const auto* bytes = reinterpret_cast<const uint8_t*>(batch.Buffer);
                size_t offset = 0;
                while (offset + sizeof(gdi_batch_header) <= batch_offset)
                {
                    const auto* header = reinterpret_cast<const gdi_batch_header*>(bytes + offset);
                    if (header->size <= 0 || offset + static_cast<size_t>(header->size) > batch_offset)
                    {
                        break;
                    }

                    if (dc_state && header->cmd == k_gdi_batch_cmd_select_clip_region &&
                        static_cast<size_t>(header->size) >= sizeof(gdi_batch_select_clip_region))
                    {
                        gdi_batch_select_clip_region selection{};
                        std::memcpy(&selection, bytes + offset, sizeof(selection));
                        if (select_batched_clip_region(c, *dc_state, selection) && surface)
                        {
                            visible = get_effective_dc_clip(c, *dc_state, POINT{.x = origin_x, .y = origin_y}).value_or(gdi::clip_region{});
                        }
                    }
                    else if (header->cmd == k_gdi_batch_cmd_select_font &&
                             static_cast<size_t>(header->size) >= sizeof(gdi_batch_select_font))
                    {
                        gdi_batch_select_font selection{};
                        std::memcpy(&selection, bytes + offset, sizeof(selection));
                        (void)select_dc_font(c, dc, static_cast<uint32_t>(selection.font));
                    }
                    else if ((header->cmd == k_gdi_batch_cmd_delete_object || header->cmd == k_gdi_batch_cmd_delete_region) &&
                             static_cast<size_t>(header->size) >= sizeof(gdi_batch_delete_object))
                    {
                        gdi_batch_delete_object delete_object{};
                        std::memcpy(&delete_object, bytes + offset, sizeof(delete_object));
                        delete_batched_object(c, static_cast<uint32_t>(delete_object.handle),
                                              header->cmd == k_gdi_batch_cmd_delete_object ? k_gdi_brush_type : k_gdi_region_type);
                    }
                    else if (surface && header->cmd == k_gdi_batch_cmd_text_out &&
                             static_cast<size_t>(header->size) >= offsetof(gdi_batch_text_out, string))
                    {
                        const auto* text_out = reinterpret_cast<const gdi_batch_text_out*>(header);
                        const auto offset_on_dc = base.shifted(text_out->viewport_org);
                        const auto shift = offset_on_dc.shifted({.x = origin_x, .y = origin_y});
                        const auto clip_rect = shift.translate(text_out->rect);
                        const auto has_rect = (text_out->options & k_gdibs_no_rect) == 0;
                        if ((text_out->options & ETO_OPAQUE) != 0 && has_rect)
                        {
                            fill_rect(c, *surface, visible, clip_rect.left, clip_rect.top, clip_rect.right, clip_rect.bottom,
                                      colorref_to_bgra(text_out->background));
                            const auto bounds = offset_on_dc.translate(text_out->rect);
                            accumulate_drawing_bounds(c, dc, bounds.left, bounds.top, bounds.right, bounds.bottom);
                        }

                        // The payload after `string` holds the text, then the advances; with ETO_PDY each character
                        // contributes two LONGs (x and y), so the advance block doubles. dx_offset is 0 without
                        // advances and otherwise the text size rounded up to a ULONG (GDIBSTEXTOUT::Size). The guest
                        // controls the batch, so both parts are checked to fit inside this command before being read.
                        const auto payload_capacity = static_cast<size_t>(header->size) - offsetof(gdi_batch_text_out, string);
                        const auto dx_offset = static_cast<size_t>(text_out->dx_offset);
                        const auto text_bytes = static_cast<size_t>(text_out->count) * sizeof(char16_t);
                        const auto pdy = (text_out->options & k_eto_pdy) != 0;
                        const auto advance_count = static_cast<size_t>(text_out->count) * (pdy ? 2 : 1);
                        const auto dx_bytes = dx_offset != 0 ? advance_count * sizeof(int32_t) : 0;
                        if (text_bytes <= payload_capacity &&
                            (dx_offset == 0 ||
                             (dx_offset >= text_bytes && dx_offset <= payload_capacity && dx_bytes <= payload_capacity - dx_offset)))
                        {
                            std::u16string text(text_out->count, u'\0');
                            std::memcpy(text.data(), text_out->string.data(), text_bytes);
                            std::vector<int32_t> advances{};
                            if (dx_offset != 0)
                            {
                                advances.resize(advance_count);
                                std::memcpy(advances.data(), reinterpret_cast<const std::byte*>(text_out->string.data()) + dx_offset,
                                            dx_bytes);
                            }

                            try
                            {
                                // The record carries the font that was selected when the call was batched; only fall
                                // back to the DC's current font when that handle no longer maps to a LOGFONT.
                                auto logfont = logfont_for_handle(c, static_cast<uint32_t>(text_out->font));
                                if (!logfont)
                                {
                                    logfont = logfont_for_dc(c, dc);
                                }
                                const auto input = (text_out->options & k_eto_glyph_index) != 0 ? gdi_text::glyph_input::indices
                                                                                                : gdi_text::glyph_input::characters;
                                const auto run = layout_for_logfont(c, logfont, text, input, advances, pdy);
                                const auto origin = align_text_origin(text_out->x + shift.x, text_out->y + shift.y, text_out->text_align,
                                                                      run.width, run.ascent, run.descent);
                                draw_text_run(c, *surface, visible, run, text, advances, pdy, origin,
                                              colorref_to_bgra(text_out->foreground), colorref_to_bgra(text_out->background),
                                              text_out->bk_mode == k_bk_mode_opaque,
                                              has_rect && (text_out->options & ETO_CLIPPED) != 0 ? &clip_rect : nullptr);
                            }
                            catch (...)
                            {
                            }
                        }
                    }
                    else if (surface && header->cmd == k_gdi_batch_cmd_text_out_rect &&
                             static_cast<size_t>(header->size) >= sizeof(gdi_batch_text_out_rect))
                    {
                        const auto* text_out_rect = reinterpret_cast<const gdi_batch_text_out_rect*>(header);
                        if ((text_out_rect->options & ETO_OPAQUE) != 0)
                        {
                            const auto rect = base.shifted(text_out_rect->viewport_org).translate(text_out_rect->rect);
                            fill_rect(c, *surface, visible, static_cast<int64_t>((std::min)(rect.left, rect.right)) + origin_x,
                                      static_cast<int64_t>((std::min)(rect.top, rect.bottom)) + origin_y,
                                      static_cast<int64_t>((std::max)(rect.left, rect.right)) + origin_x,
                                      static_cast<int64_t>((std::max)(rect.top, rect.bottom)) + origin_y,
                                      colorref_to_bgra(text_out_rect->background));
                            accumulate_drawing_bounds(c, dc, rect.left, rect.top, rect.right, rect.bottom);
                        }
                    }
                    else if (surface && header->cmd == k_gdi_batch_cmd_poly_pat_blt &&
                             static_cast<size_t>(header->size) >= k_gdi_poly_pat_blt_rect_offset)
                    {
                        uint32_t declared_count{};
                        POINTL viewport{};
                        std::memcpy(&declared_count, bytes + offset + offsetof(gdi_batch_poly_pat_blt, count), sizeof(declared_count));
                        std::memcpy(&viewport, bytes + offset + offsetof(gdi_batch_poly_pat_blt, viewport_org), sizeof(viewport));
                        const auto shift = base.shifted(viewport);

                        const auto available_rects =
                            (static_cast<size_t>(header->size) - k_gdi_poly_pat_blt_rect_offset) / k_gdi_pat_rect_size;
                        const auto rect_count = declared_count == 0 ? available_rects : std::min<size_t>(declared_count, available_rects);
                        for (size_t i = 0; i < rect_count; ++i)
                        {
                            const auto rect_offset = offset + k_gdi_poly_pat_blt_rect_offset + (i * k_gdi_pat_rect_size);
                            gdi_batch_pat_rect rect{};
                            uint64_t brush = 0;
                            std::memcpy(&rect, bytes + rect_offset, sizeof(rect));
                            brush = rect.brush;

                            const auto color =
                                brush != 0 ? get_brush_color_in_dc(c, dc, static_cast<uint32_t>(brush)) : get_dc_brush_color(c, dc);
                            if (color)
                            {
                                const auto left = rect.x + shift.x;
                                const auto top = rect.y + shift.y;
                                fill_rect(c, *surface, visible, left + origin_x, top + origin_y, left + rect.width + origin_x,
                                          top + rect.height + origin_y, *color);
                                if (rect.width != 0 && rect.height != 0)
                                {
                                    accumulate_drawing_bounds(c, dc, left, top, left + rect.width, top + rect.height);
                                }
                            }
                        }
                    }

                    offset += static_cast<size_t>(header->size);
                }

                if (surface)
                {
                    present_win_surface(c, present_handle, surface);
                }
                return true;
            }

            void seed_user_system_color_brushes(const syscall_context& c)
            {
                constexpr size_t k_brush_seed_count =
                    USER_NUM_SYSCOLORS < USER_SERVERINFO_BRUSH_SLOT_COUNT ? USER_NUM_SYSCOLORS : USER_SERVERINFO_BRUSH_SLOT_COUNT;

                std::array<uint64_t, k_brush_seed_count> system_brushes{};
                uint64_t client_drawing_brush = 0;
                bool needs_seed = false;

                c.proc.user_handles.get_server_info().access([&](USER_SERVERINFO& server_info) {
                    std::ranges::copy(k_default_system_colors, server_info.systemColors);
                    for (size_t i = 0; i < system_brushes.size(); ++i)
                    {
                        system_brushes[i] = server_info.ahbrSystem[i];
                        if (system_brushes[i] == 0)
                        {
                            needs_seed = true;
                        }
                    }

                    client_drawing_brush = server_info.ahbrSystem[k_user_client_drawing_brush_index];
                    if (client_drawing_brush == 0)
                    {
                        needs_seed = true;
                    }
                });

                if (!needs_seed)
                {
                    return;
                }

                for (auto& brush : system_brushes)
                {
                    if (brush != 0)
                    {
                        continue;
                    }

                    const uint32_t handle = allocate_gdi_object(c, k_gdi_brush_type, k_gdi_brush_attr_size, false);
                    if (handle != 0)
                    {
                        brush = handle;
                    }
                }

                const auto system_brush_count = std::min(system_brushes.size(), k_default_system_colors.size());
                for (size_t i = 0; i < system_brush_count; ++i)
                {
                    if (system_brushes[i] != 0)
                    {
                        set_gdi_object_color(c, static_cast<uint32_t>(system_brushes[i]), k_gdi_brush_type, k_default_system_colors[i]);
                    }
                }

                if (client_drawing_brush == 0)
                {
                    const uint32_t handle = allocate_gdi_object(c, k_gdi_brush_type, k_gdi_brush_attr_size, false);
                    if (handle != 0)
                    {
                        client_drawing_brush = handle;
                    }
                }
                if (client_drawing_brush != 0)
                {
                    set_gdi_object_color(c, static_cast<uint32_t>(client_drawing_brush), k_gdi_brush_type, k_default_system_colors[15]);
                }

                c.proc.user_handles.get_server_info().access([&](USER_SERVERINFO& server_info) {
                    for (size_t i = 0; i < system_brushes.size(); ++i)
                    {
                        if (server_info.ahbrSystem[i] == 0)
                        {
                            server_info.ahbrSystem[i] = system_brushes[i];
                        }
                    }

                    if (server_info.ahbrSystem[k_user_client_drawing_brush_index] == 0)
                    {
                        server_info.ahbrSystem[k_user_client_drawing_brush_index] = client_drawing_brush;
                    }
                });
            }

            uint32_t stock_brush_color(const uint32_t index)
            {
                switch (index)
                {
                case k_stock_ltgray_brush_index:
                    return 0x00C0C0C0u;
                case k_stock_gray_brush_index:
                    return 0x00808080u;
                case k_stock_dkgray_brush_index:
                    return 0x00404040u;
                case k_stock_black_brush_index:
                    return 0x00000000u;
                default:
                    return 0x00FFFFFFu;
                }
            }

            void seed_gdi_stock_objects(const syscall_context& c)
            {
                struct stock_seed
                {
                    uint32_t index;
                    uint8_t type;
                    uint32_t attr_size;
                    bool mirror_to_default_gui_slot;
                };

                constexpr std::array<EMU_PALETTEENTRY, 20> default_palette_entries = {
                    EMU_PALETTEENTRY{.peRed = 0x00, .peGreen = 0x00, .peBlue = 0x00, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0x80, .peGreen = 0x00, .peBlue = 0x00, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0x00, .peGreen = 0x80, .peBlue = 0x00, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0x80, .peGreen = 0x80, .peBlue = 0x00, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0x00, .peGreen = 0x00, .peBlue = 0x80, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0x80, .peGreen = 0x00, .peBlue = 0x80, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0x00, .peGreen = 0x80, .peBlue = 0x80, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0xC0, .peGreen = 0xC0, .peBlue = 0xC0, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0xC0, .peGreen = 0xDC, .peBlue = 0xC0, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0xA6, .peGreen = 0xCA, .peBlue = 0xF0, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0xFF, .peGreen = 0xFB, .peBlue = 0xF0, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0xA0, .peGreen = 0xA0, .peBlue = 0xA4, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0x80, .peGreen = 0x80, .peBlue = 0x80, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0xFF, .peGreen = 0x00, .peBlue = 0x00, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0x00, .peGreen = 0xFF, .peBlue = 0x00, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0xFF, .peGreen = 0xFF, .peBlue = 0x00, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0x00, .peGreen = 0x00, .peBlue = 0xFF, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0xFF, .peGreen = 0x00, .peBlue = 0xFF, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0x00, .peGreen = 0xFF, .peBlue = 0xFF, .peFlags = 0x00},
                    EMU_PALETTEENTRY{.peRed = 0xFF, .peGreen = 0xFF, .peBlue = 0xFF, .peFlags = 0x00},
                };

                constexpr std::array<stock_seed, 19> seeds = {
                    stock_seed{
                        .index = k_stock_white_brush_index,
                        .type = k_gdi_brush_type,
                        .attr_size = k_gdi_brush_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_ltgray_brush_index,
                        .type = k_gdi_brush_type,
                        .attr_size = k_gdi_brush_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_gray_brush_index,
                        .type = k_gdi_brush_type,
                        .attr_size = k_gdi_brush_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_dkgray_brush_index,
                        .type = k_gdi_brush_type,
                        .attr_size = k_gdi_brush_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_black_brush_index,
                        .type = k_gdi_brush_type,
                        .attr_size = k_gdi_brush_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_null_brush_index,
                        .type = k_gdi_brush_type,
                        .attr_size = k_gdi_brush_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_white_pen_index,
                        .type = k_gdi_pen_type,
                        .attr_size = k_gdi_pen_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_black_pen_index,
                        .type = k_gdi_pen_type,
                        .attr_size = k_gdi_pen_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_null_pen_index,
                        .type = k_gdi_pen_type,
                        .attr_size = k_gdi_pen_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_oem_fixed_font_index,
                        .type = k_gdi_font_type,
                        .attr_size = k_gdi_font_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_ansi_fixed_font_index,
                        .type = k_gdi_font_type,
                        .attr_size = k_gdi_font_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_ansi_var_font_index,
                        .type = k_gdi_font_type,
                        .attr_size = k_gdi_font_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_system_font_index,
                        .type = k_gdi_font_type,
                        .attr_size = k_gdi_font_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_device_default_font_index,
                        .type = k_gdi_font_type,
                        .attr_size = k_gdi_font_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_default_palette,
                        .type = k_gdi_palette_type,
                        .attr_size = k_gdi_palette_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_system_fixed_font_index,
                        .type = k_gdi_font_type,
                        .attr_size = k_gdi_font_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_default_gui_font_index,
                        .type = k_gdi_font_type,
                        .attr_size = k_gdi_font_attr_size,
                        .mirror_to_default_gui_slot = true,
                    },
                    stock_seed{
                        .index = k_stock_dc_brush_index,
                        .type = k_gdi_brush_type,
                        .attr_size = k_gdi_brush_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                    stock_seed{
                        .index = k_stock_dc_pen_index,
                        .type = k_gdi_pen_type,
                        .attr_size = k_gdi_pen_attr_size,
                        .mirror_to_default_gui_slot = false,
                    },
                };

                for (const auto& seed : seeds)
                {
                    if (read_gdi_object_slot(c, seed.index) != 0)
                    {
                        continue;
                    }

                    const uint32_t handle = allocate_gdi_object(c, seed.type, seed.attr_size);
                    if (handle == 0)
                    {
                        continue;
                    }

                    const uint64_t handle64 = handle;
                    write_gdi_object_slot(c, seed.index, handle64);
                    uint64_t attr = 0;
                    if (seed.type == k_gdi_brush_type && get_gdi_object_address(c, handle, k_gdi_brush_type, attr))
                    {
                        if (seed.index == k_stock_null_brush_index)
                        {
                            write_gdi_brush_attr(c, attr, {.style = k_bs_null, .color = 0, .hatch = 0});
                        }
                        else
                        {
                            write_gdi_brush_attr(c, attr, {.style = k_bs_solid, .color = stock_brush_color(seed.index), .hatch = 0});
                        }
                    }
                    else if (seed.type == k_gdi_pen_type && get_gdi_object_address(c, handle, k_gdi_pen_type, attr))
                    {
                        if (seed.index == k_stock_null_pen_index)
                        {
                            write_gdi_pen_attr(c, attr, {.style = k_ps_null, .width = 1, .color = 0});
                        }
                        else
                        {
                            const uint32_t color = seed.index == k_stock_white_pen_index ? 0x00FFFFFFu : 0x00000000u;
                            write_gdi_pen_attr(c, attr, {.style = k_ps_solid, .width = 0, .color = color});
                        }
                    }
                    else if (seed.type == k_gdi_font_type)
                    {
                        c.proc.gdi_fonts[handle] = stock_font_logfont(seed.index);
                    }
                    else if (seed.type == k_gdi_palette_type)
                    {
                        c.proc.gdi_palettes[handle].assign(default_palette_entries.begin(), default_palette_entries.end());
                    }

                    if (seed.mirror_to_default_gui_slot)
                    {
                        write_gdi_object96_slot(c, k_stock_default_gui_font_index, handle64);
                    }
                }

                if (read_gdi_object_slot(c, k_stock_bitmap_index) == 0)
                {
                    write_gdi_object_slot(c, k_stock_bitmap_index, ensure_memory_dc_default_bitmap(c));
                }

                if (read_gdi_object96_slot(c, k_stock_default_gui_font_index) == 0)
                {
                    const auto default_gui_font = read_gdi_object_slot(c, k_stock_default_gui_font_index);
                    if (default_gui_font != 0)
                    {
                        write_gdi_object96_slot(c, k_stock_default_gui_font_index, default_gui_font);
                    }
                }

                seed_user_system_color_brushes(c);
            }

            struct gdi_cached_matrix
            {
                float m11{1.0f};
                float m12{};
                float m21{};
                float m22{1.0f};
                float dx{};
                float dy{};
                int32_t fixed_dx{};
                int32_t fixed_dy{};
                uint32_t flags{0x42};
            };

            static_assert(sizeof(gdi_cached_matrix) == k_gdi_dc_attr_device_to_world_offset - k_gdi_dc_attr_world_to_device_offset);

            std::optional<uint64_t> find_mapping_dc_attr(const syscall_context& c, const hdc dc)
            {
                uint64_t dc_attr{};
                if (!c.proc.gdi_dc_states.contains(static_cast<uint32_t>(dc)) ||
                    !get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
                {
                    return std::nullopt;
                }

                return dc_attr;
            }

            gdi::display_metrics display_metrics_of(const process_context& proc)
            {
                return {.width = proc.display_width, .height = proc.display_height, .dpi = k_default_dpi};
            }

            std::optional<gdi::dc_mapping> load_dc_mapping(const syscall_context& c, const uint64_t dc_attr)
            {
                gdi::dc_mapping mapping{};
                auto& memory = c.win_emu.memory;
                if (!memory.try_read_memory(dc_attr + k_gdi_dc_attr_map_mode_offset, &mapping.map_mode, sizeof(mapping.map_mode)) ||
                    !memory.try_read_memory(dc_attr + k_gdi_dc_attr_window_org_x_offset, &mapping.window_org.x, sizeof(int32_t)) ||
                    !memory.try_read_memory(dc_attr + k_gdi_dc_attr_window_org_y_offset, &mapping.window_org.y, sizeof(int32_t)) ||
                    !memory.try_read_memory(dc_attr + k_gdi_dc_attr_window_ext_offset, &mapping.window_ext, sizeof(mapping.window_ext)) ||
                    !memory.try_read_memory(dc_attr + k_gdi_dc_attr_viewport_org_offset, &mapping.viewport_org,
                                            sizeof(mapping.viewport_org)) ||
                    !memory.try_read_memory(dc_attr + k_gdi_dc_attr_viewport_ext_offset, &mapping.viewport_ext,
                                            sizeof(mapping.viewport_ext)))
                {
                    return std::nullopt;
                }

                gdi::fit_isotropic_viewport(mapping);
                return mapping;
            }

            std::optional<RECT> map_dc_clip_rect(const syscall_context& c, const hdc dc, const RECT& rect, const bool to_device)
            {
                const auto attr = find_mapping_dc_attr(c, dc);
                const auto mapping = attr ? load_dc_mapping(c, *attr) : std::nullopt;
                if (!mapping)
                {
                    return std::nullopt;
                }

                const auto convert = to_device ? gdi::logical_to_device : gdi::device_to_logical;
                const auto first = convert(*mapping, {rect.left, rect.top});
                const auto second = convert(*mapping, {rect.right, rect.bottom});
                if (!first || !second)
                {
                    return std::nullopt;
                }

                if (!to_device)
                {
                    return RECT{.left = first->x, .top = first->y, .right = second->x, .bottom = second->y};
                }
                return RECT{.left = std::min(first->x, second->x),
                            .top = std::min(first->y, second->y),
                            .right = std::max(first->x, second->x),
                            .bottom = std::max(first->y, second->y)};
            }

            // gdi32 trusts its cached matrices whenever flXform is clean, so a change made here has to stay dirty.
            bool store_dc_mapping(const syscall_context& c, const uint64_t dc_attr, const gdi::dc_mapping& mapping)
            {
                uint32_t xform_flags{};
                if (!c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_xform_flags_offset, &xform_flags, sizeof(xform_flags)))
                {
                    return false;
                }

                xform_flags |= k_gdi_xform_page_translation_changed;
                return c.emu.try_write_memory(dc_attr + k_gdi_dc_attr_map_mode_offset, &mapping.map_mode, sizeof(mapping.map_mode)) &&
                       c.emu.try_write_memory(dc_attr + k_gdi_dc_attr_window_ext_offset, &mapping.window_ext, sizeof(mapping.window_ext)) &&
                       c.emu.try_write_memory(dc_attr + k_gdi_dc_attr_viewport_ext_offset, &mapping.viewport_ext,
                                              sizeof(mapping.viewport_ext)) &&
                       c.emu.try_write_memory(dc_attr + k_gdi_dc_attr_xform_flags_offset, &xform_flags, sizeof(xform_flags));
            }

            void initialize_dc_mapping(const syscall_context& c, const uint64_t dc_attr)
            {
                const gdi::dc_mapping mapping{};
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_map_mode_offset, &mapping.map_mode, sizeof(mapping.map_mode));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_window_ext_offset, &mapping.window_ext, sizeof(mapping.window_ext));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_viewport_ext_offset, &mapping.viewport_ext, sizeof(mapping.viewport_ext));

                const gdi_cached_matrix identity{};
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_world_to_device_offset, &identity, sizeof(identity));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_device_to_world_offset, &identity, sizeof(identity));
            }

            void initialize_dc_attr(const syscall_context& c, const uint64_t dc_attr)
            {
                std::array<uint8_t, k_gdi_dc_attr_size> zeroed{};
                c.emu.write_memory(dc_attr, zeroed.data(), zeroed.size());
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_dirty_offset, &k_gdi_dirty_charset, sizeof(k_gdi_dirty_charset));
                initialize_dc_mapping(c, dc_attr);
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_rop2_offset, &k_r2_copypen, sizeof(k_r2_copypen));

                constexpr int32_t compatible_graphics_mode = 1;
                constexpr int32_t alternate_fill_mode = 1;
                constexpr int32_t black_on_white_stretch_mode = 1;
                constexpr uint32_t default_dpi_scale_value = 1;
                constexpr std::array<uint8_t, 3> default_dc_modes{k_bk_mode_opaque, alternate_fill_mode, black_on_white_stretch_mode};
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_dpi_scale_value_offset, &default_dpi_scale_value,
                                   sizeof(default_dpi_scale_value));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_graphics_mode_offset, &compatible_graphics_mode,
                                   sizeof(compatible_graphics_mode));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_background_mode_byte_offset, &default_dc_modes[0], sizeof(default_dc_modes[0]));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_fill_mode_byte_offset, &default_dc_modes[1], sizeof(default_dc_modes[1]));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_stretch_mode_byte_offset, &default_dc_modes[2], sizeof(default_dc_modes[2]));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_fill_mode_offset, &alternate_fill_mode, sizeof(alternate_fill_mode));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_stretch_mode_offset, &black_on_white_stretch_mode,
                                   sizeof(black_on_white_stretch_mode));

                constexpr uint32_t white = 0x00FFFFFFu;
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_dc_brush_color_offset, &white, sizeof(white));

                // A new DC draws opaque text on white; gdi32 batches text with the realized background color.
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_background_color_offset, &white, sizeof(white));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_realized_background_color_offset, &white, sizeof(white));

                // gdi32 reads the background mode straight from DC_ATTR without a syscall; a new DC starts opaque.
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_bk_mode_offset, &k_bk_mode_opaque, sizeof(k_bk_mode_opaque));

                const std::array<std::pair<uint32_t, uint32_t>, 3> default_objects{{
                    {k_stock_system_font_index, k_gdi_dc_attr_font_offset},
                    {k_stock_white_brush_index, k_gdi_dc_attr_hbrush_offset},
                    {k_stock_black_pen_index, k_gdi_dc_attr_hpen_offset},
                }};
                for (const auto& [stock_index, attr_offset] : default_objects)
                {
                    const uint64_t stock_object = read_gdi_object_slot(c, stock_index);
                    if (stock_object != 0)
                    {
                        const auto handle_value = static_cast<uint32_t>(stock_object);
                        c.emu.write_memory(dc_attr + attr_offset, &handle_value, sizeof(handle_value));
                    }
                }
            }

            uint32_t allocate_gdi_dc(const syscall_context& c, uint64_t& dc_attr)
            {
                seed_gdi_stock_objects(c);

                dc_attr = allocate_gdi_user_block(c, k_gdi_dc_attr_size);
                if (dc_attr == 0)
                {
                    return 0;
                }

                initialize_dc_attr(c, dc_attr);
                const auto handle_value = allocate_gdi_handle(c, k_gdi_dc_type, dc_attr, dc_attr);
                if (handle_value != 0)
                {
                    auto& state = c.proc.gdi_dc_states[handle_value];
                    state = {};
                    c.emu.read_memory(dc_attr + k_gdi_dc_attr_font_offset, &state.selected_font, sizeof(state.selected_font));
                }
                else
                {
                    c.win_emu.memory.release_memory(dc_attr, 0);
                    dc_attr = 0;
                }
                return handle_value;
            }

            uint32_t create_gdi_bitmap_surface(const syscall_context& c, const uint32_t width, const uint32_t height,
                                               const uint32_t fill = k_default_bitmap_fill,
                                               gdi_bitmap_surface** const created_surface = nullptr)
            {
                if (created_surface != nullptr)
                {
                    *created_surface = nullptr;
                }

                const auto handle_value = allocate_gdi_object(c, k_gdi_bitmap_type, k_gdi_bitmap_attr_size);
                if (handle_value == 0)
                {
                    return 0;
                }

                auto& surface = c.proc.gdi_bitmap_surfaces[handle_value];
                surface.width = width;
                surface.height = height;
                surface.pixels.assign(static_cast<size_t>(width) * static_cast<size_t>(height), fill);
                if (created_surface != nullptr)
                {
                    *created_surface = &surface;
                }
                return handle_value;
            }

            uint32_t ensure_memory_dc_default_bitmap(const syscall_context& c)
            {
                const auto default_bitmap = c.proc.gdi_memory_dc_default_bitmap_handle;
                if (default_bitmap != 0 && c.proc.gdi_bitmap_surfaces.contains(default_bitmap))
                {
                    return default_bitmap;
                }

                gdi_bitmap_surface* surface = nullptr;
                const auto created_bitmap = create_gdi_bitmap_surface(c, 1, 1, 0xFF000000u, &surface);
                if (surface != nullptr)
                {
                    surface->guest_bpp = 1;
                }

                c.proc.gdi_memory_dc_default_bitmap_handle = created_bitmap;
                return created_bitmap;
            }

            hdc ensure_default_hdc(const syscall_context& c)
            {
                if (c.proc.gdi_default_dc_handle != 0)
                {
                    return c.proc.gdi_default_dc_handle;
                }

                uint64_t dc_attr = 0;
                const uint32_t handle_value = allocate_gdi_dc(c, dc_attr);
                if (handle_value == 0)
                {
                    return 0;
                }

                c.proc.gdi_default_dc_handle = handle_value;
                return handle_value;
            }

            constexpr uint32_t k_raster_cap_bitblt = 0x0001;
            constexpr uint32_t k_raster_cap_bitmap64 = 0x0008;
            constexpr uint32_t k_raster_cap_gdi20_output = 0x0010;
            constexpr uint32_t k_raster_cap_di_bitmap = 0x0080;
            constexpr uint32_t k_raster_cap_dib_to_device = 0x0200;
            constexpr uint32_t k_raster_cap_stretchblt = 0x0800;
            constexpr uint32_t k_raster_cap_stretchdib = 0x2000;

            uint32_t get_device_caps_value(const process_context& proc, const uint32_t index)
            {
                switch (index)
                {
                case 0: // DRIVERVERSION
                    return 0x4000;
                case 2: // TECHNOLOGY
                    return 1;
                case 16: // NUMBRUSHES
                case 18: // NUMPENS
                    return std::numeric_limits<uint32_t>::max();
                case 28: // CURVECAPS
                    return 0x1FF;
                case 30: // LINECAPS
                    return 0xFE;
                case 32: // POLYGONALCAPS
                    return 0xFF;
                case 34: // TEXTCAPS
                    return 0x7807;
                case 106: // NUMRESERVED
                    return 20;
                case 108: // COLORRES
                    return 24;
                case 4: // HORZSIZE
                    return (proc.display_width * 254) / (k_default_dpi * 10);
                case 6: // VERTSIZE
                    return (proc.display_height * 254) / (k_default_dpi * 10);
                case 8:    // HORZRES
                case 0x76: // DESKTOPHORZRES
                    return proc.display_width;
                case 0xA:  // VERTRES
                case 0x75: // DESKTOPVERTRES
                    return proc.display_height;
                case 12: // BITSPIXEL
                    return 32;
                case 14: // PLANES
                    return 1;
                case 24: // NUMCOLORS
                    return std::numeric_limits<uint32_t>::max();
                case 36: // CLIPCAPS
                    return 1;
                case 38: // RASTERCAPS
                    return k_raster_cap_bitblt | k_raster_cap_bitmap64 | k_raster_cap_gdi20_output | k_raster_cap_di_bitmap |
                           k_raster_cap_dib_to_device | k_raster_cap_stretchblt | k_raster_cap_stretchdib;
                case 0x28: // ASPECTX
                case 0x2A: // ASPECTY
                    return 36;
                case 0x2C: // ASPECTXY
                    return 51;
                case 0x58: // LOGPIXELSX
                case 0x5A: // LOGPIXELSY
                    return k_default_dpi;
                case 0x74: // VREFRESH
                    return proc.display_refresh_rate;
                default:
                    return 0;
                }
            }

            void write_device_caps(const syscall_context& c, const emulator_pointer caps_ptr, const size_t count)
            {
                static constexpr std::array<uint32_t, 9> k_cap_indices = {4, 6, 8, 0xA, 0x28, 0x2A, 0x2C, 0x58, 0x5A};

                std::vector<uint32_t> caps(count, 0);
                for (const auto index : k_cap_indices)
                {
                    if (index < caps.size())
                    {
                        caps[index] = get_device_caps_value(c.proc, index);
                    }
                }

                if (caps_ptr != 0)
                {
                    c.emu.write_memory(caps_ptr, caps.data(), caps.size() * sizeof(uint32_t));
                }
            }

            std::span<EMU_PALETTEENTRY> palette_range(std::vector<EMU_PALETTEENTRY>& palette, const uint16_t start, const uint16_t count)
            {
                if (start >= palette.size())
                {
                    return {};
                }

                return std::span{palette}.subspan(start, std::min<size_t>(count, palette.size() - start));
            }

            LONG read_palette_entries(const syscall_context& c, std::vector<EMU_PALETTEENTRY>& palette, const uint16_t start,
                                      const uint16_t count, const emulator_pointer entries)
            {
                const auto range = palette_range(palette, start, count);
                if (!c.win_emu.memory.try_write_memory(entries, range.data(), range.size_bytes()))
                {
                    return 0;
                }

                return static_cast<LONG>(range.size());
            }

            // AnimatePalette only replaces the entries that were created with PC_RESERVED.
            LONG write_palette_entries(const syscall_context& c, std::vector<EMU_PALETTEENTRY>& palette, const uint16_t start,
                                       const uint16_t count, const emulator_pointer entries, const bool reserved_only)
            {
                const auto range = palette_range(palette, start, count);
                std::vector<EMU_PALETTEENTRY> source(range.size());
                if (!c.win_emu.memory.try_read_memory(entries, source.data(), source.size() * sizeof(EMU_PALETTEENTRY)))
                {
                    return 0;
                }

                for (size_t i = 0; i < range.size(); ++i)
                {
                    if (!reserved_only || (range[i].peFlags & k_palette_entry_reserved) != 0)
                    {
                        range[i] = source[i];
                    }
                }

                return static_cast<LONG>(range.size());
            }

            uint32_t find_nearest_palette_index(const std::vector<EMU_PALETTEENTRY>& palette, const COLORREF color)
            {
                const auto distance = [color](const EMU_PALETTEENTRY& entry) {
                    const auto red = static_cast<int32_t>(entry.peRed) - static_cast<int32_t>(color & 0xFF);
                    const auto green = static_cast<int32_t>(entry.peGreen) - static_cast<int32_t>((color >> 8) & 0xFF);
                    const auto blue = static_cast<int32_t>(entry.peBlue) - static_cast<int32_t>((color >> 16) & 0xFF);
                    return red * red + green * green + blue * blue;
                };

                const auto nearest = std::ranges::min_element(palette, {}, distance);
                return static_cast<uint32_t>(std::distance(palette.begin(), nearest));
            }

            uint32_t get_gdi_object_size(const uint8_t type)
            {
                switch (type)
                {
                case k_gdi_palette_type:
                    return k_palette_object_size;
                case k_gdi_font_type:
                    return k_logfontw_size;
                case k_gdi_bitmap_type:
                    return k_bitmap64_size;
                case k_gdi_region_type:
                    return k_gdi_region_attr_size;
                default:
                    return 0;
                }
            }

            bool read_gdi_entry_for_handle(const syscall_context& c, const uint32_t handle_value, GDI_HANDLE_ENTRY64& entry,
                                           uint64_t& entry_addr)
            {
                const auto table = ensure_gdi_shared_table(c);
                if (table == 0)
                {
                    return false;
                }

                const uint32_t index = handle_value & 0xFFFF;
                if (index >= GDI_MAX_HANDLE_COUNT)
                {
                    return false;
                }

                entry_addr = table + (static_cast<uint64_t>(index) * sizeof(GDI_HANDLE_ENTRY64));
                const emulator_object<GDI_HANDLE_ENTRY64> entry_obj{c.emu, entry_addr};
                entry = entry_obj.read();

                const auto unique = static_cast<uint16_t>(handle_value >> 16);
                return entry.Type != 0 && entry.Unique == unique;
            }

            template <typename... Args>
            void dxgk_info(const syscall_context& c, const char* fmt, Args&&... args)
            {
#ifdef ENABLE_DXGK_LOGGING
                c.win_emu.log.info(fmt, std::forward<Args>(args)...);
#else
                (void)c;
                (void)fmt;
                ((void)args, ...);
#endif
            }

            template <typename... Args>
            void dxgk_warn(const syscall_context& c, const char* fmt, Args&&... args)
            {
#ifdef ENABLE_DXGK_LOGGING
                c.win_emu.log.warn(fmt, std::forward<Args>(args)...);
#else
                (void)c;
                (void)fmt;
                ((void)args, ...);
#endif
            }

            template <typename... Args>
            void dxgk_error(const syscall_context& c, const char* fmt, Args&&... args)
            {
#ifdef ENABLE_DXGK_LOGGING
                c.win_emu.log.error(fmt, std::forward<Args>(args)...);
#else
                (void)c;
                (void)fmt;
                ((void)args, ...);
#endif
            }

            std::optional<std::vector<uint8_t>> read_dxgk_private_data(const syscall_context& c, const uint64_t address,
                                                                       const uint32_t size)
            {
                if (size == 0)
                {
                    return std::vector<uint8_t>{};
                }
                if (address == 0)
                {
                    return std::nullopt;
                }
                const auto end = address + size;
                if (end < address)
                {
                    return std::nullopt;
                }

                for (auto cursor = address; cursor < end;)
                {
                    const auto region = c.win_emu.memory.get_region_info(cursor);
                    if (!region.is_committed || region.permissions.is_guarded() ||
                        (region.permissions.common & memory_permission::read) == memory_permission::none)
                    {
                        return std::nullopt;
                    }

                    const auto region_end = region.start + region.length;
                    if (region_end <= cursor)
                    {
                        return std::nullopt;
                    }
                    cursor = std::min(end, region_end);
                }

                std::vector<uint8_t> data(size);
                return c.emu.try_read_memory(address, data.data(), data.size()) ? std::optional{std::move(data)} : std::nullopt;
            }

            uint64_t infer_warp_allocation_size_from_private_data(const syscall_context& c, const uint64_t private_data,
                                                                  const uint32_t private_data_size, dxgk_state::surface_layout& surface)
            {
                if (private_data == 0 || private_data_size < 0x1C)
                {
                    return 0;
                }

                const auto kind = c.emu.read_memory<uint32_t>(private_data + 0x00);
                const auto width_or_size = c.emu.read_memory<uint32_t>(private_data + 0x04);
                const auto height = c.emu.read_memory<uint32_t>(private_data + 0x08);
                const auto pitch = c.emu.read_memory<uint32_t>(private_data + 0x14);
                const auto byte_size = c.emu.read_memory<uint32_t>(private_data + 0x18);

                if (byte_size == 0)
                {
                    return 0;
                }

                if (kind == 1)
                {
                    return width_or_size != 0 && pitch >= width_or_size && byte_size >= pitch ? byte_size : 0;
                }

                constexpr uint32_t texture_2d = 3;
                constexpr uint32_t texture_3d = 4;
                if (kind == texture_2d || kind == texture_3d)
                {
                    if (width_or_size == 0 || height == 0 || pitch == 0)
                    {
                        return 0;
                    }

                    const uint64_t slice_size = static_cast<uint64_t>(pitch) * height;
                    if (kind == texture_3d)
                    {
                        const auto depth = c.emu.read_memory<uint32_t>(private_data + 0x0C);
                        return depth != 0 && slice_size <= byte_size / depth ? byte_size : 0;
                    }

                    if (byte_size >= slice_size && pitch >= uint64_t{width_or_size} * sizeof(uint32_t))
                    {
                        surface = {.width = width_or_size, .height = height, .pitch = pitch};
                    }

                    return byte_size >= slice_size ? byte_size : 0;
                }

                return 0;
            }

            template <typename T>
            NTSTATUS write_query_adapter_info(const syscall_context& c, const EMU_D3DKMT_QUERYADAPTERINFO& query, const T& value)
            {
                if (query.PrivateDriverDataSize < sizeof(T))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                c.emu.write_memory(query.pPrivateDriverData, &value, sizeof(T));
                return STATUS_SUCCESS;
            }

            NTSTATUS write_default_dxgk_adapter_array(const syscall_context& c, const UINT32 adapter_capacity,
                                                      const emulator_pointer adapters)
            {
                if (adapters == 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (adapter_capacity < dxgk_state::adapters.size())
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                c.emu.write_memory(adapters, dxgk_state::adapters.data(), sizeof(dxgk_state::adapters));
                return STATUS_SUCCESS;
            }

            NTSTATUS write_node_metadata(const syscall_context& c, const EMU_D3DKMT_QUERYADAPTERINFO& query)
            {
                constexpr size_t node_metadata_size = 78;
                if (query.PrivateDriverDataSize < node_metadata_size)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                uint32_t node_ordinal_and_adapter_index = 0;
                c.emu.read_memory(query.pPrivateDriverData, &node_ordinal_and_adapter_index, sizeof(node_ordinal_and_adapter_index));

                const uint32_t node_ordinal = node_ordinal_and_adapter_index & 0xFFFF;
                constexpr uint32_t node_count = 7;
                if (node_ordinal >= node_count || (node_ordinal_and_adapter_index >> 16) != 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::array<uint8_t, node_metadata_size> node_metadata{};
                std::array<char16_t, 32> friendly_name{};

                uint32_t engine_type = 1;
                constexpr uint8_t gpu_mmu_supported = 0;
                constexpr uint8_t io_mmu_supported = 1;
                constexpr std::u16string_view name = u"3DNode"sv;

                std::memcpy(friendly_name.data(), name.data(), name.size() * sizeof(char16_t));
                friendly_name[6] = static_cast<char16_t>(u'0' + (node_ordinal / 10));
                friendly_name[7] = static_cast<char16_t>(u'0' + (node_ordinal % 10));

                std::memcpy(node_metadata.data(), &node_ordinal_and_adapter_index, sizeof(node_ordinal_and_adapter_index));
                std::memcpy(node_metadata.data() + sizeof(node_ordinal_and_adapter_index), &engine_type, sizeof(engine_type));
                std::memcpy(node_metadata.data() + 2 * sizeof(uint32_t), friendly_name.data(), sizeof(friendly_name));
                node_metadata[node_metadata_size - 2] = gpu_mmu_supported;
                node_metadata[node_metadata_size - 1] = io_mmu_supported;

                c.emu.write_memory(query.pPrivateDriverData, node_metadata.data(), node_metadata.size());
                return STATUS_SUCCESS;
            }

            EMU_D3DKMT_QUERYSTATISTICS_ADAPTER_INFORMATION make_dxgk_adapter_statistics(const bool is_discrete_adapter)
            {
                EMU_D3DKMT_QUERYSTATISTICS_ADAPTER_INFORMATION info{};
                info.NbSegments = is_discrete_adapter ? 3 : 2;
                info.NodeCount = 7;
                info.VidPnSourceCount = is_discrete_adapter ? 4 : 1;
                info.VSyncEnabled = is_discrete_adapter ? 1 : 0;
                info.Flags = is_discrete_adapter ? 6 : 1;
                return info;
            }

            EMU_D3DKMT_QUERYSTATISTICS_SEGMENT_INFORMATION make_dxgk_segment_statistics(const bool is_discrete_adapter,
                                                                                        const uint32_t segment_id)
            {
                EMU_D3DKMT_QUERYSTATISTICS_SEGMENT_INFORMATION info{};
                info.Aperture = 1;

                if (is_discrete_adapter)
                {
                    switch (segment_id)
                    {
                    case 0:
                        info.CommitLimit = 68630487040ull;
                        info.PowerFlags = 1;
                        info.SegmentProperties = 0x141;
                        break;
                    case 1:
                        info.CommitLimit = 12698255360ull;
                        info.BytesCommitted = 857128960ull;
                        info.BytesResident = 1842241536ull;
                        info.TotalBytesEvicted = 1195408609280ull;
                        info.AllocsCommitted = 4924;
                        info.AllocsResident = 6232;
                        info.Aperture = 0;
                        info.SegmentProperties = 0x4;
                        break;
                    case 2:
                        info.CommitLimit = std::numeric_limits<UINT64>::max();
                        info.BytesCommitted = 108326912ull;
                        info.BytesResident = 118906880ull;
                        info.TotalBytesEvicted = 151725592576ull;
                        info.AllocsCommitted = 729;
                        info.AllocsResident = 849;
                        info.PowerFlags = 0x3;
                        info.SegmentProperties = 0x149;
                        break;
                    default:
                        break;
                    }
                }
                else if (segment_id == 0)
                {
                    info.CommitLimit = 68630491136ull;
                    info.BytesCommitted = 8192;
                    info.BytesResident = 8192;
                    info.AllocsCommitted = 2;
                    info.AllocsResident = 2;
                    info.SegmentProperties = 0x101;
                }
                else
                {
                    info.CommitLimit = std::numeric_limits<UINT64>::max();
                    info.TotalBytesEvicted = 11984896;
                    info.PowerFlags = 0x3;
                    info.SegmentProperties = 0x109;
                }

                return info;
            }

            template <typename TDestroyAllocation>
            NTSTATUS destroy_dxgk_allocations(const syscall_context& c, const emulator_object<TDestroyAllocation> destroy_allocation)
            {
                if (!destroy_allocation)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                NTSTATUS status = STATUS_SUCCESS;

                destroy_allocation.access([&](const TDestroyAllocation& params) {
                    if (params.hDevice != 0 && !c.proc.dxgk.has_device(params.hDevice))
                    {
                        dxgk_warn(c, "DestroyAllocation: Unexpected device 0x%X", params.hDevice);
                    }

                    if (params.AllocationCount == 0)
                    {
                        if (params.hResource == 0)
                        {
                            return;
                        }

                        const auto destroy_count = c.proc.dxgk.destroy_resource_allocations(c.win_emu.memory, params.hResource);
                        if (destroy_count == 0)
                        {
                            dxgk_warn(c, "DestroyAllocation: Unknown resource handle 0x%X", params.hResource);
                            return;
                        }

                        dxgk_info(c, "DestroyAllocation: destroyed %zu allocation(s) for resource 0x%X", destroy_count, params.hResource);
                        return;
                    }

                    if (params.phAllocationList == 0)
                    {
                        dxgk_warn(c, "DestroyAllocation: AllocationCount=%u but phAllocationList is null", params.AllocationCount);
                        status = STATUS_INVALID_PARAMETER;
                        return;
                    }

                    const emulator_object<UINT32> allocation_list{c.emu, params.phAllocationList};
                    for (UINT32 i = 0; i < params.AllocationCount; ++i)
                    {
                        const auto allocation_handle = allocation_list.read(i);
                        if (!c.proc.dxgk.destroy_allocation(c.win_emu.memory, allocation_handle))
                        {
                            dxgk_warn(c, "DestroyAllocation: Unknown allocation handle 0x%X", allocation_handle);
                            continue;
                        }

                        dxgk_info(c, "DestroyAllocation: destroyed allocation 0x%X", allocation_handle);
                    }
                });

                return status;
            }

            using dxgk_fence_point = dxgk_state::fence_point;

            template <typename T>
            bool valid_dxgk_array(const uint64_t address, const uint32_t count)
            {
                constexpr auto max_address = std::numeric_limits<uint64_t>::max();
                return count != 0 && address != 0 && address <= max_address - uint64_t{count} * sizeof(T);
            }

            std::optional<std::vector<dxgk_fence_point>> read_dxgk_fence_points(const syscall_context& c, const uint32_t count,
                                                                                const uint64_t handles_address,
                                                                                const uint64_t values_address,
                                                                                const std::optional<uint32_t> first_handle = {})
            {
                if (!valid_dxgk_array<uint32_t>(handles_address, count) || !valid_dxgk_array<uint64_t>(values_address, count))
                {
                    return std::nullopt;
                }

                const emulator_object<uint32_t> handles{c.emu, handles_address};
                const emulator_object<uint64_t> values{c.emu, values_address};
                std::vector<dxgk_fence_point> points;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const auto handle = i == 0 && first_handle ? first_handle : handles.try_read(i);
                    const auto value = values.try_read(i);
                    if (!handle || !value)
                    {
                        return std::nullopt;
                    }
                    points.push_back({.handle = *handle, .value = *value});
                }
                return points;
            }

            struct warp_sync_packet
            {
                uint32_t magic;
                uint32_t size;
                handle start_event;
                handle completion_event;
            };

            static_assert(sizeof(warp_sync_packet) == 24);

            constexpr uint32_t warp_sync_magic = 0x434E5953;

            NTSTATUS read_legacy_warp_sync(const syscall_context& c, const uint64_t address, const uint32_t length,
                                           std::optional<dxgk_state::submission_events>& events)
            {
                uint32_t magic{};
                if (address == 0 || length < sizeof(magic) || !c.emu.try_read_memory(address, &magic, sizeof(magic)) ||
                    magic != warp_sync_magic)
                {
                    return STATUS_SUCCESS;
                }

                warp_sync_packet sync{};
                if (length < sizeof(sync) || !c.emu.try_read_memory(address, &sync, sizeof(sync)) || sync.size != sizeof(sync))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const dxgk_state::submission_events decoded{.start = sync.start_event, .completion = sync.completion_event};
                if (!dxgk_state::valid_submission_events(c.proc, decoded))
                {
                    return STATUS_INVALID_HANDLE;
                }

                constexpr std::array<uint32_t, 2> ack{0x4B415953, 8};
                if (!c.emu.try_write_memory(address, ack.data(), sizeof(ack)))
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                events = decoded;
                return STATUS_SUCCESS;
            }

            bool rop3_uses_pattern(const uint8_t rop3)
            {
                return ((rop3 >> 4) & 0x0Fu) != (rop3 & 0x0Fu);
            }

            bool rop3_uses_source(const uint8_t rop3)
            {
                // ROP3 truth-table index: bit0=D, bit1=S, bit2=P.
                // If changing S can change the output for any D/P pair, the source DC is required.
                for (uint32_t p = 0; p <= 1; ++p)
                {
                    for (uint32_t d = 0; d <= 1; ++d)
                    {
                        const uint32_t i0 = (p << 2) | d;
                        const uint32_t i1 = (p << 2) | 0x02u | d;
                        if (((rop3 >> i0) & 1u) != ((rop3 >> i1) & 1u))
                        {
                            return true;
                        }
                    }
                }

                return false;
            }

            uint32_t apply_rop3(const uint8_t rop3, const uint32_t src, const uint32_t dst, const uint32_t pat)
            {
                uint32_t out = 0;

                // Each bit of rop3 selects the output for one D/S/P boolean combination.
                // Index layout matches Win32 ROP3 encoding:
                //   bit0 = D, bit1 = S, bit2 = P
                for (uint32_t i = 0; i < 8; ++i)
                {
                    if (((rop3 >> i) & 1u) == 0)
                    {
                        continue;
                    }

                    uint32_t mask = (i & 0x01u) ? dst : ~dst;
                    mask &= (i & 0x02u) ? src : ~src;
                    mask &= (i & 0x04u) ? pat : ~pat;
                    out |= mask;
                }

                return out;
            }

            void fill_rect_rop3(const syscall_context& c, gdi_bitmap_surface& surface, const gdi::clip_region& visible, const int64_t left,
                                const int64_t top, const int64_t right, const int64_t bottom, const uint8_t rop3, const uint32_t pattern)
            {
                const auto area =
                    clamped_to_surface(surface, std::min(left, right), std::min(top, bottom), std::max(left, right), std::max(top, bottom));
                if (!transfer_dib(c, surface, area, dib_transfer::load))
                {
                    return;
                }
                visible.for_each_span(area, [&](const LONG x_begin, const LONG x_end, const LONG y) {
                    auto* row = surface_row(surface, y);
                    for (auto x = x_begin; x < x_end; ++x)
                    {
                        row[x] = apply_rop3(rop3, 0, row[x], pattern) | 0xFF000000u;
                    }
                });
                transfer_dib(c, surface, area, dib_transfer::store);
            }

            // Windows fails a request whose output would exceed this many bytes before writing anything.
            constexpr uint64_t max_char_metric_output_size = 0x2710000;

            bool is_char_metric_request_valid(const syscall_context& c, const hdc dc, const UINT char_count, const size_t entry_size,
                                              const emulator_pointer chars, const emulator_pointer buffer)
            {
                return dc != 0 && buffer != 0 && char_count != 0 &&
                       static_cast<uint64_t>(char_count) * entry_size <= max_char_metric_output_size &&
                       (chars == 0 || is_readable_range(c.win_emu, chars, static_cast<uint64_t>(char_count) * sizeof(char16_t)));
            }

            bool write_guest_block(const syscall_context& c, const emulator_pointer address, const void* data, const size_t size)
            {
                return is_writable_range(c.win_emu, address, size) && c.emu.try_write_memory(address, data, size);
            }

            bool write_guest_bytes_up_to_fault(const syscall_context& c, const emulator_pointer address, const void* data,
                                               const size_t size)
            {
                const auto* bytes = static_cast<const std::byte*>(data);
                for (size_t offset = 0; offset < size;)
                {
                    const auto current = address + offset;
                    const auto piece = static_cast<size_t>(std::min<uint64_t>(size - offset, page_align_up(current + 1) - current));
                    if (!write_guest_block(c, current, bytes + offset, piece))
                    {
                        return false;
                    }

                    offset += piece;
                }

                return true;
            }

            template <typename Entry>
            bool write_entries_up_to_fault(const syscall_context& c, const emulator_pointer buffer, const Entry* entries, const UINT count)
            {
                constexpr UINT chunk_capacity = 0x100;
                for (UINT written = 0; written < count;)
                {
                    const auto chunk_count = std::min<UINT>(chunk_capacity, count - written);
                    if (!write_guest_bytes_up_to_fault(c, buffer + (static_cast<uint64_t>(written) * sizeof(Entry)), entries + written,
                                                       chunk_count * sizeof(Entry)))
                    {
                        return false;
                    }

                    written += chunk_count;
                }

                return true;
            }

            // Windows measures at most this many characters, with or without a fit count or partial extents.
            constexpr uint64_t max_text_extent_chars = max_char_metric_output_size / (sizeof(char16_t) + sizeof(ULONG));
        }

        // Returns the surface a paint DC should be presented to, and (via present_handle) the host window handle it
        // belongs to (the top-level window for child controls). Used by NtUserEndPaint to flush guest paint output.
        gdi_bitmap_surface* get_dc_present_surface(const syscall_context& c, const hdc dc, uint32_t& present_handle)
        {
            int32_t origin_x = 0;
            int32_t origin_y = 0;
            auto* surface = resolve_dc_surface(c, dc, origin_x, origin_y, present_handle);
            return surface && sync_surface_from_guest_dib(c, *surface) ? surface : nullptr;
        }

        NTSTATUS handle_NtDxgkIsFeatureEnabled(const syscall_context&, const emulator_object<EMU_D3DKMT_ISFEATUREENABLED> query)
        {
            if (!query)
            {
                return STATUS_INVALID_PARAMETER;
            }

            query.access([](EMU_D3DKMT_ISFEATUREENABLED& params) {
                params.Result = {};
                if (params.hAdapter == 0 && params.FeatureId == 0x10000000)
                {
                    params.Result.Version = 1;
                    params.Result.Value = 0x13;
                }
            });

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiInit(const syscall_context& c)
        {
            if (ensure_gdi_shared_table(c) == 0)
            {
                return STATUS_UNSUCCESSFUL;
            }

            const auto cookie = ensure_gdi_cookie(c);
            seed_gdi_stock_objects(c);

            return static_cast<NTSTATUS>(cookie);
        }

        NTSTATUS handle_NtGdiInit2(const syscall_context& c)
        {
            return handle_NtGdiInit(c);
        }

        uint32_t handle_NtGdiGetDeviceCaps(const syscall_context& c, const hdc /*dc*/, const uint32_t index)
        {
            return get_device_caps_value(c.proc, index);
        }

        uint32_t handle_NtGdiGetDeviceCapsAll(const syscall_context& c, const hdc /*dc*/, const emulator_pointer caps)
        {
            write_device_caps(c, caps, 0x24);
            return 1;
        }

        uint32_t handle_NtGdiComputeXformCoefficients(const syscall_context&, const hdc dc)
        {
            return dc ? 1 : 0;
        }

        void draw_system_button_glyph(const syscall_context& c, const hdc dc, const int x, const int y, const uint32_t index)
        {
            constexpr uint32_t k_obi_radio_mask = 0x47;
            constexpr uint32_t k_obi_check_base = 0x48;
            constexpr uint32_t k_obi_radio_base = 0x4D;
            constexpr uint32_t k_obi_3state_base = 0x52;
            constexpr uint32_t k_state_count = 5;

            if (index == k_obi_radio_mask)
            {
                return;
            }

            bool radio = false;
            bool indeterminate = false;
            uint32_t offset = 0;
            if (index >= k_obi_radio_base && index < k_obi_radio_base + k_state_count)
            {
                radio = true;
                offset = index - k_obi_radio_base;
            }
            else if (index >= k_obi_3state_base && index < k_obi_3state_base + k_state_count)
            {
                indeterminate = true;
                offset = index - k_obi_3state_base;
            }
            else if (index >= k_obi_check_base && index < k_obi_check_base + k_state_count)
            {
                offset = index - k_obi_check_base;
            }
            else
            {
                return; // not a checkbox/radio glyph we model
            }

            const bool checked = indeterminate || offset == 1 || offset == 3 || offset == 4;
            const bool pressed = offset == 2 || offset == 3;
            const bool disabled_mark = indeterminate || offset == 4;

            gdi_dc_state* dc_state = nullptr;
            gdi_bitmap_surface* surface = nullptr;
            int32_t origin_x = 0;
            int32_t origin_y = 0;
            gdi::clip_region visible{};
            if (!get_dc_state_and_draw_target(c, dc, dc_state, surface, origin_x, origin_y, visible) || !surface)
            {
                return;
            }

            const auto position = device_position(c, dc, x, y);
            const int ox = clamp_to_long(position.x + origin_x);
            const int oy = clamp_to_long(position.y + origin_y);

            constexpr int k_glyph = 13;
            const auto area = clamped_to_surface(*surface, ox, oy, static_cast<int64_t>(ox) + k_glyph, static_cast<int64_t>(oy) + k_glyph);
            if (!transfer_dib(c, *surface, area, dib_transfer::load))
            {
                return;
            }
            const auto writeback = utils::finally([&] { transfer_dib(c, *surface, area, dib_transfer::store); });
            constexpr uint32_t k_white = 0xFFFFFFFFu;
            constexpr uint32_t k_face = 0xFFF0F0F0u;
            constexpr uint32_t k_shadow = 0xFF808080u;
            constexpr uint32_t k_frame = 0xFF404040u;
            constexpr uint32_t k_ink = 0xFF000000u;
            constexpr uint32_t k_ink_disabled = 0xFF808080u;

            const uint32_t interior = pressed ? k_face : k_white;
            const uint32_t mark = disabled_mark ? k_ink_disabled : k_ink;

            if (radio)
            {
                // 13x13 disc: thin ring around the edge, filled interior, centre dot when checked.
                constexpr int center = 6;
                for (int dy = -center; dy <= center; ++dy)
                {
                    for (int dx = -center; dx <= center; ++dx)
                    {
                        const int d2 = dx * dx + dy * dy;
                        if (d2 > 37)
                        {
                            continue;
                        }
                        uint32_t color = (d2 >= 25) ? k_frame : interior;
                        if (checked && d2 <= 5)
                        {
                            color = mark;
                        }
                        set_clipped_pixel(*surface, visible, ox + center + dx, oy + center + dy, color);
                    }
                }
                return;
            }

            fill_rect(c, *surface, visible, ox, oy, ox + k_glyph, oy + k_glyph, interior);
            for (int i = 0; i < k_glyph; ++i)
            {
                set_clipped_pixel(*surface, visible, ox + i, oy, k_shadow);              // top edge
                set_clipped_pixel(*surface, visible, ox, oy + i, k_shadow);              // left edge
                set_clipped_pixel(*surface, visible, ox + i, oy + k_glyph - 1, k_white); // bottom edge
                set_clipped_pixel(*surface, visible, ox + k_glyph - 1, oy + i, k_white); // right edge
            }
            for (int i = 1; i < k_glyph - 1; ++i)
            {
                set_clipped_pixel(*surface, visible, ox + i, oy + 1, k_frame); // inner top
                set_clipped_pixel(*surface, visible, ox + 1, oy + i, k_frame); // inner left
            }

            if (checked)
            {
                static constexpr std::array<const char*, k_glyph> k_check = {
                    "             ", //
                    "             ", //
                    "             ", //
                    "          XX ", //
                    "         XX  ", //
                    "        XX   ", //
                    "  X    XX    ", //
                    "  XX  XX     ", //
                    "   XXXX      ", //
                    "    XX       ", //
                    "             ", //
                    "             ", //
                    "             ", //
                };
                for (int row = 0; row < k_glyph; ++row)
                {
                    for (int col = 0; col < k_glyph; ++col)
                    {
                        if (k_check[row][col] != ' ')
                        {
                            set_clipped_pixel(*surface, visible, ox + col, oy + row, mark);
                        }
                    }
                }
            }
        }

        BOOL handle_NtGdiFlush(const syscall_context& c)
        {
            // A WoW64 thread has both TEBs; each batch must be consumed, not just the native one.
            auto& thread = c.thread();
            BOOL result = TRUE;
            if (thread.teb64)
            {
                const auto batch = thread.teb64->field<GDI_TEB_BATCH64>(offsetof(TEB64, GdiTebBatch));
                result = flush_gdi_text_batch(c, batch.read()) ? TRUE : FALSE;
                batch.write({});
                thread.teb64->field<ULONG>(offsetof(TEB64, GdiBatchCount)).write(0);
            }

            if (thread.teb32)
            {
                const auto batch = thread.teb32->field<GDI_TEB_BATCH32>(offsetof(TEB32, GdiTebBatch));
                result = flush_gdi_text_batch(c, batch.read()) ? result : FALSE;
                batch.write({});
                thread.teb32->field<ULONG>(offsetof(TEB32, GdiBatchCount)).write(0);
            }

            return result;
        }

        void flush_gdi_batch(const syscall_context& c)
        {
            const auto& thread = c.thread();
            ULONG batch_count = 0;
            if (thread.teb64)
            {
                c.emu.read_memory(thread.teb64->value() + offsetof(TEB64, GdiBatchCount), &batch_count, sizeof(batch_count));
            }
            ULONG batch_count32 = 0;
            if (thread.teb32)
            {
                c.emu.read_memory(thread.teb32->value() + offsetof(TEB32, GdiBatchCount), &batch_count32, sizeof(batch_count32));
            }

            if (batch_count != 0 || batch_count32 != 0)
            {
                (void)handle_NtGdiFlush(c);
            }
        }

        uint64_t handle_NtGdiCreateSolidBrush(const syscall_context& c, const uint32_t color, const uint64_t /*unused*/)
        {
            const auto handle = allocate_gdi_object(c, k_gdi_brush_type, k_gdi_brush_attr_size);
            uint64_t brush_attr = 0;
            if (handle != 0 && get_gdi_object_address(c, static_cast<uint32_t>(handle), k_gdi_brush_type, brush_attr))
            {
                c.emu.write_memory(brush_attr + sizeof(uint32_t), &color, sizeof(color));
            }
            return handle;
        }

        uint64_t handle_NtGdiCreatePatternBrushInternal(const syscall_context& c, const handle bitmap, const uint32_t /*unused*/)
        {
            const auto handle_value = allocate_gdi_object(c, k_gdi_brush_type, k_gdi_brush_attr_size, false);
            uint64_t brush_attr = 0;
            if (handle_value != 0 && get_gdi_object_address(c, handle_value, k_gdi_brush_type, brush_attr))
            {
                write_gdi_brush_attr(c, brush_attr, {.style = k_bs_pattern, .color = 0, .hatch = bitmap.bits});
            }
            return handle_value;
        }

        uint64_t handle_NtGdiCreatePen(const syscall_context& c, const uint32_t style, const uint32_t width, const uint32_t color)
        {
            if (style == k_ps_null)
            {
                auto null_pen = read_gdi_object_slot(c, k_stock_null_pen_index);
                if (null_pen == 0 && ensure_gdi_shared_table(c) != 0)
                {
                    seed_gdi_stock_objects(c);
                    null_pen = read_gdi_object_slot(c, k_stock_null_pen_index);
                }

                return null_pen;
            }

            // On Windows only solid pens of width 0, the pens gdi32 can cache, have a user attribute. gdi32 deletes the
            // others at once instead of queueing the delete in the GDI batch.
            const auto handle = allocate_gdi_object(c, k_gdi_pen_type, k_gdi_pen_attr_size, style == k_ps_solid && width == 0);
            uint64_t pen_attr = 0;
            if (handle != 0 && get_gdi_object_address(c, static_cast<uint32_t>(handle), k_gdi_pen_type, pen_attr))
            {
                const auto absolute_width = static_cast<int32_t>(width) < 0 ? 0u - width : width;
                write_gdi_pen_attr(c, pen_attr, {.style = style, .width = absolute_width, .color = color});
            }
            return handle;
        }

        uint64_t handle_NtGdiCreatePaletteInternal(const syscall_context& c, const emulator_pointer log_palette, const uint32_t entry_count)
        {
            if (entry_count == 0 || entry_count > k_max_palette_entries)
            {
                return 0;
            }

            std::vector<EMU_PALETTEENTRY> entries(entry_count);
            if (!c.win_emu.memory.try_read_memory(log_palette + k_log_palette_entries_offset, entries.data(),
                                                  entries.size() * sizeof(EMU_PALETTEENTRY)))
            {
                return 0;
            }

            const auto palette = allocate_gdi_object(c, k_gdi_palette_type, k_gdi_palette_attr_size);
            if (palette != 0)
            {
                c.proc.gdi_palettes[palette] = std::move(entries);
            }

            return palette;
        }

        uint64_t handle_NtGdiCreateHalftonePalette(const syscall_context& c)
        {
            return allocate_gdi_object(c, k_gdi_palette_type, k_gdi_palette_attr_size);
        }

        LONG handle_NtGdiDoPalette(const syscall_context& c, const handle object, const uint16_t start, const uint16_t count,
                                   const emulator_pointer entries, const uint32_t function, const BOOL /*inbound*/)
        {
            const auto palette = c.proc.gdi_palettes.find(static_cast<uint32_t>(object.bits));
            if (palette == c.proc.gdi_palettes.end())
            {
                return 0;
            }

            switch (function)
            {
            case k_gdi_pal_get_entries:
                return entries == 0 ? static_cast<LONG>(palette->second.size())
                                    : read_palette_entries(c, palette->second, start, count, entries);
            case k_gdi_pal_set_entries:
                return write_palette_entries(c, palette->second, start, count, entries, false);
            case k_gdi_pal_animate:
                return write_palette_entries(c, palette->second, start, count, entries, true) != 0 ? TRUE : FALSE;
            default:
                return 0;
            }
        }

        uint32_t handle_NtGdiGetNearestPaletteIndex(const syscall_context& c, const handle palette, const COLORREF color)
        {
            const auto it = c.proc.gdi_palettes.find(static_cast<uint32_t>(palette.bits));
            if (it == c.proc.gdi_palettes.end())
            {
                return k_clr_invalid;
            }

            return find_nearest_palette_index(it->second, color);
        }

        uint32_t count_process_gdi_objects(const syscall_context& c)
        {
            const auto table = c.proc.peb64.field<std::uint64_t>(offsetof(PEB64, GdiSharedHandleTable)).read();
            if (table == 0)
            {
                return 0;
            }

            std::unordered_set<uint32_t> system_objects{};
            any_system_gdi_object(c, [&](const uint32_t object) {
                system_objects.insert(object);
                return false;
            });

            std::vector<GDI_HANDLE_ENTRY64> entries(GDI_MAX_HANDLE_COUNT);
            c.emu.read_memory(table, entries.data(), entries.size() * sizeof(GDI_HANDLE_ENTRY64));

            uint32_t count = 0;
            for (uint32_t index = 0; index < entries.size(); ++index)
            {
                const auto& entry = entries[index];
                const auto handle_value = (static_cast<uint32_t>(entry.Unique) << 16) | index;
                if (entry.Type != 0 && (entry.Owner & ~1u) == c.proc.process_id && !system_objects.contains(handle_value))
                {
                    ++count;
                }
            }

            return count;
        }

        uint64_t handle_NtGdiCreateCompatibleDC(const syscall_context& c, const hdc /*dc*/)
        {
            uint64_t dc_attr = 0;
            const auto dc = allocate_gdi_dc(c, dc_attr);
            if (dc == 0)
            {
                return 0;
            }

            const auto it = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
            if (it == c.proc.gdi_dc_states.end())
            {
                return 0;
            }

            it->second.is_memory_dc = true;

            const auto default_bitmap = ensure_memory_dc_default_bitmap(c);
            if (default_bitmap == 0)
            {
                return 0;
            }

            it->second.selected_bitmap = default_bitmap;
            return dc;
        }

        bool is_gdi_brush(const syscall_context& c, const uint64_t handle)
        {
            GDI_HANDLE_ENTRY64 entry{};
            uint64_t entry_address = 0;
            return handle != 0 && read_gdi_entry_for_handle(c, static_cast<uint32_t>(handle), entry, entry_address) &&
                   gdi_object_type(entry) == k_gdi_brush_type;
        }

        hdc create_gdi_window_dc(const syscall_context& c, const hwnd window)
        {
            uint64_t dc_attr = 0;
            const auto dc = allocate_gdi_dc(c, dc_attr);
            if (dc != 0)
            {
                auto& state = c.proc.gdi_dc_states[dc];
                state.target_window = window;
                state.is_window_dc = true;
            }
            return dc;
        }

        hdc handle_NtGdiOpenDCW(const syscall_context& c)
        {
            return ensure_default_hdc(c);
        }

        int32_t handle_NtGdiSaveDC(const syscall_context& c, const hdc dc)
        {
            const auto dc_value = static_cast<uint32_t>(dc);
            auto& stack = c.proc.gdi_dc_save_states[dc_value];

            gdi_dc_save_state snapshot{};
            if (const auto it = c.proc.gdi_dc_states.find(dc_value); it != c.proc.gdi_dc_states.end())
            {
                snapshot.dc_state = it->second;
                if (const auto dc_attr = find_mapping_dc_attr(c, dc))
                {
                    snapshot.dc_attr.resize(k_gdi_dc_attr_size);
                    c.emu.try_read_memory(*dc_attr, snapshot.dc_attr.data(), snapshot.dc_attr.size());
                }
            }

            stack.push_back(snapshot);
            return static_cast<int32_t>(stack.size());
        }

        BOOL handle_NtGdiRestoreDC(const syscall_context& c, const hdc dc, const int32_t saved_dc)
        {
            const auto dc_value = static_cast<uint32_t>(dc);
            const auto it = c.proc.gdi_dc_save_states.find(dc_value);
            if (it == c.proc.gdi_dc_save_states.end() || it->second.empty())
            {
                return FALSE;
            }

            auto& stack = it->second;

            // A positive level identifies an absolute save instance (1-based); a negative level is
            // relative to the top of the stack (-1 being the most recently saved state).
            size_t target_index = 0;
            if (saved_dc < 0)
            {
                const auto relative = static_cast<size_t>(-static_cast<int64_t>(saved_dc));
                if (relative == 0 || relative > stack.size())
                {
                    return FALSE;
                }
                target_index = stack.size() - relative;
            }
            else
            {
                if (saved_dc < 1 || static_cast<size_t>(saved_dc) > stack.size())
                {
                    return FALSE;
                }
                target_index = static_cast<size_t>(saved_dc) - 1;
            }

            const auto& target = stack[target_index];

            if (!select_dc_font(c, dc, target.dc_state.selected_font))
            {
                return FALSE;
            }
            auto& state = c.proc.gdi_dc_states[dc_value];
            const auto application_bounds = state.application_bounds;
            const auto window_manager_bounds = state.window_manager_bounds;
            state = target.dc_state;
            state.application_bounds = application_bounds;
            state.window_manager_bounds = window_manager_bounds;

            if (const auto dc_attr = find_mapping_dc_attr(c, dc))
            {
                c.emu.try_write_memory(*dc_attr, target.dc_attr.data(), target.dc_attr.size());
            }

            stack.resize(target_index);
            return TRUE;
        }

        uint64_t handle_NtGdiAddFontMemResourceEx(const syscall_context& c, const emulator_pointer buffer, const uint32_t buffer_size,
                                                  const emulator_pointer /*design_vector*/, const uint32_t /*design_vector_size*/,
                                                  const emulator_object<uint32_t> num_fonts)
        {
            if (!buffer || !buffer_size || buffer_size > gdi_font_manager::maximum_file_bytes || !num_fonts)
            {
                return 0;
            }

            auto& fonts = c.proc.gdi_font_resources;
            try
            {
                std::vector<std::byte> bytes(buffer_size);
                if (!c.win_emu.memory.try_read_memory(buffer, bytes.data(), bytes.size()))
                {
                    return 0;
                }

                uint32_t count{};
                const auto handle = fonts.add_memory_font(std::move(bytes), count);
                if (handle && !num_fonts.try_write(count))
                {
                    fonts.remove_memory_font(handle);
                    return 0;
                }

                return handle;
            }
            catch (...)
            {
                return 0;
            }
        }

        int32_t handle_NtGdiAddFontResourceW(const syscall_context&, const emulator_pointer files, const uint32_t character_count,
                                             const uint32_t file_count, const uint32_t /*flags*/, const uint32_t /*thread_id*/,
                                             const emulator_pointer /*design_vector*/)
        {
            if (files == 0 || character_count == 0 || file_count == 0)
            {
                return 0;
            }

            return static_cast<int32_t>(file_count);
        }

        BOOL handle_NtGdiRemoveFontMemResourceEx(const syscall_context& c, const uint64_t font_handle)
        {
            if (font_handle > UINT32_MAX)
            {
                return FALSE;
            }
            return c.proc.gdi_font_resources.remove_memory_font(static_cast<uint32_t>(font_handle)) ? TRUE : FALSE;
        }

        uint64_t handle_NtGdiCreateCompatibleBitmap(const syscall_context& c, const hdc /*dc*/, const uint32_t width, const uint32_t height)
        {
            return create_gdi_bitmap_surface(c, width, height);
        }

        uint64_t handle_NtGdiCreateBitmap(const syscall_context& c, const uint32_t width, const uint32_t height, const uint32_t planes,
                                          const uint32_t bits_pixel, const emulator_pointer bits)
        {
            gdi_bitmap_surface* surface = nullptr;
            const auto monochrome = planes == 1 && bits_pixel == 1;
            const auto handle_value = create_gdi_bitmap_surface(c, width, height, 0, &surface);
            if (surface != nullptr)
            {
                if (planes == 1 && bits_pixel != 0)
                {
                    surface->guest_bpp = bits_pixel;
                }

                if (bits != 0 && monochrome)
                {
                    const auto stride = ((static_cast<size_t>(width) + 15u) / 16u) * 2u;
                    std::vector<uint8_t> input(stride * height);
                    c.emu.read_memory(bits, input.data(), input.size());
                    for (uint32_t y = 0; y < height; ++y)
                    {
                        for (uint32_t x = 0; x < width; ++x)
                        {
                            const auto bit = (input[static_cast<size_t>(y) * stride + x / 8u] >> (7u - (x & 7u))) & 1u;
                            surface->pixels[static_cast<size_t>(y) * width + x] = bit == 0 ? 0xFF000000u : 0xFFFFFFFFu;
                        }
                    }
                }
                else if (bits != 0 && planes == 1 && bits_pixel == 32)
                {
                    const auto byte_count = static_cast<size_t>(width) * static_cast<size_t>(height) * sizeof(uint32_t);
                    c.emu.read_memory(bits, surface->pixels.data(), byte_count);
                }
            }
            return handle_value;
        }

        namespace
        {
            struct gdi_bitmap_dimension
            {
                int32_t width{};
                int32_t height{};
            };

            std::optional<uint64_t> find_bitmap_dimension_address(const syscall_context& c, const handle bitmap)
            {
                if (bitmap.bits == 0)
                {
                    return std::nullopt;
                }

                uint64_t attr = 0;
                if (!get_gdi_object_address(c, static_cast<uint32_t>(bitmap.bits), k_gdi_bitmap_type, attr))
                {
                    set_engine_last_error(c, k_error_invalid_handle);
                    return std::nullopt;
                }

                return attr;
            }
        }

        BOOL handle_NtGdiGetBitmapDimension(const syscall_context& c, const handle bitmap, const emulator_pointer size)
        {
            const auto attr = find_bitmap_dimension_address(c, bitmap);
            if (!attr)
            {
                return FALSE;
            }

            const auto dimension = c.win_emu.memory.read_memory<gdi_bitmap_dimension>(*attr);
            return c.emu.try_write_memory(size, &dimension, sizeof(dimension)) ? TRUE : FALSE;
        }

        BOOL handle_NtGdiSetBitmapDimension(const syscall_context& c, const handle bitmap, const int32_t width, const int32_t height,
                                            const emulator_pointer previous)
        {
            const auto attr = find_bitmap_dimension_address(c, bitmap);
            if (!attr)
            {
                return FALSE;
            }

            const auto old_dimension = c.win_emu.memory.read_memory<gdi_bitmap_dimension>(*attr);
            c.win_emu.memory.write_memory(*attr, gdi_bitmap_dimension{.width = width, .height = height});

            if (previous == 0)
            {
                return TRUE;
            }

            return c.emu.try_write_memory(previous, &old_dimension, sizeof(old_dimension)) ? TRUE : FALSE;
        }

        namespace
        {
            size_t bitmap_bits_stride(const uint64_t width, const uint32_t bpp)
            {
                return static_cast<size_t>(((width * bpp + 15) / 16) * 2);
            }

            emulator_pointer dib_bitmap_row(const gdi_bitmap_surface& surface, const size_t y)
            {
                const auto row = surface.guest_top_down ? y : surface.height - 1 - y;
                return surface.guest_bits + static_cast<uint64_t>(row) * surface.guest_stride;
            }

            void unpack_bitmap_row(const gdi_bitmap_surface& surface, uint32_t* pixels, const std::span<const uint8_t> row)
            {
                if (surface.guest_bpp == 32)
                {
                    std::memcpy(pixels, row.data(), row.size());
                }
                else if (surface.guest_bpp == 24)
                {
                    for (size_t x = 0; x < surface.width && x * 3 < row.size(); ++x)
                    {
                        std::memcpy(&pixels[x], row.data() + x * 3, std::min<size_t>(3, row.size() - x * 3));
                    }
                }
                else
                {
                    for (size_t x = 0; x < surface.width && x / 8 < row.size(); ++x)
                    {
                        pixels[x] = (row[x / 8] & (0x80u >> (x % 8))) ? 0xFFFFFFFFu : 0xFF000000u;
                    }
                }
            }
        }

        int32_t handle_NtGdiSetBitmapBits(const syscall_context& c, const handle bitmap, const uint32_t count, const emulator_pointer bits)
        {
            if (!bits || !count)
            {
                return 0;
            }

            const auto it = c.proc.gdi_bitmap_surfaces.find(static_cast<uint32_t>(bitmap.bits));
            if (it == c.proc.gdi_bitmap_surfaces.end() || is_memory_dc_bitmap(it->second))
            {
                set_engine_last_error(c, k_error_invalid_handle);
                return 0;
            }

            auto& surface = it->second;
            if (surface.guest_bpp != 1 && surface.guest_bpp != 24 && surface.guest_bpp != 32)
            {
                return 0;
            }

            const auto stride = bitmap_bits_stride(surface.width, surface.guest_bpp);
            const auto length = std::min<size_t>(count, stride * surface.height);
            if (length == 0 || length > static_cast<size_t>(std::numeric_limits<int32_t>::max()))
            {
                return 0;
            }

            std::vector<uint8_t> input(length);
            if (!c.emu.try_read_memory(bits, input.data(), input.size()))
            {
                return 0;
            }

            if (surface.is_dib_section)
            {
                for (size_t offset = 0, y = 0; offset < length; offset += stride, ++y)
                {
                    if (!is_writable_range(c.win_emu, dib_bitmap_row(surface, y), std::min(stride, length - offset)))
                    {
                        return 0;
                    }
                }
            }

            for (size_t offset = 0, y = 0; offset < length; offset += stride, ++y)
            {
                const auto row = std::span{input}.subspan(offset, std::min(stride, length - offset));
                if (surface.is_dib_section && !c.emu.try_write_memory(dib_bitmap_row(surface, y), row.data(), row.size()))
                {
                    return 0;
                }
                unpack_bitmap_row(surface, surface.pixels.data() + y * surface.width, row);
            }
            return static_cast<int32_t>(length);
        }

        int32_t handle_NtGdiGetBitmapBits(const syscall_context& c, const handle bitmap, const int32_t count, const emulator_pointer bits)
        {
            const auto it = c.proc.gdi_bitmap_surfaces.find(static_cast<uint32_t>(bitmap.bits));
            if (it == c.proc.gdi_bitmap_surfaces.end() || is_memory_dc_bitmap(it->second))
            {
                set_engine_last_error(c, k_error_invalid_handle);
                return 0;
            }

            const auto& surface = it->second;
            const uint32_t bpp = surface.guest_bpp;

            if (bpp != 1 && bpp != 24 && bpp != 32)
            {
                c.win_emu.log.warn("NtGdiGetBitmapBits: Unsupported bitmap bit depth: %u bpp", bpp);
                return 0;
            }

            // GetBitmapBits scanlines are aligned to 16-bit boundaries.
            const size_t stride = bitmap_bits_stride(surface.width, bpp);

            const size_t total_size = stride * surface.height;

            if (total_size > static_cast<size_t>(std::numeric_limits<int32_t>::max()))
            {
                return 0;
            }

            // A null output buffer is a size query.
            if (bits == 0)
            {
                return static_cast<int32_t>(total_size);
            }

            const size_t copy_size = count < 0 ? total_size : std::min(static_cast<size_t>(count), total_size);

            if (copy_size == 0)
            {
                return 0;
            }

            std::vector<uint8_t> output(copy_size);
            for (size_t offset = 0, y = 0; offset < copy_size; offset += stride, ++y)
            {
                const auto bytes = std::min(stride, copy_size - offset);
                auto* destination = output.data() + offset;
                if (surface.is_dib_section)
                {
                    if (!c.emu.try_read_memory(dib_bitmap_row(surface, y), destination, bytes))
                    {
                        return 0;
                    }
                    continue;
                }

                const auto* source = surface.pixels.data() + y * surface.width;

                if (bpp == 1)
                {
                    for (size_t x = 0; x < surface.width && x / 8 < bytes; ++x)
                    {
                        if ((source[x] & 0x00FFFFFFu) != 0)
                        {
                            destination[x / 8u] |= static_cast<uint8_t>(0x80u >> (x & 7u));
                        }
                    }
                }
                else if (bpp == 32)
                {
                    std::memcpy(destination, source, bytes);
                }
                else
                {
                    for (size_t x = 0; x < surface.width && x * 3 < bytes; ++x)
                    {
                        std::memcpy(destination + x * 3, &source[x], std::min<size_t>(3, bytes - x * 3));
                    }
                }
            }

            return c.emu.try_write_memory(bits, output.data(), copy_size) ? static_cast<int32_t>(copy_size) : 0;
        }

        uint64_t handle_NtGdiCreateDIBSection(const syscall_context& c, const hdc /*dc*/, const uint64_t section_app, const uint32_t offset,
                                              const emulator_pointer info, const uint32_t /*usage*/, const uint32_t header_size,
                                              const uint32_t /*flags*/, const uint64_t /*color_space*/,
                                              const emulator_object<emulator_pointer> bits)
        {
            if (info == 0 || !bits || header_size < sizeof(EMU_BITMAPINFOHEADER))
            {
                return 0;
            }

            EMU_BITMAPINFOHEADER header{};
            c.emu.read_memory(info, &header, sizeof(header));

            if (header.biSize < sizeof(EMU_BITMAPINFOHEADER) || header.biWidth <= 0 || header.biHeight == 0 || header.biBitCount == 0)
            {
                return 0;
            }

            const auto width = static_cast<uint32_t>(header.biWidth);
            const auto abs_height = header.biHeight > 0 ? static_cast<uint32_t>(header.biHeight)
                                                        : static_cast<uint32_t>(-static_cast<int64_t>(header.biHeight));

            const auto stride = static_cast<uint32_t>(dib_stride(width, header.biBitCount));

            const auto allocation_bytes = static_cast<uint64_t>(stride) * abs_height;

            if (allocation_bytes == 0 || allocation_bytes > std::numeric_limits<size_t>::max())
            {
                return 0;
            }

            const auto guest_bits = c.win_emu.memory.allocate_memory(static_cast<size_t>(page_align_up(allocation_bytes)),
                                                                     memory_permission::read_write, false, gdi_allocation_start(c));

            if (guest_bits == 0)
            {
                return 0;
            }

            std::vector<uint8_t> zeroed(static_cast<size_t>(allocation_bytes), 0);
            c.emu.write_memory(guest_bits, zeroed.data(), zeroed.size());

            gdi_bitmap_surface* surface = nullptr;
            const auto handle_value = create_gdi_bitmap_surface(c, width, abs_height, 0, &surface);
            if (handle_value == 0)
            {
                c.win_emu.memory.release_memory(guest_bits, 0);
                return 0;
            }

            surface->guest_bits = guest_bits;
            surface->guest_stride = stride;
            surface->guest_bpp = header.biBitCount;
            surface->guest_top_down = header.biHeight < 0;
            surface->guest_owns_memory = true;
            surface->is_dib_section = true;
            surface->dib_header = header;
            surface->dib_header.biSize = sizeof(EMU_BITMAPINFOHEADER);
            surface->dib_header.biHeight = static_cast<LONG>(abs_height);
            surface->dib_header.biSizeImage = static_cast<uint32_t>(allocation_bytes);
            surface->dib_section = section_app;
            surface->dib_offset = offset;
            if (header.biCompression == k_bi_bitfields)
            {
                c.emu.read_memory(info + sizeof(EMU_BITMAPINFOHEADER), surface->dib_bitfields.data(), sizeof(surface->dib_bitfields));
            }
            else if (header.biCompression == k_bi_rgb && header.biBitCount == 16)
            {
                surface->dib_header.biCompression = k_bi_bitfields;
                surface->dib_bitfields = {0x7C00, 0x03E0, 0x001F};
            }

            bits.write(guest_bits);
            return handle_value;
        }

        uint64_t handle_NtGdiCreateDIBitmapInternal(const syscall_context& c, const hdc /*dc*/, const int32_t width, const int32_t height,
                                                    const uint32_t init, const emulator_pointer bits, const emulator_pointer info,
                                                    const uint32_t usage, const uint32_t /*max_info*/, const uint32_t max_bits,
                                                    const uint32_t /*flags*/, const uint64_t /*color_transform*/)
        {
            // CreateDIBitmap passes the DIB's height through, which is negative for a top-down DIB.
            if (width <= 0 || height == 0)
            {
                return 0;
            }

            const auto surface_width = static_cast<uint32_t>(width);
            const auto surface_height = static_cast<uint32_t>(std::abs(static_cast<int64_t>(height)));
            gdi_bitmap_surface* surface = nullptr;
            const auto handle_value = create_gdi_bitmap_surface(c, surface_width, surface_height, k_default_bitmap_fill, &surface);
            if (!surface || (init & CBM_INIT) == 0 || bits == 0 || info == 0)
            {
                return handle_value;
            }

            const auto header = read_bitmap_info_header(c, info);
            if (!header || !is_supported_dib(*header, usage) || header->biHeight == 0)
            {
                c.win_emu.log.warn("NtGdiCreateDIBitmapInternal: unsupported initial DIB (usage=%u)\n", usage);
                return handle_value;
            }

            const bool top_down = header->biHeight < 0;
            const auto src_width = static_cast<uint32_t>(header->biWidth);
            const auto src_height = static_cast<uint32_t>(std::abs(static_cast<int64_t>(header->biHeight)));
            const auto bit_count = header->biBitCount;
            const auto stride = dib_stride(src_width, bit_count);
            const auto palette = read_dib_palette(c, info, *header);

            std::vector<uint8_t> data(stride * src_height);
            if (max_bits != 0 && data.size() > max_bits)
            {
                data.resize(max_bits);
            }
            c.emu.read_memory(bits, data.data(), data.size());
            const auto available_rows = static_cast<uint32_t>(data.size() / stride);

            for (uint32_t y = 0; y < std::min(surface_height, src_height); ++y)
            {
                const auto stored_row = top_down ? y : (src_height - 1 - y);
                if (stored_row >= available_rows)
                {
                    continue;
                }

                const uint8_t* row = data.data() + static_cast<size_t>(stored_row) * stride;
                for (uint32_t x = 0; x < std::min(surface_width, src_width); ++x)
                {
                    set_surface_pixel(*surface, static_cast<int>(x), static_cast<int>(y), dib_pixel_to_bgra32(row, x, bit_count, palette));
                }
            }

            return handle_value;
        }

        namespace
        {
            uint16_t get_dib_output_bit_count(const uint16_t requested, const uint32_t bitmap_bit_count)
            {
                switch (requested != 0 ? requested : bitmap_bit_count)
                {
                case 16:
                    return 16;
                case 24:
                    return 24;
                case 32:
                    return 32;
                default:
                    return bitmap_bit_count == 1 ? 1 : 32;
                }
            }

            void encode_dib_row(const std::span<const uint32_t> source, const uint16_t bit_count, const std::span<uint8_t> row)
            {
                if (bit_count == 1)
                {
                    std::ranges::fill(row, uint8_t{0});
                }

                for (size_t x = 0; x < source.size(); ++x)
                {
                    const auto pixel = source[x];
                    const auto blue = static_cast<uint8_t>(pixel);
                    const auto green = static_cast<uint8_t>(pixel >> 8);
                    const auto red = static_cast<uint8_t>(pixel >> 16);

                    switch (bit_count)
                    {
                    case 1:
                        if ((pixel & 0x00FFFFFFu) != 0)
                        {
                            row[x / 8] |= static_cast<uint8_t>(0x80u >> (x & 7));
                        }
                        break;
                    case 16: {
                        const auto rgb555 = static_cast<uint16_t>(((red >> 3) << 10) | ((green >> 3) << 5) | (blue >> 3));
                        memcpy(&row[x * 2], &rgb555, sizeof(rgb555));
                        break;
                    }
                    case 24:
                        row[x * 3] = blue;
                        row[(x * 3) + 1] = green;
                        row[(x * 3) + 2] = red;
                        break;
                    default:
                        break;
                    }
                }
            }
        }

        int handle_NtGdiGetDIBitsInternal(const syscall_context& c, const hdc /*dc*/, const handle bitmap, const uint32_t start_scan,
                                          const uint32_t scan_lines, const emulator_pointer bits, const emulator_pointer info,
                                          const uint32_t /*usage*/, const uint32_t max_bits, const uint32_t /*max_info*/)
        {
            if (info == 0)
            {
                return 0;
            }

            const auto it = c.proc.gdi_bitmap_surfaces.find(static_cast<uint32_t>(bitmap.bits));
            if (it == c.proc.gdi_bitmap_surfaces.end())
            {
                return 0;
            }
            auto& surface = it->second;

            // With a buffer, the caller's header describes the requested format, and a negative height asks for top-down rows.
            int32_t requested_height = 0;
            if (bits != 0)
            {
                c.emu.read_memory(info + 8, &requested_height, sizeof(requested_height));
            }
            const bool top_down = requested_height < 0;

            uint16_t requested_bit_count = 0;
            c.emu.read_memory(info + 14, &requested_bit_count, sizeof(requested_bit_count));

            const auto bi_width = static_cast<int32_t>(surface.width);
            const auto bi_height = top_down ? -static_cast<int32_t>(surface.height) : static_cast<int32_t>(surface.height);
            const uint16_t planes = 1;
            const uint16_t bit_count = get_dib_output_bit_count(requested_bit_count, surface.guest_bpp);
            const uint32_t compression = 0; // BI_RGB
            const auto stride = dib_stride(surface.width, bit_count);
            const auto size_image = static_cast<uint32_t>(stride * surface.height);
            c.emu.write_memory(info + 4, &bi_width, sizeof(bi_width));
            c.emu.write_memory(info + 8, &bi_height, sizeof(bi_height));
            c.emu.write_memory(info + 12, &planes, sizeof(planes));
            c.emu.write_memory(info + 14, &bit_count, sizeof(bit_count));
            c.emu.write_memory(info + 16, &compression, sizeof(compression));
            c.emu.write_memory(info + 20, &size_image, sizeof(size_image));

            // Query mode: report geometry only.
            if (bits == 0 || surface.width == 0 || surface.height == 0)
            {
                return bi_height;
            }

            std::vector<uint8_t> packed_row(bit_count == 32 ? 0 : stride);
            uint32_t copied = 0;
            for (uint32_t row = 0; row < scan_lines; ++row)
            {
                const uint32_t dib_row = start_scan + row;
                if (dib_row >= surface.height)
                {
                    break;
                }
                const size_t dst_offset = static_cast<size_t>(row) * stride;
                if (max_bits != 0 && dst_offset + stride > max_bits)
                {
                    break;
                }
                const uint32_t src_y = top_down ? dib_row : surface.height - 1 - dib_row;
                if (!transfer_dib(c, surface,
                                  RECT{.left = 0,
                                       .top = static_cast<LONG>(src_y),
                                       .right = static_cast<LONG>(surface.width),
                                       .bottom = static_cast<LONG>(src_y + 1)},
                                  dib_transfer::load))
                {
                    return static_cast<int>(copied);
                }
                const std::span source{surface.pixels.data() + (static_cast<size_t>(src_y) * surface.width), surface.width};
                if (bit_count == 32)
                {
                    c.emu.write_memory(bits + dst_offset, source.data(), stride);
                }
                else
                {
                    encode_dib_row(source, bit_count, packed_row);
                    c.emu.write_memory(bits + dst_offset, packed_row.data(), packed_row.size());
                }
                ++copied;
            }

            return static_cast<int>(copied);
        }

        int handle_NtGdiSetDIBitsToDeviceInternal(const syscall_context& c, const hdc dc, const int x_dest, const int y_dest,
                                                  const uint32_t width, const uint32_t height, const int x_src, const int y_src,
                                                  const uint32_t /*start_scan*/, const uint32_t scan_lines, const emulator_pointer bits,
                                                  const emulator_pointer info, const uint32_t color_use, const uint32_t max_bits,
                                                  const uint32_t /*max_info*/, const uint32_t /*transform_coordinates*/,
                                                  const uint64_t /*color_transform*/)
        {
            if (bits == 0 || info == 0)
            {
                return 0;
            }

            int32_t origin_x = 0;
            int32_t origin_y = 0;
            uint32_t present_handle = 0;
            gdi::clip_region visible{};
            gdi_bitmap_surface* surface = resolve_dc_draw_target(c, dc, origin_x, origin_y, present_handle, visible);
            if (!surface)
            {
                return 0;
            }

            const auto header = read_bitmap_info_header(c, info);
            if (!header)
            {
                c.win_emu.log.warn("NtGdiSetDIBitsToDeviceInternal: unsupported DIB header (size=%u)\n", c.emu.read_memory<uint32_t>(info));
                return 0;
            }

            const auto bit_count = header->biBitCount;
            if (!is_supported_dib(*header, color_use))
            {
                c.win_emu.log.warn("NtGdiSetDIBitsToDeviceInternal: unsupported DIB (bpp=%u compression=%u usage=%u width=%d)\n", bit_count,
                                   static_cast<uint32_t>(header->biCompression), color_use, static_cast<int32_t>(header->biWidth));
                return 0;
            }

            const bool top_down = header->biHeight < 0;
            const auto src_width = static_cast<uint32_t>(header->biWidth);
            const auto src_height = static_cast<uint32_t>(top_down ? -header->biHeight : header->biHeight);
            const auto stored_rows = std::min(scan_lines, src_height);
            const size_t stride = dib_stride(src_width, bit_count);

            const auto palette = read_dib_palette(c, info, *header);

            std::vector<uint8_t> data(stride * stored_rows);
            if (data.empty())
            {
                return 0;
            }
            if (max_bits != 0 && data.size() > max_bits)
            {
                data.resize(max_bits);
            }
            c.emu.read_memory(bits, data.data(), data.size());
            const auto available_rows = static_cast<uint32_t>(data.size() / stride);

            const auto position = device_position(c, dc, x_dest, y_dest);
            uint32_t copied = 0;
            for (uint32_t j = 0; j < height; ++j)
            {
                const auto src_img_y = static_cast<uint32_t>(y_src) + j;
                if (src_img_y >= src_height)
                {
                    break;
                }
                const uint32_t bits_row = top_down ? src_img_y : (src_height - 1 - src_img_y);
                if (bits_row >= available_rows)
                {
                    continue;
                }

                const uint8_t* row = data.data() + static_cast<size_t>(bits_row) * stride;
                const int64_t left = position.x + origin_x;
                const int64_t out_y = position.y + origin_y + j;
                const auto first_column = std::max<int64_t>(0, -static_cast<int64_t>(x_src));
                const auto end_column = std::min<int64_t>(width, static_cast<int64_t>(src_width) - x_src);
                visible.for_each_span(clamped_to_surface(*surface, left + first_column, out_y, left + end_column, out_y + 1),
                                      [&](const LONG x_begin, const LONG x_end, const LONG y) {
                                          auto* out = surface_row(*surface, y);
                                          for (auto x = x_begin; x < x_end; ++x)
                                          {
                                              const auto src_x = static_cast<uint32_t>(x_src + (x - left));
                                              out[x] = dib_pixel_to_bgra32(row, src_x, bit_count, palette);
                                          }
                                          transfer_dib(c, *surface, RECT{.left = x_begin, .top = y, .right = x_end, .bottom = y + 1},
                                                       dib_transfer::store);
                                      });
                ++copied;
            }

            present_win_surface(c, present_handle, surface);
            return static_cast<int>(copied);
        }

        // Software Vulkan/GL drivers (e.g. SwiftShader) present a rendered frame by grabbing the window DC
        // with GetDC and StretchDIBits-ing the framebuffer into it -- there is no BeginPaint/EndPaint on
        // this path. We blit the source DIB into the DC's backing surface (nearest-neighbour scaled from
        // the source rectangle onto the destination rectangle) and, for a window-backed DC, present the
        // surface to the UI immediately, mirroring what NtUserEndPaint does for ordinary GDI painting.
        int handle_NtGdiStretchDIBitsInternal(const syscall_context& c, const hdc dc, const int x_dst, const int y_dst, const int dst_width,
                                              const int dst_height, const int x_src, const int y_src, const int src_width,
                                              const int src_height, const emulator_pointer bits, const emulator_pointer info,
                                              const uint32_t color_use, const uint32_t /*rop*/, const uint32_t /*max_info*/,
                                              const uint32_t max_bits, const uint64_t /*color_transform*/)
        {
            if (bits == 0 || info == 0 || dst_width == 0 || dst_height == 0 || src_width <= 0 || src_height <= 0)
            {
                return 0;
            }

            int32_t origin_x = 0;
            int32_t origin_y = 0;
            uint32_t present_handle = 0;
            gdi::clip_region visible{};
            gdi_bitmap_surface* surface = resolve_dc_draw_target(c, dc, origin_x, origin_y, present_handle, visible);
            if (!surface)
            {
                return 0;
            }

            const auto position = device_position(c, dc, x_dst, y_dst);
            const auto header = read_bitmap_info_header(c, info);
            if (!header)
            {
                c.win_emu.log.warn("NtGdiStretchDIBitsInternal: unsupported DIB header (size=%u)\n", c.emu.read_memory<uint32_t>(info));
                return 0;
            }

            const auto bit_count = header->biBitCount;
            if (!is_supported_dib(*header, color_use) || header->biHeight == 0)
            {
                c.win_emu.log.warn("NtGdiStretchDIBitsInternal: unsupported DIB (bpp=%u compression=%u usage=%u width=%d)\n", bit_count,
                                   static_cast<uint32_t>(header->biCompression), color_use, static_cast<int32_t>(header->biWidth));
                return 0;
            }

            const bool top_down = header->biHeight < 0;
            const auto img_width = static_cast<uint32_t>(header->biWidth);
            const auto img_height = static_cast<uint32_t>(top_down ? -header->biHeight : header->biHeight);

            const size_t stride = dib_stride(img_width, bit_count);

            const auto palette = read_dib_palette(c, info, *header);

            std::vector<uint8_t> data(stride * img_height);
            if (data.empty())
            {
                return 0;
            }
            if (max_bits != 0 && data.size() > max_bits)
            {
                data.resize(max_bits);
            }
            c.emu.read_memory(bits, data.data(), data.size());
            const auto available_rows = static_cast<uint32_t>(data.size() / stride);

            // Nearest-neighbour scale the source rectangle onto the destination rectangle. Negative dest
            // extents mirror the image (GDI semantics); the source rectangle is taken as positive.
            const int dst_w = std::abs(dst_width);
            const int dst_h = std::abs(dst_height);
            const bool flip_x = dst_width < 0;
            const bool flip_y = dst_height < 0;

            for (int dy = 0; dy < dst_h; ++dy)
            {
                const auto src_off_y = static_cast<uint32_t>(static_cast<int64_t>(dy) * src_height / dst_h);
                const auto img_y = static_cast<uint32_t>(y_src) + src_off_y;
                if (img_y >= img_height)
                {
                    continue;
                }
                const uint32_t bits_row = top_down ? img_y : (img_height - 1 - img_y);
                if (bits_row >= available_rows)
                {
                    continue;
                }
                const uint8_t* row = data.data() + static_cast<size_t>(bits_row) * stride;
                const int64_t out_y = position.y + origin_y + (flip_y ? (dst_h - 1 - dy) : dy);
                const int64_t left = position.x + origin_x;

                visible.for_each_span(clamped_to_surface(*surface, left, out_y, left + dst_w, out_y + 1),
                                      [&](const LONG x_begin, const LONG x_end, const LONG y) {
                                          const RECT area{.left = x_begin, .top = y, .right = x_end, .bottom = y + 1};
                                          if (!transfer_dib(c, *surface, area, dib_transfer::load))
                                          {
                                              return;
                                          }
                                          auto* out = surface_row(*surface, y);
                                          for (auto x = x_begin; x < x_end; ++x)
                                          {
                                              const auto offset = x - left;
                                              const auto dx = flip_x ? dst_w - 1 - offset : offset;
                                              const auto img_x = static_cast<uint32_t>(x_src) +
                                                                 static_cast<uint32_t>(static_cast<int64_t>(dx) * src_width / dst_w);
                                              if (img_x < img_width)
                                              {
                                                  out[x] = dib_pixel_to_bgra32(row, img_x, bit_count, palette);
                                              }
                                          }
                                          transfer_dib(c, *surface, area, dib_transfer::store);
                                      });
            }

            present_win_surface(c, present_handle, surface);

            return static_cast<int>(img_height);
        }

        uint32_t handle_NtGdiDeleteObjectApp(const syscall_context& c, const uint32_t handle_value)
        {
            GDI_HANDLE_ENTRY64 entry{};
            uint64_t entry_addr = 0;
            if (!read_gdi_entry_for_handle(c, handle_value, entry, entry_addr))
            {
                return 0;
            }

            if (is_system_gdi_object(c, handle_value))
            {
                return 1;
            }

            const emulator_object<GDI_HANDLE_ENTRY64> entry_obj{c.emu, entry_addr};
            entry_obj.access([&](GDI_HANDLE_ENTRY64& writable) {
                const auto unique = writable.Unique;
                writable = {};
                writable.Unique = unique;
            });

            if (handle_value == c.proc.gdi_default_dc_handle)
            {
                c.proc.gdi_default_dc_handle = 0;
            }

            if (const auto bmp_it = c.proc.gdi_bitmap_surfaces.find(handle_value);
                bmp_it != c.proc.gdi_bitmap_surfaces.end() && bmp_it->second.guest_owns_memory && bmp_it->second.guest_bits != 0)
            {
                c.win_emu.memory.release_memory(bmp_it->second.guest_bits, 0);
            }
            if (entry.Object != 0)
            {
                c.win_emu.memory.release_memory(entry.Object, 0);
            }

            c.proc.gdi_dc_states.erase(handle_value);
            c.proc.gdi_bitmap_surfaces.erase(handle_value);
            c.proc.gdi_fonts.erase(handle_value);
            c.proc.gdi_regions.erase(handle_value);
            c.proc.gdi_palettes.erase(handle_value);
            return 1;
        }

        uint64_t handle_NtGdiSelectBitmap(const syscall_context& c, const hdc dc, const handle bitmap)
        {
            const auto it = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
            if (it == c.proc.gdi_dc_states.end())
            {
                return 0;
            }

            if (!it->second.is_memory_dc)
            {
                return 0;
            }

            const auto bitmap_handle = static_cast<uint32_t>(bitmap.bits);
            if (!c.proc.gdi_bitmap_surfaces.contains(bitmap_handle))
            {
                return 0;
            }

            if (bitmap_handle != c.proc.gdi_memory_dc_default_bitmap_handle)
            {
                for (const auto& [other_dc, state] : c.proc.gdi_dc_states)
                {
                    if (other_dc != static_cast<uint32_t>(dc) && state.selected_bitmap == bitmap_handle)
                    {
                        return 0;
                    }
                }
            }

            const auto old = it->second.selected_bitmap;
            it->second.selected_bitmap = bitmap_handle;
            return old;
        }

        uint64_t handle_NtGdiSelectFont(const syscall_context& c, const hdc dc, const uint64_t font)
        {
            const auto previous = select_dc_font(c, dc, static_cast<uint32_t>(font));
            if (!previous)
            {
                set_guest_last_error(c, k_error_invalid_handle);
                return 0;
            }
            return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(*previous)));
        }

        BOOL handle_NtGdiFillRgn(const syscall_context& c, const hdc dc, const handle region, const hbrush brush)
        {
            uint64_t dc_attr = 0;
            if (!get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
            {
                return FALSE;
            }

            (void)handle_NtGdiFlush(c);

            const auto rects = read_gdi_region(c, static_cast<uint32_t>(region.bits));
            if (!rects)
            {
                return FALSE;
            }
            if (rects->empty())
            {
                return TRUE;
            }

            int32_t origin_x = 0;
            int32_t origin_y = 0;
            uint32_t present_handle = 0;
            gdi::clip_region visible{};
            auto* surface = resolve_dc_draw_target(c, dc, origin_x, origin_y, present_handle, visible);
            if (!surface)
            {
                return TRUE;
            }

            const auto shift = device_position(c, dc, origin_x, origin_y);
            const auto is_visible = [&](const RECT& rect) {
                return rect.left + shift.x < surface->width && rect.top + shift.y < surface->height && rect.right + shift.x > 0 &&
                       rect.bottom + shift.y > 0;
            };
            if (!std::ranges::any_of(*rects, is_visible))
            {
                return TRUE;
            }

            const auto brush_handle = static_cast<uint32_t>(brush);
            GDI_HANDLE_ENTRY64 brush_entry{};
            uint64_t entry_address = 0;
            if (!read_gdi_entry_for_handle(c, brush_handle, brush_entry, entry_address) || brush_entry.Type != k_gdi_brush_type)
            {
                return FALSE;
            }

            auto color = get_brush_color_in_dc(c, dc, brush_handle);
            if (gdi_object_type(brush_entry) != k_gdi_brush_type)
            {
                if (brush_handle == static_cast<uint32_t>(read_gdi_object_slot(c, k_stock_null_pen_index)))
                {
                    return FALSE;
                }
                color = brush_handle == static_cast<uint32_t>(read_gdi_object_slot(c, k_stock_dc_pen_index))
                            ? read_dc_attr_colorref(c, dc_attr + k_gdi_dc_attr_dc_pen_color_offset)
                            : read_dc_attr_colorref(c, brush_entry.Object + sizeof(uint32_t));
            }
            if (!color)
            {
                return FALSE;
            }

            const auto rop2 = static_cast<uint8_t>(((get_dc_rop2(c, dc) - 1u) & 0xFu) + 1u);
            for (const auto& rect : *rects)
            {
                fill_rect_rop2(c, *surface, visible, rect.left + shift.x, rect.top + shift.y, rect.right + shift.x, rect.bottom + shift.y,
                               *color, rop2);
            }

            present_win_surface(c, present_handle, surface);
            return TRUE;
        }

        hdc handle_NtGdiGetDCforBitmap(const syscall_context& c, const handle bitmap)
        {
            const auto bitmap_handle = static_cast<uint32_t>(bitmap.bits);
            for (const auto& [dc_handle, dc_state] : c.proc.gdi_dc_states)
            {
                if (dc_state.is_memory_dc && dc_state.selected_bitmap == bitmap_handle)
                {
                    return static_cast<hdc>(dc_handle);
                }
            }

            return 0;
        }

        BOOL handle_NtGdiGetDCPoint(const syscall_context& c, const hdc dc, const uint32_t index, const emulator_pointer result)
        {
            constexpr uint32_t redirected_dc_flag = 0x40;
            constexpr uint32_t get_dc_origin = 0x20;
            constexpr uint32_t get_viewport_extent = 1;
            const auto point_kind = index & ~redirected_dc_flag;
            if ((point_kind != get_dc_origin && point_kind != get_viewport_extent) || result == 0)
            {
                return FALSE;
            }

            uint64_t dc_attr{};
            const auto state = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
            if (state == c.proc.gdi_dc_states.end() || !get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
            {
                return FALSE;
            }

            if (point_kind == get_viewport_extent)
            {
                const auto mapping = load_dc_mapping(c, dc_attr);
                return mapping && store_dc_mapping(c, dc_attr, *mapping) &&
                               c.emu.try_write_memory(result, &mapping->viewport_ext, sizeof(mapping->viewport_ext))
                           ? TRUE
                           : FALSE;
            }

            POINT origin{};
            if (state->second.target_window != 0)
            {
                const auto* win = c.proc.windows.get(state->second.target_window);
                if (!win)
                {
                    return FALSE;
                }
                origin = c.proc.window_screen_origin(*win);
                origin.x += win->client_x_offset();
                origin.y += win->client_y_offset();
            }
            return c.emu.try_write_memory(result, &origin, sizeof(origin)) ? TRUE : FALSE;
        }

        BOOL handle_NtGdiGetDCDword(const syscall_context& c, const hdc dc, const uint32_t index, const emulator_pointer result)
        {
            if (dc == 0 || result == 0 || index > 8)
            {
                return FALSE;
            }

            const auto dc_state = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
            if (dc_state == c.proc.gdi_dc_states.end())
            {
                return FALSE;
            }

            constexpr uint32_t is_memory_dc_index = 7;
            const uint32_t value = index == is_memory_dc_index && dc_state->second.is_memory_dc ? 1 : 0;
            return c.emu.try_write_memory(result, &value, sizeof(value)) ? TRUE : FALSE;
        }

        BOOL handle_NtGdiSetBrushOrg(const syscall_context& c, const hdc dc, const int /*x*/, const int /*y*/, const emulator_pointer prev)
        {
            if (dc == 0)
            {
                return FALSE;
            }

            if (prev != 0)
            {
                constexpr POINT previous{};
                c.emu.write_memory(prev, &previous, sizeof(previous));
            }

            return TRUE;
        }

        uint64_t handle_NtGdiHfontCreate(const syscall_context& c, const emulator_pointer logfont, const uint32_t /*angle*/)
        {
            const auto handle = allocate_gdi_object(c, k_gdi_font_type, k_gdi_font_attr_size);
            if (handle != 0 && logfont != 0)
            {
                c.proc.gdi_fonts[handle] = emulator_object<EMU_LOGFONTW>{c.emu, logfont}.read();
            }
            return handle;
        }

        namespace
        {
            bool is_word_aligned(const emulator_pointer address)
            {
                return (address & 1) == 0;
            }

            uint32_t get_brush_object(const syscall_context& c, const uint64_t attr, const uint32_t size, const emulator_pointer buffer)
            {
                if (buffer == 0)
                {
                    return k_logbrush_size;
                }

                if (size == 0 || !is_word_aligned(buffer))
                {
                    return 0;
                }

                const auto brush = read_gdi_brush_attr(c, attr);
                std::array<uint8_t, k_logbrush_size> object{};
                std::memcpy(object.data(), &brush.style, sizeof(brush.style));
                std::memcpy(object.data() + sizeof(uint32_t), &brush.color, sizeof(brush.color));
                std::memcpy(object.data() + (2 * sizeof(uint32_t)), &brush.hatch, sizeof(brush.hatch));

                return c.emu.try_write_memory(buffer, object.data(), std::min(size, k_logbrush_size)) ? k_logbrush_size : 0;
            }

            uint32_t get_pen_object(const syscall_context& c, const uint64_t attr, const uint32_t size, const emulator_pointer buffer)
            {
                if (buffer == 0)
                {
                    return k_logpen_size;
                }

                if (!is_word_aligned(buffer))
                {
                    return 0;
                }

                const auto pen = read_gdi_pen_attr(c, attr);
                if (pen.style == k_ps_null && size == k_extlogpen_size)
                {
                    std::array<uint8_t, k_extlogpen_size> ext_object{};
                    std::memcpy(ext_object.data(), &pen.style, sizeof(pen.style));
                    return c.emu.try_write_memory(buffer, ext_object.data(), ext_object.size()) ? k_extlogpen_size : 0;
                }

                if (size < k_logpen_size)
                {
                    return 0;
                }

                const std::array<uint32_t, 4> object{pen.style, pen.width, 0, pen.color};
                return c.emu.try_write_memory(buffer, object.data(), sizeof(object)) ? k_logpen_size : 0;
            }
        }

        uint32_t handle_NtGdiExtGetObjectW(const syscall_context& c, const uint32_t handle_value, const uint32_t size,
                                           const emulator_pointer buffer)
        {
            GDI_HANDLE_ENTRY64 entry{};
            uint64_t entry_addr = 0;
            if (!read_gdi_entry_for_handle(c, handle_value, entry, entry_addr))
            {
                return 0;
            }

            const auto object_type = gdi_object_type(entry);
            if (object_type == k_gdi_brush_type)
            {
                return get_brush_object(c, entry.Object, size, buffer);
            }

            if (object_type == k_gdi_pen_type)
            {
                return get_pen_object(c, entry.Object, size, buffer);
            }

            const auto surface_it = c.proc.gdi_bitmap_surfaces.find(handle_value);
            const auto is_bitmap = object_type == k_gdi_bitmap_type && surface_it != c.proc.gdi_bitmap_surfaces.end();
            const auto is_dib_section = is_bitmap && surface_it->second.is_dib_section;

            uint32_t object_size = get_gdi_object_size(object_type);
            if (object_size == 0)
            {
                return 0;
            }

            if (buffer == 0)
            {
                return object_size;
            }

            if (is_dib_section && size >= k_dibsection64_size)
            {
                object_size = k_dibsection64_size;
            }

            if (size < object_size)
            {
                return 0;
            }

            std::vector<uint8_t> object_data(object_size, 0);

            if (object_type == k_gdi_palette_type)
            {
                const auto palette = c.proc.gdi_palettes.find(handle_value);
                const auto entry_count = static_cast<uint16_t>(palette == c.proc.gdi_palettes.end() ? 0 : palette->second.size());
                std::memcpy(object_data.data(), &entry_count, sizeof(entry_count));
            }
            else if (is_bitmap)
            {
                const auto& surface = surface_it->second;
                const auto bpp = static_cast<uint16_t>(surface.guest_bpp != 0 ? surface.guest_bpp : 32u);
                // GetObject reports the packed scan line even when a memory DC uses a larger pitch.
                const auto width_bytes = static_cast<uint32_t>(dib_stride(surface.width, bpp));

                const utils::safe_buffer_accessor<uint8_t> bitmap{object_data};
                bitmap.as<int32_t>(4).set(static_cast<int32_t>(surface.width));
                bitmap.as<int32_t>(8).set(static_cast<int32_t>(surface.height));
                bitmap.as<int32_t>(12).set(static_cast<int32_t>(width_bytes));
                bitmap.as<uint16_t>(16).set(1);
                bitmap.as<uint16_t>(18).set(bpp);
                bitmap.as<uint64_t>(24).set(surface.guest_bits);

                if (object_size == k_dibsection64_size)
                {
                    std::memcpy(object_data.data() + k_bitmap64_size, &surface.dib_header, sizeof(surface.dib_header));
                    std::memcpy(object_data.data() + k_bitmap64_size + sizeof(surface.dib_header), surface.dib_bitfields.data(),
                                sizeof(surface.dib_bitfields));
                    bitmap.as<uint64_t>(0x58).set(surface.dib_section);
                    bitmap.as<uint32_t>(0x60).set(surface.dib_offset);
                }
            }
            else if (object_type == k_gdi_font_type)
            {
                if (const auto font_it = c.proc.gdi_fonts.find(handle_value); font_it != c.proc.gdi_fonts.end())
                {
                    std::memcpy(object_data.data(), &font_it->second, std::min(object_data.size(), sizeof(font_it->second)));
                }
            }

            c.emu.write_memory(buffer, object_data.data(), object_data.size());
            return object_size;
        }

        BOOL handle_NtGdiEnumFonts(const syscall_context& c, const hdc dc, const ULONG /*type*/, const ULONG /*win32_compat*/,
                                   const ULONG face_name_len, const emulator_pointer face_name, const ULONG charset,
                                   const emulator_pointer count, const emulator_pointer buffer)
        {
            if (dc == 0 || count == 0 || (face_name_len != 0 && face_name == 0))
            {
                return FALSE;
            }

            std::array<char16_t, 32> face_filter{};
            if (face_name_len != 0)
            {
                const auto copied_length = std::min<size_t>(face_name_len, face_filter.size() - 1);
                c.emu.read_memory(face_name, face_filter.data(), copied_length * sizeof(char16_t));
            }

            std::vector<font_enum_record> fonts;
            if (face_filter.front() == u'\0' ||
                utils::string::equals_ignore_case(std::u16string_view{face_filter.data()}, std::u16string_view{u"Segoe UI"}))
            {
                struct font_style
                {
                    std::u16string_view full_name;
                    std::u16string_view style;
                    LONG weight;
                    bool italic;
                    bool supports_arabic_and_hebrew;
                };

                constexpr std::array styles{
                    font_style{.full_name = u"Segoe UI",
                               .style = u"Regular",
                               .weight = FW_NORMAL,
                               .italic = false,
                               .supports_arabic_and_hebrew = true},
                    font_style{.full_name = u"Segoe UI Bold",
                               .style = u"Bold",
                               .weight = FW_BOLD,
                               .italic = false,
                               .supports_arabic_and_hebrew = true},
                    font_style{.full_name = u"Segoe UI Bold Italic",
                               .style = u"Bold Italic",
                               .weight = FW_BOLD,
                               .italic = true,
                               .supports_arabic_and_hebrew = false},
                    font_style{.full_name = u"Segoe UI Italic",
                               .style = u"Italic",
                               .weight = FW_NORMAL,
                               .italic = true,
                               .supports_arabic_and_hebrew = false},
                };
                constexpr std::array<std::pair<BYTE, std::u16string_view>, 10> scripts{
                    std::pair{static_cast<BYTE>(ANSI_CHARSET), u"Western"sv},
                    std::pair{static_cast<BYTE>(SHIFTJIS_CHARSET), u"Japanese"sv},
                    std::pair{static_cast<BYTE>(HEBREW_CHARSET), u"Hebrew"sv},
                    std::pair{static_cast<BYTE>(ARABIC_CHARSET), u"Arabic"sv},
                    std::pair{static_cast<BYTE>(GREEK_CHARSET), u"Greek"sv},
                    std::pair{static_cast<BYTE>(TURKISH_CHARSET), u"Turkish"sv},
                    std::pair{static_cast<BYTE>(BALTIC_CHARSET), u"Baltic"sv},
                    std::pair{static_cast<BYTE>(EASTEUROPE_CHARSET), u"Central European"sv},
                    std::pair{static_cast<BYTE>(RUSSIAN_CHARSET), u"Cyrillic"sv},
                    std::pair{static_cast<BYTE>(VIETNAMESE_CHARSET), u"Vietnamese"sv},
                };

                for (const auto& style : styles)
                {
                    gdi_font_signature signature{};
                    for (const auto& supported_script : scripts)
                    {
                        const auto font_charset = supported_script.first;
                        if (style.supports_arabic_and_hebrew || (font_charset != ARABIC_CHARSET && font_charset != HEBREW_CHARSET))
                        {
                            add_gdi_font_charset(signature, font_charset);
                        }
                    }

                    for (const auto& [font_charset, script] : scripts)
                    {
                        if ((!style.supports_arabic_and_hebrew && (font_charset == ARABIC_CHARSET || font_charset == HEBREW_CHARSET)) ||
                            (charset != DEFAULT_CHARSET && charset != font_charset))
                        {
                            continue;
                        }

                        auto& font = fonts.emplace_back();
                        font.size = sizeof(font);
                        font.text_metric_offset = offsetof(font_enum_record, text_metric) - offsetof(font_enum_record, type);
                        font.type = TRUETYPE_FONTTYPE;
                        font.log_font.elfLogFont.lfHeight = k_default_font_height;
                        font.log_font.elfLogFont.lfWeight = style.weight;
                        font.log_font.elfLogFont.lfItalic = style.italic ? UINT8_MAX : 0;
                        font.log_font.elfLogFont.lfCharSet = font_charset;
                        font.log_font.elfLogFont.lfPitchAndFamily = DEFAULT_PITCH | FF_SWISS;
                        utils::string::copy(font.log_font.elfLogFont.lfFaceName, u"Segoe UI");
                        utils::string::copy(font.log_font.elfFullName, style.full_name);
                        utils::string::copy(font.log_font.elfStyle, style.style);
                        utils::string::copy(font.log_font.elfScript, script);
                        font.text_metric.ntmTm.tmHeight = k_default_font_height;
                        font.text_metric.ntmTm.tmAscent = k_default_font_ascent;
                        font.text_metric.ntmTm.tmDescent = k_default_font_descent;
                        font.text_metric.ntmTm.tmAveCharWidth = k_default_font_width;
                        font.text_metric.ntmTm.tmMaxCharWidth = k_default_font_width;
                        font.text_metric.ntmTm.tmWeight = style.weight;
                        font.text_metric.ntmTm.tmItalic = style.italic ? UINT8_MAX : 0;
                        font.text_metric.ntmTm.tmCharSet = font_charset;
                        font.text_metric.ntmTm.tmPitchAndFamily = DEFAULT_PITCH | FF_SWISS;
                        font.text_metric.ntmTm.ntmFlags =
                            (style.weight == FW_BOLD ? NTM_BOLD : NTM_REGULAR) | (style.italic ? NTM_ITALIC : 0);

                        std::ranges::copy(signature.unicode_subsets, font.text_metric.fsUsb);
                        std::ranges::copy(signature.code_pages, font.text_metric.fsCsb);
                    }
                }
            }

            const auto required_size = static_cast<uint32_t>(fonts.size() * sizeof(font_enum_record));
            if (buffer == 0)
            {
                c.emu.write_memory(count, &required_size, sizeof(required_size));
                return TRUE;
            }

            uint32_t buffer_size = 0;
            c.emu.read_memory(count, &buffer_size, sizeof(buffer_size));
            const auto written_size = std::min(buffer_size, required_size) / sizeof(font_enum_record) * sizeof(font_enum_record);
            if (written_size != 0)
            {
                c.emu.write_memory(buffer, fonts.data(), written_size);
            }
            c.emu.write_memory(count, &written_size, sizeof(written_size));
            return TRUE;
        }

        uint32_t handle_NtGdiGetTextCharsetInfo(const syscall_context& c, const hdc dc, const emulator_pointer sig,
                                                const uint32_t /*flags*/)
        {
            if (sig != 0)
            {
                std::array<uint8_t, 0x18> zeroed{};
                c.emu.write_memory(sig, zeroed.data(), zeroed.size());
            }

            const auto info = get_dc_charset(c, dc);
            if (!info)
            {
                set_guest_last_error(c, k_error_invalid_handle);
                return DEFAULT_CHARSET;
            }
            return info->charset;
        }

        uint32_t handle_NtGdiQueryFontAssocInfo(const syscall_context&, const hdc /*dc*/)
        {
            return 0;
        }

        namespace
        {
            static_assert(offsetof(EMU_NEWTEXTMETRICW, ntmFlags) == k_textmetric_size);

            struct dc_font_metrics
            {
                EMU_NEWTEXTMETRICW text{};
                uint32_t units_per_em{2048};
                int32_t typo_ascent{k_default_font_ascent};
                int32_t typo_descent{-static_cast<int32_t>(k_default_font_descent)};
                int32_t typo_line_gap{};
            };

            dc_font_metrics dc_text_metrics(const syscall_context& c, const hdc dc)
            {
                dc_font_metrics result{};
                auto& tm = result.text;
                tm.tmHeight = k_default_font_height;
                tm.tmAscent = k_default_font_ascent;
                tm.tmDescent = k_default_font_descent;
                tm.tmAveCharWidth = k_default_font_width;
                tm.tmMaxCharWidth = k_default_font_width;
                tm.tmWeight = k_default_font_weight;
                tm.tmFirstChar = u' ';
                tm.tmLastChar = u'~';
                tm.tmDefaultChar = u'?';
                tm.tmBreakChar = u' ';
                const auto charset = get_dc_charset(c, dc);
                tm.tmCharSet = charset ? charset->charset : DEFAULT_CHARSET;

                const auto logfont = logfont_for_dc(c, dc);
                if (!logfont)
                {
                    return result;
                }

                if (const auto font = make_font_source(c).select(*logfont))
                {
                    try
                    {
                        const auto metrics = c.proc.gdi_font_resources.metrics(*font);
                        result.units_per_em = metrics.units_per_em;
                        result.typo_ascent = metrics.typo_ascent;
                        result.typo_descent = metrics.typo_descent;
                        result.typo_line_gap = metrics.typo_line_gap;
                        tm.tmHeight = metrics.ascent + metrics.descent;
                        tm.tmAscent = metrics.ascent;
                        tm.tmDescent = metrics.descent;
                        tm.tmInternalLeading = std::max(0, metrics.ascent + metrics.descent - static_cast<int32_t>(font->pixel_height));
                        tm.tmExternalLeading = std::max(0, metrics.height - metrics.ascent - metrics.descent);
                        tm.tmAveCharWidth = metrics.average_width;
                        tm.tmMaxCharWidth = metrics.maximum_width;
                        tm.tmWeight = logfont->lfWeight;
                        tm.tmItalic = logfont->lfItalic;
                    }
                    catch (...)
                    {
                        return result;
                    }
                }

                return result;
            }
        }

        uint32_t handle_NtGdiGetTextMetricsW(const syscall_context& c, const hdc dc, const emulator_pointer ptm, const uint32_t cj)
        {
            if (dc == 0 || ptm == 0 || cj < k_textmetric_size)
            {
                return 0;
            }

            const auto tm = dc_text_metrics(c, dc).text;
            c.emu.write_memory(ptm, &tm, k_textmetric_size);
            return 1;
        }

        int32_t handle_NtGdiGetTextFaceW(const syscall_context& c, const hdc dc, const int32_t count, const emulator_pointer face_name,
                                         const BOOL /*alias_name*/)
        {
            if (dc == 0)
            {
                return 0;
            }

            auto name = std::u16string{u"Segoe UI"};
            if (const auto handle = current_dc_font_handle(c, dc))
            {
                if (const auto logfont = logfont_for_handle(c, *handle))
                {
                    try
                    {
                        const auto source = make_font_source(c);
                        if (const auto font = source.select(*logfont))
                        {
                            if (const auto family = c.proc.gdi_font_resources.family_name(*font); !family.empty())
                            {
                                name = std::u16string{family};
                            }
                        }
                    }
                    catch (...)
                    {
                    }
                }
            }

            const auto required = static_cast<int32_t>(name.size() + 1);
            if (face_name == 0)
            {
                return required;
            }

            if (count <= 0)
            {
                return 0;
            }

            const auto writable_chars = std::min<int32_t>(count - 1, static_cast<int32_t>(name.size()));
            if (writable_chars > 0)
            {
                c.emu.write_memory(face_name, name.data(), static_cast<size_t>(writable_chars) * sizeof(char16_t));
            }

            const char16_t terminator = u'\0';
            c.emu.write_memory(face_name + static_cast<uint64_t>(writable_chars) * sizeof(char16_t), &terminator, sizeof(terminator));
            return required;
        }

        uint32_t handle_NtGdiGetKerningPairs(const syscall_context&, const hdc /*dc*/, const uint32_t /*pair_count*/,
                                             const emulator_pointer /*pairs*/)
        {
            return 0;
        }

        BOOL handle_NtGdiGetTextExtent(const syscall_context& c, const hdc dc, const emulator_pointer text, const int32_t char_count,
                                       const emulator_pointer size, const ULONG flags)
        {
            if (dc == 0 || size == 0 || char_count < 0)
            {
                return FALSE;
            }

            if (char_count == 0)
            {
                constexpr SIZE empty_size{};
                return write_guest_block(c, size, &empty_size, sizeof(empty_size)) ? TRUE : FALSE;
            }

            if (static_cast<uint64_t>(char_count) > max_text_extent_chars ||
                !is_readable_range(c.win_emu, text, static_cast<uint64_t>(char_count) * sizeof(char16_t)))
            {
                return FALSE;
            }

            std::u16string glyphs(static_cast<size_t>(char_count), u'\0');
            c.emu.read_memory(text, glyphs.data(), glyphs.size() * sizeof(char16_t));

            try
            {
                const auto input = (flags & k_gte_indices) != 0 ? gdi_text::glyph_input::indices : gdi_text::glyph_input::characters;
                const auto measured = measure_text_for_dc(c, dc, glyphs, input, {});
                const SIZE text_size{
                    .cx = clamp_to_long(measured.width),
                    .cy = measured.height,
                };
                return write_guest_block(c, size, &text_size, sizeof(text_size)) ? TRUE : FALSE;
            }
            catch (...)
            {
                return FALSE;
            }
        }

        BOOL handle_NtGdiGetTextExtentExW(const syscall_context& c, const hdc dc, const emulator_pointer text, const ULONG char_count,
                                          const ULONG max_extent, const emulator_object<ULONG> fit, const emulator_pointer extents,
                                          const emulator_pointer size, const ULONG flags)
        {
            // Windows answers an empty string without looking at the DC or the text.
            if (char_count == 0)
            {
                constexpr SIZE empty_size{};
                constexpr ULONG no_fit = 0;
                if (size == 0 || !write_guest_block(c, size, &empty_size, sizeof(empty_size)))
                {
                    return FALSE;
                }

                if (fit && !write_guest_block(c, fit.value(), &no_fit, sizeof(no_fit)))
                {
                    return FALSE;
                }

                return TRUE;
            }

            // Windows reads the whole text before writing anything.
            if (dc == 0 || size == 0 || char_count > max_text_extent_chars ||
                !is_readable_range(c.win_emu, text, static_cast<uint64_t>(char_count) * sizeof(char16_t)))
            {
                return FALSE;
            }

            std::u16string glyphs(char_count, u'\0');
            c.emu.read_memory(text, glyphs.data(), glyphs.size() * sizeof(char16_t));

            try
            {
                const auto input = (flags & k_gte_ex_indices) != 0 ? gdi_text::glyph_input::indices : gdi_text::glyph_input::characters;

                // Collect the per-unit cumulative widths first; size, fit and extents are written in that order and
                // Windows fails the call at the first output that faults, after writing the earlier ones.
                std::vector<ULONG> cumulative{};
                cumulative.reserve(glyphs.size());
                const auto measured = measure_text_for_dc(c, dc, glyphs, input, [&](const gdi_text::measured_cell& cell) {
                    for (uint32_t unit = 0; unit < cell.unit_count; ++unit)
                    {
                        cumulative.push_back(clamp_extent(cell.origin + cell.advance * (unit + 1) / cell.unit_count));
                    }
                });

                const SIZE text_size{
                    .cx = clamp_to_long(measured.width),
                    .cy = measured.height,
                };
                if (!write_guest_block(c, size, &text_size, sizeof(text_size)))
                {
                    return FALSE;
                }

                const auto fitting =
                    static_cast<ULONG>(std::distance(cumulative.begin(), std::ranges::upper_bound(cumulative, max_extent)));
                if (fit && !write_guest_block(c, fit.value(), &fitting, sizeof(fitting)))
                {
                    return FALSE;
                }

                const auto extent_count = fit ? fitting : static_cast<ULONG>(cumulative.size());
                if (extents != 0 && extent_count != 0 && !write_entries_up_to_fault(c, extents, cumulative.data(), extent_count))
                {
                    return FALSE;
                }

                return TRUE;
            }
            catch (...)
            {
                return FALSE;
            }
        }

        BOOL handle_NtGdiGetCharWidthW(const syscall_context& c, const hdc dc, const UINT first_char, const UINT char_count,
                                       const emulator_pointer chars, const UINT flags, const emulator_pointer buffer)
        {
            if (!is_char_metric_request_valid(c, dc, char_count, sizeof(int32_t), chars, buffer))
            {
                return FALSE;
            }

            std::u16string text(char_count, u'\0');
            if (chars != 0)
            {
                if (!c.win_emu.memory.try_read_memory(chars, text.data(), text.size() * sizeof(char16_t)))
                {
                    return FALSE;
                }
            }
            else
            {
                for (UINT i = 0; i < char_count; ++i)
                {
                    text[i] = static_cast<char16_t>(first_char + i);
                }
            }

            try
            {
                const auto input = (flags & k_gcw_indices) != 0 ? gdi_text::glyph_input::indices : gdi_text::glyph_input::utf16_units;
                const auto as_integer = (flags & k_gcw_int) != 0;
                std::vector<int32_t> widths{};
                std::vector<float> float_widths{};
                measure_text_for_dc(c, dc, text, input, [&](const gdi_text::measured_cell& cell) {
                    if (as_integer)
                    {
                        widths.push_back(static_cast<int32_t>(cell.advance));
                    }
                    else
                    {
                        float_widths.push_back(static_cast<float>(cell.advance));
                    }
                });

                if (as_integer)
                {
                    return write_entries_up_to_fault(c, buffer, widths.data(), static_cast<UINT>(widths.size())) ? TRUE : FALSE;
                }

                return write_entries_up_to_fault(c, buffer, float_widths.data(), static_cast<UINT>(float_widths.size())) ? TRUE : FALSE;
            }
            catch (...)
            {
                return FALSE;
            }
        }

        BOOL handle_NtGdiGetCharABCWidthsW(const syscall_context& c, const hdc dc, const UINT first_char, const UINT char_count,
                                           const emulator_pointer chars, const UINT flags, const emulator_pointer buffer)
        {
            if (!is_char_metric_request_valid(c, dc, char_count, sizeof(ABC), chars, buffer))
            {
                return FALSE;
            }

            std::u16string text(char_count, u'\0');
            if (chars != 0)
            {
                if (!c.win_emu.memory.try_read_memory(chars, text.data(), text.size() * sizeof(char16_t)))
                {
                    return FALSE;
                }
            }
            else
            {
                for (UINT i = 0; i < char_count; ++i)
                {
                    text[i] = static_cast<char16_t>(first_char + i);
                }
            }

            try
            {
                const auto input = (flags & k_gcabcw_indices) != 0 ? gdi_text::glyph_input::indices : gdi_text::glyph_input::utf16_units;
                const auto as_integer = (flags & k_gcabcw_int) != 0;
                std::vector<ABC> metrics{};
                std::vector<ABCFLOAT> float_metrics{};
                measure_text_for_dc(c, dc, text, input, [&](const gdi_text::measured_cell& cell) {
                    if (as_integer)
                    {
                        metrics.push_back(
                            {.abcA = static_cast<LONG>(cell.a), .abcB = static_cast<UINT>(cell.b), .abcC = static_cast<LONG>(cell.c)});
                    }
                    else
                    {
                        float_metrics.push_back({.abcfA = static_cast<float>(cell.a),
                                                 .abcfB = static_cast<float>(cell.b),
                                                 .abcfC = static_cast<float>(cell.c)});
                    }
                });

                if (as_integer)
                {
                    return write_entries_up_to_fault(c, buffer, metrics.data(), static_cast<UINT>(metrics.size())) ? TRUE : FALSE;
                }

                return write_entries_up_to_fault(c, buffer, float_metrics.data(), static_cast<UINT>(float_metrics.size())) ? TRUE : FALSE;
            }
            catch (...)
            {
                return FALSE;
            }
        }

        namespace
        {
            struct glyph_outline_metrics
            {
                uint32_t width{};
                uint32_t height{};
                POINT origin{};
                int16_t advance_x{};
                int16_t advance_y{};
            };

            static_assert(sizeof(glyph_outline_metrics) == 20);

            std::shared_ptr<const gdi_glyph_bitmap> rasterize_dc_glyph(const syscall_context& c, const hdc dc, const UINT character,
                                                                       const UINT format)
            {
                constexpr UINT ggo_glyph_index = 0x80;

                const auto request = logfont_for_dc(c, dc);
                if (!request)
                {
                    return {};
                }

                const auto indexed = (format & ggo_glyph_index) != 0;
                const auto font = make_font_source(c).select(*request, indexed ? 0 : character);
                if (!font)
                {
                    return {};
                }

                try
                {
                    auto& fonts = c.proc.gdi_font_resources;
                    const auto index = indexed ? character : fonts.glyph_index(*font, character);
                    return fonts.rasterize(*font, index);
                }
                catch (...)
                {
                    return {};
                }
            }
        }

        uint32_t handle_NtGdiGetGlyphOutline(const syscall_context& c, const hdc dc, const UINT character, const UINT format,
                                             const emulator_pointer glyph_metrics, const DWORD buffer_size, const emulator_pointer buffer,
                                             const emulator_pointer mat2)
        {
            static constexpr uint32_t gdi_error = 0xFFFFFFFF;
            static constexpr uint32_t ggo_metrics = 0;
            static constexpr uint32_t ggo_bitmap = 1;
            static constexpr uint32_t ggo_native = 2;
            static constexpr uint32_t ggo_gray2_bitmap = 4;
            static constexpr uint32_t ggo_gray4_bitmap = 5;
            static constexpr uint32_t ggo_gray8_bitmap = 6;
            static constexpr uint32_t format_mask = 0x7;

            if (dc == 0 || glyph_metrics == 0 || mat2 == 0)
            {
                return gdi_error;
            }

            const auto glyph_format = format & format_mask;
            const auto glyph = glyph_format == ggo_native ? nullptr : rasterize_dc_glyph(c, dc, character, format);
            const uint32_t glyph_width = glyph ? glyph->width : 8;
            const uint32_t glyph_height = glyph ? glyph->height : 16;
            const glyph_outline_metrics metrics{
                .width = glyph_width,
                .height = glyph_height,
                .origin = {.x = glyph ? glyph->left : 0, .y = glyph ? glyph->top : 12},
                .advance_x = static_cast<int16_t>(glyph ? (glyph->metrics.advance_x_26_6 + 32) / 64 : 8),
            };

            c.emu.write_memory(glyph_metrics, &metrics, sizeof(metrics));

            if (glyph_format == ggo_metrics)
            {
                return 0;
            }

            const auto make_pointfx = [](const int16_t x, const int16_t y) {
                return POINTFX{
                    .x = {.fract = 0, .value = x},
                    .y = {.fract = 0, .value = y},
                };
            };
            const auto append_outline = []<typename T>(std::vector<uint8_t>& outline, const T& value) {
                const auto* const bytes = reinterpret_cast<const uint8_t*>(&value);
                outline.insert(outline.end(), bytes, bytes + sizeof(value));
            };
            const auto make_native_outline = [&]() {
                std::vector<uint8_t> outline;
                const std::array<POINTFX, 4> points{
                    make_pointfx(static_cast<int16_t>(glyph_width), 0),
                    make_pointfx(static_cast<int16_t>(glyph_width), static_cast<int16_t>(glyph_height)),
                    make_pointfx(0, static_cast<int16_t>(glyph_height)),
                    make_pointfx(0, 0),
                };

                const EMU_TTPOLYCURVE_HEADER curve{
                    .wType = 1,
                    .cpfx = static_cast<uint16_t>(points.size()),
                };
                const EMU_TTPOLYGONHEADER header{
                    .cb = static_cast<uint32_t>(sizeof(EMU_TTPOLYGONHEADER) + sizeof(EMU_TTPOLYCURVE_HEADER) + sizeof(points)),
                    .dwType = 24,
                    .pfxStart = make_pointfx(0, 0),
                };

                outline.reserve(header.cb);
                append_outline(outline, header);
                append_outline(outline, curve);
                append_outline(outline, points);
                return outline;
            };

            std::vector<uint8_t> native_outline;
            uint32_t required_size = 0;
            switch (glyph_format)
            {
            case ggo_bitmap:
                required_size = ((glyph_width + 31) / 32) * 4 * glyph_height;
                break;
            case ggo_gray2_bitmap:
            case ggo_gray4_bitmap:
            case ggo_gray8_bitmap:
                required_size = ((glyph_width + 3) & ~3u) * glyph_height;
                break;
            case ggo_native:
                native_outline = make_native_outline();
                required_size = static_cast<uint32_t>(native_outline.size());
                break;
            default:
                return gdi_error;
            }

            if (buffer == 0 || buffer_size == 0)
            {
                return required_size;
            }

            if (buffer_size < required_size)
            {
                return gdi_error;
            }

            if (glyph_format == ggo_native)
            {
                c.emu.write_memory(buffer, native_outline.data(), native_outline.size());
            }
            else
            {
                std::vector<uint8_t> bitmap(required_size);

                std::vector<uint8_t> fallback;
                if (!glyph)
                {
                    gdi_bitmap_surface glyph_surface{
                        .width = 8,
                        .height = 16,
                        .pixels = std::vector<uint32_t>(8 * 16),
                    };
                    const auto glyph_character = static_cast<char16_t>(
                        character >= debug_font::first_codepoint && character <= debug_font::last_codepoint ? character : u'.');
                    draw_text(c, glyph_surface, gdi::clip_region::whole(8, 16), {}, std::u16string_view{&glyph_character, 1}, 0xFFFFFFFFu,
                              nullptr, {}, false);

                    for (const auto pixel : glyph_surface.pixels)
                    {
                        fallback.push_back(pixel ? 255 : 0);
                    }
                }

                const auto& coverage = glyph ? glyph->coverage : fallback;
                const auto mono = glyph_format == ggo_bitmap;
                const auto stride = mono ? ((glyph_width + 31) / 32) * 4 : ((glyph_width + 3) & ~3u);
                auto levels = 64u;
                if (glyph_format == ggo_gray2_bitmap)
                {
                    levels = 4u;
                }
                else if (glyph_format == ggo_gray4_bitmap)
                {
                    levels = 16u;
                }

                for (uint32_t y = 0; y < glyph_height; ++y)
                {
                    for (uint32_t x = 0; x < glyph_width; ++x)
                    {
                        const auto alpha = coverage[y * glyph_width + x];
                        if (!mono)
                        {
                            bitmap[y * stride + x] = static_cast<uint8_t>((alpha * levels + 127) / 255);
                        }
                        else if (alpha >= 128)
                        {
                            bitmap[y * stride + x / 8] |= static_cast<uint8_t>(0x80u >> (x % 8));
                        }
                    }
                }

                c.emu.write_memory(buffer, bitmap.data(), bitmap.size());
            }

            return required_size;
        }

        uint32_t handle_NtGdiGetOutlineTextMetricsInternalW(const syscall_context& c, const hdc dc, const uint32_t cj_copy,
                                                            const emulator_pointer metrics, const emulator_pointer unknown)
        {
            if (dc == 0)
            {
                return 0;
            }

            static constexpr uint32_t k_outline_text_metric_fixed_size = 0xE8;
            static constexpr uint32_t k_outline_text_metric_text_metric_offset = 0x04;
            static constexpr std::u16string_view k_family_name = u"Segoe UI";
            static constexpr std::u16string_view k_face_name = u"Segoe UI";
            static constexpr std::u16string_view k_style_name = u"Normal";
            static constexpr std::u16string_view k_full_name = u"Segoe UI Regular";

            const auto string_bytes = [](const std::u16string_view str) {
                return static_cast<uint32_t>((str.size() + 1) * sizeof(char16_t));
            };
            const auto ansi_string_bytes = [](const std::u16string_view str) { return static_cast<uint32_t>(str.size() + 1); };

            const auto required_size = k_outline_text_metric_fixed_size + string_bytes(k_family_name) + string_bytes(k_face_name) +
                                       string_bytes(k_style_name) + string_bytes(k_full_name);
            const auto required_size_a = k_outline_text_metric_fixed_size + ansi_string_bytes(k_family_name) +
                                         ansi_string_bytes(k_face_name) + ansi_string_bytes(k_style_name) + ansi_string_bytes(k_full_name);

            if (unknown != 0)
            {
                const auto required_size_a64 = static_cast<uint64_t>(required_size_a);
                c.emu.write_memory(unknown, &required_size_a64, sizeof(required_size_a64));
            }

            if (metrics == 0 || cj_copy == 0)
            {
                return required_size;
            }

            if (cj_copy < required_size)
            {
                return 0;
            }

            std::vector<uint8_t> zeroed(required_size);
            c.emu.write_memory(metrics, zeroed.data(), zeroed.size());

            const auto write_u32 = [&](const uint32_t offset, const uint32_t value) {
                c.emu.write_memory(metrics + offset, &value, sizeof(value));
            };
            const auto write_i32 = [&](const uint32_t offset, const int32_t value) {
                c.emu.write_memory(metrics + offset, &value, sizeof(value));
            };
            const auto write_offset = [&](const uint32_t pointer_offset, const uint32_t string_offset_value) {
                const auto value64 = static_cast<uint64_t>(string_offset_value);
                c.emu.write_memory(metrics + pointer_offset, &value64, sizeof(value64));
            };

            write_u32(0x00, required_size);

            const auto font_metrics = dc_text_metrics(c, dc);
            const auto& tm = font_metrics.text;
            c.emu.write_memory(metrics + k_outline_text_metric_text_metric_offset, &tm, k_textmetric_size);

            write_u32(0x60, font_metrics.units_per_em);
            write_i32(0x64, font_metrics.typo_ascent);
            write_i32(0x68, font_metrics.typo_descent);
            write_i32(0x6C, font_metrics.typo_line_gap);
            write_i32(0x70, tm.tmAscent);
            write_i32(0x74, tm.tmHeight / 2);
            write_i32(0x78, 0);
            write_i32(0x7C, tm.tmAscent);
            write_i32(0x80, tm.tmMaxCharWidth);
            write_i32(0x84, -tm.tmDescent);
            write_i32(0x88, tm.tmAscent);
            write_i32(0x8C, -tm.tmDescent);
            write_i32(0x90, tm.tmExternalLeading);
            write_u32(0x94, 8);
            write_i32(0x98, tm.tmAveCharWidth / 2);
            write_i32(0x9C, tm.tmHeight / 2);
            write_i32(0xA0, 0);
            write_i32(0xA4, -tm.tmDescent / 2);
            write_i32(0xA8, tm.tmAveCharWidth / 2);
            write_i32(0xAC, tm.tmHeight / 2);
            write_i32(0xB0, 0);
            write_i32(0xB4, tm.tmAscent / 2);
            write_u32(0xB8, 1);
            write_i32(0xBC, tm.tmHeight / 3);
            write_i32(0xC0, 1);
            write_i32(0xC4, -1);

            auto string_offset = k_outline_text_metric_fixed_size;
            const auto write_string = [&](const uint32_t pointer_offset, const std::u16string_view str) {
                const auto string_ptr = metrics + string_offset;
                write_offset(pointer_offset, string_offset);
                c.emu.write_memory(string_ptr, str.data(), str.size() * sizeof(char16_t));

                constexpr char16_t terminator = u'\0';
                c.emu.write_memory(string_ptr + str.size() * sizeof(char16_t), &terminator, sizeof(terminator));
                string_offset += string_bytes(str);
            };

            write_string(0xC8, k_family_name);
            write_string(0xD0, k_face_name);
            write_string(0xD8, k_style_name);
            write_string(0xE0, k_full_name);

            return required_size;
        }

        NTSTATUS handle_NtGdiExtCreateRegion()
        {
            return STATUS_SUCCESS;
        }

        uint64_t handle_NtGdiCreateRectRgn(const syscall_context& c, const LONG x_left, const LONG y_top, const LONG x_right,
                                           const LONG y_bottom)
        {
            const auto region = allocate_gdi_object(c, k_gdi_region_type, k_gdi_region_attr_size);
            const RECT rect{
                .left = (std::min)(x_left, x_right),
                .top = (std::min)(y_top, y_bottom),
                .right = (std::max)(x_left, x_right),
                .bottom = (std::max)(y_top, y_bottom),
            };
            (void)store_gdi_region(c, region, rect_region(rect));
            return region;
        }

        bool set_gdi_region_rect(const syscall_context& c, const handle region, const RECT& rect)
        {
            return store_gdi_region(c, static_cast<uint32_t>(region.bits), rect_region(rect)) != RGN_ERROR;
        }

        int32_t handle_NtGdiCombineRgn(const syscall_context& c, const handle destination, const handle first_source,
                                       const handle second_source, const int32_t mode)
        {
            if (mode < RGN_AND || mode > RGN_COPY)
            {
                c.win_emu.log.error("Unsupported region combine mode: %d\n", mode);
                set_guest_last_error(c, k_error_invalid_parameter);
                return RGN_ERROR;
            }

            const auto first = read_gdi_region(c, static_cast<uint32_t>(first_source.bits));
            const auto second =
                mode == RGN_COPY ? std::optional{std::vector<RECT>{}} : read_gdi_region(c, static_cast<uint32_t>(second_source.bits));
            if (!first || !second)
            {
                set_guest_last_error(c, k_error_invalid_handle);
                return RGN_ERROR;
            }

            const auto result = store_gdi_region(c, static_cast<uint32_t>(destination.bits), combine_regions(*first, *second, mode));
            if (result == RGN_ERROR)
            {
                set_guest_last_error(c, k_error_invalid_handle);
            }

            return result;
        }

        BOOL handle_NtGdiEqualRgn(const syscall_context& c, const handle first_region, const handle second_region)
        {
            const auto first = read_gdi_region(c, static_cast<uint32_t>(first_region.bits));
            const auto second = read_gdi_region(c, static_cast<uint32_t>(second_region.bits));
            if (!first || !second)
            {
                return FALSE;
            }

            return combine_regions(*first, *second, RGN_XOR).empty() ? TRUE : FALSE;
        }

        int32_t handle_NtGdiGetRandomRgn(const syscall_context& c, const hdc dc, const uint64_t region, const LONG index)
        {
            constexpr LONG cliprgn = 1;
            constexpr LONG apirgn = 3;
            constexpr LONG sysrgn = 4;
            if (index == 5)
            {
                return 0;
            }

            const auto dc_state_it = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
            if (dc_state_it == c.proc.gdi_dc_states.end())
            {
                set_guest_last_error(c, k_error_invalid_handle);
                return -1;
            }

            uint64_t region_attr = 0;
            if (!get_gdi_object_address(c, static_cast<uint32_t>(region), k_gdi_region_type, region_attr))
            {
                return -1;
            }

            const auto& dc_state = dc_state_it->second;
            if (index == cliprgn || index == apirgn)
            {
                if (!dc_state.application_clip_region)
                {
                    return 0;
                }

                return store_gdi_region(c, static_cast<uint32_t>(region), *dc_state.application_clip_region) == RGN_ERROR ? -1 : 1;
            }
            if (index != sysrgn)
            {
                return 0;
            }

            const auto visible = get_system_dc_clip(c, dc_state);
            if (!visible)
            {
                return -1;
            }

            drawing_offset screen_origin{};
            if (has_window_surface(c.proc, dc_state))
            {
                const auto* target = c.proc.windows.get(dc_state.target_window);
                const auto origin = c.proc.window_screen_origin(*target);
                screen_origin.x = static_cast<int64_t>(origin.x) + target->client_x_offset();
                screen_origin.y = static_cast<int64_t>(origin.y) + target->client_y_offset();
            }

            auto screen_rects = combine_regions(visible->rects(), {}, RGN_COPY);
            for (auto& rect : screen_rects)
            {
                rect = screen_origin.translate(rect);
            }

            return store_gdi_region(c, static_cast<uint32_t>(region), std::move(screen_rects)) == RGN_ERROR ? -1 : 1;
        }

        int32_t handle_NtGdiGetRgnBox(const syscall_context& c, const handle region, const emulator_pointer output)
        {
            const auto id = static_cast<uint32_t>(region.bits);
            const auto attr = read_region_attr(c, id);
            if (!attr || attr->complexity < NULLREGION || attr->complexity > COMPLEXREGION ||
                (attr->complexity == COMPLEXREGION && !c.proc.gdi_regions.contains(id)))
            {
                return RGN_ERROR;
            }

            const auto bounds = attr->complexity == NULLREGION ? RECT{} : attr->bounds;
            if (!c.emu.try_write_memory(output, &bounds, sizeof(bounds)))
            {
                return RGN_ERROR;
            }
            return static_cast<int32_t>(attr->complexity);
        }

        uint32_t handle_NtGdiGetRegionData(const syscall_context& c, const handle hrgn, const ULONG buffer_size,
                                           const emulator_pointer region_data)
        {
            const auto rects = read_gdi_region(c, static_cast<uint32_t>(hrgn.bits));
            if (!rects)
            {
                return 0;
            }

            const auto rects_bytes = rects->size() * sizeof(RECT);
            if (rects_bytes > std::numeric_limits<DWORD>::max() - sizeof(RGNDATAHEADER))
            {
                return 0;
            }

            const auto rects_size = static_cast<DWORD>(rects_bytes);
            const auto required_size = static_cast<DWORD>(sizeof(RGNDATAHEADER) + rects_bytes);
            if (region_data == 0)
            {
                return required_size;
            }

            if (buffer_size < required_size)
            {
                set_guest_last_error(c, k_error_invalid_parameter);
                return 0;
            }

            RGNDATAHEADER header{};
            header.dwSize = sizeof(header);
            header.iType = RDH_RECTANGLES;
            header.nCount = static_cast<DWORD>(rects->size());
            header.nRgnSize = rects_size;
            header.rcBound = region_bounds(*rects);
            c.emu.write_memory(region_data, &header, sizeof(header));
            if (!rects->empty())
            {
                c.emu.write_memory(region_data + sizeof(header), rects->data(), rects_size);
            }

            return required_size;
        }

        int32_t handle_NtGdiGetAppClipBox(const syscall_context& c, const hdc dc, const emulator_object<RECT> rect)
        {
            if (!rect)
            {
                return 0;
            }

            const auto dc_it = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
            if (dc_it == c.proc.gdi_dc_states.end())
            {
                set_guest_last_error(c, k_error_invalid_handle);
                return RGN_ERROR;
            }

            const auto clip = get_effective_dc_clip(c, dc_it->second);
            if (!clip)
            {
                return RGN_ERROR;
            }

            if (clip->rects().empty())
            {
                rect.write(RECT{});
                return NULLREGION;
            }

            const auto bounds = map_dc_clip_rect(c, dc, region_bounds(clip->rects()), false);
            if (!bounds)
            {
                return RGN_ERROR;
            }

            rect.write(*bounds);
            return effective_clip_complexity(clip->rects());
        }

        int32_t handle_NtGdiExcludeClipRect(const syscall_context&, const hdc dc, const LONG /*x_left*/, const LONG /*y_top*/,
                                            const LONG /*x_right*/, const LONG /*y_bottom*/)
        {
            return dc != 0 ? 2 : 0;
        }

        int32_t handle_NtGdiIntersectClipRect(const syscall_context& c, const hdc dc, const LONG x_left, const LONG y_top,
                                              const LONG x_right, const LONG y_bottom)
        {
            const auto dc_state = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
            if (dc_state == c.proc.gdi_dc_states.end())
            {
                set_guest_last_error(c, k_error_invalid_handle);
                return RGN_ERROR;
            }

            auto& state = dc_state->second;
            const RECT rect{.left = x_left, .top = y_top, .right = x_right, .bottom = y_bottom};
            const auto mapped = map_dc_clip_rect(c, dc, rect, true);
            if (!mapped)
            {
                return RGN_ERROR;
            }

            // Windows reports COMPLEXREGION on the rectangular fast path, even for two disjoint nonempty rectangles.
            const bool rectangular =
                !state.application_clip_region || (state.application_clip_region->size() == 1 && !is_empty_rect(*mapped));
            select_dc_clip_region(c, state, rect_region(*mapped), RGN_AND);
            return rectangular || (state.application_clip_region && !state.application_clip_region->empty()) ? COMPLEXREGION : NULLREGION;
        }

        BOOL handle_NtGdiRectVisible(const syscall_context& c, const hdc dc, const emulator_object<RECT> rect)
        {
            if (!rect)
            {
                return FALSE;
            }

            const auto dc_it = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
            if (dc_it == c.proc.gdi_dc_states.end())
            {
                set_guest_last_error(c, k_error_invalid_handle);
                return -1;
            }

            const auto clip = get_effective_dc_clip(c, dc_it->second);
            if (!clip)
            {
                return FALSE;
            }

            const auto mapped = map_dc_clip_rect(c, dc, rect.read(), true);
            if (!mapped)
            {
                return FALSE;
            }

            return std::ranges::any_of(clip->rects(), [&](const RECT& area) {
                return mapped->left < area.right && mapped->right > area.left && mapped->top < area.bottom && mapped->bottom > area.top;
            });
        }

        uint32_t handle_NtGdiGetCharSet(const syscall_context& c, const hdc dc)
        {
            const auto info = get_dc_charset(c, dc);
            if (!info)
            {
                set_guest_last_error(c, k_error_invalid_handle);
                return static_cast<uint32_t>(DEFAULT_CHARSET) << 16;
            }
            return info->packed();
        }

        uint32_t handle_NtGdiGetSystemPaletteUse(const syscall_context&, const hdc)
        {
            return 0;
        }

        int32_t handle_NtGdiExtSelectClipRgn(const syscall_context& c, const hdc dc, const uint64_t region, const LONG mode)
        {
            const auto dc_state = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
            if (dc_state == c.proc.gdi_dc_states.end())
            {
                set_guest_last_error(c, k_error_invalid_handle);
                return RGN_ERROR;
            }
            if (mode < RGN_AND || mode > RGN_COPY)
            {
                set_guest_last_error(c, k_error_invalid_parameter);
                return RGN_ERROR;
            }

            auto clip = region == 0 ? std::nullopt : read_gdi_region(c, static_cast<uint32_t>(region));
            auto& state = dc_state->second;
            if ((region != 0 && !clip) || !select_dc_clip_region(c, state, std::move(clip), static_cast<uint32_t>(mode)))
            {
                return RGN_ERROR;
            }

            return effective_dc_clip_complexity(c, state);
        }

        BOOL handle_NtGdiLineTo(const syscall_context& c, const hdc dc, const LONG x_end, const LONG y_end)
        {
            (void)handle_NtGdiFlush(c);

            gdi_dc_state* dc_state = nullptr;
            gdi_bitmap_surface* surface = nullptr;
            int32_t origin_x = 0;
            int32_t origin_y = 0;
            gdi::clip_region visible{};
            if (!get_dc_state_and_draw_target(c, dc, dc_state, surface, origin_x, origin_y, visible) || !dc_state || !surface)
            {
                return FALSE;
            }

            uint64_t dc_attr = 0;
            if (get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
            {
                struct
                {
                    int32_t x{};
                    int32_t y{};
                } current_point;

                if (c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_pt_current_offset, &current_point, sizeof(current_point)))
                {
                    dc_state->current_x = current_point.x;
                    dc_state->current_y = current_point.y;
                }
            }

            if (!is_stock_object_selected(c, dc, k_gdi_dc_attr_hpen_offset, k_stock_null_pen_index))
            {
                const auto color = get_dc_pen_color(c, dc);
                const auto shift = drawing_origin(c, dc_attr);
                const auto start_x = dc_state->current_x + shift.x;
                const auto start_y = dc_state->current_y + shift.y;
                const auto end_x = x_end + shift.x;
                const auto end_y = y_end + shift.y;
                draw_line(c, *surface, visible, clamp_to_long(start_x + origin_x), clamp_to_long(start_y + origin_y),
                          clamp_to_long(end_x + origin_x), clamp_to_long(end_y + origin_y), color);
                accumulate_drawing_bounds(c, dc, (std::min)(start_x, end_x), (std::min)(start_y, end_y), (std::max)(start_x, end_x) + 1,
                                          (std::max)(start_y, end_y) + 1);
            }

            dc_state->current_x = x_end;
            dc_state->current_y = y_end;
            if (dc_attr != 0)
            {
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_pt_current_offset, &dc_state->current_x, sizeof(dc_state->current_x));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_pt_current_offset + sizeof(int32_t), &dc_state->current_y,
                                   sizeof(dc_state->current_y));
            }
            return TRUE;
        }

        BOOL handle_NtGdiRectangle(const syscall_context& c, const hdc dc, const LONG left, const LONG top, const LONG right,
                                   const LONG bottom)
        {
            uint64_t dc_attr = 0;
            if (!get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
            {
                set_guest_last_error(c, k_error_invalid_handle);
                return FALSE;
            }

            (void)handle_NtGdiFlush(c);

            gdi_dc_state* dc_state = nullptr;
            gdi_bitmap_surface* surface = nullptr;
            int32_t origin_x = 0;
            int32_t origin_y = 0;
            uint32_t present_handle = 0;
            gdi::clip_region visible{};
            if (!get_dc_state_and_draw_target(c, dc, dc_state, surface, origin_x, origin_y, visible, &present_handle) || !surface)
            {
                return TRUE;
            }

            const auto shift = drawing_origin(c, dc_attr);
            const auto x0 = (std::min)(left, right) + shift.x + origin_x;
            const auto y0 = (std::min)(top, bottom) + shift.y + origin_y;
            const auto x1 = (std::max)(left, right) + shift.x + origin_x;
            const auto y1 = (std::max)(top, bottom) + shift.y + origin_y;
            const auto rop2 = get_dc_rop2(c, dc);
            const auto has_outline = !is_stock_object_selected(c, dc, k_gdi_dc_attr_hpen_offset, k_stock_null_pen_index);

            if (const auto brush_color = get_dc_brush_color(c, dc))
            {
                const auto inset = has_outline ? 1 : 0;
                fill_rect_rop2(c, *surface, visible, x0 + inset, y0 + inset, x1 - 1, y1 - 1, *brush_color, rop2);
            }

            if (has_outline)
            {
                draw_rectangle_outline(c, *surface, visible, x0, y0, x1, y1, get_dc_pen_color(c, dc), rop2);
            }

            accumulate_drawing_bounds(c, dc, x0 - origin_x, y0 - origin_y, x1 - origin_x, y1 - origin_y);
            present_win_surface(c, present_handle, surface);
            return TRUE;
        }

        BOOL handle_NtGdiBitBlt(const syscall_context& c, const hdc dst_dc, const int x_dst, const int y_dst, const int width,
                                const int height, const hdc src_dc, const int x_src, const int y_src, const DWORD rop,
                                const DWORD /*cr_back_color*/, const FLONG /*fl*/)
        {
            if (dst_dc == 0 || width <= 0 || height <= 0)
            {
                return FALSE;
            }

            // Make pending batched GDI output visible before using either DC as source/destination.
            (void)handle_NtGdiFlush(c);

            int32_t dst_origin_x = 0;
            int32_t dst_origin_y = 0;
            uint32_t present_handle = 0;
            gdi::clip_region visible{};
            gdi_bitmap_surface* dst_surface = resolve_dc_draw_target(c, dst_dc, dst_origin_x, dst_origin_y, present_handle, visible);
            if (!dst_surface || dst_surface->width == 0 || dst_surface->height == 0 || dst_surface->pixels.empty())
            {
                return FALSE;
            }

            const auto rop3 = static_cast<uint8_t>((rop >> 16) & 0xFFu);
            const bool needs_source = rop3_uses_source(rop3);

            int32_t src_origin_x = 0;
            int32_t src_origin_y = 0;
            gdi_bitmap_surface* src_surface = nullptr;

            if (needs_source)
            {
                uint32_t unused_present_handle = 0;
                if (src_dc == 0)
                {
                    return FALSE;
                }

                src_surface = resolve_dc_surface(c, src_dc, src_origin_x, src_origin_y, unused_present_handle);
                if (!src_surface || src_surface->width == 0 || src_surface->height == 0 || src_surface->pixels.empty())
                {
                    return FALSE;
                }
            }

            const auto dst_position = device_position(c, dst_dc, x_dst, y_dst);
            const auto src_position = needs_source ? device_position(c, src_dc, x_src, y_src) : drawing_offset{};
            accumulate_drawing_bounds(c, dst_dc, dst_position.x, dst_position.y, dst_position.x + width, dst_position.y + height);

            auto dx = dst_position.x + dst_origin_x;
            auto dy = dst_position.y + dst_origin_y;
            auto sx = src_position.x + src_origin_x;
            auto sy = src_position.y + src_origin_y;
            int64_t w = width;
            int64_t h = height;

            // Clip to destination surface.
            if (dx < 0)
            {
                const int64_t delta = -dx;
                dx = 0;
                sx += delta;
                w -= delta;
            }
            if (dy < 0)
            {
                const int64_t delta = -dy;
                dy = 0;
                sy += delta;
                h -= delta;
            }
            if (dx + w > static_cast<int64_t>(dst_surface->width))
            {
                w = static_cast<int64_t>(dst_surface->width) - dx;
            }
            if (dy + h > static_cast<int64_t>(dst_surface->height))
            {
                h = static_cast<int64_t>(dst_surface->height) - dy;
            }

            // Clip to source surface only when the ROP actually depends on S.
            if (needs_source)
            {
                if (sx < 0)
                {
                    const int64_t delta = -sx;
                    sx = 0;
                    dx += delta;
                    w -= delta;
                }
                if (sy < 0)
                {
                    const int64_t delta = -sy;
                    sy = 0;
                    dy += delta;
                    h -= delta;
                }
                if (sx + w > static_cast<int64_t>(src_surface->width))
                {
                    w = static_cast<int64_t>(src_surface->width) - sx;
                }
                if (sy + h > static_cast<int64_t>(src_surface->height))
                {
                    h = static_cast<int64_t>(src_surface->height) - sy;
                }
            }

            if (w <= 0 || h <= 0)
            {
                return TRUE;
            }

            const auto blt_area = clamped_to_surface(*dst_surface, dx, dy, dx + w, dy + h);
            if (!transfer_dib(c, *dst_surface, blt_area, dib_transfer::load) ||
                (needs_source &&
                 !transfer_dib(c, *src_surface, clamped_to_surface(*src_surface, sx, sy, sx + w, sy + h), dib_transfer::load)))
            {
                return FALSE;
            }
            const auto blt_width = static_cast<size_t>(w);
            const auto blt_height = static_cast<size_t>(h);
            const auto pixel_count = blt_width * blt_height;

            if (blt_width != 0 && pixel_count / blt_width != blt_height)
            {
                return FALSE;
            }

            std::vector<uint32_t> dst_snapshot(pixel_count);
            std::vector<uint32_t> src_snapshot;
            if (needs_source)
            {
                src_snapshot.resize(pixel_count);
            }

            // Snapshot first. This avoids corrupting overlapping source/destination blits.
            for (size_t row = 0; row < blt_height; ++row)
            {
                const auto dst_index = (static_cast<size_t>(dy) + row) * dst_surface->width + static_cast<size_t>(dx);
                std::memcpy(dst_snapshot.data() + row * blt_width, dst_surface->pixels.data() + dst_index, blt_width * sizeof(uint32_t));

                if (needs_source)
                {
                    const auto src_index = (static_cast<size_t>(sy) + row) * src_surface->width + static_cast<size_t>(sx);
                    std::memcpy(src_snapshot.data() + row * blt_width, src_surface->pixels.data() + src_index,
                                blt_width * sizeof(uint32_t));
                }
            }

            const auto pattern_color = get_dc_brush_color(c, dst_dc);
            if (!pattern_color && !needs_source && rop3_uses_pattern(rop3))
            {
                return TRUE;
            }
            const uint32_t pattern = pattern_color.value_or(0xFFFFFFFFu);

            visible.for_each_span(blt_area, [&](const LONG x_begin, const LONG x_end, const LONG y) {
                auto* dst_row = surface_row(*dst_surface, y);
                const auto row = static_cast<size_t>(y - dy);
                for (auto x = x_begin; x < x_end; ++x)
                {
                    const size_t i = row * blt_width + static_cast<size_t>(x - dx);
                    const uint32_t src = needs_source ? src_snapshot[i] : 0;

                    // Your renderer presents BGRA8 surfaces. Keeping alpha opaque matches the rest of this file's
                    // DIB-to-surface paths. Remove the OR if you later model real alpha-carrying 32-bpp DIB sections.
                    dst_row[x] = apply_rop3(rop3, src, dst_snapshot[i], pattern) | 0xFF000000u;
                }
            });

            transfer_dib(c, *dst_surface, blt_area, dib_transfer::store);
            present_win_surface(c, present_handle, dst_surface);

            return TRUE;
        }

        // Like BitBlt, but nearest-neighbour scales the source rectangle onto the destination rectangle.
        // Used by the user32 SS_BITMAP static control to paint its image (e.g. the open-iw5 splash).
        BOOL handle_NtGdiStretchBlt(const syscall_context& c, const hdc dst_dc, const int x_dst, const int y_dst, const int dst_width,
                                    const int dst_height, const hdc src_dc, const int x_src, const int y_src, const int src_width,
                                    const int src_height, const DWORD rop, const DWORD /*cr_back_color*/)
        {
            if (dst_dc == 0 || dst_width == 0 || dst_height == 0 || src_width == 0 || src_height == 0)
            {
                return FALSE;
            }

            (void)handle_NtGdiFlush(c);

            int32_t dst_origin_x = 0;
            int32_t dst_origin_y = 0;
            uint32_t present_handle = 0;
            gdi::clip_region visible{};
            gdi_bitmap_surface* dst_surface = resolve_dc_draw_target(c, dst_dc, dst_origin_x, dst_origin_y, present_handle, visible);
            if (!dst_surface || dst_surface->width == 0 || dst_surface->height == 0 || dst_surface->pixels.empty())
            {
                return FALSE;
            }

            const auto rop3 = static_cast<uint8_t>((rop >> 16) & 0xFFu);
            const bool needs_source = rop3_uses_source(rop3);

            int32_t src_origin_x = 0;
            int32_t src_origin_y = 0;
            gdi_bitmap_surface* src_surface = nullptr;
            if (needs_source)
            {
                if (src_dc == 0)
                {
                    return FALSE;
                }

                uint32_t unused_present_handle = 0;
                src_surface = resolve_dc_surface(c, src_dc, src_origin_x, src_origin_y, unused_present_handle);
                if (!src_surface || src_surface->width == 0 || src_surface->height == 0 || src_surface->pixels.empty())
                {
                    return FALSE;
                }
            }

            const auto dst_position = device_position(c, dst_dc, x_dst, y_dst);
            const auto src_position = needs_source ? device_position(c, src_dc, x_src, y_src) : drawing_offset{};
            accumulate_drawing_bounds(c, dst_dc, dst_position.x, dst_position.y, dst_position.x + dst_width, dst_position.y + dst_height);

            const int dst_w = std::abs(dst_width);
            const int dst_h = std::abs(dst_height);
            const int src_w = std::abs(src_width);
            const int src_h = std::abs(src_height);
            const bool flip_x = dst_width < 0;
            const bool flip_y = dst_height < 0;
            // Negative source extents mirror the source image (GDI semantics), independently of the
            // destination flip; sample the mirrored position within the (absolute) source rectangle.
            const bool flip_src_x = src_width < 0;
            const bool flip_src_y = src_height < 0;

            const auto pattern_color = get_dc_brush_color(c, dst_dc);
            if (!pattern_color && !needs_source && rop3_uses_pattern(rop3))
            {
                return TRUE;
            }
            const uint32_t pattern = pattern_color.value_or(0xFFFFFFFFu);

            const int64_t left = dst_position.x + dst_origin_x;
            const int64_t top = dst_position.y + dst_origin_y;
            const auto dst_area = clamped_to_surface(*dst_surface, left, top, left + dst_w, top + dst_h);
            if (!transfer_dib(c, *dst_surface, dst_area, dib_transfer::load))
            {
                return FALSE;
            }
            if (needs_source)
            {
                const int64_t src_left = src_position.x + src_origin_x;
                const int64_t src_top = src_position.y + src_origin_y;
                if (!transfer_dib(c, *src_surface, clamped_to_surface(*src_surface, src_left, src_top, src_left + src_w, src_top + src_h),
                                  dib_transfer::load))
                {
                    return FALSE;
                }
            }
            for (int dy = 0; dy < dst_h; ++dy)
            {
                const int64_t out_y = top + (flip_y ? (dst_h - 1 - dy) : dy);

                int64_t sy = 0;
                if (needs_source)
                {
                    const int src_dy = static_cast<int>(static_cast<int64_t>(dy) * src_h / dst_h);
                    sy = src_position.y + src_origin_y + (flip_src_y ? (src_h - 1 - src_dy) : src_dy);
                    if (sy < 0 || sy >= static_cast<int>(src_surface->height))
                    {
                        continue;
                    }
                }

                visible.for_each_span(
                    clamped_to_surface(*dst_surface, left, out_y, left + dst_w, out_y + 1),
                    [&](const LONG x_begin, const LONG x_end, const LONG y) {
                        auto* dst_row = surface_row(*dst_surface, y);
                        for (auto out_x = x_begin; out_x < x_end; ++out_x)
                        {
                            const auto offset = static_cast<int>(out_x - left);
                            const int dx = flip_x ? dst_w - 1 - offset : offset;

                            uint32_t src = 0;
                            if (needs_source)
                            {
                                const int src_dx = static_cast<int>(static_cast<int64_t>(dx) * src_w / dst_w);
                                const auto sx = src_position.x + src_origin_x + (flip_src_x ? (src_w - 1 - src_dx) : src_dx);
                                if (sx < 0 || sx >= static_cast<int>(src_surface->width))
                                {
                                    continue;
                                }
                                src = src_surface->pixels[static_cast<size_t>(sy) * src_surface->width + static_cast<size_t>(sx)];
                            }

                            dst_row[out_x] = apply_rop3(rop3, src, dst_row[out_x], pattern) | 0xFF000000u;
                        }
                    });
            }

            transfer_dib(c, *dst_surface, dst_area, dib_transfer::store);
            present_win_surface(c, present_handle, dst_surface);
            return TRUE;
        }

        BOOL handle_NtGdiTransparentBlt(const syscall_context& c, const hdc dst_dc, const int x_dst, const int y_dst, const int dst_width,
                                        const int dst_height, const hdc src_dc, const int x_src, const int y_src, const int src_width,
                                        const int src_height, const COLORREF /*transparent_color*/)
        {
            // TODO: This is only an approximation; honor the transparent color instead of using SRCCOPY.
            constexpr DWORD srccopy = 0x00CC0020u;
            return handle_NtGdiStretchBlt(c, dst_dc, x_dst, y_dst, dst_width, dst_height, src_dc, x_src, y_src, src_width, src_height,
                                          srccopy, 0);
        }

        // BLENDFUNCTION is passed by value: BlendOp, BlendFlags, SourceConstantAlpha, AlphaFormat from the low byte up.
        BOOL handle_NtGdiAlphaBlend(const syscall_context& c, const hdc dst_dc, const LONG x_dst, const LONG y_dst, const LONG dst_width,
                                    const LONG dst_height, const hdc src_dc, const LONG x_src, const LONG y_src, const LONG src_width,
                                    const LONG src_height, const DWORD blend_function, const handle /*color_transform*/)
        {
            constexpr uint8_t ac_src_over = 0x00;
            constexpr uint8_t ac_src_alpha = 0x01;

            if (dst_dc == 0 || src_dc == 0 || dst_width <= 0 || dst_height <= 0 || src_width <= 0 || src_height <= 0 ||
                (blend_function & 0xFFu) != ac_src_over)
            {
                return FALSE;
            }

            const auto constant_alpha = static_cast<uint32_t>((blend_function >> 16) & 0xFFu);
            const bool per_pixel_alpha = ((blend_function >> 24) & ac_src_alpha) != 0;

            (void)handle_NtGdiFlush(c);

            int32_t dst_origin_x = 0;
            int32_t dst_origin_y = 0;
            uint32_t present_handle = 0;
            gdi::clip_region visible{};
            gdi_bitmap_surface* dst_surface = resolve_dc_draw_target(c, dst_dc, dst_origin_x, dst_origin_y, present_handle, visible);
            if (!dst_surface || dst_surface->width == 0 || dst_surface->height == 0 || dst_surface->pixels.empty())
            {
                return FALSE;
            }

            int32_t src_origin_x = 0;
            int32_t src_origin_y = 0;
            uint32_t unused_present_handle = 0;
            auto* src_surface = resolve_dc_surface(c, src_dc, src_origin_x, src_origin_y, unused_present_handle);
            if (!src_surface || src_surface->width == 0 || src_surface->height == 0 || src_surface->pixels.empty())
            {
                return FALSE;
            }

            // Windows fails rather than clips when the source rectangle leaves the source surface, and when source and
            // destination overlap on the same surface.
            const auto src_position = device_position(c, src_dc, x_src, y_src);
            const auto src_left = src_position.x + src_origin_x;
            const auto src_top = src_position.y + src_origin_y;
            if (src_left < 0 || src_top < 0 || src_left + src_width > static_cast<int64_t>(src_surface->width) ||
                src_top + src_height > static_cast<int64_t>(src_surface->height))
            {
                return FALSE;
            }

            const auto dst_position = device_position(c, dst_dc, x_dst, y_dst);
            const auto dst_left = dst_position.x + dst_origin_x;
            const auto dst_top = dst_position.y + dst_origin_y;
            if (src_surface == dst_surface && dst_left < src_left + src_width && src_left < dst_left + dst_width &&
                dst_top < src_top + src_height && src_top < dst_top + dst_height)
            {
                return FALSE;
            }

            const auto blend_channel = [](const uint32_t src, const uint32_t dst, const int shift, const uint32_t src_weight,
                                          const uint32_t dst_weight) {
                const auto s = (src >> shift) & 0xFFu;
                const auto d = (dst >> shift) & 0xFFu;
                return std::min<uint32_t>(255, (s * src_weight + d * dst_weight + 127) / 255) << shift;
            };

            const auto dst_area = clamped_to_surface(*dst_surface, dst_left, dst_top, dst_left + dst_width, dst_top + dst_height);
            if (!transfer_dib(c, *dst_surface, dst_area, dib_transfer::load) ||
                !transfer_dib(c, *src_surface,
                              clamped_to_surface(*src_surface, src_left, src_top, src_left + src_width, src_top + src_height),
                              dib_transfer::load))
            {
                return FALSE;
            }
            visible.for_each_span(dst_area, [&](const LONG x_begin, const LONG x_end, const LONG out_y) {
                const auto sy = src_top + ((out_y - dst_top) * src_height / dst_height);
                auto* dst_row = surface_row(*dst_surface, out_y);
                const auto* src_row = src_surface->pixels.data() + static_cast<size_t>(sy) * src_surface->width;

                for (auto out_x = x_begin; out_x < x_end; ++out_x)
                {
                    const uint32_t src = src_row[src_left + ((out_x - dst_left) * src_width / dst_width)];
                    const uint32_t dst = dst_row[out_x];

                    // With AC_SRC_ALPHA the source is premultiplied.
                    const auto src_alpha = per_pixel_alpha ? (src >> 24) & 0xFFu : 255u;
                    const auto dst_weight = 255 - ((src_alpha * constant_alpha + 127) / 255);

                    dst_row[out_x] =
                        blend_channel(src, dst, 0, constant_alpha, dst_weight) | blend_channel(src, dst, 8, constant_alpha, dst_weight) |
                        blend_channel(src, dst, 16, constant_alpha, dst_weight) | blend_channel(src, dst, 24, constant_alpha, dst_weight);
                }
            });

            transfer_dib(c, *dst_surface, dst_area, dib_transfer::store);
            present_win_surface(c, present_handle, dst_surface);
            return TRUE;
        }

        BOOL draw_icon_bitmap(const syscall_context& c, const hdc dc, const int x, const int y, const hbitmap color_handle,
                              const hbitmap mask_handle, const uint32_t cx, const uint32_t cy, const uint64_t flicker_brush,
                              const bool draw_mask, const bool draw_image)
        {
            if (!flicker_brush && !draw_mask && !draw_image)
            {
                return TRUE;
            }

            const auto bitmap = [&](const hbitmap handle_value) -> gdi_bitmap_surface* {
                const auto it = c.proc.gdi_bitmap_surfaces.find(static_cast<uint32_t>(handle_value));
                if (it == c.proc.gdi_bitmap_surfaces.end() || !sync_surface_from_guest_dib(c, it->second))
                {
                    return nullptr;
                }
                return &it->second;
            };

            const auto* mask = bitmap(mask_handle);
            const auto* color = bitmap(color_handle);
            if (!mask || (color_handle && !color))
            {
                return FALSE;
            }

            const auto width = color ? color->width : mask->width;
            const auto height = color ? color->height : mask->height / 2;
            if (!width || !height || mask->width < width || mask->height < height)
            {
                return FALSE;
            }

            const auto target_width = cx ? cx : width;
            const auto target_height = cy ? cy : height;
            const bool use_alpha = color && color->guest_bpp == 32 && draw_mask && draw_image &&
                                   std::ranges::any_of(color->pixels, [](const uint32_t pixel) { return (pixel >> 24) != 0; });

            int32_t ox{};
            int32_t oy{};
            uint32_t present{};
            gdi::clip_region visible{};
            auto* surface = resolve_dc_draw_target(c, dc, ox, oy, present, visible);
            if (!surface)
            {
                return FALSE;
            }

            const auto position = device_position(c, dc, x, y);
            const auto left = position.x + ox;
            const auto top = position.y + oy;
            const auto area = clamped_to_surface(*surface, left, top, left + target_width, top + target_height);
            if (!transfer_dib(c, *surface, area, dib_transfer::load))
            {
                return FALSE;
            }

            const auto background = flicker_brush ? get_brush_color_in_dc(c, dc, static_cast<uint32_t>(flicker_brush)) : std::nullopt;

            visible.for_each_span(area, [&](const LONG begin, const LONG end, const LONG out_y) {
                const auto sy = static_cast<size_t>((out_y - top) * height / target_height);
                auto* row = surface_row(*surface, out_y);
                for (auto out_x = begin; out_x < end; ++out_x)
                {
                    const auto sx = static_cast<size_t>((out_x - left) * width / target_width);
                    const auto mask_index = sy * mask->width + sx;
                    const auto image =
                        color ? color->pixels[sy * width + sx] : mask->pixels[mask_index + static_cast<size_t>(height) * mask->width];

                    const auto destination = background.value_or(row[out_x]);

                    if (use_alpha)
                    {
                        const auto alpha = image >> 24;
                        // GDI truncates when premultiplying the icon, then rounds the destination contribution.
                        const auto channel = [&](const unsigned shift) {
                            const auto source = (image >> shift) & 0xFFu;
                            const auto dest = (destination >> shift) & 0xFFu;
                            return (source * alpha / 255 + blend_channel(0, dest, alpha)) << shift;
                        };
                        row[out_x] = (blend_channel(255, destination >> 24, alpha) << 24) | channel(16) | channel(8) | channel(0);
                    }
                    else if (!flicker_brush && draw_mask != draw_image)
                    {
                        row[out_x] = draw_mask ? mask->pixels[mask_index] : image;
                    }
                    else
                    {
                        const auto and_mask = mask->pixels[mask_index];
                        row[out_x] = 0xFF000000u | ((destination & and_mask) ^ image);
                    }
                }
            });

            if (!transfer_dib(c, *surface, area, dib_transfer::store))
            {
                return FALSE;
            }

            accumulate_drawing_bounds(c, dc, position.x, position.y, position.x + target_width, position.y + target_height);
            present_win_surface(c, present, surface);
            return TRUE;
        }

        BOOL handle_NtGdiGradientFill(const syscall_context& c, const hdc dc, const emulator_pointer vertices, const ULONG vertex_count,
                                      const emulator_pointer mesh, const ULONG mesh_count, const ULONG mode)
        {
            constexpr ULONG horizontal = 0;
            constexpr ULONG vertical = 1;
            constexpr ULONG triangle = 2;

            struct vertex
            {
                LONG x, y;
                uint16_t red, green, blue, alpha;
            };

            static_assert(sizeof(vertex) == 16);
            const size_t stride = mode == triangle ? 3 : 2;
            constexpr uint64_t max_bytes = 0x2710000;
            const auto bytes =
                static_cast<uint64_t>(vertex_count) * sizeof(vertex) + static_cast<uint64_t>(mesh_count) * stride * sizeof(uint32_t);
            if (!dc || !vertices || !mesh || mode > triangle || !vertex_count || !mesh_count || bytes > max_bytes)
            {
                set_guest_last_error(c, k_error_invalid_parameter);
                return FALSE;
            }

            constexpr DWORD k_error_not_enough_memory = 8;
            if (bytes == max_bytes)
            {
                // Win32k accepts this size during argument validation but rejects it at allocation.
                set_guest_last_error(c, k_error_not_enough_memory);
                return FALSE;
            }
            std::vector<vertex> points;
            std::vector<uint32_t> indices;
            try
            {
                points.resize(vertex_count);
                indices.resize(mesh_count * stride);
            }
            catch (const std::bad_alloc&)
            {
                set_guest_last_error(c, k_error_not_enough_memory);
                return FALSE;
            }
            if (!c.emu.try_read_memory(vertices, points.data(), points.size() * sizeof(vertex)) ||
                !c.emu.try_read_memory(mesh, indices.data(), indices.size() * sizeof(uint32_t)))
            {
                return FALSE;
            }
            if (std::ranges::any_of(indices, [&](const auto index) { return index >= vertex_count; }))
            {
                set_guest_last_error(c, k_error_invalid_parameter);
                return FALSE;
            }

            (void)handle_NtGdiFlush(c);
            int32_t ox{};
            int32_t oy{};
            uint32_t present{};
            gdi::clip_region visible{};
            auto* surface = resolve_dc_draw_target(c, dc, ox, oy, present, visible);
            if (!surface)
            {
                return FALSE;
            }

            const auto origin = drawing_origin(c, drawing_dc_attr(c, dc));
            const auto shift = origin.shifted({.x = ox, .y = oy});
            for (size_t i = 0; i < indices.size(); i += stride)
            {
                const auto& a = points[indices[i]];
                const auto& b = points[indices[i + 1]];
                const auto& d = mode == triangle ? points[indices[i + 2]] : b;
                const int64_t left = std::min({a.x, b.x, d.x});
                const int64_t right = std::max({a.x, b.x, d.x});
                const int64_t top = std::min({a.y, b.y, d.y});
                const int64_t bottom = std::max({a.y, b.y, d.y});
                const auto area = clamped_to_surface(*surface, left + shift.x, top + shift.y, right + shift.x, bottom + shift.y);
                if (area.left >= area.right || area.top >= area.bottom)
                {
                    continue;
                }

                const double bx = static_cast<double>(b.x) - a.x;
                const double by = static_cast<double>(b.y) - a.y;
                const double dx = static_cast<double>(d.x) - a.x;
                const double dy = static_cast<double>(d.y) - a.y;
                const double determinant = bx * dy - by * dx;
                if (mode == triangle && determinant == 0)
                {
                    continue;
                }
                accumulate_drawing_bounds(c, dc, left + origin.x, top + origin.y, right + origin.x, bottom + origin.y);
                const auto pixel = [&](const double u, const double v) {
                    const auto channel = [&](uint16_t vertex::* member) {
                        const auto value = a.*member + u * (b.*member - a.*member) + v * (d.*member - a.*member);
                        return static_cast<uint32_t>(std::clamp(value, 0.0, 65535.0)) >> 8;
                    };
                    return (channel(&vertex::alpha) << 24) | (channel(&vertex::red) << 16) | (channel(&vertex::green) << 8) |
                           channel(&vertex::blue);
                };
                bool stored = true;
                visible.for_each_span(area, [&](LONG begin, LONG end, const LONG y) {
                    const double row = static_cast<double>(y) - static_cast<double>(shift.y);
                    if (mode == triangle)
                    {
                        std::array<double, 2> crossings{};
                        size_t count{};
                        const auto edge = [&](const vertex& p, const vertex& q) {
                            if ((p.y <= row) != (q.y <= row))
                            {
                                crossings[count++] =
                                    p.x + (row - p.y) * (static_cast<double>(q.x) - p.x) / (static_cast<double>(q.y) - p.y);
                            }
                        };
                        edge(a, b);
                        edge(b, d);
                        edge(d, a);
                        const auto [first, last] = std::minmax(crossings[0], crossings[1]);
                        begin = static_cast<LONG>(std::clamp(std::ceil(first) + static_cast<double>(shift.x), static_cast<double>(begin),
                                                             static_cast<double>(end)));
                        end = static_cast<LONG>(std::clamp(std::ceil(last) + static_cast<double>(shift.x), static_cast<double>(begin),
                                                           static_cast<double>(end)));
                    }
                    auto* pixels = surface_row(*surface, y);
                    if (mode == vertical)
                    {
                        std::fill(pixels + begin, pixels + end, pixel((row - a.y) / by, 0));
                    }
                    else
                    {
                        for (auto x = begin; x < end; ++x)
                        {
                            const auto px = static_cast<double>(x) - static_cast<double>(shift.x) - a.x;
                            const auto py = row - a.y;
                            pixels[x] = mode == horizontal ? pixel(px / bx, 0)
                                                           : pixel((px * dy - py * dx) / determinant, (bx * py - by * px) / determinant);
                        }
                    }
                    stored &= transfer_dib(c, *surface, RECT{.left = begin, .top = y, .right = end, .bottom = y + 1}, dib_transfer::store);
                });
                if (!stored)
                {
                    return FALSE;
                }
            }
            present_win_surface(c, present, surface);
            return TRUE;
        }

        BOOL handle_NtGdiPatBlt(const syscall_context& c, const hdc dc, const LONG x, const LONG y, const LONG width, const LONG height,
                                const DWORD rop)
        {
            gdi_dc_state* dc_state = nullptr;
            gdi_bitmap_surface* surface = nullptr;
            int32_t origin_x = 0;
            int32_t origin_y = 0;
            gdi::clip_region visible{};
            if (!get_dc_state_and_draw_target(c, dc, dc_state, surface, origin_x, origin_y, visible) || !dc_state || !surface)
            {
                return FALSE;
            }

            const auto rop3 = static_cast<uint8_t>((rop >> 16) & 0xFFu);
            if (rop3_uses_source(rop3))
            {
                return FALSE;
            }

            const auto color = get_dc_brush_color(c, dc);
            if (!color && rop3_uses_pattern(rop3))
            {
                return TRUE;
            }

            const auto shift = drawing_origin(c, drawing_dc_attr(c, dc));
            const auto left = x + shift.x;
            const auto top = y + shift.y;
            if (width != 0 && height != 0)
            {
                accumulate_drawing_bounds(c, dc, left, top, left + width, top + height);
            }

            fill_rect_rop3(c, *surface, visible, left + origin_x, top + origin_y, left + width + origin_x, top + height + origin_y, rop3,
                           color.value_or(0));
            return TRUE;
        }

        BOOL erase_window_background(const syscall_context& c, const window& win, const hdc dc)
        {
            uint64_t background = 0;
            uint32_t class_style = 0;
            if (const auto it = c.proc.classes.find(win.class_key); it != c.proc.classes.end())
            {
                background = it->second.wnd_class.hbrBackground;
                class_style = it->second.wnd_class.style;
            }

            if (background == 0)
            {
                return FALSE;
            }

            if (!c.proc.gdi_dc_states.contains(static_cast<uint32_t>(dc)))
            {
                set_guest_last_error(c, k_error_invalid_handle);
                return TRUE;
            }

            std::optional<uint32_t> color{};
            if (background <= USER_NUM_SYSCOLORS)
            {
                color = colorref_to_bgra(k_default_system_colors[static_cast<size_t>(background - 1)]);
            }
            else if (uint64_t brush_attr = 0; get_gdi_object_address(c, static_cast<uint32_t>(background), k_gdi_brush_type, brush_attr))
            {
                color = get_brush_color_in_dc(c, dc, static_cast<uint32_t>(background));
            }
            else
            {
                color = get_dc_brush_color(c, dc);
            }

            gdi_dc_state* dc_state = nullptr;
            gdi_bitmap_surface* surface = nullptr;
            int32_t origin_x = 0;
            int32_t origin_y = 0;
            gdi::clip_region visible{};
            uint32_t present_handle = 0;
            if (color && get_dc_state_and_draw_target(c, dc, dc_state, surface, origin_x, origin_y, visible, &present_handle))
            {
                int64_t left = 0;
                int64_t top = 0;
                int64_t right = surface->width;
                int64_t bottom = surface->height;
                if ((class_style & CS_PARENTDC) != 0)
                {
                    left = origin_x;
                    top = origin_y;
                    right = left + win.client_width();
                    bottom = top + win.client_height();
                }

                fill_rect(c, *surface, visible, left, top, right, bottom, *color);
                present_win_surface(c, present_handle, surface);
            }

            return TRUE;
        }

        BOOL handle_NtGdiPolyPatBlt(const syscall_context& c, const hdc dc, const DWORD rop, const emulator_pointer poly, const DWORD count,
                                    const DWORD mode)
        {
            if (count == 0)
            {
                return TRUE;
            }

            if (poly == 0)
            {
                return FALSE;
            }

            if (!c.proc.gdi_dc_states.contains(static_cast<uint32_t>(dc)))
            {
                set_guest_last_error(c, k_error_invalid_handle);
                return FALSE;
            }

            constexpr DWORD k_max_poly_pat_blt_count = 0xAAAAAAA;
            if (count > k_max_poly_pat_blt_count)
            {
                return FALSE;
            }

            gdi_dc_state* dc_state = nullptr;
            gdi_bitmap_surface* surface = nullptr;
            int32_t origin_x = 0;
            int32_t origin_y = 0;
            gdi::clip_region visible{};
            if (!get_dc_state_and_draw_target(c, dc, dc_state, surface, origin_x, origin_y, visible) || !surface)
            {
                return FALSE;
            }

            constexpr DWORD k_ppb_brush = 0;
            const auto rop3 = static_cast<uint8_t>((rop >> 16) & 0xFFu);
            if (mode != k_ppb_brush || rop3_uses_source(rop3))
            {
                return FALSE;
            }

            // POLYPATBLT entry (verified at runtime against this build's gdi32): { int x; int y; int cx; int cy; HBRUSH hbr; }
            // i.e. position + size, NOT a RECT with right/bottom. Button frame draws pass thin edges such as
            // {x=96, y=4, cx=1, cy=20}, which only make sense as width/height. HBRUSH is a QWORD at +0x10;
            // wow64win's whNtGdiPolyPatBlt hands a 32-bit guest's entries to this handler in the same 0x18 layout.
            constexpr uint64_t k_entry_size = 0x18;
            constexpr uint64_t k_brush_offset = 0x10;
            const auto shift = drawing_origin(c, drawing_dc_attr(c, dc));
            for (DWORD i = 0; i < count; ++i)
            {
                const auto entry = poly + static_cast<uint64_t>(i) * k_entry_size;
                std::array<int32_t, 4> rect{}; // x, y, cx, cy
                uint64_t brush = 0;
                if (!c.win_emu.memory.try_read_memory(entry, rect.data(), rect.size() * sizeof(int32_t)) ||
                    !c.win_emu.memory.try_read_memory(entry + k_brush_offset, &brush, sizeof(brush)))
                {
                    return FALSE;
                }

                const auto color = get_poly_pat_blt_color(c, dc, brush);
                if (!color && rop3_uses_pattern(rop3))
                {
                    continue;
                }

                const auto device_rect = poly_pat_blt_device_rect(rect, origin_x + shift.x, origin_y + shift.y);
                if (!device_rect)
                {
                    continue;
                }

                fill_rect_rop3(c, *surface, visible, device_rect->left, device_rect->top, device_rect->right, device_rect->bottom, rop3,
                               color.value_or(0));
                if (rect[2] != 0 && rect[3] != 0)
                {
                    accumulate_drawing_bounds(
                        c, dc, static_cast<int64_t>(device_rect->left) - origin_x, static_cast<int64_t>(device_rect->top) - origin_y,
                        static_cast<int64_t>(device_rect->right) - origin_x, static_cast<int64_t>(device_rect->bottom) - origin_y);
                }
            }
            return TRUE;
        }

        BOOL handle_NtGdiExtTextOutW(const syscall_context& c, const hdc dc, const LONG x, const LONG y, const UINT options,
                                     const emulator_pointer rect, const emulator_pointer text, const UINT count, const emulator_pointer dx,
                                     const DWORD /*code_page*/)
        {
            (void)handle_NtGdiFlush(c);

            gdi_dc_state* dc_state = nullptr;
            gdi_bitmap_surface* surface = nullptr;
            int32_t origin_x = 0;
            int32_t origin_y = 0;
            gdi::clip_region visible{};
            if (!get_dc_state_and_draw_target(c, dc, dc_state, surface, origin_x, origin_y, visible) || !dc_state || !surface)
            {
                return FALSE;
            }

            uint64_t dc_attr = 0;
            const auto has_dc_attr = get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr);
            const auto offset_on_dc = drawing_origin(c, dc_attr);
            const auto shift = offset_on_dc.shifted({.x = origin_x, .y = origin_y});

            RECT clip_rect{};
            const auto has_rect = rect != 0 && (options & k_gdibs_no_rect) == 0;
            if (has_rect)
            {
                c.emu.read_memory(rect, &clip_rect, sizeof(clip_rect));
                const auto bounds = offset_on_dc.translate(clip_rect);
                clip_rect = shift.translate(clip_rect);
                if ((options & ETO_OPAQUE) != 0)
                {
                    fill_rect(c, *surface, visible, clip_rect.left, clip_rect.top, clip_rect.right, clip_rect.bottom,
                              get_dc_background_color(c, dc));
                    accumulate_drawing_bounds(c, dc, bounds.left, bounds.top, bounds.right, bounds.bottom);
                }
            }

            if (count == 0)
            {
                return TRUE;
            }

            if (text == 0 || count > k_maximum_text_out_chars ||
                !is_readable_range(c.win_emu, text, static_cast<uint64_t>(count) * sizeof(char16_t)))
            {
                return FALSE;
            }

            std::u16string glyphs(count, u'\0');
            c.emu.read_memory(text, glyphs.data(), count * sizeof(char16_t));

            // lpDx holds one signed LONG per character, or two (x, y) with ETO_PDY.
            const auto pdy = (options & k_eto_pdy) != 0;
            const auto advance_count = static_cast<size_t>(count) * (pdy ? 2 : 1);
            std::vector<int32_t> advances{};
            if (dx != 0)
            {
                advances.resize(advance_count);
                if (!c.win_emu.memory.try_read_memory(dx, advances.data(), advances.size() * sizeof(int32_t)))
                {
                    return FALSE;
                }
            }

            uint32_t text_align = 0;
            auto bk_mode = k_bk_mode_opaque;
            if (has_dc_attr)
            {
                c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_text_align_offset, &text_align, sizeof(text_align));
                c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_bk_mode_offset, &bk_mode, sizeof(bk_mode));
            }

            // TA_UPDATECP names the current position instead of (x, y) and advances it by the run width.
            auto ref_x = x;
            auto ref_y = y;
            const auto update_current_point = (text_align & k_ta_updatecp) != 0;
            if (update_current_point && has_dc_attr)
            {
                c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_pt_current_offset, &ref_x, sizeof(ref_x));
                c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_pt_current_offset + sizeof(int32_t), &ref_y, sizeof(ref_y));
            }

            int64_t run_width = 0;
            try
            {
                const auto input = (options & k_eto_glyph_index) != 0 ? gdi_text::glyph_input::indices : gdi_text::glyph_input::characters;
                const auto run = layout_for_logfont(c, logfont_for_dc(c, dc), glyphs, input, advances, pdy);
                run_width = run.width;
                const auto origin = align_text_origin(ref_x + shift.x, ref_y + shift.y, text_align, run.width, run.ascent, run.descent);
                draw_text_run(c, *surface, visible, run, glyphs, advances, pdy, origin, get_dc_text_color(c, dc),
                              get_dc_background_color(c, dc), bk_mode == k_bk_mode_opaque,
                              has_rect && (options & ETO_CLIPPED) != 0 ? &clip_rect : nullptr);
            }
            catch (...)
            {
                return FALSE;
            }

            if (update_current_point)
            {
                set_dc_current_point(c, dc, clamp_to_long(static_cast<int64_t>(ref_x) + run_width), ref_y);
            }

            return TRUE;
        }

        // The caller sets the size: 16 bytes for GetFontRealizationInfo, 24 when it also wants the face, and 812 for the
        // variant that lists the font files. The emulated fonts are raster fonts without font files, so everything after
        // the common header stays zero.
        BOOL handle_NtGdiGetRealizationInfo(const syscall_context& c, const hdc dc, const emulator_pointer realization_info)
        {
            struct font_realization_info_header
            {
                uint32_t size;
                uint32_t flags;
                uint32_t cache_num;
                uint32_t instance_id;
            };

            constexpr std::array<uint32_t, 3> supported_sizes{sizeof(font_realization_info_header), 24, 812};
            constexpr uint32_t realized = 1;

            uint64_t dc_attr = 0;
            if (dc == 0 || realization_info == 0 || !get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
            {
                return FALSE;
            }

            uint32_t size = 0;
            c.emu.read_memory(realization_info, &size, sizeof(size));
            if (std::ranges::find(supported_sizes, size) == supported_sizes.end())
            {
                return FALSE;
            }

            uint32_t font_handle = 0;
            c.emu.read_memory(dc_attr + k_gdi_dc_attr_font_offset, &font_handle, sizeof(font_handle));

            std::vector<uint8_t> info(size);
            const font_realization_info_header header{
                .size = size,
                .flags = realized,
                .cache_num = font_handle,
                .instance_id = font_handle,
            };
            std::memcpy(info.data(), &header, sizeof(header));

            c.emu.write_memory(realization_info, info.data(), info.size());
            return TRUE;
        }

        BOOL handle_NtGdiFontIsLinked(const syscall_context&, const hdc /*dc*/)
        {
            return FALSE;
        }

        // The emulated fonts are raster fonts without TrueType tables, which GetFontData reports with GDI_ERROR.
        uint32_t handle_NtGdiGetFontData(const syscall_context&, const hdc /*dc*/, const uint32_t /*table*/, const uint32_t /*offset*/,
                                         const emulator_pointer /*buffer*/, const uint32_t /*size*/)
        {
            constexpr uint32_t gdi_error = 0xFFFFFFFF;
            return gdi_error;
        }

        BOOL handle_NtGdiMoveToEx(const syscall_context& c, const hdc dc, const LONG x, const LONG y, const emulator_pointer old_point_ptr)
        {
            if (old_point_ptr != 0)
            {
                uint64_t dc_attr = 0;
                if (get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
                {
                    int32_t old_x = 0;
                    int32_t old_y = 0;
                    c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_pt_current_offset, &old_x, sizeof(old_x));
                    c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_pt_current_offset + sizeof(int32_t), &old_y, sizeof(old_y));
                    c.emu.write_memory(old_point_ptr, &old_x, sizeof(old_x));
                    c.emu.write_memory(old_point_ptr + sizeof(int32_t), &old_y, sizeof(old_y));
                }
            }
            set_dc_current_point(c, dc, x, y);
            return dc != 0 ? TRUE : FALSE;
        }

        uint64_t handle_NtGdiSelectBrushLocal(const syscall_context& c, const hdc dc, const uint32_t brush,
                                              const emulator_pointer /*old_brush_ptr*/)
        {
            uint32_t old_brush = 0;
            uint64_t dc_attr = 0;
            if (get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
            {
                c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_hbrush_offset, &old_brush, sizeof(old_brush));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_hbrush_offset, &brush, sizeof(brush));
            }
            return old_brush;
        }

        uint64_t handle_NtGdiSelectPenLocal(const syscall_context& c, const hdc dc, const uint32_t pen,
                                            const emulator_pointer /*old_pen_ptr*/)
        {
            uint32_t old_pen = 0;
            uint64_t dc_attr = 0;
            if (get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
            {
                c.win_emu.memory.try_read_memory(dc_attr + k_gdi_dc_attr_hpen_offset, &old_pen, sizeof(old_pen));
                c.emu.write_memory(dc_attr + k_gdi_dc_attr_hpen_offset, &pen, sizeof(pen));
            }
            return old_pen;
        }

        NTSTATUS handle_NtGdiGetEntry(const syscall_context& c, const uint32_t handle_value, const emulator_pointer entry_ptr)
        {
            if (entry_ptr == 0)
            {
                return STATUS_INVALID_PARAMETER;
            }

            GDI_HANDLE_ENTRY64 entry{};
            uint64_t entry_addr = 0;
            if (!read_gdi_entry_for_handle(c, handle_value, entry, entry_addr))
            {
                return STATUS_INVALID_HANDLE;
            }

            if (c.proc.is_wow64_process)
            {
                GDI_HANDLE_ENTRY32 entry32{};
                entry32.Object = static_cast<uint32_t>(entry.Object & std::numeric_limits<uint32_t>::max());
                entry32.OwnerValue = entry.Owner;
                entry32.Unique = entry.Unique;
                entry32.Type = entry.Type;
                entry32.Flags = entry.Flags;
                entry32.UserPointer = static_cast<uint32_t>(entry.UserPointer & std::numeric_limits<uint32_t>::max());
                c.emu.write_memory(entry_ptr, &entry32, sizeof(entry32));
                return STATUS_SUCCESS;
            }

            c.emu.write_memory(entry_ptr, &entry, sizeof(entry));
            return STATUS_SUCCESS;
        }

        int32_t handle_NtGdiSetIcmMode()
        {
            return 0;
        }

        NTSTATUS handle_NtGdiSetLayout()
        {
            return STATUS_SUCCESS;
        }

        std::optional<uint32_t> get_dc_attr_object_offset(const int32_t object_type)
        {
            switch (object_type)
            {
            case k_gdi_dc_object_font:
                return k_gdi_dc_attr_font_offset;
            case k_gdi_dc_object_brush:
                return k_gdi_dc_attr_hbrush_offset;
            case k_gdi_dc_object_pen:
                return k_gdi_dc_attr_hpen_offset;
            default:
                return std::nullopt;
            }
        }

        uint64_t handle_NtGdiGetDCObject(const syscall_context& c, const hdc dc, const int32_t object_type)
        {
            if (const auto offset = get_dc_attr_object_offset(object_type))
            {
                uint64_t dc_attr = 0;
                if (!get_gdi_object_address(c, static_cast<uint32_t>(dc), k_gdi_dc_type, dc_attr))
                {
                    return 0;
                }

                uint32_t object = 0;
                c.win_emu.memory.try_read_memory(dc_attr + *offset, &object, sizeof(object));
                return object;
            }

            if (object_type != k_gdi_dc_object_bitmap)
            {
                return 0;
            }

            const auto dc_it = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
            if (dc_it == c.proc.gdi_dc_states.end())
            {
                return 0;
            }

            const auto bitmap = dc_it->second.selected_bitmap;
            return c.proc.gdi_bitmap_surfaces.contains(bitmap) ? bitmap : 0;
        }

        BOOL handle_NtGdiUnrealizeObject(const syscall_context& c, const handle h)
        {
            GDI_HANDLE_ENTRY64 entry{};
            uint64_t entry_addr = 0;
            return read_gdi_entry_for_handle(c, static_cast<uint32_t>(h.bits), entry, entry_addr) ? TRUE : FALSE;
        }

        NTSTATUS handle_NtGdiDdDDIEnumAdapters(const syscall_context& c, const emulator_object<EMU_D3DKMT_ENUMADAPTERS> enum_adapters)
        {
            if (!enum_adapters)
            {
                return STATUS_INVALID_PARAMETER;
            }

            static_assert(dxgk_state::adapters.size() <= D3DKMT_MAX_ENUM_ADAPTERS);
            const auto status = write_default_dxgk_adapter_array(c, D3DKMT_MAX_ENUM_ADAPTERS,
                                                                 enum_adapters.value() + offsetof(EMU_D3DKMT_ENUMADAPTERS, Adapters));
            if (status != STATUS_SUCCESS)
            {
                return status;
            }

            c.emu.write_memory<UINT32>(enum_adapters.value() + offsetof(EMU_D3DKMT_ENUMADAPTERS, NumAdapters),
                                       static_cast<UINT32>(dxgk_state::adapters.size()));
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIEnumAdapters2(const syscall_context& c, const emulator_object<EMU_D3DKMT_ENUMADAPTERS2> enum_adapters)
        {
            if (!enum_adapters)
            {
                return STATUS_INVALID_PARAMETER;
            }

            NTSTATUS status = STATUS_SUCCESS;
            enum_adapters.access([&](EMU_D3DKMT_ENUMADAPTERS2& desc) {
                if (desc.pAdapters == 0)
                {
                    desc.NumAdapters = static_cast<UINT32>(dxgk_state::adapters.size());
                    return;
                }

                status = write_default_dxgk_adapter_array(c, desc.NumAdapters, desc.pAdapters);
                if (status == STATUS_SUCCESS)
                {
                    desc.NumAdapters = static_cast<UINT32>(dxgk_state::adapters.size());
                }
            });

            return status;
        }

        NTSTATUS handle_NtDxgkEnumAdapters3(const syscall_context& c, const emulator_object<EMU_D3DKMT_ENUMADAPTERS3> enum_adapters)
        {
            if (!enum_adapters)
            {
                return STATUS_INVALID_PARAMETER;
            }

            NTSTATUS status = STATUS_SUCCESS;
            enum_adapters.access([&](EMU_D3DKMT_ENUMADAPTERS3& desc) {
                if (desc.pAdapters == 0)
                {
                    desc.NumAdapters = static_cast<UINT32>(dxgk_state::adapters.size());
                    return;
                }

                status = write_default_dxgk_adapter_array(c, desc.NumAdapters, desc.pAdapters);
                if (status == STATUS_SUCCESS)
                {
                    desc.NumAdapters = static_cast<UINT32>(dxgk_state::adapters.size());
                }
            });

            return status;
        }

        NTSTATUS handle_NtGdiDdDDIQueryStatistics(const syscall_context&, const emulator_object<EMU_D3DKMT_QUERYSTATISTICS> query)
        {
            if (!query)
            {
                return STATUS_INVALID_PARAMETER;
            }

            NTSTATUS status = STATUS_SUCCESS;
            query.access([&](EMU_D3DKMT_QUERYSTATISTICS& params) {
                switch (params.Type)
                {
                case EMU_D3DKMT_QUERYSTATISTICS_TYPE::Adapter2: {
                    if (params.QueryAdapter2.PhysicalAdapterIndex != 0)
                    {
                        status = STATUS_INVALID_PARAMETER;
                        return;
                    }

                    const bool discrete_adapter = dxgk_state::is_discrete_adapter_luid(params.AdapterLuid);
                    std::memset(params.QueryResult, 0, sizeof(params.QueryResult));
                    const auto info = make_dxgk_adapter_statistics(discrete_adapter);
                    std::memcpy(params.QueryResult, &info, sizeof(info));
                    return;
                }

                case EMU_D3DKMT_QUERYSTATISTICS_TYPE::Segment2: {
                    const auto query_segment = params.QuerySegment2;
                    const bool discrete_adapter = dxgk_state::is_discrete_adapter_luid(params.AdapterLuid);
                    if (query_segment.PhysicalAdapterIndex != 0 || query_segment.SegmentId > (discrete_adapter ? 2 : 1))
                    {
                        status = STATUS_INVALID_PARAMETER;
                        return;
                    }

                    std::memset(params.QueryResult, 0, sizeof(params.QueryResult));
                    const auto info = make_dxgk_segment_statistics(discrete_adapter, query_segment.SegmentId);
                    std::memcpy(params.QueryResult, &info, sizeof(info));
                    return;
                }

                default:
                    status = STATUS_NOT_SUPPORTED;
                    return;
                }
            });

            return status;
        }

        NTSTATUS handle_NtDxgkGetProperties(const syscall_context& c, const emulator_object<EMU_D3DKMT_GET_PROPERTIES> get_properties)
        {
            if (!get_properties)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto props = get_properties.read();

            if (props.PropertyId == 1 || props.PropertyId == 2)
            {
                EMU_DXGK_PREFERRED_ADAPTER_INFO info{};

                if (props.Size < sizeof(info) || !props.pBuffer)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                info.LuidLow = 0;
                info.LuidHigh = 0;
                info.SourceId = 0;
                info.Flags = c.proc.dxgk.properties_set ? 1 : 0;

                c.emu.write_memory(props.pBuffer, &info, sizeof(info));
                return STATUS_SUCCESS;
            }

            dxgk_error(c, "NtDxgkGetProperties: Unknown PropertyId %d", props.PropertyId);
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtDxgkSetProperties(const syscall_context& c, const emulator_object<EMU_D3DKMT_GET_PROPERTIES> set_properties)
        {
            if (!set_properties)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto props = set_properties.read();
            if ((props.PropertyId == 1 || props.PropertyId == 2) && props.Size >= sizeof(EMU_DXGK_PREFERRED_ADAPTER_INFO) && props.pBuffer)
            {
                c.proc.dxgk.properties_set = true;
                return STATUS_SUCCESS;
            }

            if (props.PropertyId != 1 && props.PropertyId != 2)
            {
                dxgk_error(c, "NtDxgkSetProperties: Unknown PropertyId %d", props.PropertyId);
                return STATUS_NOT_SUPPORTED;
            }

            return STATUS_INVALID_PARAMETER;
        }

        NTSTATUS handle_NtGdiDdDDICloseAdapter()
        {
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIQueryAdapterInfo(const syscall_context& c,
                                                   const emulator_object<EMU_D3DKMT_QUERYADAPTERINFO> query_adapter)
        {
            if (!query_adapter)
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto query = query_adapter.read();

            if (!query.pPrivateDriverData)
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (!dxgk_state::has_adapter(query.hAdapter))
            {
                dxgk_warn(c, "NtGdiDdDDIQueryAdapterInfo: Querying unknown adapter handle 0x%X", query.hAdapter);
            }

            const bool is_discrete_adapter = query.hAdapter == dxgk_state::discrete_adapter_handle;

            switch (query.Type)
            {
            case KMTQAITYPE::KMTQAITYPE_UMDRIVERPRIVATE: {
                constexpr std::array<uint32_t, 3> driver_private_data{2, 0x3200, 1};
                return write_query_adapter_info(c, query, driver_private_data);
            }

            case KMTQAITYPE::KMTQAITYPE_UMDRIVERNAME: {
                struct D3DKMT_UMDFILENAMEINFO
                {
                    UINT32 Version;
                    std::array<char16_t, 260> UmdFileName;
                };

                static_assert(sizeof(D3DKMT_UMDFILENAMEINFO) == 524);

                if (query.PrivateDriverDataSize < sizeof(D3DKMT_UMDFILENAMEINFO))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                D3DKMT_UMDFILENAMEINFO driver_name{};
                std::ranges::copy(u"d3d10warp.dll", driver_name.UmdFileName.begin());
                c.emu.write_memory(query.pPrivateDriverData + offsetof(D3DKMT_UMDFILENAMEINFO, UmdFileName), driver_name.UmdFileName.data(),
                                   sizeof(driver_name.UmdFileName));
                return STATUS_SUCCESS;
            }

            case KMTQAITYPE::KMTQAITYPE_GETSEGMENTSIZE: {
                if (query.PrivateDriverDataSize == 24)
                {
                    struct EMU_D3DKMT_SEGMENTSIZEINFO
                    {
                        UINT64 DedicatedVideoMemorySize;
                        UINT64 DedicatedSystemMemorySize;
                        UINT64 SharedSystemMemorySize;
                    } segment_info{};

                    segment_info.DedicatedVideoMemorySize = dxgk_state::dedicated_video_memory_size;
                    segment_info.DedicatedSystemMemorySize = 0;
                    segment_info.SharedSystemMemorySize = dxgk_state::shared_system_memory_size;

                    c.emu.write_memory(query.pPrivateDriverData, &segment_info, sizeof(segment_info));
                    return STATUS_SUCCESS;
                }

                if (query.PrivateDriverDataSize >= 32)
                {
                    struct EMU_D3DKMT_QUERYSEGMENT
                    {
                        UINT32 PhysicalAdapterIndex;
                        UINT32 Padding;
                        UINT64 DedicatedVideoMemorySize;
                        UINT64 DedicatedSystemMemorySize;
                        UINT64 SharedSystemMemorySize;
                    } segment_data{};

                    segment_data.DedicatedVideoMemorySize = dxgk_state::dedicated_video_memory_size;
                    segment_data.DedicatedSystemMemorySize = 0;
                    segment_data.SharedSystemMemorySize = dxgk_state::shared_system_memory_size;

                    c.emu.write_memory(query.pPrivateDriverData, &segment_data, sizeof(segment_data));
                    return STATUS_SUCCESS;
                }

                return STATUS_BUFFER_TOO_SMALL;
            }

            case KMTQAITYPE::KMTQAITYPE_ADAPTERGUID: {
                constexpr GUID adapter_guid = {
                    .Data1 = 0x00000001, .Data2 = 0x0002, .Data3 = 0x0003, .Data4 = {0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01}};
                return write_query_adapter_info(c, query, adapter_guid);
            }

            case KMTQAITYPE::KMTQAITYPE_FLIPQUEUEINFO: {
                struct EMU_D3DKMT_FLIPQUEUEINFO
                {
                    UINT32 MaxHardwareFlipQueueLength;
                    UINT32 MaxSoftwareFlipQueueLength;
                    UINT32 FlipFlags;
                } flip_queue_info{};

                if (query.PrivateDriverDataSize < sizeof(flip_queue_info))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                flip_queue_info.MaxHardwareFlipQueueLength = 0;
                flip_queue_info.MaxSoftwareFlipQueueLength = 0x1F;
                flip_queue_info.FlipFlags = 0;

                return write_query_adapter_info(c, query, flip_queue_info);
            }

            case KMTQAITYPE::KMTQAITYPE_DRIVERVERSION: {
                return write_query_adapter_info(c, query, 3200);
            }

            case KMTQAITYPE::KMTQAITYPE_DRIVERVERSION_RENDER: {
                return write_query_adapter_info(c, query, 3200);
            }

            case KMTQAITYPE::KMTQAITYPE_DRIVER_DESCRIPTION_RENDER: {
                std::array<char16_t, 4096> description{};
                std::ranges::copy(emulated_display::description, description.begin());
                return write_query_adapter_info(c, query, description);
            }

            case KMTQAITYPE::KMTQAITYPE_WDDM_1_2_CAPS: {
                struct EMU_D3DKMT_WDDM_1_2_CAPS
                {
                    UINT32 Value0;
                    UINT32 Value1;
                    UINT32 Value2;
                } caps{};

                if (is_discrete_adapter)
                {
                    caps.Value0 = 0x190;
                    caps.Value1 = 0xC8;
                    caps.Value2 = 0x1DF;
                }
                else
                {
                    caps.Value0 = 0x1F4;
                    caps.Value1 = 0x1F4;
                    caps.Value2 = 0x34;
                }

                return write_query_adapter_info(c, query, caps);
            }

            case KMTQAITYPE::KMTQAITYPE_WDDM_1_3_CAPS: {
                return write_query_adapter_info(c, query, is_discrete_adapter ? 0x34u : 0x20u);
            }

            case KMTQAITYPE::KMTQAITYPE_UMD_DRIVER_VERSION: {
                return write_query_adapter_info(c, query, is_discrete_adapter ? 0x0020000000100440ull : 0x000A000065F4265Aull);
            }

            case KMTQAITYPE::KMTQAITYPE_ADAPTERTYPE: {
                return write_query_adapter_info(c, query, is_discrete_adapter ? 0x31Bu : 0x105u);
            }

            case KMTQAITYPE::KMTQAITYPE_PHYSICALADAPTERCOUNT: {
                return write_query_adapter_info(c, query, 1);
            }

            case KMTQAITYPE::KMTQAITYPE_NODEMETADATA: {
                return write_node_metadata(c, query);
            }

            case KMTQAITYPE::KMTQAITYPE_PHYSICALADAPTERDEVICEIDS: {
                struct EMU_D3DKMT_PHYSICAL_ADAPTER_DEVICE_IDS
                {
                    UINT32 PhysicalAdapterIndex;
                    UINT32 VendorID;
                    UINT32 DeviceID;
                    UINT32 SubVendorID;
                    UINT32 SubSystemID;
                    UINT32 RevisionID;
                    UINT32 BusType;
                } ids{};

                static_assert(sizeof(ids) == 28);
                ids.PhysicalAdapterIndex = 0;
                ids.VendorID = emulated_display::vendor_id;
                ids.DeviceID = emulated_display::device_id;
                ids.SubVendorID = 0;
                ids.SubSystemID = 0;
                ids.RevisionID = emulated_display::revision_id;
                ids.BusType = 3;

                return write_query_adapter_info(c, query, ids);
            }

            case KMTQAITYPE::KMTQAITYPE_ADAPTERTYPE_RENDER: {
                const uint32_t adapter_type = query.hAdapter == dxgk_state::warp_adapter_handle ? 0x105u : 1u;
                return write_query_adapter_info(c, query, adapter_type);
            }

            case KMTQAITYPE::KMTQAITYPE_CROSSADAPTERRESOURCE_SUPPORT: {
                return write_query_adapter_info(c, query, is_discrete_adapter ? 1u : 2u);
            }

            case KMTQAITYPE::KMTQAITYPE_QUERY_ADAPTER_UNIQUE_GUID: {
                std::array<char16_t, 40> unique_guid{};

                static_assert(sizeof(unique_guid) == 80);
                const std::u16string_view guid =
                    is_discrete_adapter ? u"{00000002-0002-0003-0004-000000000002}" : u"{00000001-0002-0003-0004-000000000001}";
                std::ranges::copy(guid, unique_guid.begin());
                return write_query_adapter_info(c, query, unique_guid);
            }

            case KMTQAITYPE::KMTQAITYPE_NODEPERFDATA:
            case KMTQAITYPE::KMTQAITYPE_ADAPTERPERFDATA: {
                if (is_discrete_adapter)
                {
                    const uint32_t data_size = query.Type == KMTQAITYPE::KMTQAITYPE_NODEPERFDATA ? 56 : 64;
                    if (query.PrivateDriverDataSize < data_size)
                    {
                        return STATUS_BUFFER_TOO_SMALL;
                    }

                    std::array<uint8_t, 64> data{};
                    c.emu.write_memory(query.pPrivateDriverData, data.data(), data_size);
                    return STATUS_SUCCESS;
                }

                return STATUS_INVALID_PARAMETER;
            }

            default: {
                dxgk_warn(c, "NtGdiDdDDIQueryAdapterInfo: Unhandled query Type %d", static_cast<UINT32>(query.Type));

                if (query.PrivateDriverDataSize != 0)
                {
                    std::vector<uint8_t> zeros(query.PrivateDriverDataSize, 0);
                    c.emu.write_memory(query.pPrivateDriverData, zeros.data(), zeros.size());
                }

                return STATUS_SUCCESS;
            }
            }
        }

        NTSTATUS handle_NtGdiDdDDICreateDevice(const syscall_context& c, const emulator_object<EMU_D3DKMT_CREATEDEVICE> device_desc)
        {
            if (!device_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            device_desc.access([&](EMU_D3DKMT_CREATEDEVICE& create_device) {
                if (!dxgk_state::has_adapter(create_device.hAdapter))
                {
                    dxgk_warn(c, "NtGdiDdDDICreateDevice: Invalid Adapter Handle 0x%X", create_device.hAdapter);
                }

                create_device.hDevice = c.proc.dxgk.create_device();
                create_device.pCommandBuffer = 0;
                create_device.CommandBufferSize = 0;
                create_device.pAllocationList = 0;
                create_device.AllocationListSize = 0;
                create_device.pPatchLocationList = 0;
                create_device.PatchLocationListSize = 0;

                dxgk_info(c, "NtGdiDdDDICreateDevice: Created Device Handle 0x%X on Adapter 0x%X", create_device.hDevice,
                          create_device.hAdapter);
            });

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDISetQueuedLimit(const syscall_context& c, const emulator_object<EMU_D3DKMT_SETQUEUEDLIMIT> request)
        {
            constexpr UINT32 set_queued_present_limit = 1;
            constexpr UINT32 set_queued_pending_flip_limit = 2;

            const auto params = request.try_read();
            if (!params)
            {
                return STATUS_ACCESS_VIOLATION;
            }
            if (!c.proc.dxgk.has_device(params->hDevice))
            {
                return STATUS_INVALID_HANDLE;
            }

            if (params->Type != set_queued_present_limit && params->Type != set_queued_pending_flip_limit)
            {
                return STATUS_INVALID_PARAMETER;
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDISetContextInProcessSchedulingPriority(
            const syscall_context& c, const emulator_object<EMU_D3DKMT_SETCONTEXTINPROCESSSCHEDULINGPRIORITY> request)
        {
            const auto params = request.try_read();
            if (!params)
            {
                return STATUS_ACCESS_VIOLATION;
            }
            return c.proc.dxgk.has_context(params->hContext) ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
        }

        NTSTATUS handle_NtGdiDdDDIMakeResident(const syscall_context& c, const emulator_object<EMU_D3DDDI_MAKERESIDENT> request)
        {
            auto params = request.try_read();
            if (!params)
            {
                return STATUS_ACCESS_VIOLATION;
            }
            if (params->NumAllocations > 0x10000)
            {
                return STATUS_INVALID_PARAMETER;
            }

            std::vector<uint32_t> allocations(params->NumAllocations);
            if (!allocations.empty() &&
                !c.emu.try_read_memory(params->AllocationList, allocations.data(), allocations.size() * sizeof(uint32_t)))
            {
                return STATUS_ACCESS_VIOLATION;
            }

            const auto status = c.proc.dxgk.can_make_resident(params->hPagingQueue, allocations);
            if (status != STATUS_SUCCESS)
            {
                return status;
            }

            params->PagingFenceValue = 0;
            params->NumBytesToTrim = 0;
            return request.try_write(*params) ? STATUS_SUCCESS : STATUS_ACCESS_VIOLATION;
        }

        NTSTATUS handle_NtGdiDdDDIShareObjects(const syscall_context& c, const uint32_t object_count, const emulator_pointer object_handles,
                                               const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                               const ACCESS_MASK /*desired_access*/, const emulator_object<handle> shared_handle)
        {
            constexpr uint32_t d3dkmt_max_objects_per_handle = 3;
            std::array<uint32_t, d3dkmt_max_objects_per_handle> handles{};
            if (object_count == 0 || object_count > handles.size())
            {
                return STATUS_INVALID_PARAMETER;
            }
            if ((object_attributes && !object_attributes.try_read()) ||
                !c.emu.try_read_memory(object_handles, handles.data(), object_count * sizeof(handles[0])))
            {
                return STATUS_ACCESS_VIOLATION;
            }

            const auto objects = std::span(handles).first(object_count);
            if (!std::ranges::all_of(objects, [&](const uint32_t object) {
                    return c.proc.dxgk.can_share(object) || object == dxgk_state::shared_primary_handle;
                }))
            {
                return STATUS_INVALID_PARAMETER;
            }

            dxgk_shared_object shared_object{};
            for (const auto object : objects)
            {
                const auto* resource = c.proc.dxgk.get_resource_private_data(object);
                if (resource && c.proc.dxgk.has_resource(object))
                {
                    if (shared_object.resource)
                    {
                        return STATUS_NOT_SUPPORTED;
                    }
                    shared_object.resource = *resource;
                    std::erase_if(shared_object.resource->allocations,
                                  [&](const auto& allocation) { return !c.proc.dxgk.get_allocation(allocation.handle); });
                    if (shared_object.resource->allocations.empty())
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                }
                if (c.proc.dxgk.is_monitored_fence(object))
                {
                    if (shared_object.monitored_fence != 0)
                    {
                        return STATUS_NOT_SUPPORTED;
                    }
                    shared_object.monitored_fence = object;
                }
            }
            if (object_count != 1 && (shared_object.resource || shared_object.monitored_fence != 0))
            {
                return STATUS_NOT_SUPPORTED;
            }
            if (shared_object.monitored_fence != 0)
            {
                c.proc.dxgk.retain_monitored_fence(shared_object.monitored_fence);
            }
            if (shared_object.resource)
            {
                for (const auto& allocation : shared_object.resource->allocations)
                {
                    c.proc.dxgk.retain_allocation(allocation.handle);
                }
            }
            const auto shared = c.proc.dxgk_shared_objects.store(std::move(shared_object));
            if (!shared_handle.try_write(shared))
            {
                if (const auto* object = c.proc.dxgk_shared_objects.get(shared); object && object->resource)
                {
                    for (const auto& allocation : object->resource->allocations)
                    {
                        c.proc.dxgk.release_allocation(c.win_emu.memory, allocation.handle);
                    }
                }
                if (const auto* object = c.proc.dxgk_shared_objects.get(shared); object && object->monitored_fence != 0)
                {
                    c.proc.dxgk.release_monitored_fence(c.win_emu.memory, object->monitored_fence);
                }
                c.proc.dxgk_shared_objects.erase(shared);
                return STATUS_ACCESS_VIOLATION;
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDICreatePagingQueue(const syscall_context& c,
                                                    const emulator_object<EMU_D3DKMT_CREATEPAGINGQUEUE> paging_queue_desc)
        {
            if (!paging_queue_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto request = paging_queue_desc.read();
            if (!c.proc.dxgk.has_device(request.hDevice))
            {
                return STATUS_INVALID_HANDLE;
            }

            const auto queue = c.proc.dxgk.create_paging_queue(c.win_emu.memory, request.hDevice);
            if (queue.handle == 0)
            {
                return STATUS_NO_MEMORY;
            }

            request.hPagingQueue = queue.handle;
            request.hSyncObject = queue.fence;
            request.FenceValueCPUVirtualAddress = queue.fence_address;
            paging_queue_desc.write(request);
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIDestroyPagingQueue(const syscall_context& c, const emulator_object<UINT32> paging_queue_handle)
        {
            if (!paging_queue_handle)
            {
                return STATUS_INVALID_PARAMETER;
            }

            return c.proc.dxgk.destroy_paging_queue(c.win_emu, paging_queue_handle.read()) ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
        }

        NTSTATUS handle_NtGdiDdDDIEscape(const syscall_context& c, const emulator_object<EMU_D3DKMT_ESCAPE> escape_desc)
        {
            if (!escape_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto escape = escape_desc.read();

            if (escape.hAdapter != dxgk_state::warp_adapter_handle)
            {
                dxgk_warn(c, "NtGdiDdDDIEscape: Unknown Adapter 0x%X", escape.hAdapter);
            }

            if (escape.Type == 0 && escape.pPrivateDriverData != 0 && escape.PrivateDriverDataSize >= 4)
            {
                const auto command = c.emu.read_memory<uint32_t>(escape.pPrivateDriverData);

                dxgk_info(c, "NtGdiDdDDIEscape: Cmd 0x%X, Size %d", command, escape.PrivateDriverDataSize);

                switch (command)
                {
                case 1: {
                    if (escape.PrivateDriverDataSize >= 16)
                    {
                        struct WARP_CMD_GET_INFO
                        {
                            UINT32 Command;
                            UINT32 Status;
                            UINT32 LuidLow;
                            UINT32 LuidHigh;
                        } info{};

                        info.Command = command;
                        info.Status = 0;
                        info.LuidLow = 5;
                        info.LuidHigh = 1;

                        c.emu.write_memory(escape.pPrivateDriverData, &info, sizeof(info));
                        return STATUS_SUCCESS;
                    }
                    break;
                }

                case 3:
                    return STATUS_SUCCESS;

                case 4: {
                    if (escape.PrivateDriverDataSize >= 8)
                    {
                        auto buffer = c.emu.read_memory(escape.pPrivateDriverData, escape.PrivateDriverDataSize);

                        uint32_t status = 0;
                        if (buffer.size() >= 8)
                        {
                            std::memcpy(&buffer[4], &status, sizeof(status));
                            c.emu.write_memory(escape.pPrivateDriverData, buffer.data(), buffer.size());
                        }
                    }
                    return STATUS_SUCCESS;
                }

                case 7: {
                    struct WARP_CMD_GET_COMMAND_BUFFER_SIZE
                    {
                        UINT32 Command;
                        UINT32 Reserved;
                        uint64_t Context;
                        uint64_t CommandBuffer;
                        UINT32 CommandBufferSize;
                        UINT32 Reserved2;
                        uint64_t Reserved3;
                        UINT32 CommandLength;
                        UINT32 Reserved4;
                    };

                    if (escape.PrivateDriverDataSize >= sizeof(WARP_CMD_GET_COMMAND_BUFFER_SIZE))
                    {
                        const auto request = c.emu.read_memory<WARP_CMD_GET_COMMAND_BUFFER_SIZE>(escape.pPrivateDriverData);
                        c.emu.write_memory(escape.pPrivateDriverData + offsetof(WARP_CMD_GET_COMMAND_BUFFER_SIZE, CommandLength),
                                           request.CommandBufferSize);
                        return STATUS_SUCCESS;
                    }
                    break;
                }

                case 0:
                    if (escape.PrivateDriverDataSize >= 56)
                    {
                        int one = 1;
                        c.emu.write_memory(escape.pPrivateDriverData + 28, &one, sizeof(one));
                        return STATUS_SUCCESS;
                    }
                    break;

                default: {
                    if (escape.PrivateDriverDataSize >= 8)
                    {
                        const auto current_val = c.emu.read_memory<uint32_t>(escape.pPrivateDriverData + 4);
                        if (current_val != 0)
                        {
                            uint32_t success = 0;
                            c.emu.write_memory(escape.pPrivateDriverData + 4, &success, sizeof(success));
                        }
                    }
                    break;
                }
                }
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDICreateSynchronizationObject(
            const syscall_context& c, const emulator_object<EMU_D3DKMT_CREATESYNCHRONIZATIONOBJECT2> sync_object_desc)
        {
            if (!sync_object_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto request = sync_object_desc.read();
            if (!c.proc.dxgk.has_device(request.hDevice))
            {
                return STATUS_INVALID_HANDLE;
            }

            constexpr UINT32 monitored_fence_type = 5;
            if (request.Info.Type == monitored_fence_type)
            {
                auto& fence = request.Info.Value.MonitoredFence;
                constexpr uint32_t nt_security_share_flags = 0x3;
                request.hSyncObject = c.proc.dxgk.create_monitored_fence(
                    c.win_emu.memory, request.hDevice, fence.InitialFenceValue, fence.FenceValueCPUVirtualAddress,
                    fence.FenceValueGPUVirtualAddress, (request.Info.Flags & nt_security_share_flags) == nt_security_share_flags);
                if (request.hSyncObject == 0)
                {
                    return STATUS_NO_MEMORY;
                }
            }
            else
            {
                request.hSyncObject = dxgk_state::legacy_sync_object_handle;
            }

            request.Info.SharedHandle = 0;
            sync_object_desc.write(request);

            dxgk_info(c, "NtGdiDdDDICreateSynchronizationObject: Created synchronization object 0x%X on device 0x%X type %u",
                      request.hSyncObject, request.hDevice, static_cast<UINT32>(request.Info.Type));

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIOpenSyncObjectFromNtHandle2(
            const syscall_context& c, const emulator_object<EMU_D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2> sync_object_desc)
        {
            if (!sync_object_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto request = sync_object_desc.read();
            if (!c.proc.dxgk.has_device(request.hDevice))
            {
                return STATUS_INVALID_HANDLE;
            }

            const auto* shared = c.proc.dxgk_shared_objects.get(make_handle(request.hNtHandle));
            if (!shared || shared->monitored_fence == 0)
            {
                return STATUS_INVALID_HANDLE;
            }

            request.hSyncObject = c.proc.dxgk.open_shared_monitored_fence(shared->monitored_fence, request.hDevice,
                                                                          request.Value.MonitoredFence.FenceValueCPUVirtualAddress,
                                                                          request.Value.MonitoredFence.FenceValueGPUVirtualAddress);
            if (request.hSyncObject == 0)
            {
                return STATUS_INVALID_HANDLE;
            }
            if (!sync_object_desc.try_write(request))
            {
                c.proc.dxgk.destroy_monitored_fence(c.win_emu, request.hSyncObject);
                return STATUS_ACCESS_VIOLATION;
            }
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIDestroySynchronizationObject(
            const syscall_context& c, const emulator_object<EMU_D3DKMT_DESTROYSYNCHRONIZATIONOBJECT> sync_object_desc)
        {
            if (!sync_object_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto h_sync_object = sync_object_desc.read().hSyncObject;
            return h_sync_object == dxgk_state::legacy_sync_object_handle || c.proc.dxgk.destroy_monitored_fence(c.win_emu, h_sync_object)
                       ? STATUS_SUCCESS
                       : STATUS_INVALID_HANDLE;
        }

        NTSTATUS handle_NtGdiDdDDICreateContext(const syscall_context& c, const emulator_object<EMU_D3DKMT_CREATECONTEXT> context_desc)
        {
            if (!context_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            NTSTATUS status = STATUS_SUCCESS;
            context_desc.access([&](EMU_D3DKMT_CREATECONTEXT& create_context) {
                if (!c.proc.dxgk.has_device(create_context.hDevice))
                {
                    dxgk_warn(c, "NtGdiDdDDICreateContext: Invalid Device Handle 0x%X", create_context.hDevice);
                    status = STATUS_INVALID_HANDLE;
                    return;
                }

                create_context.hContext = c.proc.dxgk.create_context(c.win_emu.memory, create_context.hDevice, true);
                if (create_context.hContext == 0)
                {
                    status = STATUS_NO_MEMORY;
                    return;
                }

                const auto* buffers = c.proc.dxgk.get_submission_buffers(create_context.hContext);
                if (!buffers)
                {
                    handle completion{};
                    c.proc.dxgk.destroy_context(c.win_emu, create_context.hContext, completion);
                    status = STATUS_NO_MEMORY;
                    return;
                }

                create_context.pCommandBuffer = buffers->command_buffer.address;
                create_context.CommandBuffer = buffers->command_buffer.address;
                create_context.CommandBufferSize = buffers->command_buffer.size;
                create_context.pAllocationList = buffers->allocation_list.address;
                create_context.AllocationListSize = buffers->allocation_list.size / dxgk_state::allocation_list_entry_size;
                create_context.pPatchLocationList = buffers->patch_location_list.address;
                create_context.PatchLocationListSize = buffers->patch_location_list.size / dxgk_state::patch_location_list_entry_size;

                dxgk_info(c, "NtGdiDdDDICreateContext: Created Context 0x%X on Device 0x%X (CmdBuf: 0x%llX)", create_context.hContext,
                          create_context.hDevice, buffers->command_buffer.address);
            });

            return status;
        }

        NTSTATUS handle_NtGdiDdDDICreateContextVirtual(const syscall_context& c,
                                                       const emulator_object<EMU_D3DKMT_CREATECONTEXTVIRTUAL> context_desc)
        {
            if (!context_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            NTSTATUS status = STATUS_SUCCESS;
            context_desc.access([&](EMU_D3DKMT_CREATECONTEXTVIRTUAL& create_context) {
                if (!c.proc.dxgk.has_device(create_context.hDevice))
                {
                    dxgk_warn(c, "NtGdiDdDDICreateContextVirtual: Invalid Device Handle 0x%X", create_context.hDevice);
                    status = STATUS_INVALID_HANDLE;
                    return;
                }

                create_context.hContext = c.proc.dxgk.create_context(c.win_emu.memory, create_context.hDevice, false);

                dxgk_info(c, "NtGdiDdDDICreateContextVirtual: Created Context 0x%X on Device 0x%X", create_context.hContext,
                          create_context.hDevice);
            });

            return status;
        }

        NTSTATUS handle_NtGdiDdDDIRender(const syscall_context& c, const emulator_object<EMU_D3DKMT_RENDER> render_desc)
        {
            if (!render_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            NTSTATUS status = STATUS_SUCCESS;
            render_desc.access([&](EMU_D3DKMT_RENDER& render) {
                auto& dxgk = c.proc.dxgk;
                const auto* current_buffers = dxgk.get_submission_buffers(render.hContext);
                if (!current_buffers)
                {
                    dxgk_warn(c, "NtGdiDdDDIRender: Unknown context 0x%X", render.hContext);
                    status = STATUS_INVALID_HANDLE;
                    return;
                }

                const auto& command_buffer = current_buffers->command_buffer;
                const auto command_offset = static_cast<uint64_t>(render.CommandOffset);
                const auto command_length = static_cast<uint64_t>(render.CommandLength);

                if (command_buffer.address != 0 && command_offset <= command_buffer.size &&
                    command_length <= static_cast<uint64_t>(command_buffer.size) - command_offset)
                {
                    std::optional<dxgk_state::submission_events> events;
                    status = read_legacy_warp_sync(c, command_buffer.address + command_offset, render.CommandLength, events);
                    if (status != STATUS_SUCCESS)
                    {
                        return;
                    }

                    if (events)
                    {
                        status = dxgk.submit(c.proc, std::span{&render.hContext, 1}, events);
                        if (status != STATUS_SUCCESS)
                        {
                            return;
                        }
                    }
                }

                const auto& buffers = dxgk.reserve_submission_buffers(c.win_emu.memory, render.hContext, render.NewCommandBufferSize,
                                                                      render.NewAllocationListSize, render.NewPatchLocationListSize);
                render.pNewCommandBuffer = buffers.command_buffer.address;
                render.NewCommandBuffer = buffers.command_buffer.address;
                render.NewCommandBufferSize = buffers.command_buffer.size;
                render.pNewAllocationList = buffers.allocation_list.address;
                render.NewAllocationListSize = buffers.allocation_list.size / dxgk_state::allocation_list_entry_size;
                render.pNewPatchLocationList = buffers.patch_location_list.address;
                render.NewPatchLocationListSize = buffers.patch_location_list.size / dxgk_state::patch_location_list_entry_size;
                render.QueuedBufferCount = dxgk.queued_submission_count(render.hContext);

                dxgk_info(c, "NtGdiDdDDIRender: Context 0x%X CommandOffset=0x%X CommandLength=0x%X Allocations=%u Patches=%u",
                          render.hContext, render.CommandOffset, render.CommandLength, render.AllocationCount, render.PatchLocationCount);
            });

            return status;
        }

        NTSTATUS handle_NtGdiDdDDISubmitCommand(const syscall_context& c,
                                                const emulator_object<EMU_D3DKMT_SUBMITCOMMAND> submit_command_desc)
        {
            if (!submit_command_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto submit_command = submit_command_desc.read();
            if (submit_command.BroadcastContextCount > 64 || submit_command.NumPrimaries > 16)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto contexts = std::span(submit_command.BroadcastContext, submit_command.BroadcastContextCount);

            constexpr uint64_t private_sync_offset = 0x118;
            constexpr auto private_sync_size = private_sync_offset + sizeof(warp_sync_packet);
            const auto private_data = submit_command.pPrivateDriverData;

            std::optional<dxgk_state::submission_events> events;
            if (submit_command.PrivateDriverDataSize == private_sync_size && private_data != 0 &&
                private_data <= std::numeric_limits<uint64_t>::max() - private_sync_size)
            {
                const auto packet = emulator_object<warp_sync_packet>{c.emu, private_data + private_sync_offset}.try_read();
                if (packet && packet->magic == warp_sync_magic && packet->size == sizeof(warp_sync_packet))
                {
                    events = dxgk_state::submission_events{.start = packet->start_event, .completion = packet->completion_event};
                }
            }

            return c.proc.dxgk.submit(c.proc, contexts, events);
        }

        NTSTATUS handle_NtGdiDdDDIPresent(const syscall_context& c, const emulator_object<EMU_D3DKMT_PRESENT> present_desc)
        {
            if (!present_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto present = present_desc.try_read();
            if (!present)
            {
                return STATUS_ACCESS_VIOLATION;
            }

            const auto read_flip_present_info = [&](const emulator_object<EMU_D3DKMT_PRESENT> desc, const uint32_t flags) {
                struct flip_present_info
                {
                    handle composition_surface{};
                    std::optional<bool> vsync{};
                    uint64_t binding_id{};
                    uint64_t fence_value{};
                };

                if ((flags & d3dkmt_present_redirected_flip) == 0)
                {
                    return flip_present_info{};
                }

                constexpr uint32_t flip_model = 2;
                constexpr size_t token_offset = offsetof(EMU_D3DKMT_PRESENT_WITH_FLIP_TOKEN, PresentHistoryToken);
                const auto token = desc.field<EMU_D3DKMT_PRESENTHISTORYTOKEN_PREFIX>(token_offset).try_read();
                if (!token || token->Model != flip_model)
                {
                    return flip_present_info{};
                }

                return flip_present_info{
                    .composition_surface = make_handle(token->Flip.hLogicalSurface),
                    .vsync = token->Flip.FlipInterval != 0,
                    .binding_id = token->CompositionBindingId,
                    .fence_value = token->Flip.FenceValue,
                };
            };

            const auto flip = read_flip_present_info(present_desc, present->Flags);

            dxgk_state::present_request request{.window_handle = present->hWindow,
                                                .source_handle = present->hSource,
                                                .destination_handle = present->hDestination,
                                                .vsync = flip.vsync,
                                                .flags = present->Flags,
                                                .source_left = present->SrcRect.left,
                                                .source_top = present->SrcRect.top,
                                                .source_right = present->SrcRect.right,
                                                .source_bottom = present->SrcRect.bottom,
                                                .destination_left = present->DstRect.left,
                                                .destination_top = present->DstRect.top,
                                                .destination_right = present->DstRect.right,
                                                .destination_bottom = present->DstRect.bottom,
                                                .composition_binding_id = flip.binding_id,
                                                .flip_fence_value = flip.fence_value};

            if (present->SubRectCnt != 0)
            {
                if (!present->pSrcSubRects)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto bytes = static_cast<uint64_t>(present->SubRectCnt) * sizeof(RECT);
                if (bytes > std::numeric_limits<uint32_t>::max())
                {
                    return STATUS_INTEGER_OVERFLOW;
                }

                if (!is_readable_range(c.win_emu, present->pSrcSubRects, bytes))
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                request.source_rects.resize(present->SubRectCnt);

                if (!c.emu.try_read_memory(present->pSrcSubRects, request.source_rects.data(), static_cast<size_t>(bytes)))
                {
                    return STATUS_ACCESS_VIOLATION;
                }
            }

            const auto status = c.proc.dxgk.present(c.win_emu, present->hContext, std::move(request), flip.composition_surface);
            if (status != STATUS_SUCCESS)
            {
                return status;
            }

            dxgk_info(c, "NtGdiDdDDIPresent: Window=0x%llX Source=0x%X Flags=0x%08X", present->hWindow, present->hSource, present->Flags);

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDICreateAllocation(const syscall_context& c,
                                                   const emulator_object<EMU_D3DKMT_CREATEALLOCATION> allocation_desc)
        {
            if (!allocation_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto request = allocation_desc.read();
            auto& dxgk = c.proc.dxgk;
            auto& memory = c.win_emu.memory;

            if (!dxgk.has_device(request.hDevice))
            {
                return STATUS_INVALID_HANDLE;
            }
            if (request.hResource != 0 && !dxgk.get_resource_private_data(request.hResource))
            {
                return STATUS_INVALID_HANDLE;
            }

            constexpr uint32_t create_resource_flag = 0x1;
            constexpr uint32_t nt_security_share_flags = 0x43;
            const bool created_resource = (request.Flags & create_resource_flag) != 0 && request.hResource == 0;
            if ((request.Flags & create_resource_flag) != 0)
            {
                if (request.NumAllocations == 0 || request.pAllocationInfo == 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (created_resource)
                {
                    const bool nt_security_sharing = (request.Flags & nt_security_share_flags) == nt_security_share_flags;
                    std::vector<uint8_t> runtime;
                    std::vector<uint8_t> driver;
                    if (nt_security_sharing)
                    {
                        auto runtime_data = read_dxgk_private_data(c, request.pPrivateRuntimeData, request.PrivateRuntimeDataSize);
                        auto driver_data = read_dxgk_private_data(c, request.pPrivateDriverData, request.PrivateDriverDataSize);
                        if (!runtime_data || !driver_data)
                        {
                            return STATUS_ACCESS_VIOLATION;
                        }
                        runtime = std::move(*runtime_data);
                        driver = std::move(*driver_data);
                    }
                    request.hResource = dxgk.create_resource();
                    dxgk.record_resource_private_data(request.hResource, std::move(runtime), std::move(driver), nt_security_sharing);
                }
            }

            if (request.NumAllocations > 0 && request.pAllocationInfo != 0)
            {
                std::vector<uint32_t> allocations;

                const emulator_object<EMU_D3DDDI_ALLOCATIONINFO> infos{c.emu, request.pAllocationInfo};
                for (uint32_t index = 0; index < request.NumAllocations; ++index)
                {
                    dxgk_state::surface_layout surface{};

                    const auto info = infos.read(index);
                    std::optional<std::vector<uint8_t>> driver;
                    const bool capture_private_data =
                        request.hResource != 0 && dxgk.get_resource_private_data(request.hResource)->nt_security_sharing;
                    if (capture_private_data)
                    {
                        driver = read_dxgk_private_data(c, info.pPrivateDriverData, info.PrivateDriverDataSize);
                        if (!driver)
                        {
                            for (const auto alloc_handle : allocations)
                            {
                                dxgk.destroy_allocation(memory, alloc_handle);
                            }
                            if (created_resource)
                            {
                                dxgk.destroy_resource_allocations(memory, request.hResource);
                            }
                            return STATUS_ACCESS_VIOLATION;
                        }
                    }
                    const auto size =
                        infer_warp_allocation_size_from_private_data(c, info.pPrivateDriverData, info.PrivateDriverDataSize, surface);

                    auto& handle = allocations.emplace_back();
                    handle = dxgk.create_allocation(memory, request.hDevice, request.hResource, size, surface);

                    if (handle == 0)
                    {
                        for (const auto alloc_handle : allocations)
                        {
                            dxgk.destroy_allocation(memory, alloc_handle);
                        }
                        if (created_resource)
                        {
                            dxgk.destroy_resource_allocations(memory, request.hResource);
                        }
                        return STATUS_NO_MEMORY;
                    }
                    if (capture_private_data)
                    {
                        dxgk.record_allocation_private_data(handle, std::move(*driver));
                    }
                }

                for (size_t index = 0; index < allocations.size(); ++index)
                {
                    c.emu.write_memory(request.pAllocationInfo + index * sizeof(EMU_D3DDDI_ALLOCATIONINFO) +
                                           offsetof(EMU_D3DDDI_ALLOCATIONINFO, hAllocation),
                                       allocations[index]);
                }

                constexpr uint32_t zeroed_flag = 0x4000;
                request.Flags |= zeroed_flag;

                allocation_desc.write(request);

                return STATUS_SUCCESS;
            }

            allocation_desc.write(request);
            return STATUS_SUCCESS;
        }

        bool write_warp_open_resource_resource_private_data(const syscall_context& c, const uint64_t buffer, const uint32_t buffer_size,
                                                            const uint64_t allocation_private)
        {
            if (buffer == 0 || buffer_size < dxgk_state::open_resource_resource_private_size)
            {
                return false;
            }

            std::vector<uint8_t> resource_private_data(dxgk_state::open_resource_resource_private_size, 0);
            std::memcpy(resource_private_data.data() + 0x08, &allocation_private, sizeof(allocation_private));

            c.emu.write_memory(buffer, resource_private_data.data(), resource_private_data.size());

            dxgk_info(c, "NtGdiDdDDIOpenResource: resource private data=0x%llX alloc_private=0x%llX size=0x%X", buffer, allocation_private,
                      buffer_size);
            return true;
        }

        bool write_warp_open_resource_allocation_private_data(const syscall_context& c, const uint64_t buffer, const uint32_t buffer_size)
        {
            if (buffer == 0 || buffer_size < dxgk_state::open_resource_total_private_size)
            {
                return false;
            }

            std::vector<uint8_t> private_data(dxgk_state::open_resource_total_private_size, 0);

            const uint64_t allocation_private = buffer;
            const uint64_t descriptor = buffer + dxgk_state::open_resource_allocation_private_size;

            const auto write_private = [&](const size_t offset, const auto value) {
                std::memcpy(private_data.data() + offset, &value, sizeof(value));
            };

            write_private(0x08, descriptor);

            const size_t descriptor_offset = dxgk_state::open_resource_allocation_private_size;
            write_private(descriptor_offset + 0x00, 2u);
            write_private(descriptor_offset + 0x04, c.proc.display_width);
            write_private(descriptor_offset + 0x08, c.proc.display_height);
            write_private(descriptor_offset + 0x0C, 1u);
            write_private(descriptor_offset + 0x10, 0x57u);
            write_private(descriptor_offset + 0x1C, 1u);
            write_private(descriptor_offset + 0x20, 1u);

            c.emu.write_memory(buffer, private_data.data(), private_data.size());

            dxgk_info(c, "NtGdiDdDDIOpenResource: allocation private data=0x%llX descriptor=0x%llX size=0x%X", allocation_private,
                      descriptor, buffer_size);
            return true;
        }

        NTSTATUS handle_NtGdiDdDDIQueryResourceInfo(const syscall_context& c,
                                                    const emulator_object<EMU_D3DKMT_QUERYRESOURCEINFO> resource_info)
        {
            if (!resource_info)
            {
                return STATUS_INVALID_PARAMETER;
            }

            resource_info.access([&](EMU_D3DKMT_QUERYRESOURCEINFO& params) {
                if (params.hDevice != 0 && !c.proc.dxgk.has_device(params.hDevice))
                {
                    dxgk_warn(c, "NtGdiDdDDIQueryResourceInfo: Unexpected device 0x%X", params.hDevice);
                }

                if (params.hGlobalShare != dxgk_state::shared_primary_handle && params.hGlobalShare <= 0x8000)
                {
                    dxgk_warn(c, "NtGdiDdDDIQueryResourceInfo: Unexpected global share 0x%X", params.hGlobalShare);
                }

                if (params.pPrivateRuntimeData != 0 && params.PrivateRuntimeDataSize != 0)
                {
                    std::vector<uint8_t> zeros(params.PrivateRuntimeDataSize, 0);
                    c.emu.write_memory(params.pPrivateRuntimeData, zeros.data(), zeros.size());
                }

                params.PrivateRuntimeDataSize = 0;
                params.TotalPrivateDriverDataSize = dxgk_state::open_resource_total_private_size;
                params.ResourcePrivateDriverDataSize = dxgk_state::open_resource_resource_private_size;
                params.NumAllocations = 1;
            });

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIQueryResourceInfoFromNtHandle(
            const syscall_context& c, const emulator_object<EMU_D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE> resource_info)
        {
            auto params = resource_info.try_read();
            if (!params)
            {
                return STATUS_ACCESS_VIOLATION;
            }
            if (!c.proc.dxgk.has_device(params->hDevice))
            {
                return STATUS_INVALID_HANDLE;
            }
            const auto* shared = c.proc.dxgk_shared_objects.get(make_handle(params->hNtHandle));
            if (!shared || !shared->resource)
            {
                return STATUS_INVALID_HANDLE;
            }

            const auto& resource = *shared->resource;
            uint64_t total_driver_size = 0;
            for (const auto& allocation : resource.allocations)
            {
                total_driver_size += allocation.private_data.size();
            }
            if (total_driver_size > std::numeric_limits<uint32_t>::max())
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto capacity = params->PrivateRuntimeDataSize;
            params->PrivateRuntimeDataSize = static_cast<uint32_t>(resource.runtime_private_data.size());
            params->TotalPrivateDriverDataSize = static_cast<uint32_t>(total_driver_size);
            params->ResourcePrivateDriverDataSize = static_cast<uint32_t>(resource.resource_private_data.size());
            params->NumAllocations = static_cast<uint32_t>(resource.allocations.size());

            if (!resource_info.try_write(*params))
            {
                return STATUS_ACCESS_VIOLATION;
            }
            if (params->pPrivateRuntimeData == 0 || resource.runtime_private_data.empty())
            {
                return STATUS_SUCCESS;
            }
            if (capacity < resource.runtime_private_data.size())
            {
                return STATUS_BUFFER_TOO_SMALL;
            }
            return c.emu.try_write_memory(params->pPrivateRuntimeData, resource.runtime_private_data.data(),
                                          resource.runtime_private_data.size())
                       ? STATUS_SUCCESS
                       : STATUS_ACCESS_VIOLATION;
        }

        NTSTATUS handle_NtGdiDdDDIOpenResourceFromNtHandle(const syscall_context& c,
                                                           const emulator_object<EMU_D3DKMT_OPENRESOURCEFROMNTHANDLE> open_resource)
        {
            auto params = open_resource.try_read();
            if (!params)
            {
                return STATUS_ACCESS_VIOLATION;
            }
            auto& dxgk = c.proc.dxgk;
            if (!dxgk.has_device(params->hDevice))
            {
                return STATUS_INVALID_HANDLE;
            }
            const auto* shared = c.proc.dxgk_shared_objects.get(make_handle(params->hNtHandle));
            if (!shared || !shared->resource)
            {
                return STATUS_INVALID_HANDLE;
            }

            const auto& source = *shared->resource;
            uint64_t total_driver_size = 0;
            for (const auto& allocation : source.allocations)
            {
                total_driver_size += allocation.private_data.size();
            }
            if (total_driver_size > std::numeric_limits<uint32_t>::max() || params->NumAllocations != source.allocations.size() ||
                params->pOpenAllocationInfo2 == 0)
            {
                return STATUS_INVALID_PARAMETER;
            }
            if (params->PrivateRuntimeDataSize < source.runtime_private_data.size() ||
                params->ResourcePrivateDriverDataSize < source.resource_private_data.size() ||
                params->TotalPrivateDriverDataBufferSize < total_driver_size ||
                (!source.runtime_private_data.empty() && params->pPrivateRuntimeData == 0) ||
                (!source.resource_private_data.empty() && params->pResourcePrivateDriverData == 0) ||
                (total_driver_size != 0 && params->pTotalPrivateDriverDataBuffer == 0))
            {
                return STATUS_BUFFER_TOO_SMALL;
            }

            const auto write_blob = [&](const uint64_t address, const std::vector<uint8_t>& data) {
                return data.empty() || c.emu.try_write_memory(address, data.data(), data.size());
            };
            if (!write_blob(params->pPrivateRuntimeData, source.runtime_private_data) ||
                !write_blob(params->pResourcePrivateDriverData, source.resource_private_data))
            {
                return STATUS_ACCESS_VIOLATION;
            }

            const auto resource = dxgk.create_resource();
            dxgk.record_resource_private_data(resource, source.runtime_private_data, source.resource_private_data,
                                              source.nt_security_sharing);

            uint64_t private_offset = 0;
            for (size_t index = 0; index < source.allocations.size(); ++index)
            {
                const auto& original = source.allocations[index];
                const auto allocation = dxgk.open_shared_allocation(original.handle, params->hDevice, resource);
                if (allocation == 0)
                {
                    dxgk.destroy_resource_allocations(c.win_emu.memory, resource);
                    return STATUS_INVALID_HANDLE;
                }
                dxgk.record_allocation_private_data(allocation, original.private_data);

                const auto private_address = params->pTotalPrivateDriverDataBuffer + private_offset;
                if (!write_blob(private_address, original.private_data))
                {
                    dxgk.destroy_resource_allocations(c.win_emu.memory, resource);
                    return STATUS_ACCESS_VIOLATION;
                }
                const auto* opened = dxgk.get_allocation(allocation);
                EMU_D3DDDI_OPENALLOCATIONINFO2 info{};
                info.hAllocation = allocation;
                info.pPrivateDriverData = original.private_data.empty() ? 0 : private_address;
                info.PrivateDriverDataSize = static_cast<uint32_t>(original.private_data.size());
                info.GpuVirtualAddress = opened->backing_memory;
                const emulator_object<EMU_D3DDDI_OPENALLOCATIONINFO2> output{c.emu, params->pOpenAllocationInfo2 +
                                                                                        index * sizeof(EMU_D3DDDI_OPENALLOCATIONINFO2)};
                if (!output.try_write(info))
                {
                    dxgk.destroy_resource_allocations(c.win_emu.memory, resource);
                    return STATUS_ACCESS_VIOLATION;
                }
                private_offset += original.private_data.size();
            }

            params->hResource = resource;
            params->hKeyedMutex = 0;
            params->hSyncObject = 0;
            params->TotalPrivateDriverDataBufferSize = static_cast<uint32_t>(total_driver_size);
            if (!open_resource.try_write(*params))
            {
                dxgk.destroy_resource_allocations(c.win_emu.memory, resource);
                return STATUS_ACCESS_VIOLATION;
            }
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIOpenResource(const syscall_context& c, const emulator_object<EMU_D3DKMT_OPENRESOURCE> open_resource)
        {
            if (!open_resource)
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto& dxgk = c.proc.dxgk;
            auto& memory = c.win_emu.memory;

            std::vector<uint32_t> allocations;

            NTSTATUS status = STATUS_SUCCESS;
            open_resource.access([&](EMU_D3DKMT_OPENRESOURCE& params) {
                if (!c.proc.dxgk.has_device(params.hDevice))
                {
                    status = STATUS_INVALID_HANDLE;
                    return;
                }

                if (params.hGlobalShare != dxgk_state::shared_primary_handle && params.hGlobalShare <= 0x8000)
                {
                    dxgk_warn(c, "NtGdiDdDDIOpenResource: Unexpected global share 0x%X", params.hGlobalShare);
                }

                if (params.pTotalPrivateDriverDataBuffer == 0 ||
                    params.TotalPrivateDriverDataBufferSize < dxgk_state::open_resource_total_private_size)
                {
                    status = STATUS_BUFFER_TOO_SMALL;
                    return;
                }

                if (params.pResourcePrivateDriverData == 0 ||
                    params.ResourcePrivateDriverDataSize < dxgk_state::open_resource_resource_private_size)
                {
                    status = STATUS_BUFFER_TOO_SMALL;
                    return;
                }

                const auto resource = dxgk.create_resource();
                const auto backing_size = static_cast<uint64_t>(c.proc.display_width) * static_cast<uint64_t>(c.proc.display_height) * 4ull;
                if (params.pOpenAllocationInfo != 0)
                {
                    for (uint32_t index = 0; index < params.NumAllocations; ++index)
                    {
                        auto& handle = allocations.emplace_back();
                        handle = dxgk.create_allocation(memory, params.hDevice, resource, backing_size, {});
                        if (handle == 0)
                        {
                            status = STATUS_NO_MEMORY;
                            return;
                        }
                    }
                }

                params.hResource = resource;
                const auto allocation_private_data = params.pTotalPrivateDriverDataBuffer;

                if (allocation_private_data != 0 &&
                    write_warp_open_resource_allocation_private_data(c, allocation_private_data, params.TotalPrivateDriverDataBufferSize))
                {
                    params.TotalPrivateDriverDataBufferSize = dxgk_state::open_resource_total_private_size;
                }

                if (params.pResourcePrivateDriverData != 0)
                {
                    write_warp_open_resource_resource_private_data(c, params.pResourcePrivateDriverData,
                                                                   params.ResourcePrivateDriverDataSize, allocation_private_data);
                }

                if (params.NumAllocations > 0 && params.pOpenAllocationInfo != 0)
                {
                    constexpr size_t info_size = sizeof(EMU_D3DDDI_OPENALLOCATIONINFO2);

                    for (UINT32 allocation_index = 0; allocation_index < params.NumAllocations; ++allocation_index)
                    {
                        const emulator_pointer info_ptr = params.pOpenAllocationInfo + (allocation_index * info_size);
                        const emulator_object<EMU_D3DDDI_OPENALLOCATIONINFO2> allocation_info{c.emu, info_ptr};

                        allocation_info.access([&](EMU_D3DDDI_OPENALLOCATIONINFO2& alloc_info) {
                            alloc_info.hAllocation = allocations[allocation_index];
                            alloc_info.pPrivateDriverData = allocation_private_data;
                            alloc_info.PrivateDriverDataSize =
                                allocation_private_data != 0 ? dxgk_state::open_resource_allocation_private_size : 0;

                            const auto& allocation = *dxgk.get_allocation(alloc_info.hAllocation);
                            const auto actual_size = allocation.backing_size;
                            const auto backing_memory = allocation.backing_memory;

                            alloc_info.GpuVirtualAddress = backing_memory;
                            std::ranges::fill(alloc_info.Reserved, 0ull);

                            dxgk_info(c, "NtGdiDdDDIOpenResource: Alloc %u/%u -> Handle 0x%X Size=0x%llX Address=0x%llX",
                                      allocation_index + 1, params.NumAllocations, alloc_info.hAllocation, actual_size, backing_memory);
                        });
                    }
                }

                dxgk_info(c, "NtGdiDdDDIOpenResource: share=0x%X -> resource=0x%X allocs=%u", params.hGlobalShare, params.hResource,
                          params.NumAllocations);
            });

            if (status != STATUS_SUCCESS)
            {
                for (const auto handle : allocations)
                {
                    dxgk.destroy_allocation(memory, handle);
                }
            }

            return status;
        }

        NTSTATUS handle_NtGdiDdDDILock(const syscall_context& c, const emulator_object<EMU_D3DKMT_LOCK> lock_desc)
        {
            if (!lock_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            NTSTATUS status = STATUS_SUCCESS;

            lock_desc.access([&](EMU_D3DKMT_LOCK& lock_params) {
                if (!c.proc.dxgk.has_device(lock_params.hDevice) && lock_params.hDevice != 0)
                {
                    dxgk_warn(c, "NtGdiDdDDILock: Locking on unknown device 0x%X", lock_params.hDevice);
                }

                const auto* allocation = c.proc.dxgk.get_allocation(lock_params.hAllocation);
                if (allocation == nullptr)
                {
                    dxgk_warn(c, "NtGdiDdDDILock: Unknown allocation handle 0x%X", lock_params.hAllocation);
                    status = STATUS_INVALID_HANDLE;
                    return;
                }

                lock_params.pData = allocation->backing_memory;
                lock_params.GpuVirtualAddress = allocation->backing_memory;

                dxgk_info(c, "NtGdiDdDDILock: Handle 0x%X -> Address=0x%llX Size=0x%llX", lock_params.hAllocation,
                          allocation->backing_memory, allocation->backing_size);
            });

            return status;
        }

        NTSTATUS handle_NtGdiDdDDIGetDisplayModeList(const syscall_context& c,
                                                     const emulator_object<EMU_D3DKMT_GETDISPLAYMODELIST> display_mode_list)
        {
            if (!display_mode_list)
            {
                return STATUS_INVALID_PARAMETER;
            }

            NTSTATUS status = STATUS_SUCCESS;

            display_mode_list.access([&](EMU_D3DKMT_GETDISPLAYMODELIST& params) {
                if (!dxgk_state::has_adapter(params.hAdapter))
                {
                    dxgk_warn(c, "NtGdiDdDDIGetDisplayModeList: Unknown adapter 0x%X", params.hAdapter);
                }

                const auto capacity = params.ModeCount;
                params.ModeCount = 1;

                if (params.pModeList == 0)
                {
                    return;
                }

                if (capacity < 1)
                {
                    status = STATUS_BUFFER_TOO_SMALL;
                    return;
                }

                const emulator_object<EMU_D3DKMT_DISPLAYMODE> mode{c.emu, params.pModeList};
                mode.write({
                    .Width = c.proc.display_width,
                    .Height = c.proc.display_height,
                    .Format = 22,
                    .IntegerRefreshRate = c.proc.display_refresh_rate,
                    .RefreshRate = {.Numerator = c.proc.display_refresh_rate, .Denominator = 1},
                    .ScanLineOrdering = 1,
                    .DisplayOrientation = 1,
                    .DisplayFixedOutput = 0,
                    .Flags = {},
                });
            });

            return status;
        }

        NTSTATUS handle_NtGdiDdDDIGetSharedPrimaryHandle(const syscall_context& c,
                                                         const emulator_object<EMU_D3DKMT_GETSHAREDPRIMARYHANDLE> shared_primary)
        {
            if (!shared_primary)
            {
                return STATUS_INVALID_PARAMETER;
            }

            shared_primary.access([&](EMU_D3DKMT_GETSHAREDPRIMARYHANDLE& params) {
                if (!dxgk_state::has_adapter(params.hAdapter))
                {
                    dxgk_warn(c, "NtGdiDdDDIGetSharedPrimaryHandle: Unknown adapter 0x%X", params.hAdapter);
                }

                params.hSharedPrimary = dxgk_state::shared_primary_handle;
            });

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIConfigureSharedResource(const syscall_context& c,
                                                          const emulator_object<EMU_D3DKMT_CONFIGURE_SHARED_RESOURCE> request)
        {
            const auto params = request.try_read();
            if (!params)
            {
                return STATUS_ACCESS_VIOLATION;
            }

            if (!c.proc.dxgk.has_device(params->device) || !c.proc.dxgk.has_resource(params->resource, params->device))
            {
                return STATUS_INVALID_HANDLE;
            }

            dxgk_info(c, "NtGdiDdDDIConfigureSharedResource: Device=0x%X Resource=0x%X IsDwm=%u Process=0x%llX AllowAccess=%u",
                      params->device, params->resource, params->is_dwm, params->process, params->allow_access);

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIGetDeviceState(const syscall_context& c, const emulator_object<EMU_D3DKMT_GETDEVICESTATE> device_state)
        {
            constexpr UINT32 execution_state_type = 1;
            constexpr UINT32 active_execution_state = 1;

            if (!device_state)
            {
                return STATUS_INVALID_PARAMETER;
            }

            NTSTATUS status = STATUS_SUCCESS;
            device_state.access([&](EMU_D3DKMT_GETDEVICESTATE& params) {
                if (!c.proc.dxgk.has_device(params.hDevice))
                {
                    status = STATUS_INVALID_PARAMETER;
                    return;
                }

                if (params.StateType == execution_state_type)
                {
                    params.ExecutionState = active_execution_state;
                }
                else
                {
                    params.State = 0;
                }
            });

            return status;
        }

        NTSTATUS handle_NtGdiDdDDIMarkDeviceAsError(const syscall_context& c,
                                                    const emulator_object<EMU_D3DKMT_MARKDEVICEASERROR> mark_error)
        {
            if (!mark_error)
            {
                return STATUS_INVALID_PARAMETER;
            }

            mark_error.access([&](const EMU_D3DKMT_MARKDEVICEASERROR& params) {
                if (params.hDevice != 0 && !c.proc.dxgk.has_device(params.hDevice))
                {
                    dxgk_warn(c, "NtGdiDdDDIMarkDeviceAsError: Unexpected device 0x%X", params.hDevice);
                }

                dxgk_info(c, "NtGdiDdDDIMarkDeviceAsError: device=0x%X reason=0x%X", params.hDevice, params.Reason);
            });

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIQueryVideoMemoryInfo(const syscall_context& c,
                                                       const emulator_object<EMU_D3DKMT_QUERYVIDEOMEMORYINFO> video_memory_info)
        {
            constexpr UINT32 segment_group_local = 0;
            constexpr UINT32 segment_group_non_local = 1;

            if (!video_memory_info)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto input = video_memory_info.try_read();
            if (!input)
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (input->hProcess != 0 && !c.proc.is_current_process_handle(handle{.bits = input->hProcess}))
            {
                return STATUS_INVALID_HANDLE;
            }

            if (!dxgk_state::has_adapter(input->hAdapter) || input->PhysicalAdapterIndex != 0 ||
                (input->MemorySegmentGroup != segment_group_local && input->MemorySegmentGroup != segment_group_non_local))
            {
                return STATUS_INVALID_PARAMETER;
            }

            const bool is_discrete = input->hAdapter == dxgk_state::discrete_adapter_handle;
            const uint64_t budget = (input->MemorySegmentGroup == segment_group_local && is_discrete)
                                        ? dxgk_state::dedicated_video_memory_size
                                        : dxgk_state::shared_system_memory_size;

            auto result = *input;
            result.Budget = budget;
            result.CurrentUsage = 0;
            result.CurrentReservation = 0;
            result.AvailableForReservation = budget / 2;
            video_memory_info.write(result);

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIGetCachedHybridQueryValue(const syscall_context&, const emulator_object<uint32_t> value)
        {
            if (value)
            {
                value.write(0);
            }
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDICacheHybridQueryValue()
        {
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDINetDispQueryMiracastDisplayDeviceSupport(
            const syscall_context&, const emulator_object<EMU_D3DKMT_MIRACAST_DISPLAY_DEVICE_CAPS> display_caps)
        {
            if (!display_caps)
            {
                return STATUS_INVALID_PARAMETER;
            }

            display_caps.write({});
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIUnlock()
        {
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIDestroyAllocation2(const syscall_context& c,
                                                     const emulator_object<EMU_D3DKMT_DESTROYALLOCATION2> destroy_allocation)
        {
            return destroy_dxgk_allocations(c, destroy_allocation);
        }

        NTSTATUS handle_NtGdiDdDDIDestroyAllocation(const syscall_context& c,
                                                    const emulator_object<EMU_D3DKMT_DESTROYALLOCATION> destroy_allocation)
        {
            return destroy_dxgk_allocations(c, destroy_allocation);
        }

        NTSTATUS handle_NtGdiDdDDIDestroyContext(const syscall_context& c, const emulator_object<uint32_t> context_desc)
        {
            const auto context = context_desc ? context_desc.try_read() : std::nullopt;
            if (!context)
            {
                return STATUS_INVALID_PARAMETER;
            }

            handle internal_event{};
            if (!c.proc.dxgk.destroy_context(c.win_emu, *context, internal_event))
            {
                return STATUS_INVALID_HANDLE;
            }

            if (!internal_event.bits)
            {
                return STATUS_SUCCESS;
            }

            const auto status = handle_NtWaitForSingleObject(c, internal_event, FALSE, {c.emu.memory()});
            c.proc.events.erase(internal_event);
            return status;
        }

        NTSTATUS handle_NtGdiDdDDIDestroyDevice(const syscall_context& c, const emulator_object<uint32_t> device_desc)
        {
            const auto device = device_desc ? device_desc.try_read() : std::nullopt;
            return device && c.proc.dxgk.destroy_device(c.win_emu, *device) ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
        }

        BOOL handle_NtGdiBeginGdiRendering(const syscall_context& c, const uint32_t bitmap, BOOL /*discard*/, uint32_t /*device*/)
        {
            return is_memory_dc_bitmap(c, bitmap) ? TRUE : FALSE;
        }

        BOOL handle_NtGdiEndGdiRendering(const syscall_context& c, const uint32_t bitmap, BOOL /*discard*/, const emulator_pointer output,
                                         uint32_t /*device*/)
        {
            constexpr uint32_t result = 0;
            if (output && !write_guest_block(c, output, &result, sizeof(result)))
            {
                return FALSE;
            }

            return is_memory_dc_bitmap(c, bitmap) ? TRUE : FALSE;
        }

        NTSTATUS handle_NtGdiDdDDICreateDCFromMemory(const syscall_context& c,
                                                     const emulator_object<EMU_D3DKMT_CREATEDCFROMMEMORY> create_dc)
        {
            if (!create_dc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto params = create_dc.read();
            constexpr uint32_t d3dddifmt_a8r8g8b8 = 21;
            constexpr uint32_t d3dddifmt_x8r8g8b8 = 22;
            const auto row_bytes = static_cast<uint64_t>(params.Width) * sizeof(uint32_t);
            if (params.Width == 0 || params.Height == 0 || params.Pitch < row_bytes || params.pMemory == 0 ||
                params.Height > static_cast<uint32_t>(std::numeric_limits<LONG>::max()) ||
                (params.Format != d3dddifmt_a8r8g8b8 && params.Format != d3dddifmt_x8r8g8b8))
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (params.hDeviceDc != 0 && !c.proc.gdi_dc_states.contains(static_cast<uint32_t>(params.hDeviceDc)))
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto extent = static_cast<uint64_t>(params.Height - 1) * params.Pitch + row_bytes;
            if (!is_writable_range(c.win_emu, params.pMemory, extent))
            {
                return STATUS_INVALID_PARAMETER;
            }

            gdi_bitmap_surface* surface = nullptr;
            const auto bitmap_handle = create_gdi_bitmap_surface(c, params.Width, params.Height, 0, &surface);
            if (bitmap_handle == 0)
            {
                return STATUS_NO_MEMORY;
            }

            surface->guest_bits = params.pMemory;
            surface->guest_stride = params.Pitch;
            surface->guest_top_down = true;
            surface->is_dib_section = true;
            surface->dib_header = {.biSize = sizeof(EMU_BITMAPINFOHEADER),
                                   .biWidth = static_cast<LONG>(params.Width),
                                   .biHeight = static_cast<LONG>(params.Height),
                                   .biPlanes = 1,
                                   .biBitCount = 32,
                                   .biCompression = k_bi_rgb,
                                   .biSizeImage = 0,
                                   .biXPelsPerMeter = 0,
                                   .biYPelsPerMeter = 0,
                                   .biClrUsed = 0,
                                   .biClrImportant = 0};

            uint64_t dc_attr = 0;
            const auto dc_handle = allocate_gdi_dc(c, dc_attr);
            if (dc_handle == 0)
            {
                handle_NtGdiDeleteObjectApp(c, bitmap_handle);
                return STATUS_NO_MEMORY;
            }

            auto dc_it = c.proc.gdi_dc_states.find(dc_handle);
            if (dc_it == c.proc.gdi_dc_states.end())
            {
                handle_NtGdiDeleteObjectApp(c, dc_handle);
                handle_NtGdiDeleteObjectApp(c, bitmap_handle);
                return STATUS_NO_MEMORY;
            }

            dc_it->second.is_memory_dc = true;
            dc_it->second.selected_bitmap = bitmap_handle;

            create_dc.access([&](EMU_D3DKMT_CREATEDCFROMMEMORY& writable) {
                writable.hDc = dc_handle;
                writable.hBitmap = bitmap_handle;
            });

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIDestroyDCFromMemory(const syscall_context& c,
                                                      const emulator_object<EMU_D3DKMT_DESTROYDCFROMMEMORY> destroy_dc)
        {
            if (!destroy_dc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto params = destroy_dc.read();
            const auto dc_handle = static_cast<uint32_t>(params.hDc);
            const auto bitmap_handle = static_cast<uint32_t>(params.hBitmap);
            if (dc_handle == 0 || bitmap_handle == 0)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto dc_it = c.proc.gdi_dc_states.find(dc_handle);
            if (dc_it == c.proc.gdi_dc_states.end() || !dc_it->second.is_memory_dc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (!c.proc.gdi_bitmap_surfaces.contains(bitmap_handle))
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (handle_NtGdiDeleteObjectApp(c, dc_handle) == 0)
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (handle_NtGdiDeleteObjectApp(c, bitmap_handle) == 0)
            {
                return STATUS_INVALID_PARAMETER;
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIOpenAdapterFromLuid(const syscall_context&,
                                                      const emulator_object<EMU_D3DKMT_OPENADAPTERFROMLUID> open_adapter)
        {
            if (!open_adapter)
            {
                return STATUS_INVALID_PARAMETER;
            }

            open_adapter.access([](EMU_D3DKMT_OPENADAPTERFROMLUID& params) {
                const bool is_discrete_adapter = dxgk_state::is_discrete_adapter_luid(params.AdapterLuid);
                params.hAdapter = is_discrete_adapter ? dxgk_state::discrete_adapter_handle : dxgk_state::warp_adapter_handle;
            });

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIOpenAdapterFromHdc(const syscall_context&,
                                                     const emulator_object<EMU_D3DKMT_OPENADAPTERFROMHDC> open_adapter)
        {
            if (!open_adapter)
            {
                return STATUS_INVALID_PARAMETER;
            }

            open_adapter.access([](EMU_D3DKMT_OPENADAPTERFROMHDC& open_params) {
                open_params.hAdapter = dxgk_state::warp_adapter_handle;
                open_params.AdapterLuid = dxgk_state::warp_adapter_luid;
                open_params.VidPnSourceId = 0;
            });

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIWaitForVerticalBlankEvent()
        {
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDIWaitForSynchronizationObjectFromGpu(
            const syscall_context& c, const emulator_object<EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU> wait_desc)
        {
            if (!wait_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }
            const auto wait = wait_desc.try_read();
            if (!wait || !valid_dxgk_array<uint32_t>(wait->ObjectHandleArray, wait->ObjectCount))
            {
                return STATUS_INVALID_PARAMETER;
            }

            const emulator_object<uint32_t> handles{c.emu, wait->ObjectHandleArray};
            const auto first = handles.try_read();
            if (!first)
            {
                return STATUS_INVALID_PARAMETER;
            }
            if (*first == dxgk_state::legacy_sync_object_handle)
            {
                for (uint32_t i = 1; i < wait->ObjectCount; ++i)
                {
                    if (handles.try_read(i) != dxgk_state::legacy_sync_object_handle)
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                }
                return c.proc.dxgk.has_context(wait->hContext) ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
            }

            auto points =
                read_dxgk_fence_points(c, wait->ObjectCount, wait->ObjectHandleArray, wait->Value.MonitoredFenceValueArray, first);
            if (!points)
            {
                return STATUS_INVALID_PARAMETER;
            }
            return c.proc.dxgk.wait_from_gpu(wait->hContext, std::move(*points));
        }

        NTSTATUS handle_NtGdiDdDDIWaitForSynchronizationObjectFromCpu(
            const syscall_context& c, const emulator_object<EMU_D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU> wait_desc)
        {
            constexpr uint32_t dxgk_wait_any = 1 << 0;

            if (!wait_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto wait = wait_desc.try_read();
            if (!wait || !c.proc.dxgk.has_device(wait->hDevice) || (wait->Flags & ~dxgk_wait_any) != 0)
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto points = read_dxgk_fence_points(c, wait->ObjectCount, wait->ObjectHandleArray, wait->FenceValueArray);
            if (!points)
            {
                return STATUS_INVALID_PARAMETER;
            }

            handle internal_event{};
            const auto status = c.proc.dxgk.wait_from_cpu(c.win_emu, wait->hDevice, std::move(*points), (wait->Flags & dxgk_wait_any) != 0,
                                                          handle{.bits = wait->hAsyncEvent}, internal_event);
            if (status != STATUS_SUCCESS || !internal_event.bits)
            {
                return status;
            }

            const auto wait_status = handle_NtWaitForSingleObject(c, internal_event, FALSE, {c.emu.memory()});
            c.proc.events.erase(internal_event);
            return wait_status;
        }

        NTSTATUS handle_NtGdiDdDDISignalSynchronizationObjectFromGpu()
        {
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGdiDdDDISignalSynchronizationObjectFromGpu2(
            const syscall_context& c, const emulator_object<EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2> signal_desc)
        {
            constexpr uint32_t dxgk_signal_at_submission = 1 << 0;
            constexpr uint32_t dxgk_enqueue_cpu_event = 1 << 1;
            constexpr uint32_t dxgk_allow_fence_rewind = 1 << 2;
            constexpr uint32_t dxgk_max_signal_objects = 32;
            constexpr uint32_t dxgk_max_broadcast_contexts = 64;

            if (!signal_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            constexpr auto supported_flags = dxgk_signal_at_submission | dxgk_enqueue_cpu_event | dxgk_allow_fence_rewind;
            const auto signal = signal_desc.try_read();
            if (!signal || (signal->Flags & ~supported_flags) != 0 || signal->BroadcastContextCount > dxgk_max_broadcast_contexts ||
                (signal->BroadcastContextCount != 0 && signal->BroadcastContextArray == 0))
            {
                return STATUS_INVALID_PARAMETER;
            }

            std::array<uint32_t, dxgk_max_broadcast_contexts> contexts{};
            const auto broadcast = std::span(contexts).first(signal->BroadcastContextCount);
            if (!broadcast.empty() && !c.emu.try_read_memory(signal->BroadcastContextArray, broadcast.data(), broadcast.size_bytes()))
            {
                return STATUS_INVALID_PARAMETER;
            }

            const bool at_submission = (signal->Flags & dxgk_signal_at_submission) != 0;
            const bool allow_rewind = (signal->Flags & dxgk_allow_fence_rewind) != 0;
            if ((signal->Flags & dxgk_enqueue_cpu_event) != 0)
            {
                if (signal->ObjectCount != 0 || signal->Value.CpuEventHandle == 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                return c.proc.dxgk.signal_from_gpu(c.win_emu, broadcast, {}, handle{.bits = signal->Value.CpuEventHandle}, at_submission,
                                                   allow_rewind);
            }

            if (signal->ObjectCount > dxgk_max_signal_objects)
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto points = read_dxgk_fence_points(c, signal->ObjectCount, signal->ObjectHandleArray, signal->Value.MonitoredFenceValueArray);
            if (!points)
            {
                return STATUS_INVALID_PARAMETER;
            }

            return c.proc.dxgk.signal_from_gpu(c.win_emu, broadcast, std::move(*points), {}, at_submission, allow_rewind);
        }

        NTSTATUS handle_NtGdiDdDDISignalSynchronizationObjectFromCpu(
            const syscall_context& c, const emulator_object<EMU_D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU> signal_desc)
        {
            if (!signal_desc)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto signal = signal_desc.try_read();
            if (!signal || !c.proc.dxgk.has_device(signal->hDevice))
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto points = read_dxgk_fence_points(c, signal->ObjectCount, signal->ObjectHandleArray, signal->FenceValueArray);
            if (!points)
            {
                return STATUS_INVALID_PARAMETER;
            }

            constexpr uint32_t dxgk_allow_fence_rewind = 1 << 2;
            return c.proc.dxgk.signal_from_cpu(c.win_emu, *points, (signal->Flags & dxgk_allow_fence_rewind) != 0);
        }

        COLORREF handle_NtGdiSetPixel(const syscall_context& c, const hdc dc, const int x, const int y, const COLORREF color)
        {
            constexpr uint64_t clr_invalid = 0xFFFFFFFF;

            gdi_dc_state* dc_state = nullptr;
            gdi_bitmap_surface* surface = nullptr;
            int32_t origin_x = 0;
            int32_t origin_y = 0;
            uint32_t present_handle = 0;
            gdi::clip_region visible{};
            if (!get_dc_state_and_draw_target(c, dc, dc_state, surface, origin_x, origin_y, visible, &present_handle) || !surface)
            {
                return clr_invalid;
            }

            const auto position = device_position(c, dc, x, y);
            const auto surface_x = clamp_to_long(position.x + origin_x);
            const auto surface_y = clamp_to_long(position.y + origin_y);
            if (!get_surface_pixel(*surface, surface_x, surface_y).has_value())
            {
                return clr_invalid;
            }

            if (!visible.contains(surface_x, surface_y))
            {
                return clr_invalid;
            }

            const auto bgra = colorref_to_bgra(color);
            set_surface_pixel(*surface, surface_x, surface_y, is_memory_dc_bitmap(*surface) ? bgra & 0x00FFFFFFu : bgra);
            accumulate_drawing_bounds(c, dc, position.x, position.y, position.x + 1, position.y + 1);
            transfer_dib(c, *surface, RECT{.left = surface_x, .top = surface_y, .right = surface_x + 1, .bottom = surface_y + 1},
                         dib_transfer::store);
            present_win_surface(c, present_handle, surface);

            return bgra_to_colorref(bgra);
        }

        COLORREF handle_NtGdiGetPixel(const syscall_context& c, const hdc dc, const int x, const int y)
        {
            constexpr uint64_t clr_invalid = 0xFFFFFFFF;

            int32_t origin_x = 0;
            int32_t origin_y = 0;
            uint32_t present_handle = 0;
            gdi::clip_region visible{};
            auto* surface = resolve_dc_draw_target(c, dc, origin_x, origin_y, present_handle, visible);
            if (!surface)
            {
                return clr_invalid;
            }

            const auto position = device_position(c, dc, x, y);
            const int64_t sx = position.x + origin_x;
            const int64_t sy = position.y + origin_y;
            if (!visible.contains(sx, sy))
            {
                return clr_invalid;
            }
            const auto area = clamped_to_surface(*surface, sx, sy, sx + 1, sy + 1);
            if (area.left >= area.right || area.top >= area.bottom || !transfer_dib(c, *surface, area, dib_transfer::load))
            {
                return clr_invalid;
            }
            const auto pixel = get_surface_pixel(*surface, area.left, area.top);
            if (!pixel.has_value())
            {
                return clr_invalid;
            }

            return bgra_to_colorref(*pixel);
        }

        uint32_t handle_NtGdiGetPublicFontTableChangeCookie()
        {
            return 1;
        }

        COLORREF handle_NtGdiGetNearestColor(const syscall_context&, const hdc, const COLORREF color)
        {
            return static_cast<COLORREF>(color & 0x00FFFFFFu);
        }

        uint32_t handle_NtGdiSetBoundsRect(const syscall_context& c, const hdc dc, const emulator_pointer rect, const uint32_t flags)
        {
            (void)handle_NtGdiFlush(c);

            const auto dc_state = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
            if (dc_state == c.proc.gdi_dc_states.end())
            {
                return 0;
            }

            RECT extent{};
            if (rect != 0 &&
                (!is_readable_range(c.win_emu, rect, sizeof(extent)) || !c.win_emu.memory.try_read_memory(rect, &extent, sizeof(extent))))
            {
                return 0;
            }

            const bool window_manager = (flags & k_dcb_windowmgr) != 0;
            auto& bounds = window_manager ? dc_state->second.window_manager_bounds : dc_state->second.application_bounds;
            const auto previous_state = k_dcb_reset | (bounds_accumulated(bounds) ? k_dcb_accumulate : 0) |
                                        (bounds.enabled ? k_dcb_enable : k_dcb_disable) | (window_manager ? k_dcb_windowmgr : 0);

            if ((flags & k_dcb_reset) != 0)
            {
                reset_bounds(bounds);
            }

            if ((flags & k_dcb_accumulate) != 0 && rect != 0)
            {
                accumulate_bounds(bounds, extent.left, extent.top, extent.right, extent.bottom);
            }

            if ((flags & k_dcb_enable) != 0)
            {
                bounds.enabled = true;
            }

            if ((flags & k_dcb_disable) != 0)
            {
                bounds.enabled = false;
            }

            return previous_state;
        }

        uint32_t handle_NtGdiGetBoundsRect(const syscall_context& c, const hdc dc, const emulator_pointer rect, const uint32_t flags)
        {
            (void)handle_NtGdiFlush(c);

            const auto dc_state = c.proc.gdi_dc_states.find(static_cast<uint32_t>(dc));
            if (dc_state == c.proc.gdi_dc_states.end())
            {
                return 0;
            }

            auto& bounds = (flags & k_dcb_windowmgr) != 0 ? dc_state->second.window_manager_bounds : dc_state->second.application_bounds;
            const auto* surface = (flags & k_dcb_windowmgr) != 0 ? nullptr : memory_dc_surface(c, dc_state->second);
            const auto current = bounds_rect(bounds, surface);
            const auto accumulated = bounds_accumulated(bounds);
            const auto state = k_dcb_reset | (accumulated ? k_dcb_accumulate : 0);

            // DCB_RESET empties the rectangle even when the caller's RECT turns out to be unwritable. An empty rectangle is left
            // as it is, so a DC that was never reset still includes the origin on the next accumulation.
            if ((flags & k_dcb_reset) != 0 && accumulated)
            {
                reset_bounds(bounds);
            }

            return rect != 0 && write_guest_bytes_up_to_fault(c, rect, &current, sizeof(current)) ? state : 0;
        }

        BOOL handle_NtGdiGetAndSetDCDword(const syscall_context& c, const hdc dc, const uint32_t method, const uint32_t value,
                                          const emulator_pointer result)
        {
            constexpr uint32_t set_map_mode_method = 8;

            if (dc == 0 || result == 0 || method != set_map_mode_method)
            {
                return FALSE;
            }

            const auto dc_attr = find_mapping_dc_attr(c, dc);
            auto mapping = dc_attr ? load_dc_mapping(c, *dc_attr) : std::nullopt;
            if (!mapping)
            {
                return FALSE;
            }

            const auto previous = gdi::set_map_mode(*mapping, static_cast<int32_t>(value), display_metrics_of(c.proc));
            const auto previous_value = static_cast<uint32_t>(previous.value_or(0));
            if (!c.emu.try_write_memory(result, &previous_value, sizeof(previous_value)))
            {
                return FALSE;
            }

            return previous && !store_dc_mapping(c, *dc_attr, *mapping) ? FALSE : TRUE;
        }

        BOOL handle_NtGdiGetTransform(const syscall_context& c, const hdc dc, const uint32_t transform, const emulator_pointer result)
        {
            constexpr uint32_t world_to_page = 0x0203;
            constexpr uint32_t world_to_device = 0x0204;
            constexpr uint32_t page_to_device = 0x0304;
            constexpr uint32_t device_to_world = 0x0402;

            const auto dc_attr = find_mapping_dc_attr(c, dc);
            const auto mapping = dc_attr ? load_dc_mapping(c, *dc_attr) : std::nullopt;
            if (!mapping || !result)
            {
                return FALSE;
            }

            std::array<float, 6> matrix{1, 0, 0, 1, 0, 0};
            if (transform != world_to_page)
            {
                const bool inverse = transform == device_to_world;
                if (!inverse && transform != page_to_device && transform != world_to_device)
                {
                    return FALSE;
                }

                const auto& from = inverse ? mapping->viewport_ext : mapping->window_ext;
                const auto& to = inverse ? mapping->window_ext : mapping->viewport_ext;
                if (from.x == 0 || from.y == 0)
                {
                    return FALSE;
                }

                const auto& source = inverse ? mapping->viewport_org : mapping->window_org;
                const auto& destination = inverse ? mapping->window_org : mapping->viewport_org;
                matrix[0] = static_cast<float>(to.x) / static_cast<float>(from.x);
                matrix[3] = static_cast<float>(to.y) / static_cast<float>(from.y);
                matrix[4] = static_cast<float>(destination.x) - static_cast<float>(source.x) * matrix[0];
                matrix[5] = static_cast<float>(destination.y) - static_cast<float>(source.y) * matrix[3];
            }
            return c.emu.try_write_memory(result, matrix.data(), sizeof(matrix)) ? TRUE : FALSE;
        }

        BOOL handle_NtGdiTransformPoints(const syscall_context& c, const hdc dc, const emulator_pointer source,
                                         const emulator_pointer destination, const int32_t count, const uint32_t mode)
        {
            constexpr size_t chunk_size = 256;
            constexpr uint32_t mode_mask = 0x7FFFFFFF;
            constexpr uint32_t logical_to_device_mode = 1;
            constexpr uint32_t logical_to_device_fixed_point_mode = 2;

            const auto dc_attr = find_mapping_dc_attr(c, dc);
            auto mapping = dc_attr ? load_dc_mapping(c, *dc_attr) : std::nullopt;
            if (!mapping)
            {
                return FALSE;
            }

            const auto conversion = mode & mode_mask;
            if (conversion > logical_to_device_fixed_point_mode)
            {
                return FALSE;
            }

            if (count <= 0)
            {
                return TRUE;
            }

            const auto convert = [&](const gdi::mapping_vec& point) {
                switch (conversion)
                {
                case logical_to_device_mode:
                    return gdi::logical_to_device(*mapping, point);
                case logical_to_device_fixed_point_mode:
                    return gdi::logical_to_device_fixed_point(*mapping, point);
                default:
                    return gdi::device_to_logical(*mapping, point);
                }
            };
            if (source == 0 || destination == 0 || !convert({}))
            {
                return FALSE;
            }

            std::array<gdi::mapping_vec, chunk_size> points{};
            for (size_t done = 0; done < static_cast<size_t>(count); done += chunk_size)
            {
                const auto chunk = std::min(chunk_size, static_cast<size_t>(count) - done);
                const auto bytes = chunk * sizeof(gdi::mapping_vec);
                if (!c.win_emu.memory.try_read_memory(source + done * sizeof(gdi::mapping_vec), points.data(), bytes))
                {
                    return FALSE;
                }

                for (size_t i = 0; i < chunk; ++i)
                {
                    points[i] = *convert(points[i]);
                }

                if (!c.emu.try_write_memory(destination + done * sizeof(gdi::mapping_vec), points.data(), bytes))
                {
                    return FALSE;
                }
            }

            return store_dc_mapping(c, *dc_attr, *mapping) ? TRUE : FALSE;
        }

        BOOL handle_NtGdiScaleWindowExtEx(const syscall_context& c, const hdc dc, const int32_t x_numerator, const int32_t x_denominator,
                                          const int32_t y_numerator, const int32_t y_denominator, const emulator_pointer previous_extent)
        {
            const auto dc_attr = find_mapping_dc_attr(c, dc);
            auto mapping = dc_attr ? load_dc_mapping(c, *dc_attr) : std::nullopt;
            if (!mapping)
            {
                return FALSE;
            }

            const auto previous = mapping->window_ext;
            if (!gdi::scale_window_extent(*mapping, x_numerator, x_denominator, y_numerator, y_denominator))
            {
                return FALSE;
            }

            if (previous_extent != 0 && !c.emu.try_write_memory(previous_extent, &previous, sizeof(previous)))
            {
                return FALSE;
            }

            return store_dc_mapping(c, *dc_attr, *mapping) ? TRUE : FALSE;
        }

        BOOL handle_NtGdiScaleViewportExtEx(const syscall_context& c, const hdc dc, const int32_t x_numerator, const int32_t x_denominator,
                                            const int32_t y_numerator, const int32_t y_denominator, const emulator_pointer previous_extent)
        {
            const auto dc_attr = find_mapping_dc_attr(c, dc);
            auto mapping = dc_attr ? load_dc_mapping(c, *dc_attr) : std::nullopt;
            if (!mapping)
            {
                return FALSE;
            }

            const auto previous = mapping->viewport_ext;
            if (previous_extent != 0 && !c.emu.try_write_memory(previous_extent, &previous, sizeof(previous)))
            {
                return FALSE;
            }

            if (!gdi::scale_viewport_extent(*mapping, x_numerator, x_denominator, y_numerator, y_denominator))
            {
                return FALSE;
            }

            return store_dc_mapping(c, *dc_attr, *mapping) ? TRUE : FALSE;
        }

        uint32_t handle_NtGdiGetGlyphIndicesW(const syscall_context& c, const hdc dc, const emulator_pointer text, const int32_t char_count,
                                              const emulator_pointer glyph_indices, const uint32_t flags)
        {
            constexpr uint32_t gdi_error = 0xFFFFFFFF;
            constexpr size_t max_glyph_count = 1 << 16;
            if (dc == 0 || text == 0 || glyph_indices == 0 || char_count < 0 || static_cast<size_t>(char_count) > max_glyph_count)
            {
                return gdi_error;
            }

            const auto count = static_cast<size_t>(char_count);
            std::vector<char16_t> characters(count);
            if (!c.win_emu.memory.try_read_memory(text, characters.data(), count * sizeof(char16_t)))
            {
                return gdi_error;
            }

            // Without a resolvable font the historical behavior answers the UTF-16 units themselves.
            std::vector<uint16_t> indices(count);
            const auto logfont = logfont_for_dc(c, dc);
            std::optional<gdi_font_reference> font{};
            if (logfont)
            {
                try
                {
                    font = make_font_source(c).select(*logfont);
                }
                catch (...)
                {
                    font = std::nullopt;
                }
            }

            if (!font)
            {
                std::ranges::copy(characters, indices.begin());
            }
            else
            {
                const uint32_t missing_index = (flags & k_ggi_mark_nonexisting_glyphs) != 0 ? 0xFFFF : 0;
                for (size_t offset = 0; offset < count; ++offset)
                {
                    uint32_t index = 0;
                    try
                    {
                        index = c.proc.gdi_font_resources.glyph_index(*font, characters[offset]);
                    }
                    catch (...)
                    {
                        index = 0;
                    }

                    indices[offset] = static_cast<uint16_t>(index != 0 ? index : missing_index);
                }
            }

            if (!write_guest_bytes_up_to_fault(c, glyph_indices, indices.data(), indices.size() * sizeof(uint16_t)))
            {
                return gdi_error;
            }

            return static_cast<uint32_t>(count);
        }

        BOOL handle_NtGdiPolyPolyDraw()
        {
            return TRUE;
        }
    }

    std::vector<RECT> gdi::union_regions(const std::span<const RECT> first, const std::span<const RECT> second)
    {
        return syscalls::combine_regions(first, second, RGN_OR);
    }

    void gdi::resize_window_surface(windows_emulator& emu, const window& root, gdi_bitmap_surface& surface)
    {
        auto& vcpu = emu.vcpu(0);
        const syscall_context context{.win_emu = emu, .emu = vcpu.cpu, .vcpu = vcpu, .proc = emu.process};
        syscalls::resize_window_surface(context, root, surface);
    }

} // namespace sogen
