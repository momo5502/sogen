#include "std_include.hpp"

#include <platform/win_pe_resources.hpp>

namespace sogen::test
{
    namespace
    {
        template <typename T>
        std::vector<std::byte> make_resource_image()
        {
            std::vector<std::byte> image(0x400);
            const utils::safe_buffer_accessor<std::byte> file{std::span{image}};
            PEDosHeader_t dos{};
            dos.e_magic = PEDosHeader_t::k_Magic;
            dos.e_lfanew = 0x80;
            file.as<PEDosHeader_t>(0).set(dos);

            PENTHeaders_t<T> nt{};
            nt.Signature = PENTHeaders_t<T>::k_Signature;
            nt.FileHeader.NumberOfSections = 1;
            nt.FileHeader.SizeOfOptionalHeader = sizeof(nt.OptionalHeader);
            nt.OptionalHeader.Magic = PEOptionalHeader_t<T>::k_Magic;
            nt.OptionalHeader.SizeOfHeaders = 0x200;
            nt.OptionalHeader.NumberOfRvaAndSizes = 16;
            nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_RESOURCE] = {0x3040, 0x100};
            file.as<PENTHeaders_t<T>>(dos.e_lfanew).set(nt);

            IMAGE_SECTION_HEADER section{};
            section.VirtualAddress = 0x3000;
            section.Misc.VirtualSize = 0x1000;
            section.SizeOfRawData = 0x200;
            section.PointerToRawData = 0x200;
            file.as<IMAGE_SECTION_HEADER>(dos.e_lfanew + sizeof(nt)).set(section);

            constexpr uint32_t directory = 0x80000000;
            constexpr uint32_t named = 0x80000000;
            constexpr uint32_t one_id = 1u << 16;
            const auto root = 0x240u;
            file.as<std::array<uint32_t, 6>>(root).set({0, 0, 0, one_id, 24, directory | 24});
            file.as<std::array<uint32_t, 8>>(root + 24).set({0, 0, 0, one_id + 1, named | 136, directory | 56, 1, directory | 80});
            file.as<std::array<uint32_t, 6>>(root + 56).set({0, 0, 0, one_id, 1033, 104});
            file.as<std::array<uint32_t, 6>>(root + 80).set({0, 0, 0, one_id, 1033, 120});
            file.as<std::array<uint32_t, 4>>(root + 104).set({0x3100, 2, 0, 0});
            file.as<std::array<uint32_t, 4>>(root + 120).set({0x3110, 1, 0, 0});
            file.as<uint32_t>(root + 136).set(0x00410001);
            image[0x300] = std::byte{0xaa};
            image[0x310] = std::byte{0xbb};
            return image;
        }
    }

    TEST(PeResourcesTest, ResolvesDirectoryRelativeOffsetsAndImageRelativePayloads)
    {
        for (const auto& image : {make_resource_image<uint32_t>(), make_resource_image<uint64_t>()})
        {
            const winpe::resource_reader reader{image};
            const auto exact = reader.find(24u, 1u, 1033u);
            ASSERT_TRUE(exact);
            ASSERT_EQ(exact->size(), 1u);
            EXPECT_EQ(exact->front(), std::byte{0xbb});
            EXPECT_FALSE(reader.find(24u, 2u, 1033u));
            EXPECT_FALSE(reader.find(24u, 1u, 0u));

            const auto first = reader.find(24u, winpe::resource_position::first, winpe::resource_position::first_numeric);
            ASSERT_TRUE(first);
            ASSERT_EQ(first->size(), 2u);
            EXPECT_EQ(first->front(), std::byte{0xaa});
        }
    }

    TEST(PeResourcesTest, RejectsPayloadExtendingIntoVirtualPadding)
    {
        auto image = make_resource_image<uint64_t>();
        image.resize(0x500);
        const utils::safe_buffer_accessor<std::byte> file{std::span{image}};
        file.as<std::array<uint32_t, 4>>(0x240 + 120).set({0x31ff, 2, 0, 0});
        EXPECT_FALSE(winpe::resource_reader{image}.find(24u, 1u, 1033u));
    }
}
