#include "std_include.hpp"

#include <limits>

namespace sogen::syscalls
{
    NTSTATUS handle_NtGdiDdDDICreateDCFromMemory(const syscall_context& c, emulator_object<EMU_D3DKMT_CREATEDCFROMMEMORY> create_dc);
    NTSTATUS handle_NtGdiDdDDIDestroyDCFromMemory(const syscall_context& c, emulator_object<EMU_D3DKMT_DESTROYDCFROMMEMORY> destroy_dc);
    BOOL handle_NtGdiBeginGdiRendering(const syscall_context& c, uint32_t bitmap, BOOL discard, uint32_t device);
    BOOL handle_NtGdiEndGdiRendering(const syscall_context& c, uint32_t bitmap, BOOL discard, emulator_pointer output, uint32_t device);
    NTSTATUS handle_NtGdiInit(const syscall_context& c);
    uint64_t handle_NtGdiCreateCompatibleDC(const syscall_context& c, hdc dc);
    uint64_t handle_NtGdiCreateBitmap(const syscall_context& c, uint32_t width, uint32_t height, uint32_t planes, uint32_t bits_pixel,
                                      emulator_pointer bits);
    uint64_t handle_NtGdiSelectBitmap(const syscall_context& c, hdc dc, handle bitmap);
    int handle_NtGdiSetDIBitsToDeviceInternal(const syscall_context& c, hdc dc, int x_dest, int y_dest, uint32_t width, uint32_t height,
                                              int x_src, int y_src, uint32_t start_scan, uint32_t scan_lines, emulator_pointer bits,
                                              emulator_pointer info, uint32_t color_use, uint32_t max_bits, uint32_t max_info,
                                              uint32_t transform_coordinates, uint64_t color_transform);
    COLORREF handle_NtGdiSetPixel(const syscall_context& c, hdc dc, int x, int y, COLORREF color);
    COLORREF handle_NtGdiGetPixel(const syscall_context& c, hdc dc, int x, int y);
    BOOL handle_NtGdiGradientFill(const syscall_context& c, hdc dc, emulator_pointer vertices, ULONG vertex_count, emulator_pointer mesh,
                                  ULONG mesh_count, ULONG mode);
    BOOL handle_NtGdiLineTo(const syscall_context& c, hdc dc, LONG x_end, LONG y_end);
    BOOL handle_NtGdiPatBlt(const syscall_context& c, hdc dc, LONG x, LONG y, LONG width, LONG height, DWORD rop);
    BOOL handle_NtGdiPolyPatBlt(const syscall_context& c, hdc dc, DWORD rop, emulator_pointer poly, DWORD count, DWORD mode);
    BOOL handle_NtGdiExtTextOutW(const syscall_context& c, hdc dc, LONG x, LONG y, UINT options, emulator_pointer rect,
                                 emulator_pointer text, UINT count, emulator_pointer dx, DWORD code_page);
    uint64_t handle_NtGdiCreateDIBSection(const syscall_context& c, hdc dc, uint64_t section_app, uint32_t offset, emulator_pointer info,
                                          uint32_t usage, uint32_t header_size, uint32_t flags, uint64_t color_space,
                                          emulator_object<emulator_pointer> bits);
    uint32_t handle_NtGdiExtGetObjectW(const syscall_context& c, uint32_t handle_value, uint32_t size, emulator_pointer buffer);
    uint32_t handle_NtGdiGetDeviceCaps(const syscall_context& c, hdc dc, uint32_t index);
    BOOL handle_NtGdiBitBlt(const syscall_context& c, hdc dst_dc, int x_dst, int y_dst, int width, int height, hdc src_dc, int x_src,
                            int y_src, DWORD rop, DWORD cr_back_color, FLONG fl);
    int handle_NtGdiGetDIBitsInternal(const syscall_context& c, hdc dc, handle bitmap, uint32_t start_scan, uint32_t scan_lines,
                                      emulator_pointer bits, emulator_pointer info, uint32_t usage, uint32_t max_bits, uint32_t max_info);
}

namespace sogen::test
{
    namespace
    {
        constexpr int k_canvas_width = 8;
        constexpr COLORREF k_background = 0x777777;
        constexpr std::array<uint32_t, 4> k_dib_row = {0x00112233, 0x00445566, 0x00778899, 0x00AABBCC};

        COLORREF dib_pixel_as_colorref(const uint32_t pixel)
        {
            return ((pixel & 0xFF) << 16) | (pixel & 0xFF00) | ((pixel >> 16) & 0xFF);
        }

        class GdiSetDIBitsTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu.setup_process_if_necessary();
                syscalls::handle_NtGdiInit(this->context());

                this->dc = static_cast<hdc>(syscalls::handle_NtGdiCreateCompatibleDC(this->context(), 0));
                ASSERT_NE(0u, this->dc);
                const auto bitmap = syscalls::handle_NtGdiCreateBitmap(this->context(), k_canvas_width, 1, 1, 32, 0);
                ASSERT_NE(0u, bitmap);
                syscalls::handle_NtGdiSelectBitmap(this->context(), this->dc, make_handle(bitmap));
                for (int x = 0; x < k_canvas_width; ++x)
                {
                    syscalls::handle_NtGdiSetPixel(this->context(), this->dc, x, 0, k_background);
                }

                this->info = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);
                this->bits = this->info + 0x100;
                const EMU_BITMAPINFOHEADER header{
                    .biSize = sizeof(EMU_BITMAPINFOHEADER),
                    .biWidth = static_cast<LONG>(k_dib_row.size()),
                    .biHeight = 1,
                    .biPlanes = 1,
                    .biBitCount = 32,
                    .biCompression = 0,
                    .biSizeImage = 0,
                    .biXPelsPerMeter = 0,
                    .biYPelsPerMeter = 0,
                    .biClrUsed = 0,
                    .biClrImportant = 0,
                };
                this->emu.memory.write_memory(this->info, &header, sizeof(header));
                this->emu.memory.write_memory(this->bits, k_dib_row.data(), sizeof(k_dib_row));
            }

            void set_origins(const hdc target, const POINTL window, const POINTL viewport)
            {
                const auto table = this->emu.process.peb64.read().GdiSharedHandleTable;
                const auto index = static_cast<uint32_t>(target) & 0xFFFF;
                const auto attr = this->emu.memory.read_memory<GDI_HANDLE_ENTRY64>(table + index * sizeof(GDI_HANDLE_ENTRY64)).Object;
                this->emu.memory.write_memory(attr + 0x130, std::array<int32_t, 3>{window.x, window.x, window.y});
                this->emu.memory.write_memory(attr + 0x144, viewport);
            }

            syscall_context context()
            {
                return {.win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
            }

            int set_dibits(const int x_dest, const uint32_t width, const int x_src)
            {
                return syscalls::handle_NtGdiSetDIBitsToDeviceInternal(this->context(), this->dc, x_dest, 0, width, 1, x_src, 0, 0, 1,
                                                                       this->bits, this->info, 0, sizeof(k_dib_row), 0, 0, 0);
            }

            COLORREF pixel(const int x)
            {
                return syscalls::handle_NtGdiGetPixel(this->context(), this->dc, x, 0);
            }

            windows_emulator emu = create_sample_emulator();
            hdc dc{};
            emulator_pointer info{};
            emulator_pointer bits{};
        };
    }

    TEST_F(GdiSetDIBitsTest, GetDibitsLoadsOnlyRowsThatFitTheOutput)
    {
        const auto output = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);
        for (const LONG height : {3, -3})
        {
            const EMU_BITMAPINFOHEADER header{.biSize = sizeof(EMU_BITMAPINFOHEADER),
                                              .biWidth = 1024,
                                              .biHeight = height,
                                              .biPlanes = 1,
                                              .biBitCount = 32,
                                              .biCompression = 0,
                                              .biSizeImage = 0,
                                              .biXPelsPerMeter = 0,
                                              .biYPelsPerMeter = 0,
                                              .biClrUsed = 0,
                                              .biClrImportant = 0};
            this->emu.memory.write_memory(this->info, header);
            const emulator_object<emulator_pointer> bits_output{this->emu.memory, this->info + 0x200};
            const auto bitmap =
                syscalls::handle_NtGdiCreateDIBSection(this->context(), this->dc, 0, 0, this->info, 0, sizeof(header), 0, 0, bits_output);
            ASSERT_NE(0u, bitmap);
            const auto pixels = bits_output.read();
            ASSERT_TRUE(this->emu.memory.decommit_memory(pixels + 0x1000, 0x2000));
            this->emu.memory.write_memory(pixels, 0x00112233u);
            this->emu.memory.write_memory(pixels + 4092, 0x00445566u);
            EXPECT_EQ(1, syscalls::handle_NtGdiGetDIBitsInternal(this->context(), this->dc, make_handle(bitmap), 0, 3, output, this->info,
                                                                 0, 0x1000, sizeof(header)));
            EXPECT_EQ(0x00112233u, this->emu.memory.read_memory<uint32_t>(output));
            EXPECT_EQ(0x00445566u, this->emu.memory.read_memory<uint32_t>(output + 4092));
        }
    }

    TEST_F(GdiSetDIBitsTest, GetDibitsRefreshesBitsOutsideAnEarlierBlit)
    {
        for (const LONG height : {2, -2})
        {
            for (const LONG output_height : {2, -2})
            {
                const EMU_BITMAPINFOHEADER header{.biSize = sizeof(EMU_BITMAPINFOHEADER),
                                                  .biWidth = 4,
                                                  .biHeight = height,
                                                  .biPlanes = 1,
                                                  .biBitCount = 32,
                                                  .biCompression = 0,
                                                  .biSizeImage = 0,
                                                  .biXPelsPerMeter = 0,
                                                  .biYPelsPerMeter = 0,
                                                  .biClrUsed = 0,
                                                  .biClrImportant = 0};
                this->emu.memory.write_memory(this->info, header);
                const emulator_object<emulator_pointer> bits_output{this->emu.memory, this->info + 0x200};
                const auto bitmap = syscalls::handle_NtGdiCreateDIBSection(this->context(), this->dc, 0, 0, this->info, 0, sizeof(header),
                                                                           0, 0, bits_output);
                ASSERT_NE(0u, bitmap);
                const auto src_dc = static_cast<hdc>(syscalls::handle_NtGdiCreateCompatibleDC(this->context(), 0));
                ASSERT_NE(0u, src_dc);
                const auto old_bitmap = syscalls::handle_NtGdiSelectBitmap(this->context(), src_dc, make_handle(bitmap));
                const std::array<uint32_t, 8> pixels{0x00112233, 0x00445566, 0x00778899, 0x00AABBCC,
                                                     0x00010203, 0x00040506, 0x00070809, 0x000A0B0C};
                this->emu.memory.write_memory(bits_output.read(), pixels.data(), sizeof(pixels));
                ASSERT_TRUE(syscalls::handle_NtGdiBitBlt(this->context(), this->dc, 0, 0, 1, 1, src_dc, 1, 0, 0x00CC0020, 0, 0));
                syscalls::handle_NtGdiSelectBitmap(this->context(), src_dc, make_handle(old_bitmap));
                auto output_header = header;
                output_header.biHeight = output_height;
                this->emu.memory.write_memory(this->info + 0x300, output_header);
                ASSERT_EQ(2, syscalls::handle_NtGdiGetDIBitsInternal(this->context(), src_dc, make_handle(bitmap), 0, 2, this->info + 0x400,
                                                                     this->info + 0x300, 0, sizeof(pixels), sizeof(header)));
                std::array<uint32_t, 8> actual{};
                this->emu.memory.read_memory(this->info + 0x400, actual.data(), sizeof(actual));
                for (size_t y = 0; y < 2; ++y)
                {
                    const auto src_row = (height < 0) == (output_height < 0) ? y : 1 - y;
                    for (size_t x = 0; x < 4; ++x)
                    {
                        EXPECT_EQ(pixels[src_row * 4 + x], actual[y * 4 + x]) << height << "/" << output_height << ":" << x << "," << y;
                    }
                }
            }
        }
    }

    TEST_F(GdiSetDIBitsTest, ClippedDrawPreservesPaddingAndAdjacentPixelsInBottomUp24BitDib)
    {
        const EMU_BITMAPINFOHEADER header{.biSize = sizeof(EMU_BITMAPINFOHEADER),
                                          .biWidth = 3,
                                          .biHeight = 2,
                                          .biPlanes = 1,
                                          .biBitCount = 24,
                                          .biCompression = 0,
                                          .biSizeImage = 0,
                                          .biXPelsPerMeter = 0,
                                          .biYPelsPerMeter = 0,
                                          .biClrUsed = 0,
                                          .biClrImportant = 0};
        this->emu.memory.write_memory(this->info, header);
        const emulator_object<emulator_pointer> bits_output{this->emu.memory, this->info + 0x200};
        const auto bitmap =
            syscalls::handle_NtGdiCreateDIBSection(this->context(), this->dc, 0, 0, this->info, 0, sizeof(header), 0, 0, bits_output);
        ASSERT_NE(0u, bitmap);
        syscalls::handle_NtGdiSelectBitmap(this->context(), this->dc, make_handle(bitmap));
        std::array<uint8_t, 24> expected{};
        expected.fill(0x35);
        this->emu.memory.write_memory(bits_output.read(), expected.data(), expected.size());
        constexpr DWORD dst_invert = 0x00550009;
        ASSERT_TRUE(syscalls::handle_NtGdiPatBlt(this->context(), this->dc, 2, -1, 3, 2, dst_invert));
        ASSERT_TRUE(syscalls::handle_NtGdiExtTextOutW(this->context(), this->dc, 0, 0, 0, 0, 0, 0, 0, 0));
        expected[18] = expected[19] = expected[20] = 0xCA;
        std::array<uint8_t, 24> actual{};
        this->emu.memory.read_memory(bits_output.read(), actual.data(), actual.size());
        EXPECT_EQ(expected, actual);
    }

    TEST_F(GdiSetDIBitsTest, BlitTransfersOnlyTranslatedSourceAndDestinationPixels)
    {
        const auto src = static_cast<hdc>(syscalls::handle_NtGdiCreateCompatibleDC(this->context(), 0));
        ASSERT_NE(0u, src);
        const emulator_object<emulator_pointer> bits_output{this->emu.memory, this->info + 0x200};
        for (const auto target : {src, this->dc})
        {
            const auto bitmap = syscalls::handle_NtGdiCreateDIBSection(this->context(), target, 0, 0, this->info, 0,
                                                                       sizeof(EMU_BITMAPINFOHEADER), 0, 0, bits_output);
            ASSERT_NE(0u, bitmap);
            syscalls::handle_NtGdiSelectBitmap(this->context(), target, make_handle(bitmap));
            this->emu.memory.write_memory(bits_output.read(), k_dib_row);
        }
        this->set_origins(src, {5, 6}, {8, 4});
        this->set_origins(this->dc, {7, 3}, {5, 4});
        ASSERT_TRUE(syscalls::handle_NtGdiBitBlt(this->context(), this->dc, 3, -1, 1, 1, src, 0, 2, 0x00CC0020, 0, 0));
        auto expected = k_dib_row;
        expected[1] = 0xFF000000u | k_dib_row[3];
        EXPECT_EQ(expected, this->emu.memory.read_memory<decltype(expected)>(bits_output.read()));
    }

    TEST_F(GdiSetDIBitsTest, DirectDrawsUpdateGuestDibPixelsAcrossCalls)
    {
        const emulator_object<emulator_pointer> bits_output{this->emu.memory, this->info + 0x200};
        const auto bitmap = syscalls::handle_NtGdiCreateDIBSection(this->context(), this->dc, 0, 0, this->info, 0,
                                                                   sizeof(EMU_BITMAPINFOHEADER), 0, 0, bits_output);
        ASSERT_NE(0u, bitmap);
        syscalls::handle_NtGdiSelectBitmap(this->context(), this->dc, make_handle(bitmap));
        const auto pixels = bits_output.read();
        this->emu.memory.write_memory(pixels, k_dib_row.data(), sizeof(k_dib_row));

        constexpr DWORD whiteness = 0x00FF0062;
        const std::array<int32_t, 6> entry{2, 0, 1, 1, 0, 0};
        this->emu.memory.write_memory(this->bits, entry.data(), sizeof(entry));
        ASSERT_TRUE(syscalls::handle_NtGdiLineTo(this->context(), this->dc, 1, 0));
        ASSERT_TRUE(syscalls::handle_NtGdiPatBlt(this->context(), this->dc, 1, 0, 1, 1, whiteness));
        ASSERT_TRUE(syscalls::handle_NtGdiPolyPatBlt(this->context(), this->dc, whiteness, this->bits, 1, 0));

        constexpr UINT opaque = 0x2;
        this->emu.memory.write_memory(this->bits, RECT{.left = 3, .top = 0, .right = 4, .bottom = 1});
        ASSERT_TRUE(syscalls::handle_NtGdiExtTextOutW(this->context(), this->dc, 0, 0, opaque, this->bits, 0, 0, 0, 0));
        for (size_t x = 0; x < k_dib_row.size(); ++x)
        {
            const auto pixel = this->emu.memory.read_memory<uint32_t>(pixels + x * sizeof(uint32_t));
            EXPECT_EQ(x == 0 ? 0u : 0xFFFFFFu, pixel & 0xFFFFFFu) << "column " << x;
        }
    }

    TEST_F(GdiSetDIBitsTest, LineToLeavesItsUndrawnEndpointPixelInGuestMemory)
    {
        const emulator_object<emulator_pointer> bits_output{this->emu.memory, this->info + 0x200};
        const auto bitmap = syscalls::handle_NtGdiCreateDIBSection(this->context(), this->dc, 0, 0, this->info, 0,
                                                                   sizeof(EMU_BITMAPINFOHEADER), 0, 0, bits_output);
        ASSERT_NE(0u, bitmap);
        syscalls::handle_NtGdiSelectBitmap(this->context(), this->dc, make_handle(bitmap));
        const auto pixels = bits_output.read();

        constexpr uint32_t endpoint_sentinel = 0x00ABCDEF;
        const std::array<uint32_t, 4> seeded{endpoint_sentinel, endpoint_sentinel, endpoint_sentinel, endpoint_sentinel};
        this->emu.memory.write_memory(pixels, seeded.data(), sizeof(seeded));

        ASSERT_TRUE(syscalls::handle_NtGdiLineTo(this->context(), this->dc, 3, 0));

        EXPECT_EQ(0u, this->emu.memory.read_memory<uint32_t>(pixels + 0 * sizeof(uint32_t)) & 0xFFFFFFu);
        EXPECT_EQ(0u, this->emu.memory.read_memory<uint32_t>(pixels + 1 * sizeof(uint32_t)) & 0xFFFFFFu);
        EXPECT_EQ(0u, this->emu.memory.read_memory<uint32_t>(pixels + 2 * sizeof(uint32_t)) & 0xFFFFFFu);
        EXPECT_EQ(endpoint_sentinel, this->emu.memory.read_memory<uint32_t>(pixels + 3 * sizeof(uint32_t)) & 0xFFFFFFu);
    }

    TEST_F(GdiSetDIBitsTest, SourceColumnsLeftOfTheDibAreNotDrawn)
    {
        EXPECT_EQ(1, this->set_dibits(0, 6, -2));

        EXPECT_EQ(k_background, this->pixel(0));
        EXPECT_EQ(k_background, this->pixel(1));
        for (int x = 2; x < 6; ++x)
        {
            EXPECT_EQ(dib_pixel_as_colorref(k_dib_row[static_cast<size_t>(x - 2)]), this->pixel(x)) << "column " << x;
        }
        EXPECT_EQ(k_background, this->pixel(6));
        EXPECT_EQ(k_background, this->pixel(7));
    }

    TEST_F(GdiSetDIBitsTest, SourceColumnsRightOfTheDibAreNotDrawn)
    {
        EXPECT_EQ(1, this->set_dibits(0, 6, 2));

        EXPECT_EQ(dib_pixel_as_colorref(k_dib_row[2]), this->pixel(0));
        EXPECT_EQ(dib_pixel_as_colorref(k_dib_row[3]), this->pixel(1));
        for (int x = 2; x < k_canvas_width; ++x)
        {
            EXPECT_EQ(k_background, this->pixel(x)) << "column " << x;
        }
    }

    TEST_F(GdiSetDIBitsTest, DisplayDcReportsRasterDrawingCapabilities)
    {
        const auto technology = syscalls::handle_NtGdiGetDeviceCaps(this->context(), this->dc, 2);
        const auto colors = syscalls::handle_NtGdiGetDeviceCaps(this->context(), this->dc, 24);
        const auto clipping = syscalls::handle_NtGdiGetDeviceCaps(this->context(), this->dc, 36);
        const auto raster = syscalls::handle_NtGdiGetDeviceCaps(this->context(), this->dc, 38);
        const auto aspect_x = syscalls::handle_NtGdiGetDeviceCaps(this->context(), this->dc, 40);
        const auto aspect_y = syscalls::handle_NtGdiGetDeviceCaps(this->context(), this->dc, 42);
        const auto aspect_xy = syscalls::handle_NtGdiGetDeviceCaps(this->context(), this->dc, 44);

        EXPECT_EQ(1u, technology);
        EXPECT_EQ(std::numeric_limits<uint32_t>::max(), colors);
        EXPECT_EQ(1u, clipping);
        EXPECT_EQ(36u, aspect_x);
        EXPECT_EQ(36u, aspect_y);
        EXPECT_EQ(51u, aspect_xy);
        EXPECT_EQ(0x0001u, raster & 0x0001u);
        EXPECT_EQ(0x0008u, raster & 0x0008u);
        EXPECT_EQ(0x0010u, raster & 0x0010u);
        EXPECT_EQ(0x0080u, raster & 0x0080u);
        EXPECT_EQ(0x0200u, raster & 0x0200u);
        EXPECT_EQ(0x0800u, raster & 0x0800u);
        EXPECT_EQ(0x2000u, raster & 0x2000u);
    }

    TEST_F(GdiSetDIBitsTest, GradientInputLimitAccountsForBothVerticesAndMeshIndices)
    {
        constexpr ULONG count = 0x10001;
        const auto vertices = this->emu.memory.allocate_memory(0x101000, memory_permission::read_write);
        this->emu.memory.write_memory(vertices, std::array<uint32_t, 4>{0, 0, 0xff00, 0});
        this->emu.memory.write_memory(vertices + (count - 1) * 16, std::array<uint32_t, 4>{1, 1, 0xff00, 0});
        this->emu.memory.write_memory(this->bits, std::array<uint32_t, 2>{0, count - 1});
        const auto draw = [&](const ULONG points, const ULONG meshes, const ULONG mode) {
            return syscalls::handle_NtGdiGradientFill(this->context(), this->dc, vertices, points, this->bits, meshes, mode);
        };
        ASSERT_TRUE(draw(count, 1, 0));
        EXPECT_EQ(0x0000ffu, syscalls::handle_NtGdiGetPixel(this->context(), this->dc, 0, 0));
        const auto expect_error = [&](const ULONG points, const ULONG meshes, const ULONG mode, const DWORD error) {
            this->emu.vcpu(0).active_thread->teb64->access([](TEB64& teb) { teb.LastErrorValue = 0; });
            EXPECT_FALSE(draw(points, meshes, mode));
            EXPECT_EQ(error, this->emu.vcpu(0).active_thread->teb64->read().LastErrorValue);
        };
        expect_error(0x270FFF, 2, 0, 8);
        expect_error(0x270FFF, 3, 0, 87);
        expect_error(0x270FFD, 4, 2, 8);
        expect_error(0x270FFD, 5, 2, 87);
        expect_error(0x271000, 1, 0, 87);
        expect_error(0x271001, 1, 0, 87);
        expect_error(0x80000000u, 1, 0, 87);
        expect_error(2, 0x80000000u, 0, 87);
    }

    TEST_F(GdiSetDIBitsTest, GradientMeshesWriteOnlyCoveredPixelsToPitchedMemory)
    {
        const emulator_object<EMU_D3DKMT_CREATEDCFROMMEMORY> create{this->emu.memory, this->info + 0x200};
        create.write({.pMemory = this->bits,
                      .Format = 21,
                      .Width = 4,
                      .Height = 4,
                      .Pitch = 24,
                      .hDeviceDc = 0,
                      .pColorTable = 0,
                      .hDc = 0,
                      .hBitmap = 0});
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDICreateDCFromMemory(this->context(), create));
        const auto target = static_cast<hdc>(create.read().hDc);
        const auto vertices = this->info + 0x400;
        const auto mesh = this->info + 0x500;
        const std::array<uint32_t, 16> data{0, 0, 0xff00, 0, 4, 4, 0xff000000, 0, 0, 4, 0, 0xff00, 4, 0, 0xff000000, 0};
        this->emu.memory.write_memory(vertices, data.data(), sizeof(data));
        const auto draw = [&](ULONG mode, const std::array<uint32_t, 3>& indices) {
            this->emu.memory.set_memory(this->bits, 0x77, 96);
            this->emu.memory.write_memory(mesh, indices.data(), sizeof(indices));
            return syscalls::handle_NtGdiGradientFill(this->context(), target, vertices, 4, mesh, 1, mode);
        };
        const auto pixel = [&](uint32_t x, uint32_t y) { return this->emu.memory.read_memory<uint32_t>(this->bits + y * 24 + x * 4); };
        ASSERT_TRUE(draw(0, {0, 1}));
        EXPECT_EQ(0xff0000u, pixel(0, 0));
        EXPECT_EQ(0xbf3f00u, pixel(1, 2));
        EXPECT_EQ(0x3fbf00u, pixel(3, 3));
        EXPECT_EQ(0x77777777u, pixel(4, 0));
        ASSERT_TRUE(draw(1, {1, 0}));
        EXPECT_EQ(0x7f7f00u, pixel(3, 2));
        ASSERT_TRUE(draw(2, {0, 3, 2}));
        EXPECT_EQ(0x7f3f3fu, pixel(1, 1));
        EXPECT_EQ(0x3f00bfu, pixel(0, 3));
        EXPECT_EQ(0x77777777u, pixel(1, 3));
        this->set_origins(target, {4, 6}, {5, 7});
        ASSERT_TRUE(draw(2, {0, 3, 2}));
        EXPECT_EQ(0x77777777u, pixel(0, 1));
        EXPECT_EQ(0x77777777u, pixel(1, 0));
        EXPECT_EQ(0x7f3f3fu, pixel(2, 2));
        EXPECT_FALSE(draw(2, {0, 2, 9}));
        EXPECT_EQ(0x77777777u, pixel(0, 0));
    }

    TEST_F(GdiSetDIBitsTest, MemoryDcSharesPitchedRowsAcrossRenderingPasses)
    {
        const emulator_object<EMU_D3DKMT_CREATEDCFROMMEMORY> create{this->emu.memory, this->info + 0x200};
        const emulator_object<EMU_D3DKMT_DESTROYDCFROMMEMORY> destroy{this->emu.memory, this->info + 0x300};
        const auto output = this->info + 0x400;
        for (const auto format : {21u, 22u})
        {
            create.write({.pMemory = this->bits,
                          .Format = format,
                          .Width = 4,
                          .Height = 2,
                          .Pitch = 32,
                          .hDeviceDc = 0,
                          .pColorTable = 0,
                          .hDc = 0,
                          .hBitmap = 0});
            ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDICreateDCFromMemory(this->context(), create));
            const auto handles = create.read();
            const auto memory_dc = static_cast<hdc>(handles.hDc);
            const auto bitmap = static_cast<uint32_t>(handles.hBitmap);
            this->set_origins(memory_dc, {5, 3}, {6, 4});
            this->emu.memory.write_memory(this->bits, 0x7F445566u);
            this->emu.memory.write_memory(this->bits + 16, 0x12345678u);
            this->emu.memory.write_memory(this->bits + 36, 0x11223344u);
            this->emu.memory.write_memory(output, 0xFFFFFFFFu);
            EXPECT_EQ(0x102030u, syscalls::handle_NtGdiSetPixel(this->context(), memory_dc, 0, 0, 0x102030));
            constexpr DWORD whiteness = 0x00FF0062;
            ASSERT_TRUE(syscalls::handle_NtGdiPatBlt(this->context(), memory_dc, 1, 0, 1, 1, whiteness));
            EXPECT_EQ(0xFFFFFFu, this->emu.memory.read_memory<uint32_t>(this->bits + 40) & 0xFFFFFFu);
            this->emu.memory.write_memory(this->bits + 12, 0u);
            this->emu.memory.write_memory(this->info + 0x500, RECT{.left = 2, .top = -1, .right = 3, .bottom = 0});
            ASSERT_TRUE(syscalls::handle_NtGdiExtTextOutW(this->context(), memory_dc, 0, 0, 0x2, this->info + 0x500, 0, 0, 0, 0));
            EXPECT_EQ(0xFFFFFFu, this->emu.memory.read_memory<uint32_t>(this->bits + 12) & 0xFFFFFFu);
            EXPECT_EQ(0xFFFFFFu, syscalls::handle_NtGdiGetPixel(this->context(), memory_dc, 1, 0));
            EXPECT_TRUE(syscalls::handle_NtGdiEndGdiRendering(this->context(), bitmap, FALSE, output, 0));
            EXPECT_EQ(0u, this->emu.memory.read_memory<uint32_t>(output));
            EXPECT_EQ(0x00302010u, this->emu.memory.read_memory<uint32_t>(this->bits + 36));
            EXPECT_EQ(0x12345678u, this->emu.memory.read_memory<uint32_t>(this->bits + 16));
            EXPECT_EQ(0x7F445566u, this->emu.memory.read_memory<uint32_t>(this->bits));
            EXPECT_TRUE(syscalls::handle_NtGdiEndGdiRendering(this->context(), bitmap, FALSE, 0, 0));
            this->emu.memory.write_memory(this->bits + 36, 0xAABBCCDDu);
            EXPECT_TRUE(syscalls::handle_NtGdiBeginGdiRendering(this->context(), bitmap, FALSE, 0));
            EXPECT_TRUE(syscalls::handle_NtGdiBeginGdiRendering(this->context(), bitmap, TRUE, 0));
            EXPECT_EQ(0xDDCCBBu, syscalls::handle_NtGdiGetPixel(this->context(), memory_dc, 0, 0));
            EXPECT_TRUE(syscalls::handle_NtGdiEndGdiRendering(this->context(), bitmap, TRUE, 0, 0));
            EXPECT_FALSE(syscalls::handle_NtGdiEndGdiRendering(this->context(), bitmap, FALSE, 1, 0));
            ASSERT_EQ(0x68u, syscalls::handle_NtGdiExtGetObjectW(this->context(), bitmap, 0x68, output));
            EXPECT_EQ(16u, this->emu.memory.read_memory<uint32_t>(output + 12));
            EXPECT_EQ(this->bits, this->emu.memory.read_memory<uint64_t>(output + 24));
            destroy.write({.hDc = handles.hDc, .hBitmap = handles.hBitmap});
            ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIDestroyDCFromMemory(this->context(), destroy));
            EXPECT_EQ(0xAABBCCDDu, this->emu.memory.read_memory<uint32_t>(this->bits + 36));
            EXPECT_FALSE(syscalls::handle_NtGdiBeginGdiRendering(this->context(), bitmap, FALSE, 0));
        }
    }

    TEST_F(GdiSetDIBitsTest, PixelAccessDoesNotDependOnUnrelatedMemoryDcPages)
    {
        const auto pixels = this->emu.memory.allocate_memory(0x4000, memory_permission::read_write);
        const emulator_object<EMU_D3DKMT_CREATEDCFROMMEMORY> create{this->emu.memory, this->info + 0x200};
        create.write({.pMemory = pixels,
                      .Format = 21,
                      .Width = 2048,
                      .Height = 2,
                      .Pitch = 8192,
                      .hDeviceDc = 0,
                      .pColorTable = 0,
                      .hDc = 0,
                      .hBitmap = 0});
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDICreateDCFromMemory(this->context(), create));
        const auto handles = create.read();
        const auto memory_dc = static_cast<hdc>(handles.hDc);
        ASSERT_TRUE(this->emu.memory.decommit_memory(pixels, 0x3000));
        this->emu.memory.write_memory(pixels + 0x3000, 0x00112233u);
        EXPECT_EQ(0x332211u, syscalls::handle_NtGdiGetPixel(this->context(), memory_dc, 1024, 1));
        ASSERT_TRUE(syscalls::handle_NtGdiPatBlt(this->context(), memory_dc, 1024, 1, 1, 1, 0x00550009));
        EXPECT_EQ(0xEEDDCCu, this->emu.memory.read_memory<uint32_t>(pixels + 0x3000) & 0xFFFFFFu);
        const emulator_object<EMU_D3DKMT_DESTROYDCFROMMEMORY> destroy{this->emu.memory, this->info + 0x300};
        destroy.write({.hDc = handles.hDc, .hBitmap = handles.hBitmap});
        EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIDestroyDCFromMemory(this->context(), destroy));
    }

    TEST_F(GdiSetDIBitsTest, MemoryDcRejectsIncompatiblePixelLayouts)
    {
        const emulator_object<EMU_D3DKMT_CREATEDCFROMMEMORY> create{this->emu.memory, this->info + 0x200};
        for (const auto format : {32u, 33u})
        {
            create.write({.pMemory = this->bits,
                          .Format = format,
                          .Width = 4,
                          .Height = 2,
                          .Pitch = 32,
                          .hDeviceDc = 0,
                          .pColorTable = 0,
                          .hDc = 0,
                          .hBitmap = 0});
            EXPECT_EQ(STATUS_INVALID_PARAMETER, syscalls::handle_NtGdiDdDDICreateDCFromMemory(this->context(), create));
        }
        create.write({.pMemory = this->bits,
                      .Format = 21,
                      .Width = 4,
                      .Height = 2,
                      .Pitch = 12,
                      .hDeviceDc = 0,
                      .pColorTable = 0,
                      .hDc = 0,
                      .hBitmap = 0});
        EXPECT_EQ(STATUS_INVALID_PARAMETER, syscalls::handle_NtGdiDdDDICreateDCFromMemory(this->context(), create));
    }

    TEST_F(GdiSetDIBitsTest, OrdinaryBitmapCannotEnterSharedRendering)
    {
        const auto bitmap = static_cast<uint32_t>(syscalls::handle_NtGdiCreateBitmap(this->context(), 4, 4, 1, 32, 0));
        ASSERT_NE(0u, bitmap);
        const auto output = this->info + 0x200;
        this->emu.memory.write_memory(output, 1u);
        EXPECT_FALSE(syscalls::handle_NtGdiBeginGdiRendering(this->context(), bitmap, FALSE, 0));
        EXPECT_FALSE(syscalls::handle_NtGdiEndGdiRendering(this->context(), bitmap, FALSE, output, 0));
        EXPECT_EQ(0u, this->emu.memory.read_memory<uint32_t>(output));
    }

    TEST_F(GdiSetDIBitsTest, NativeGetObjectUsesTheDibSectionLayout)
    {
        constexpr uint64_t section = 0x1234567887654321;
        constexpr uint32_t section_offset = 0x200;
        constexpr uint32_t dibsection_size = 0x68;
        const auto output = this->info + 0x200;
        const auto bits_output = this->info + 0x300;

        const auto bitmap = syscalls::handle_NtGdiCreateDIBSection(this->context(), this->dc, section, section_offset, this->info, 0,
                                                                   sizeof(EMU_BITMAPINFOHEADER), 0, 0,
                                                                   emulator_object<emulator_pointer>{this->emu.memory, bits_output});
        ASSERT_NE(bitmap, 0u);
        EXPECT_FALSE(syscalls::handle_NtGdiEndGdiRendering(this->context(), static_cast<uint32_t>(bitmap), FALSE, output, 0));

        EXPECT_EQ(dibsection_size,
                  syscalls::handle_NtGdiExtGetObjectW(this->context(), static_cast<uint32_t>(bitmap), dibsection_size, output));
        EXPECT_EQ(this->emu.memory.read_memory<uint64_t>(bits_output), this->emu.memory.read_memory<uint64_t>(output + 0x18));
        EXPECT_EQ(sizeof(EMU_BITMAPINFOHEADER), this->emu.memory.read_memory<uint32_t>(output + 0x20));
        EXPECT_EQ(section, this->emu.memory.read_memory<uint64_t>(output + 0x58));
        EXPECT_EQ(section_offset, this->emu.memory.read_memory<uint32_t>(output + 0x60));

        const auto compatible_bitmap =
            syscalls::handle_NtGdiCreateBitmap(this->context(), static_cast<uint32_t>(k_dib_row.size()), 1, 1, 32, 0);
        ASSERT_NE(compatible_bitmap, 0u);
        EXPECT_EQ(0x20u,
                  syscalls::handle_NtGdiExtGetObjectW(this->context(), static_cast<uint32_t>(compatible_bitmap), dibsection_size, output));
    }
}
