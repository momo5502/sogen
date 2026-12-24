#include "std_include.hpp"

#include <limits>

namespace sogen::syscalls
{
    NTSTATUS handle_NtGdiDdDDICreateDCFromMemory(const syscall_context& c, emulator_object<EMU_D3DKMT_CREATEDCFROMMEMORY> create_dc);
    NTSTATUS handle_NtGdiDdDDIDestroyDCFromMemory(const syscall_context& c, emulator_object<EMU_D3DKMT_DESTROYDCFROMMEMORY> destroy_dc);
    BOOL handle_NtGdiBeginGdiRendering(const syscall_context& c, uint32_t bitmap, BOOL discard, uint32_t device);
    BOOL handle_NtGdiEndGdiRendering(const syscall_context& c, uint32_t bitmap, BOOL discard, emulator_pointer output, uint32_t device);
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
    BOOL handle_NtGdiPatBlt(const syscall_context& c, hdc dc, LONG x, LONG y, LONG width, LONG height, DWORD rop);
    BOOL handle_NtGdiExtTextOutW(const syscall_context& c, hdc dc, LONG x, LONG y, UINT options, emulator_pointer rect,
                                 emulator_pointer text, UINT count, emulator_pointer dx, DWORD code_page);
    uint64_t handle_NtGdiCreateDIBSection(const syscall_context& c, hdc dc, uint64_t section_app, uint32_t offset, emulator_pointer info,
                                          uint32_t usage, uint32_t header_size, uint32_t flags, uint64_t color_space,
                                          emulator_object<emulator_pointer> bits);
    uint32_t handle_NtGdiExtGetObjectW(const syscall_context& c, uint32_t handle_value, uint32_t size, emulator_pointer buffer);
    uint32_t handle_NtGdiGetDeviceCaps(const syscall_context& c, hdc dc, uint32_t index);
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

    TEST_F(GdiSetDIBitsTest, MemoryDcSharesPitchedRowsAcrossRenderingPasses)
    {
        const emulator_object<EMU_D3DKMT_CREATEDCFROMMEMORY> create{this->emu.memory, this->info + 0x200};
        const emulator_object<EMU_D3DKMT_DESTROYDCFROMMEMORY> destroy{this->emu.memory, this->info + 0x300};
        const auto output = this->info + 0x400;
        for (const auto format : {21u, 22u})
        {
            create.write({.pMemory = this->bits, .Format = format, .Width = 4, .Height = 2, .Pitch = 32});
            ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDICreateDCFromMemory(this->context(), create));
            const auto handles = create.read();
            const auto memory_dc = static_cast<hdc>(handles.hDc);
            const auto bitmap = static_cast<uint32_t>(handles.hBitmap);
            this->emu.memory.write_memory(this->bits, 0x7F445566u);
            this->emu.memory.write_memory(this->bits + 16, 0x12345678u);
            this->emu.memory.write_memory(this->bits + 36, 0x11223344u);
            this->emu.memory.write_memory(output, 0xFFFFFFFFu);
            EXPECT_EQ(0x102030u, syscalls::handle_NtGdiSetPixel(this->context(), memory_dc, 1, 1, 0x102030));
            constexpr DWORD whiteness = 0x00FF0062;
            ASSERT_TRUE(syscalls::handle_NtGdiPatBlt(this->context(), memory_dc, 2, 1, 1, 1, whiteness));
            EXPECT_EQ(0xFFFFFFu, this->emu.memory.read_memory<uint32_t>(this->bits + 40) & 0xFFFFFFu);
            this->emu.memory.write_memory(this->bits + 12, 0u);
            this->emu.memory.write_memory(this->info + 0x500, RECT{3, 0, 4, 1});
            ASSERT_TRUE(syscalls::handle_NtGdiExtTextOutW(this->context(), memory_dc, 0, 0, 0x2, this->info + 0x500, 0, 0, 0, 0));
            EXPECT_EQ(0xFFFFFFu, this->emu.memory.read_memory<uint32_t>(this->bits + 12) & 0xFFFFFFu);
            EXPECT_EQ(0xFFFFFFu, syscalls::handle_NtGdiGetPixel(this->context(), memory_dc, 2, 1));
            EXPECT_TRUE(syscalls::handle_NtGdiEndGdiRendering(this->context(), bitmap, FALSE, output, 0));
            EXPECT_EQ(0u, this->emu.memory.read_memory<uint32_t>(output));
            EXPECT_EQ(0x00302010u, this->emu.memory.read_memory<uint32_t>(this->bits + 36));
            EXPECT_EQ(0x12345678u, this->emu.memory.read_memory<uint32_t>(this->bits + 16));
            EXPECT_EQ(0x7F445566u, this->emu.memory.read_memory<uint32_t>(this->bits));
            EXPECT_TRUE(syscalls::handle_NtGdiEndGdiRendering(this->context(), bitmap, FALSE, 0, 0));
            this->emu.memory.write_memory(this->bits + 36, 0xAABBCCDDu);
            EXPECT_TRUE(syscalls::handle_NtGdiBeginGdiRendering(this->context(), bitmap, FALSE, 0));
            EXPECT_TRUE(syscalls::handle_NtGdiBeginGdiRendering(this->context(), bitmap, TRUE, 0));
            EXPECT_EQ(0xDDCCBBu, syscalls::handle_NtGdiGetPixel(this->context(), memory_dc, 1, 1));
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
        create.write({.pMemory = pixels, .Format = 21, .Width = 2048, .Height = 2, .Pitch = 8192});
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
            create.write({.pMemory = this->bits, .Format = format, .Width = 4, .Height = 2, .Pitch = 32});
            EXPECT_EQ(STATUS_INVALID_PARAMETER, syscalls::handle_NtGdiDdDDICreateDCFromMemory(this->context(), create));
        }
        create.write({.pMemory = this->bits, .Format = 21, .Width = 4, .Height = 2, .Pitch = 12});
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
