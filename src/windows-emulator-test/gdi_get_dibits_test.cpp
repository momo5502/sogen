#include "std_include.hpp"

namespace sogen::syscalls
{
    uint64_t handle_NtGdiCreateCompatibleDC(const syscall_context& c, hdc dc);
    uint64_t handle_NtGdiCreateDIBitmapInternal(const syscall_context& c, hdc dc, int32_t width, int32_t height, uint32_t init,
                                                emulator_pointer bits, emulator_pointer info, uint32_t usage, uint32_t max_info,
                                                uint32_t max_bits, uint32_t flags, uint64_t color_transform);
    int handle_NtGdiGetDIBitsInternal(const syscall_context& c, hdc dc, handle bitmap, uint32_t start_scan, uint32_t scan_lines,
                                      emulator_pointer bits, emulator_pointer info, uint32_t usage, uint32_t max_bits, uint32_t max_info);
}

namespace sogen::test
{
    namespace
    {
        constexpr int32_t width = 3;
        constexpr int32_t height = 2;
        constexpr size_t stride = 12;
        constexpr uint32_t image_size = stride * height;
        constexpr uint32_t cbm_init = 4;

        constexpr std::array<uint8_t, image_size> pixels = {
            0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80, 0x90, 0, 0, 0, //
            0x11, 0x21, 0x31, 0x41, 0x51, 0x61, 0x71, 0x81, 0x91, 0, 0, 0,
        };

        class GdiGetDIBitsTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu.setup_process_if_necessary();

                this->info = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);
                this->bits = this->info + 0x100;
                this->write_header(height);
                this->emu.memory.write_memory(this->bits, pixels.data(), pixels.size());

                this->dc = static_cast<hdc>(syscalls::handle_NtGdiCreateCompatibleDC(this->context(), 0));
                this->bitmap = syscalls::handle_NtGdiCreateDIBitmapInternal(this->context(), this->dc, width, height, cbm_init, this->bits,
                                                                            this->info, 0, sizeof(EMU_BITMAPINFOHEADER), image_size, 0, 0);
                ASSERT_NE(0u, this->bitmap);
            }

            syscall_context context()
            {
                return {.win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
            }

            void write_header(const int32_t header_height)
            {
                EMU_BITMAPINFOHEADER header{};
                header.biSize = sizeof(header);
                header.biWidth = width;
                header.biHeight = header_height;
                header.biPlanes = 1;
                header.biBitCount = 24;
                this->emu.memory.write_memory(this->info, &header, sizeof(header));
            }

            std::array<uint8_t, image_size> get_bits(const int32_t header_height)
            {
                this->write_header(header_height);
                EXPECT_EQ(height,
                          syscalls::handle_NtGdiGetDIBitsInternal(this->context(), this->dc, make_handle(this->bitmap), 0, height,
                                                                  this->bits, this->info, 0, image_size, sizeof(EMU_BITMAPINFOHEADER)));

                std::array<uint8_t, image_size> result{};
                this->emu.memory.read_memory(this->bits, result.data(), result.size());
                return result;
            }

            windows_emulator emu = create_sample_emulator();
            hdc dc{};
            uint64_t bitmap{};
            emulator_pointer info{};
            emulator_pointer bits{};
        };
    }

    TEST_F(GdiGetDIBitsTest, ReturnsTheRequested24BitRows)
    {
        EXPECT_EQ(pixels, this->get_bits(height));

        const auto header = this->emu.memory.read_memory<EMU_BITMAPINFOHEADER>(this->info);
        EXPECT_EQ(24u, header.biBitCount);
        EXPECT_EQ(image_size, header.biSizeImage);
    }

    TEST_F(GdiGetDIBitsTest, NegativeHeightReturnsTopDownRows)
    {
        const auto result = this->get_bits(-height);

        EXPECT_TRUE(std::equal(pixels.begin() + stride, pixels.end(), result.begin()));
        EXPECT_TRUE(std::equal(pixels.begin(), pixels.begin() + stride, result.begin() + stride));
    }
}
