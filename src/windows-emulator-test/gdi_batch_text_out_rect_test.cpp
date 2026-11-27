#include "std_include.hpp"

namespace sogen::syscalls
{
    uint64_t handle_NtGdiCreateRectRgn(const syscall_context& c, LONG left, LONG top, LONG right, LONG bottom);
    BOOL handle_NtGdiEqualRgn(const syscall_context& c, handle first, handle second);
    int32_t handle_NtGdiGetRandomRgn(const syscall_context& c, hdc dc, uint64_t region, LONG index);
    NTSTATUS handle_NtGdiInit(const syscall_context& c);
    uint64_t handle_NtGdiCreateCompatibleDC(const syscall_context& c, hdc dc);
    uint64_t handle_NtGdiCreateBitmap(const syscall_context& c, uint32_t width, uint32_t height, uint32_t planes, uint32_t bits_pixel,
                                      emulator_pointer bits);
    uint64_t handle_NtGdiSelectBitmap(const syscall_context& c, hdc dc, handle bitmap);
    COLORREF handle_NtGdiSetPixel(const syscall_context& c, hdc dc, int x, int y, COLORREF color);
    COLORREF handle_NtGdiGetPixel(const syscall_context& c, hdc dc, int x, int y);
    BOOL handle_NtGdiFlush(const syscall_context& c);
    BOOL handle_NtGdiPatBlt(const syscall_context& c, hdc dc, LONG x, LONG y, LONG width, LONG height, DWORD rop);
    BOOL handle_NtGdiExtTextOutW(const syscall_context& c, hdc dc, LONG x, LONG y, UINT options, emulator_pointer rect,
                                 emulator_pointer text, UINT count, emulator_pointer dx, DWORD code_page);
    BOOL handle_NtGdiBitBlt(const syscall_context& c, hdc dst_dc, int x_dst, int y_dst, int width, int height, hdc src_dc, int x_src,
                            int y_src, DWORD rop, DWORD cr_back_color, FLONG flags);
    BOOL handle_NtGdiRectangle(const syscall_context& c, hdc dc, LONG left, LONG top, LONG right, LONG bottom);
    BOOL handle_NtGdiMoveToEx(const syscall_context& c, hdc dc, LONG x, LONG y, emulator_pointer old_point_ptr);
    BOOL handle_NtGdiLineTo(const syscall_context& c, hdc dc, LONG x_end, LONG y_end);
}

namespace sogen::test
{
    namespace
    {
        constexpr int k_side = 16;
        constexpr int16_t k_text_out_rect = 3;
        constexpr int16_t k_select_clip_region = 5;
        constexpr uint32_t k_null_clip_region = 0x08000000u;
        constexpr uint32_t k_background = 0x112233;
        constexpr uint32_t k_fill = 0xAABBCC;
        constexpr UINT k_eto_opaque = 0x2;
        constexpr UINT k_eto_clipped = 0x4;

        struct batch_text_out_rect
        {
            int16_t size{sizeof(batch_text_out_rect)};
            int16_t command{k_text_out_rect};
            COLORREF background{};
            UINT options{};
            RECT rect{};
            POINTL viewport_org{};
            uint32_t background_attribute{};
        };

        static_assert(sizeof(batch_text_out_rect) == 0x28);

        struct batch_select_clip_region
        {
            int16_t size{sizeof(batch_select_clip_region)};
            int16_t command{k_select_clip_region};
            uint32_t mode{};
            RECT rect{};
        };

        static_assert(sizeof(batch_select_clip_region) == 0x18);

        COLORREF colorref_of(const uint32_t rgb)
        {
            return ((rgb & 0xFF) << 16) | (rgb & 0xFF00) | ((rgb >> 16) & 0xFF);
        }

        class GdiBatchTextOutRectTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu.setup_process_if_necessary();
                syscalls::handle_NtGdiInit(this->context());

                this->dc = static_cast<hdc>(syscalls::handle_NtGdiCreateCompatibleDC(this->context(), 0));
                const auto bitmap = syscalls::handle_NtGdiCreateBitmap(this->context(), k_side, k_side, 1, 32, 0);
                ASSERT_NE(0u, this->dc);
                ASSERT_NE(0u, bitmap);
                syscalls::handle_NtGdiSelectBitmap(this->context(), this->dc, make_handle(bitmap));
            }

            syscall_context context()
            {
                return {.win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
            }

            void fill_background()
            {
                for (int y = 0; y < k_side; ++y)
                {
                    for (int x = 0; x < k_side; ++x)
                    {
                        syscalls::handle_NtGdiSetPixel(this->context(), this->dc, x, y, colorref_of(k_background));
                    }
                }
            }

            void set_origins(const POINTL window, const POINTL viewport)
            {
                const auto table = this->emu.process.peb64.read().GdiSharedHandleTable;
                const auto index = static_cast<uint32_t>(this->dc) & 0xFFFF;
                const auto attr = this->emu.memory.read_memory<GDI_HANDLE_ENTRY64>(table + index * sizeof(GDI_HANDLE_ENTRY64)).Object;
                this->emu.memory.write_memory(attr + 0x130, std::array<int32_t, 3>{window.x, window.x, window.y});
                this->emu.memory.write_memory(attr + 0x144, viewport);
            }

            template <typename Record>
            void queue(const Record& record)
            {
                this->emu.vcpu(0).active_thread->teb64->access([&](TEB64& teb) {
                    auto& batch = teb.GdiTebBatch;
                    std::memcpy(reinterpret_cast<std::byte*>(batch.Buffer) + batch.Offset, &record, sizeof(record));
                    batch.Offset += sizeof(record);
                    batch.HDC = static_cast<uint64_t>(this->dc);
                    ++teb.GdiBatchCount;
                });
            }

            void queue_and_flush(const batch_text_out_rect& record)
            {
                this->queue(record);
                EXPECT_EQ(TRUE, syscalls::handle_NtGdiFlush(this->context()));
            }

            uint32_t pixel(const int x, const int y)
            {
                return colorref_of(syscalls::handle_NtGdiGetPixel(this->context(), this->dc, x, y));
            }

            windows_emulator emu = create_sample_emulator();
            hdc dc{};
        };
    }

    TEST_F(GdiBatchTextOutRectTest, ApiRegionTracksBatchClipWhileSystemRegionTracksBitmap)
    {
        const auto c = this->context();
        const auto output = syscalls::handle_NtGdiCreateRectRgn(c, 0, 0, 0, 0);
        const auto clip = syscalls::handle_NtGdiCreateRectRgn(c, 3, 2, 8, 7);
        const auto bitmap = syscalls::handle_NtGdiCreateRectRgn(c, 0, 0, k_side, k_side);
        EXPECT_EQ(0, syscalls::handle_NtGdiGetRandomRgn(c, this->dc, output, 3));
        this->queue(batch_select_clip_region{.mode = RGN_COPY, .rect = {.left = 3, .top = 2, .right = 8, .bottom = 7}});
        ASSERT_TRUE(syscalls::handle_NtGdiFlush(c));
        ASSERT_EQ(1, syscalls::handle_NtGdiGetRandomRgn(c, this->dc, output, 3));
        EXPECT_TRUE(syscalls::handle_NtGdiEqualRgn(c, make_handle(output), make_handle(clip)));
        ASSERT_EQ(1, syscalls::handle_NtGdiGetRandomRgn(c, this->dc, output, 4));
        EXPECT_TRUE(syscalls::handle_NtGdiEqualRgn(c, make_handle(output), make_handle(bitmap)));
    }

    TEST_F(GdiBatchTextOutRectTest, AppliesAndClearsTheClipInBatchOrder)
    {
        this->fill_background();
        this->queue(batch_select_clip_region{.mode = RGN_COPY, .rect = {.left = 3, .top = 2, .right = 8, .bottom = 7}});
        this->queue(batch_text_out_rect{
            .background = colorref_of(k_fill), .options = k_eto_opaque, .rect = {.left = 0, .top = 0, .right = k_side, .bottom = k_side}});
        this->queue(batch_select_clip_region{.mode = RGN_COPY | k_null_clip_region});
        this->queue_and_flush(batch_text_out_rect{
            .background = colorref_of(k_fill), .options = k_eto_opaque, .rect = {.left = 9, .top = 2, .right = 11, .bottom = 4}});

        EXPECT_EQ(k_fill, this->pixel(3, 2));
        EXPECT_EQ(k_fill, this->pixel(7, 6));
        EXPECT_EQ(k_background, this->pixel(2, 2));
        EXPECT_EQ(k_background, this->pixel(8, 2));
        EXPECT_EQ(k_fill, this->pixel(9, 2));
        EXPECT_EQ(k_background, this->pixel(11, 2));
    }

    TEST_F(GdiBatchTextOutRectTest, UsesWindowOriginAndTheViewportAtQueueTime)
    {
        this->fill_background();
        this->set_origins({7, 5}, {11, 12});
        this->queue_and_flush(batch_text_out_rect{
            .background = colorref_of(k_fill), .options = k_eto_opaque, .rect = {9, 9, 20, 17}, .viewport_org = {-2, -4}});
        this->set_origins({}, {});
        EXPECT_EQ(k_fill, this->pixel(0, 0));
        EXPECT_EQ(k_fill, this->pixel(10, 7));
        EXPECT_EQ(k_background, this->pixel(11, 7));
        EXPECT_EQ(k_background, this->pixel(10, 8));
    }

    TEST_F(GdiBatchTextOutRectTest, TranslatesDirectOpaqueTextAndPatternFillsOnTheSameBitmap)
    {
        this->fill_background();
        this->set_origins({4, 6}, {-5, -3});
        const auto address = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);
        this->emu.memory.write_memory(address, RECT{9, 9, 20, 17});
        ASSERT_TRUE(syscalls::handle_NtGdiExtTextOutW(this->context(), this->dc, 0, 0, k_eto_opaque, address, 0, 0, 0, 0));
        ASSERT_TRUE(syscalls::handle_NtGdiPatBlt(this->context(), this->dc, 10, 10, 2, 2, 0x00000042));
        this->set_origins({}, {});
        EXPECT_EQ(0xFFFFFFu, this->pixel(0, 0));
        EXPECT_EQ(0u, this->pixel(1, 1));
        EXPECT_EQ(0xFFFFFFu, this->pixel(3, 3));
        EXPECT_EQ(0xFFFFFFu, this->pixel(10, 7));
        EXPECT_EQ(k_background, this->pixel(11, 8));
    }

    TEST_F(GdiBatchTextOutRectTest, BlitsUseTheSameLogicalCoordinatesAsFillsOnBothDevices)
    {
        this->fill_background();
        const auto other = static_cast<hdc>(syscalls::handle_NtGdiCreateCompatibleDC(this->context(), 0));
        const auto bitmap = syscalls::handle_NtGdiCreateBitmap(this->context(), k_side, k_side, 1, 32, 0);
        ASSERT_NE(0u, bitmap);
        syscalls::handle_NtGdiSelectBitmap(this->context(), other, make_handle(bitmap));

        constexpr DWORD copy = 0x00CC0020;
        this->set_origins({5, 6}, {-3, -2});
        ASSERT_TRUE(syscalls::handle_NtGdiPatBlt(this->context(), this->dc, 9, 9, 3, 3, 0x00FF0062));
        ASSERT_TRUE(syscalls::handle_NtGdiBitBlt(this->context(), other, 0, 0, 3, 3, this->dc, 9, 9, copy, 0, 0));
        EXPECT_EQ(0xFFFFFFu, syscalls::handle_NtGdiGetPixel(this->context(), other, 0, 0));
        ASSERT_EQ(0u, syscalls::handle_NtGdiSetPixel(this->context(), other, 4, 4, 0));
        ASSERT_TRUE(syscalls::handle_NtGdiBitBlt(this->context(), this->dc, 10, 10, 1, 1, other, 4, 4, copy, 0, 0));
        EXPECT_EQ(0u, this->pixel(10, 10));
        syscalls::handle_NtGdiSetPixel(this->context(), this->dc, 11, 11, colorref_of(k_fill));
        this->set_origins({}, {});
        EXPECT_EQ(0xFFFFFFu, this->pixel(1, 1));
        EXPECT_EQ(0u, this->pixel(2, 2));
        EXPECT_EQ(k_fill, this->pixel(3, 3));
        EXPECT_EQ(k_background, this->pixel(10, 10));
    }

    TEST_F(GdiBatchTextOutRectTest, RectangleAndLineUseTheSameDeviceOrigin)
    {
        this->fill_background();
        this->set_origins({9, 7}, {1, -1});
        ASSERT_TRUE(syscalls::handle_NtGdiRectangle(this->context(), this->dc, 9, 9, 16, 16));
        ASSERT_TRUE(syscalls::handle_NtGdiMoveToEx(this->context(), this->dc, 10, 11, 0));
        ASSERT_TRUE(syscalls::handle_NtGdiLineTo(this->context(), this->dc, 13, 11));
        this->set_origins({}, {});
        EXPECT_EQ(0u, this->pixel(1, 1));
        EXPECT_EQ(0xFFFFFFu, this->pixel(2, 2));
        EXPECT_EQ(0u, this->pixel(2, 3));
        EXPECT_EQ(0u, this->pixel(4, 3));
        EXPECT_EQ(k_background, this->pixel(9, 9));
    }

    TEST_F(GdiBatchTextOutRectTest, FillsLikeTheWindowsCaptureOfOpaqueExtTextOut)
    {
        struct fill_case
        {
            std::string_view name{};
            UINT options{};
            RECT rect{};
            POINTL viewport_org{};
            RECT painted{};
        };

        const std::array<fill_case, 8> cases{{
            {.name = "opaque", .options = k_eto_opaque, .rect = {2, 3, 8, 8}, .painted = {2, 3, 8, 8}},
            {.name = "opaque and clipped", .options = k_eto_opaque | k_eto_clipped, .rect = {2, 3, 8, 8}, .painted = {2, 3, 8, 8}},
            {.name = "empty rect", .options = k_eto_opaque, .rect = {4, 4, 4, 4}, .painted = {0, 0, 0, 0}},
            {.name = "inverted rect", .options = k_eto_opaque, .rect = {8, 8, 4, 4}, .painted = {4, 4, 8, 8}},
            {.name = "inverted in x only", .options = k_eto_opaque, .rect = {8, 3, 4, 8}, .painted = {4, 3, 8, 8}},
            {.name = "inverted in y only", .options = k_eto_opaque, .rect = {3, 8, 8, 4}, .painted = {3, 4, 8, 8}},
            {.name = "past the surface", .options = k_eto_opaque, .rect = {12, 12, 24, 24}, .painted = {12, 12, 16, 16}},
            {.name = "viewport origin",
             .options = k_eto_opaque,
             .rect = {1, 1, 5, 5},
             .viewport_org = {.x = 3, .y = 2},
             .painted = {4, 3, 8, 7}},
        }};

        for (const auto& fill : cases)
        {
            SCOPED_TRACE(fill.name);
            this->fill_background();
            this->queue_and_flush(batch_text_out_rect{
                .background = colorref_of(k_fill), .options = fill.options, .rect = fill.rect, .viewport_org = fill.viewport_org});

            for (int y = 0; y < k_side; ++y)
            {
                for (int x = 0; x < k_side; ++x)
                {
                    const auto inside =
                        x >= fill.painted.left && x < fill.painted.right && y >= fill.painted.top && y < fill.painted.bottom;
                    EXPECT_EQ(inside ? k_fill : k_background, this->pixel(x, y)) << "pixel " << x << "," << y;
                }
            }
        }
    }
}
