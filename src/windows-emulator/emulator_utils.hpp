#pragma once

#include <arch_emulator.hpp>
#include <function_calling_convention.hpp>

#include "memory_manager.hpp"
#include "memory_utils.hpp"
#include "code_page.hpp"
#include "address_utils.hpp"
#include "x86_register.hpp"
#include "segment_utils.hpp"

#include <utils/time.hpp>
#include <algorithm>
#include <array>
#include <optional>
#include <type_traits>
#include <vector>

namespace sogen
{

    namespace network
    {
        struct socket_factory;
    }

    using emulator_pointer = uint64_t;

    template <typename T>
    class object_wrapper
    {
        T* obj_;

      public:
        object_wrapper(T& obj)
            : obj_(&obj)
        {
        }

        T& get() const
        {
            return *this->obj_;
        }

        operator T&() const
        {
            return this->get();
        }

        void serialize(utils::buffer_serializer&) const
        {
        }

        void deserialize(utils::buffer_deserializer&)
        {
        }
    };

    class windows_emulator;
    class module_manager;
    class file_system;
    struct process_context;

    using clock_wrapper = object_wrapper<utils::clock>;
    using guest_machine_wrapper = object_wrapper<guest_machine>;
    using memory_manager_wrapper = object_wrapper<memory_manager>;
    using module_manager_wrapper = object_wrapper<module_manager>;
    using process_context_wrapper = object_wrapper<process_context>;
    using windows_emulator_wrapper = object_wrapper<windows_emulator>;
    using socket_factory_wrapper = object_wrapper<network::socket_factory>;
    using file_system_wrapper = object_wrapper<file_system>;

    template <typename T>
    class emulator_object
    {
      public:
        using value_type = T;

        emulator_object(const guest_machine_wrapper& wrapper, const uint64_t address = 0)
            : emulator_object(wrapper.get(), address)
        {
        }

        emulator_object(memory_interface& memory, const uint64_t address = 0)
            : memory_(&memory),
              address_(address)
        {
        }

        emulator_object(emulator& emu, const void* address)
            : emulator_object(emu, reinterpret_cast<uint64_t>(address))
        {
        }

        emulator_object(utils::buffer_deserializer& buffer)
            : emulator_object(buffer.read<memory_manager_wrapper>().get())
        {
        }

        uint64_t value() const
        {
            return this->address_;
        }

        constexpr uint64_t size() const
        {
            return sizeof(T);
        }

        uint64_t end() const
        {
            return this->value() + this->size();
        }

        explicit operator bool() const
        {
            return this->address_ != 0;
        }

        std::optional<T> try_read(const size_t index = 0) const
        {
            T obj{};
            if (this->memory_->try_read_memory(this->address_ + index * this->size(), &obj, sizeof(obj)))
            {
                return obj;
            }
            return std::nullopt;
        }

        T read(const size_t index = 0) const
        {
            T obj{};
            this->memory_->read_memory(this->address_ + index * this->size(), &obj, sizeof(obj));
            return obj;
        }

        bool try_write(const T& value, const size_t index = 0) const
        {
            return this->memory_->try_write_memory(this->address_ + index * this->size(), &value, sizeof(value));
        }

        void write(const T& value, const size_t index = 0) const
        {
            this->memory_->write_memory(this->address_ + index * this->size(), &value, sizeof(value));
        }

        void write_if_valid(const T& value, const size_t index = 0) const
        {
            if (this->operator bool())
            {
                this->write(value, index);
            }
        }

        template <typename F>
        void access_safe(const F& accessor, const size_t index = 0) const
        {
            auto obj = std::make_unique<T>();
            this->access_object(accessor, *obj, index);
        }

        template <typename F>
        void access(const F& accessor, const size_t index = 0) const
        {
            if constexpr (sizeof(T) < 0x4000)
            {
                // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
                T obj{};
                this->access_object(accessor, obj, index);
            }
            else
            {
                this->access_safe(accessor, index);
            }
        }

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write(this->address_);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read(this->address_);
        }

        void set_address(const uint64_t address)
        {
            this->address_ = address;
        }

        emulator_object<T> shift(const int64_t offset) const
        {
            return emulator_object<T>(*this->memory_, this->address_ + offset);
        }

        // One field of the object at `offset`. Guest threads on other vCPUs update fields of shared structures such as
        // the PEB and TEB while a syscall runs, so a runtime access must read and write only the field it means; access()
        // would write the whole object back.
        template <typename F>
        emulator_object<F> field(const size_t offset) const
        {
            return emulator_object<F>(*this->memory_, this->address_ + offset);
        }

        memory_interface* get_memory_interface() const
        {
            return this->memory_;
        }

      private:
        memory_interface* memory_{};
        uint64_t address_{};

        template <typename F>
        void access_object(const F& accessor, T& obj, const size_t index = 0) const
        {
            this->memory_->read_memory(this->address_ + index * this->size(), &obj, sizeof(obj));

            accessor(obj);

            this->write(obj, index);
        }
    };

    class emulator_allocator
    {
      public:
        emulator_allocator(memory_interface& memory)
            : memory_(&memory)
        {
        }

        emulator_allocator(memory_interface& memory, const uint64_t address, const uint64_t size)
            : memory_(&memory),
              address_(address),
              size_(size),
              active_address_(address)
        {
        }

        uint64_t reserve(const uint64_t count, const uint64_t alignment = 1)
        {
            const auto potential_start = align_up(this->active_address_, alignment);
            const auto potential_end = potential_start + count;
            const auto total_end = this->address_ + this->size_;

            if (potential_end > total_end)
            {
                throw std::runtime_error("Out of memory");
            }

            this->active_address_ = potential_end;

            return potential_start;
        }

        template <typename T>
        emulator_object<T> reserve(const size_t count = 1)
        {
            const auto potential_start = this->reserve(sizeof(T) * count, alignof(T));
            return emulator_object<T>(*this->memory_, potential_start);
        }

        template <typename T>
        emulator_object<T> reserve_page_aligned(const size_t count = 1)
        {
            constexpr auto page_aligned_size = page_align_up(sizeof(T));
            const auto potential_start = this->reserve(page_aligned_size * count, 0x1000);
            return emulator_object<T>(*this->memory_, potential_start);
        }

        uint64_t copy_string(const std::u16string_view str)
        {
            UNICODE_STRING<EmulatorTraits<Emu64>> uc_str{};
            this->make_unicode_string(uc_str, str);
            return uc_str.Buffer;
        }

        template <typename EMU = Emu64>
        void make_unicode_string(UNICODE_STRING<EmulatorTraits<EMU>>& result, const std::u16string_view str,
                                 const std::optional<size_t> maximum_length = std::nullopt)
        {
            using string_element = std::remove_cvref_t<decltype(str)>::value_type;
            constexpr auto element_size = sizeof(string_element);
            constexpr auto required_alignment = alignof(string_element);
            const auto total_length = str.size() * element_size;
            const auto total_buffer_length = total_length + element_size;

            const auto max_length = std::max(maximum_length.value_or(total_buffer_length), total_buffer_length);

            const auto string_buffer = this->reserve(max_length, required_alignment);

            this->memory_->write_memory(string_buffer, str.data(), total_length);

            constexpr std::array<char, element_size> nullbyte{};
            this->memory_->write_memory(string_buffer + total_length, nullbyte.data(), nullbyte.size());

            result.Buffer = static_cast<EmulatorTraits<EMU>::PVOID>(string_buffer);
            result.Length = static_cast<USHORT>(total_length);
            result.MaximumLength = static_cast<USHORT>(max_length);
        }

        template <typename EMU = Emu64>
        emulator_object<UNICODE_STRING<EmulatorTraits<EMU>>> make_unicode_string(const std::u16string_view str,
                                                                                 const std::optional<size_t> maximum_length = std::nullopt)
        {
            const auto unicode_string = this->reserve<UNICODE_STRING<EmulatorTraits<Emu64>>>();

            unicode_string.access([&](UNICODE_STRING<EmulatorTraits<Emu64>>& unicode_str) { //
                this->make_unicode_string(unicode_str, str, maximum_length);
            });

            return unicode_string;
        }

        uint64_t get_base() const
        {
            return this->address_;
        }

        uint64_t get_size() const
        {
            return this->size_;
        }

        uint64_t get_next_address() const
        {
            return this->active_address_;
        }

        memory_interface& get_memory() const
        {
            return *this->memory_;
        }

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write(this->address_);
            buffer.write(this->size_);
            buffer.write(this->active_address_);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read(this->address_);
            buffer.read(this->size_);
            buffer.read(this->active_address_);
        }

        void release(memory_manager& manager)
        {
            if (this->address_ && this->size_)
            {
                manager.release_memory(this->address_, static_cast<size_t>(this->size_));
                this->address_ = 0;
                this->size_ = 0;
            }
        }

        void skip(const uint64_t bytes)
        {
            this->active_address_ += bytes;
        }

        void skip_until(const uint64_t offset)
        {
            this->active_address_ = this->address_ + offset;
        }

      private:
        memory_interface* memory_{};
        uint64_t address_{};
        uint64_t size_{};
        uint64_t active_address_{0};
    };

    template <typename Element>
    std::basic_string<Element> read_string(memory_interface& mem, const uint64_t address, const std::optional<size_t> size = {})
    {
        std::basic_string<Element> result{};

        for (size_t i = 0;; ++i)
        {
            if (size && i >= *size)
            {
                break;
            }

            Element element{};
            mem.read_memory(address + (i * sizeof(element)), &element, sizeof(element));

            if (!size && !element)
            {
                break;
            }

            result.push_back(element);
        }

        return result;
    }

    inline bool is_memory_readable(const memory_interface& memory, const uint64_t address, const uint64_t size)
    {
        std::array<std::byte, 0x1000> chunk{};
        for (uint64_t offset = 0; offset < size; offset += chunk.size())
        {
            const auto chunk_size = static_cast<size_t>(std::min<uint64_t>(chunk.size(), size - offset));
            if (!memory.try_read_memory(address + offset, chunk.data(), chunk_size))
            {
                return false;
            }
        }
        return true;
    }

    inline std::u16string read_unicode_string(const memory_interface& emu, const UNICODE_STRING<EmulatorTraits<Emu64>> ucs)
    {
        static_assert(offsetof(UNICODE_STRING<EmulatorTraits<Emu64>>, Length) == 0);
        static_assert(offsetof(UNICODE_STRING<EmulatorTraits<Emu64>>, MaximumLength) == 2);
        static_assert(offsetof(UNICODE_STRING<EmulatorTraits<Emu64>>, Buffer) == 8);
        static_assert(sizeof(UNICODE_STRING<EmulatorTraits<Emu64>>) == 16);

        std::u16string result{};
        result.resize(ucs.Length / 2);

        emu.read_memory(ucs.Buffer, result.data(), ucs.Length);

        return result;
    }

    inline std::u16string read_unicode_string(const memory_interface& emu,
                                              const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> uc_string,
                                              const size_t index = 0)
    {
        const auto ucs = uc_string.read(index);
        return read_unicode_string(emu, ucs);
    }

    inline std::u16string read_unicode_string(memory_interface& emu, const uint64_t uc_string, const size_t index = 0)
    {
        return read_unicode_string(emu, emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>>{emu, uc_string}, index);
    }

    inline void write_unicode_string(memory_interface& emu, const uint64_t guest_addr, std::u16string_view string)
    {
        const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> guest_string{emu, guest_addr};

        guest_string.access([&](UNICODE_STRING<EmulatorTraits<Emu64>>& str) {
            str.Length = static_cast<USHORT>(string.length() * sizeof(char16_t));
            str.MaximumLength = str.Length + sizeof(char16_t);
            str.MaximumLength = std::max(str.MaximumLength, str.Length);
            str.Buffer = guest_addr + sizeof(str);

            emu.write_memory(str.Buffer, string.data(), str.Length);
            if (str.MaximumLength > str.Length)
            {
                emu.write_memory(str.Buffer + str.Length, u'\0');
            }
        });
    }

    inline std::u16string read_large_string(const emulator_object<LARGE_STRING> str_obj, const code_page& ansi_code_page,
                                            const size_t index = 0)
    {
        if (!str_obj)
        {
            return {};
        }

        const auto str = str_obj.read(index);
        if (!str.bAnsi)
        {
            return read_string<char16_t>(*str_obj.get_memory_interface(), str.Buffer, str.Length / 2);
        }

        const auto ansi_string = read_string<char>(*str_obj.get_memory_interface(), str.Buffer, str.Length);
        return ansi_code_page.decode(ansi_string);
    }

    inline uint64_t get_function_argument_x64_fastcall(x86_64_cpu& emu, const size_t index,
                                                       const std::optional<uint64_t> argument_stack_pointer = std::nullopt)
    {
        switch (index)
        {
        case 0:
            return emu.reg(x86_register::rcx);
        case 1:
            return emu.reg(x86_register::rdx);
        case 2:
            return emu.reg(x86_register::r8);
        case 3:
            return emu.reg(x86_register::r9);
        default: {
            const auto stack = argument_stack_pointer ? *argument_stack_pointer : emu.read_stack_pointer();
            return emu.read_memory<uint64_t>(stack + (index + 1) * sizeof(uint64_t));
        }
        }
    }

    inline uint64_t get_function_argument_x64_syscall(x86_64_cpu& emu, const size_t index,
                                                      const std::optional<uint64_t> argument_stack_pointer = std::nullopt)
    {
        if (index == 0)
        {
            return emu.reg(x86_register::r10);
        }

        return get_function_argument_x64_fastcall(emu, index, argument_stack_pointer);
    }

    inline bool is_32bit_code_segment(x86_64_cpu& emu)
    {
        const auto cs_selector = emu.reg<uint16_t>(x86_register::cs);
        const auto bitness = segment_utils::get_segment_bitness(emu, cs_selector);
        return bitness && *bitness == segment_utils::segment_bitness::bit32;
    }

    inline uint64_t get_function_argument_x86_stack(x86_64_cpu& emu, const size_t index)
    {
        const auto esp = emu.reg<uint32_t>(x86_register::esp);
        const auto address = static_cast<uint64_t>(esp) + static_cast<uint64_t>((index + 1) * sizeof(uint32_t));
        return static_cast<uint64_t>(emu.read_memory<uint32_t>(address));
    }

    inline uint64_t get_function_argument(x86_64_cpu& emu, const function_calling_convention cc, const size_t index)
    {
        using enum function_calling_convention;

        switch (cc)
        {
        case x86_cdecl:
        case x86_stdcall:
            return get_function_argument_x86_stack(emu, index);
        case x64_syscall:
            return get_function_argument_x64_syscall(emu, index);
        case x64_fastcall:
            return get_function_argument_x64_fastcall(emu, index);
        default:
            throw std::runtime_error("Unsupported calling convention");
        }
    }

    inline uint64_t get_function_argument(x86_64_cpu& emu, const size_t index, const bool is_syscall = false)
    {
        if (is_syscall)
        {
            return get_function_argument_x64_syscall(emu, index);
        }

        if (is_32bit_code_segment(emu))
        {
            return get_function_argument_x86_stack(emu, index);
        }

        return get_function_argument_x64_fastcall(emu, index);
    }

    inline std::vector<uint64_t> get_function_arguments(x86_64_cpu& emu, const function_calling_convention cc, const size_t count)
    {
        std::vector<uint64_t> args{};
        args.reserve(count);

        for (size_t i = 0; i < count; ++i)
        {
            args.emplace_back(get_function_argument(emu, cc, i));
        }

        return args;
    }

    inline void set_function_argument_x64_fastcall(x86_64_cpu& emu, const size_t index, const uint64_t value)
    {
        switch (index)
        {
        case 0:
            emu.reg(x86_register::rcx, value);
            break;
        case 1:
            emu.reg(x86_register::rdx, value);
            break;
        case 2:
            emu.reg(x86_register::r8, value);
            break;
        case 3:
            emu.reg(x86_register::r9, value);
            break;
        default:
            emu.write_stack(index + 1, value);
            break;
        }
    }

    inline void set_function_argument_x64_syscall(x86_64_cpu& emu, const size_t index, const uint64_t value)
    {
        if (index == 0)
        {
            emu.reg(x86_register::r10, value);
            return;
        }

        set_function_argument_x64_fastcall(emu, index, value);
    }

    inline void set_function_argument_x86_stack(x86_64_cpu& emu, const size_t index, const uint64_t value)
    {
        const auto esp = emu.reg<uint32_t>(x86_register::esp);
        const auto address = static_cast<uint64_t>(esp) + static_cast<uint64_t>((index + 1) * sizeof(uint32_t));
        emu.write_memory<uint32_t>(address, static_cast<uint32_t>(value));
    }

    inline void set_function_argument(x86_64_cpu& emu, const function_calling_convention cc, const size_t index, const uint64_t value)
    {
        using enum function_calling_convention;

        switch (cc)
        {
        case x86_cdecl:
        case x86_stdcall:
            set_function_argument_x86_stack(emu, index, value);
            return;
        case x64_syscall:
            set_function_argument_x64_syscall(emu, index, value);
            return;
        case x64_fastcall:
            set_function_argument_x64_fastcall(emu, index, value);
            return;
        default:
            throw std::runtime_error("Unsupported calling convention");
        }
    }

    inline void set_function_argument(x86_64_cpu& emu, const size_t index, const uint64_t value, const bool is_syscall = false)
    {
        if (is_32bit_code_segment(emu))
        {
            set_function_argument_x86_stack(emu, index, value);
            return;
        }

        if (is_syscall)
        {
            set_function_argument_x64_syscall(emu, index, value);
            return;
        }

        set_function_argument_x64_fastcall(emu, index, value);
    }

    inline void set_function_arguments(x86_64_cpu& emu, const function_calling_convention cc, const std::span<const uint64_t> values)
    {
        for (size_t i = 0; i < values.size(); ++i)
        {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
            set_function_argument(emu, cc, i, values[i]);
        }
    }

    constexpr size_t aligned_stack_space(const size_t arg_count)
    {
        const size_t slots = (arg_count < 4) ? 4 : arg_count;
        const size_t bytes = slots * sizeof(uint64_t);
        return (bytes + 15) & ~15;
    }

} // namespace sogen
