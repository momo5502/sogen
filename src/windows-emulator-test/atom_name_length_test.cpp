#include "std_include.hpp"

#include <syscall_utils.hpp>

namespace sogen::syscalls
{
    NTSTATUS handle_NtAddAtomEx(const syscall_context& c, uint64_t atom_name, ULONG length, emulator_object<RTL_ATOM> atom, ULONG flags);
}

namespace sogen::test
{
    namespace
    {
        class AtomNameLengthTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu.setup_process_if_necessary();
                this->storage = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);

                const std::u16string name(256, u'a');
                this->emu.memory.write_memory(this->storage, name.data(), name.size() * sizeof(char16_t));
            }

            NTSTATUS add_atom(const uint64_t name, const ULONG length)
            {
                const syscall_context context{
                    .win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
                return syscalls::handle_NtAddAtomEx(context, name, length, this->atom(), 0);
            }

            emulator_object<RTL_ATOM> atom()
            {
                return {this->emu.memory, this->storage + 0x800};
            }

            windows_emulator emu = create_sample_emulator();
            uint64_t storage{};
        };
    }

    TEST_F(AtomNameLengthTest, TrailingByteOfAnOddLengthIsIgnored)
    {
        ASSERT_EQ(STATUS_SUCCESS, this->add_atom(this->storage, 5));
        EXPECT_EQ(u"aa", this->emu.process.get_atom_name(this->atom().read()).value_or(u""));
    }

    TEST_F(AtomNameLengthTest, NamesAreLimitedTo255Characters)
    {
        EXPECT_EQ(STATUS_SUCCESS, this->add_atom(this->storage, 255 * sizeof(char16_t)));
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->add_atom(this->storage, 256 * sizeof(char16_t)));
    }

    TEST_F(AtomNameLengthTest, TrailingByteOfAnOddLengthMustBeReadable)
    {
        const auto split = this->emu.memory.allocate_memory(0x2000, memory_permission::read_write);
        ASSERT_TRUE(this->emu.memory.release_memory(split + 0x1000, 0x1000));
        const auto name = split + 0x1000 - 4;
        this->emu.memory.write_memory(name, u"bb", 4);
        this->atom().write(0xCCCC);

        EXPECT_EQ(STATUS_ACCESS_VIOLATION, this->add_atom(name, 5));
        EXPECT_EQ(0xCCCC, this->atom().read());
        EXPECT_EQ(STATUS_SUCCESS, this->add_atom(name, 4));
        EXPECT_EQ(u"bb", this->emu.process.get_atom_name(this->atom().read()).value_or(u""));
    }
}
