#define UMI_EMULATOR_IMPL
#include "umi_x86_64_emulator.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#include <utils/shared_host_buffer.hpp>

#ifdef _WIN32
#include <intrin.h>
#include <Windows.h>
#else
#include <cpuid.h>
#include <x86intrin.h>
#include <utils/host_mappings.hpp>
#endif

using umi_engine = struct umi_engine_;
using umi_vcpu = struct umi_vcpu_;
using umi_stop_handle = struct umi_stop_handle_;

extern "C"
{
    struct umi_cpu_state
    {
        uint64_t gpr[16];
        uint64_t rip;
        uint64_t rflags;
        uint64_t fs_base;
        uint64_t gs_base;
        uint16_t sel[6];
    };

    struct umi_exit
    {
        uint32_t kind;
        uint32_t code;
        uint64_t pc;
        uint64_t next;
        uint64_t address;
        uint64_t detail;
    };

    umi_engine* umi_engine_create();
    void umi_engine_destroy(umi_engine*);
    int32_t umi_map(const umi_engine*, uint64_t address, uint64_t size, uint8_t permissions);
    int32_t umi_unmap(const umi_engine*, uint64_t address, uint64_t size);
    int32_t umi_map_external(const umi_engine*, uint64_t address, uint64_t size, uint8_t permissions);
    int32_t umi_protect(const umi_engine*, uint64_t address, uint64_t size, uint8_t permissions);
    int32_t umi_reserve(const umi_engine*, uint64_t address, uint64_t size);
    void umi_release(const umi_engine*, uint64_t address, uint64_t size);
    int32_t umi_reclaim(const umi_engine*, uint64_t address, uint64_t size);
    bool umi_owns(const umi_engine*, uint64_t address);
    void umi_owned_ranges(const umi_engine*, uint64_t lo, uint64_t hi, void (*f)(void*, uint64_t, uint64_t), void* user);
    bool umi_read(const umi_engine*, uint64_t address, void* data, size_t size);
    bool umi_write(const umi_engine*, uint64_t address, const void* data, size_t size);

    umi_vcpu* umi_vcpu_create(const umi_engine*);
    void umi_vcpu_destroy(umi_vcpu*);
    umi_cpu_state* umi_vcpu_state(umi_vcpu*);
    uint8_t* umi_vcpu_xsave_area(umi_vcpu*, size_t* size);
    void umi_vcpu_normalize_fip(umi_vcpu*);
    bool umi_vcpu_is_32bit(umi_vcpu*);
    void umi_vcpu_set_32bit(umi_vcpu*, bool is_32bit);
    void umi_vcpu_set_budget(umi_vcpu*, bool enabled, uint64_t count);
    void umi_vcpu_set_guest_stack(umi_vcpu*, bool enabled, uint64_t base, uint64_t limit, uint64_t deallocation);
    void umi_vcpu_set_stoppable(umi_vcpu*, bool on);
    umi_stop_handle* umi_vcpu_stop_handle(umi_vcpu*);
    void umi_stop_handle_destroy(umi_stop_handle*);
    void umi_stop(const umi_stop_handle*);
    void umi_stop_clear(const umi_stop_handle*);
    uint64_t umi_vcpu_add_exec_hook(umi_vcpu*, uint64_t start, uint64_t end);
    void umi_vcpu_remove_exec_hook(umi_vcpu*, uint64_t id);
    void umi_vcpu_set_global_exec_hook(umi_vcpu*, bool on);
    void umi_vcpu_set_block_hook(umi_vcpu*, bool on);
    void umi_vcpu_set_memory_watch(umi_vcpu*, uint32_t kind, const std::array<uint64_t, 2>* ranges, size_t count);
    void umi_vcpu_memory_events(umi_vcpu*, void (*f)(void*, uint32_t kind, uint64_t address, const uint8_t* data, size_t size), void* user);
    void umi_vcpu_set_trap(umi_vcpu*, uint32_t instruction, bool on);
    void umi_vcpu_flush(umi_vcpu*);
    void umi_vcpu_run(umi_vcpu*, umi_exit*);
}

namespace sogen::umi
{
    namespace
    {
        enum class exit_kind : uint32_t
        {
            syscall = 0,
            interrupt = 1,
            fault = 2,
            unsupported = 3,
            hook = 4,
            trap = 5,
            budget = 6,
            stopped = 7,
            segment_load = 8,
            single_step = 9,
            block = 10,
            memory = 11,
        };

        enum class unsupported_kind : uint32_t
        {
            instruction = 0,
            memory_watch = 1,
        };

        enum class memory_access_kind : uint32_t
        {
            read = 0,
            write = 1,
        };

        enum class fault_kind : uint32_t
        {
            access = 0,
            divide = 1,
            overflow = 2,
            invalid_opcode = 3,
            privileged = 4,
            general_protection = 5,
            x87 = 6,
            simd = 7,
            alignment = 8,
            other = 9,
        };

        enum class trap_kind : uint32_t
        {
            cpuid = 0,
            rdtsc = 1,
            rdtscp = 2,
        };

        constexpr int result_ok = 0;
        constexpr int result_occupied = 1;

        constexpr uint16_t selector_code32 = 0x23;
        constexpr uint16_t selector_code64 = 0x33;
        [[maybe_unused]] constexpr size_t page_size = 0x1000;
        constexpr uint64_t dr6_single_step = 1ULL << 14;

        // The guest's KUSER_SHARED_DATA address holds the host's own, which this process cannot replace. The guest reads
        // the host kernel's page instead; what sogen maps or writes in this allocation granule is dropped.
        constexpr uint64_t host_shared_start = 0x7FFE0000;
        constexpr uint64_t host_shared_end = 0x7FFF0000;
#ifdef _WIN32
        constexpr bool host_owns_shared_data = true;
#else
        constexpr bool host_owns_shared_data = false;
#endif

        void cpuid(int regs[4], const int leaf, const int subleaf)
        {
#ifdef _WIN32
            __cpuidex(regs, leaf, subleaf);
#else
            unsigned int a{}, b{}, c{}, d{};
            __cpuid_count(leaf, subleaf, a, b, c, d);
            regs[0] = static_cast<int>(a);
            regs[1] = static_cast<int>(b);
            regs[2] = static_cast<int>(c);
            regs[3] = static_cast<int>(d);
#endif
        }

        uint64_t read_xcr0()
        {
#ifdef _WIN32
            return _xgetbv(0);
#else
            uint32_t low{}, high{};
            __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
            return (static_cast<uint64_t>(high) << 32) | low;
#endif
        }

        std::string to_hex(const uint64_t value)
        {
            char buffer[17]{};
            snprintf(buffer, sizeof(buffer), "%llx", static_cast<unsigned long long>(value));
            return buffer;
        }

        uint64_t range_end(const uint64_t address, const uint64_t size)
        {
            return size > std::numeric_limits<uint64_t>::max() - address ? std::numeric_limits<uint64_t>::max() : address + size;
        }

        bool overlaps_host_shared(const uint64_t address, const uint64_t size)
        {
            return host_owns_shared_data && size != 0 && address < host_shared_end && range_end(address, size) > host_shared_start;
        }

        bool inside_host_shared(const uint64_t address, const uint64_t size)
        {
            return host_owns_shared_data && size != 0 && address >= host_shared_start && range_end(address, size) <= host_shared_end;
        }

        constexpr size_t fx_fcw = 0;
        constexpr size_t fx_fsw = 2;
        constexpr size_t fx_ftw = 4;
        constexpr size_t fx_fop = 6;
        constexpr size_t fx_fip = 8;
        constexpr size_t fx_fcs = 12;
        constexpr size_t fx_fdp = 16;
        constexpr size_t fx_fds = 20;
        constexpr size_t fx_mxcsr = 24;
        constexpr size_t fx_st = 32;
        constexpr size_t fx_xmm = 160;
        constexpr size_t xsave_header = 512;
        constexpr uint64_t component_x87 = 1;
        constexpr uint64_t component_sse = 2;
        constexpr uint64_t component_avx = 4;
        constexpr uint64_t avx_state_mask = component_sse | component_avx;

        size_t ymm_offset()
        {
            int regs[4]{};
            cpuid(regs, 0xD, 2);
            return static_cast<size_t>(regs[1]);
        }

        uint8_t to_umi_permissions(memory_permission permissions)
        {
            if ((permissions & memory_permission::guard) != memory_permission::none)
            {
                return 0;
            }

            return static_cast<uint8_t>(permissions & memory_permission::all);
        }

        struct descriptor
        {
            uint64_t base{};
            bool long_mode{};
        };

        struct hook_record
        {
            enum class kind
            {
                syscall,
                cpuid,
                rdtsc,
                rdtscp,
                invalid,
                interrupt,
                violation,
                execution,
                basic_block,
                memory_read,
                memory_write,
                ignored,
            };

            kind type{};
            uint64_t start{};
            uint64_t end{};
            std::atomic_bool deleted{};
            instruction_hook_callback instruction{};
            interrupt_hook_callback interrupt{};
            memory_violation_hook_callback violation{};
            memory_execution_hook_callback execution{};
            basic_block_hook_callback basic_block{};
            memory_access_hook_callback memory_access{};
        };

        struct memory_event
        {
            memory_access_kind kind{};
            uint64_t address{};
            size_t offset{};
            size_t size{};
        };

        struct memory_events
        {
            std::vector<memory_event> events{};
            std::vector<uint8_t> data{};
        };

        using watch_ranges = std::vector<std::array<uint64_t, 2>>;

        // On a Windows host the guest's KUSER_SHARED_DATA is the host's own page, which umi cannot report accesses to: it is
        // left out of the watched ranges.
        void add_watch_range(watch_ranges& ranges, const uint64_t start, const uint64_t end)
        {
            if (!host_owns_shared_data || end <= host_shared_start || start >= host_shared_end)
            {
                ranges.push_back({start, end});
                return;
            }

            if (start < host_shared_start)
            {
                ranges.push_back({start, host_shared_start});
            }

            if (end > host_shared_end)
            {
                ranges.push_back({host_shared_end, end});
            }
        }

        uint64_t end_of_range(const uint64_t address, const uint64_t size)
        {
            const auto length = std::max<uint64_t>(size, 1);
            return address > std::numeric_limits<uint64_t>::max() - length ? std::numeric_limits<uint64_t>::max() : address + length;
        }

        bool is_global_execution_hook(const hook_record& record)
        {
            return record.start == 0 && record.end == std::numeric_limits<uint64_t>::max();
        }

        using hook_list = std::vector<std::shared_ptr<hook_record>>;

        constexpr size_t hook_kind_count = static_cast<size_t>(hook_record::kind::ignored) + 1;

        // vCPUs retain immutable snapshots; only unobserved tables may change under the machine's hook mutex.
        struct hook_table
        {
            uint64_t generation{};
            std::map<uint64_t, std::shared_ptr<hook_record>> hooks{};
            std::array<hook_list, hook_kind_count> by_kind{};
            bool indexed{};

            void invalidate_index()
            {
                for (auto& list : this->by_kind)
                {
                    list.clear();
                }
                this->indexed = false;
            }

            void index()
            {
                if (this->indexed)
                {
                    return;
                }

                this->invalidate_index();
                for (const auto& [id, record] : this->hooks)
                {
                    this->by_kind[static_cast<size_t>(record->type)].push_back(record);
                }
                this->indexed = true;
            }
        };

        struct saved_registers
        {
            umi_cpu_state state{};
            bool is_32bit{};
            std::array<uint64_t, 8> debug{};
            uint64_t gdt_base{};
            uint32_t gdt_limit{};
            uint64_t idt_base{};
            uint32_t idt_limit{};
        };
    }

    class umi_machine;

    class umi_cpu final : public x86_64_cpu
    {
      public:
        umi_cpu(umi_machine& machine, umi_engine* engine, const size_t index)
            : machine_(machine),
              index_(index),
              vcpu_(umi_vcpu_create(engine))
        {
            if (!this->vcpu_)
            {
                throw std::runtime_error("Failed to create a umi vCPU");
            }

            this->stop_handle_ = umi_vcpu_stop_handle(this->vcpu_);
            umi_vcpu_set_stoppable(this->vcpu_, true);
            this->xsave_ = umi_vcpu_xsave_area(this->vcpu_, &this->xsave_size_);
            this->ymm_offset_ = ymm_offset();
            this->has_avx_state_ = (read_xcr0() & avx_state_mask) == avx_state_mask && this->ymm_offset_ >= xsave_header &&
                                   this->ymm_offset_ + 16 * 16 <= this->xsave_size_;
        }

        ~umi_cpu() override
        {
            umi_stop_handle_destroy(this->stop_handle_);
            umi_vcpu_destroy(this->vcpu_);
        }

        umi_cpu(const umi_cpu&) = delete;
        umi_cpu& operator=(const umi_cpu&) = delete;
        umi_cpu(umi_cpu&&) = delete;
        umi_cpu& operator=(umi_cpu&&) = delete;

        size_t index() const override
        {
            return this->index_;
        }

        memory_interface& memory() override;
        const memory_interface& memory() const override;

        bool supports_instruction_counting() const override
        {
            return true;
        }

        bool is_stop_thread_safe() const override
        {
            return true;
        }

        bool has_violation() const override
        {
            return false;
        }

        std::optional<uint64_t> read_native_timestamp_counter() override
        {
            return __rdtsc();
        }

        void start(size_t count) override;

        void stop() override
        {
            if (this->running_ && std::this_thread::get_id() == this->run_thread_)
            {
                this->stop_requested_ = true;
                return;
            }

            this->remote_stop_ = true;
            umi_stop(this->stop_handle_);
        }

        // Makes a running vCPU leave its translated code and pick up the machine's hooks before it runs guest code again.
        void refresh_hooks()
        {
            if (this->running_)
            {
                umi_stop(this->stop_handle_);
            }
        }

        size_t read_raw_register(const int reg, void* value, const size_t size) override
        {
            return this->access_register(static_cast<x86_register>(reg), value, size, false);
        }

        size_t write_raw_register(const int reg, const void* value, const size_t size) override
        {
            return this->access_register(static_cast<x86_register>(reg), const_cast<void*>(value), size, true);
        }

        std::vector<std::byte> save_registers() const override
        {
            saved_registers saved{};
            saved.state = *umi_vcpu_state(this->vcpu_);
            saved.is_32bit = umi_vcpu_is_32bit(this->vcpu_);
            saved.debug = this->debug_registers_;
            saved.gdt_base = this->gdt_base_;
            saved.gdt_limit = this->gdt_limit_;
            saved.idt_base = this->idt_base_;
            saved.idt_limit = this->idt_limit_;

            umi_vcpu_normalize_fip(this->vcpu_);
            std::vector<std::byte> data(sizeof(saved) + this->xsave_size_);
            memcpy(data.data(), &saved, sizeof(saved));
            memcpy(data.data() + sizeof(saved), this->xsave_, this->xsave_size_);
            return data;
        }

        void restore_registers(const std::vector<std::byte>& register_data) override
        {
            if (register_data.size() != sizeof(saved_registers) + this->xsave_size_)
            {
                throw std::runtime_error("Register state does not match this umi host");
            }

            saved_registers saved{};
            memcpy(&saved, register_data.data(), sizeof(saved));
            *umi_vcpu_state(this->vcpu_) = saved.state;
            umi_vcpu_set_32bit(this->vcpu_, saved.is_32bit);
            this->debug_registers_ = saved.debug;
            this->gdt_base_ = saved.gdt_base;
            this->gdt_limit_ = saved.gdt_limit;
            this->idt_base_ = saved.idt_base;
            this->idt_limit_ = saved.idt_limit;
            memcpy(this->xsave_, register_data.data() + sizeof(saved), this->xsave_size_);
        }

        bool read_descriptor_table(const int reg, descriptor_table_register& table) override
        {
            if (reg == static_cast<int>(x86_register::gdtr))
            {
                table = {.base = this->gdt_base_, .limit = this->gdt_limit_};
                return true;
            }

            if (reg == static_cast<int>(x86_register::idtr))
            {
                table = {.base = this->idt_base_, .limit = this->idt_limit_};
                return true;
            }

            return false;
        }

        void load_gdt(const pointer_type address, const uint32_t limit) override
        {
            this->gdt_base_ = address;
            this->gdt_limit_ = limit;
        }

        void set_segment_base(const x86_register base, const pointer_type value) override
        {
            auto& state = this->state();
            if (base == x86_register::fs || base == x86_register::fs_base)
            {
                state.fs_base = value;
            }
            else if (base == x86_register::gs || base == x86_register::gs_base)
            {
                state.gs_base = value;
            }
        }

        pointer_type get_segment_base(const x86_register base) override
        {
            const auto& state = this->state();
            if (base == x86_register::fs || base == x86_register::fs_base)
            {
                return state.fs_base;
            }

            if (base == x86_register::gs || base == x86_register::gs_base)
            {
                return state.gs_base;
            }

            return 0;
        }

      private:
        umi_machine& machine_;
        size_t index_{};
        umi_vcpu* vcpu_{};
        umi_stop_handle* stop_handle_{};
        uint8_t* xsave_{};
        size_t xsave_size_{};
        size_t ymm_offset_{};
        bool has_avx_state_{};

        std::array<uint64_t, 8> debug_registers_{};
        uint64_t gdt_base_{};
        uint32_t gdt_limit_{};
        uint64_t idt_base_{};
        uint32_t idt_limit_{};

        std::atomic_bool stop_requested_{};
        std::atomic_bool remote_stop_{};
        std::atomic_bool running_{};
        std::atomic<std::thread::id> run_thread_{};

        std::shared_ptr<const hook_table> hooks_{};
        std::map<const hook_record*, uint64_t> applied_execution_hooks_{};
        memory_events memory_events_{};

        struct finally_reset
        {
            std::atomic_bool& flag;

            explicit finally_reset(std::atomic_bool& f)
                : flag(f)
            {
            }

            ~finally_reset()
            {
                this->flag = false;
            }

            finally_reset(const finally_reset&) = delete;
            finally_reset& operator=(const finally_reset&) = delete;
        };

        const umi_engine* engine() const;

        // Windows checks a faulting thread's stack pointer against its TEB's stack bounds while it dispatches the
        // exception, and guest faults are taken on the guest's stack: give the host thread the bounds of the guest
        // memory around it while the guest runs.
        void publish_guest_stack()
        {
#ifdef _WIN32
            std::pair<uint64_t, uint64_t> stack{};
            const auto rsp = this->state().gpr[4];
            umi_owned_ranges(
                this->engine(), rsp, rsp + 1,
                [](void* user, const uint64_t lo, const uint64_t hi) { *static_cast<std::pair<uint64_t, uint64_t>*>(user) = {lo, hi}; },
                &stack);
            umi_vcpu_set_guest_stack(this->vcpu_, stack.second > stack.first, stack.second, stack.first, stack.first);
#endif
        }

        const hook_list& hooks_of(hook_record::kind type) const;
        void apply_hooks();

        umi_cpu_state& state() const
        {
            return *umi_vcpu_state(this->vcpu_);
        }

        void set_rip(const uint64_t rip) const
        {
            this->state().rip = rip;
        }

        std::optional<instruction_hook_continuation> run_instruction_hooks(const hook_record::kind type)
        {
            std::optional<instruction_hook_continuation> result{};
            for (const auto& record : this->hooks_of(type))
            {
                if (record->deleted)
                {
                    continue;
                }

                const auto continuation = record->instruction(*this, 0);
                if (!result || static_cast<uint8_t>(continuation) > static_cast<uint8_t>(*result))
                {
                    result = continuation;
                }
            }

            return result;
        }

        void run_interrupt_hooks(const int interrupt)
        {
            for (const auto& record : this->hooks_of(hook_record::kind::interrupt))
            {
                if (!record->deleted)
                {
                    record->interrupt(*this, interrupt);
                }
            }
        }

        // umi reports the block before it runs, with `rip` at its start: a hook that moves `rip` redirects execution.
        void run_basic_block_hooks(const umi_exit& exit)
        {
            const basic_block block{
                .address = exit.pc,
                .instruction_count = exit.code,
                .size = static_cast<size_t>(exit.detail),
            };

            for (const auto& record : this->hooks_of(hook_record::kind::basic_block))
            {
                if (!record->deleted)
                {
                    record->basic_block(*this, block);
                }
            }
        }

        void take_memory_events(memory_events& out) const
        {
            out.events.clear();
            out.data.clear();
            umi_vcpu_memory_events(
                this->vcpu_,
                [](void* user, const uint32_t kind, const uint64_t address, const uint8_t* data, const size_t size) {
                    auto& events = *static_cast<memory_events*>(user);
                    events.events.push_back({
                        .kind = static_cast<memory_access_kind>(kind),
                        .address = address,
                        .offset = events.data.size(),
                        .size = size,
                    });
                    events.data.insert(events.data.end(), data, data + size);
                },
                &out);
        }

        // umi reports an instruction's watched accesses once it completed, with `rip` still at it: a hook that moves `rip`
        // redirects execution.
        void run_memory_hooks()
        {
            auto events = std::move(this->memory_events_);
            this->take_memory_events(events);

            for (const auto& event : events.events)
            {
                const auto type = event.kind == memory_access_kind::read ? hook_record::kind::memory_read : hook_record::kind::memory_write;
                const auto* data = events.data.data() + event.offset;
                const auto end = end_of_range(event.address, event.size);
                for (const auto& record : this->hooks_of(type))
                {
                    if (!record->deleted && event.address < record->end && record->start < end)
                    {
                        record->memory_access(*this, event.address, data, event.size);
                    }
                }
            }

            this->memory_events_ = std::move(events);
        }

        [[noreturn]] static void throw_unwatchable(const umi_exit& exit)
        {
            const std::string_view reason{reinterpret_cast<const char*>(exit.address), static_cast<size_t>(exit.detail)};
            throw std::runtime_error("umi cannot report the memory accesses of the instruction at 0x" + to_hex(exit.pc) + ": " +
                                     std::string(reason));
        }

        void run_execution_hooks(const uint64_t address)
        {
            for (const auto& record : this->hooks_of(hook_record::kind::execution))
            {
                if (!record->deleted && address >= record->start && address < record->end)
                {
                    record->execution(*this, address);
                }
            }
        }

        bool handle_access_violation(const umi_exit& exit)
        {
            const auto operation = exit.detail == 1   ? memory_operation::write
                                   : exit.detail == 2 ? memory_operation::exec
                                                      : memory_operation::read;

            uint8_t probe{};
            const auto mapped = umi_read(this->engine(), exit.address, &probe, 1);
            const auto type = mapped ? memory_violation_type::protection : memory_violation_type::unmapped;

            for (const auto& record : this->hooks_of(hook_record::kind::violation))
            {
                if (!record->deleted && record->violation(*this, exit.address, 1, operation, type) != memory_violation_continuation::stop)
                {
                    return true;
                }
            }

            return false;
        }

        bool handle_exit(const umi_exit& exit)
        {
            switch (static_cast<exit_kind>(exit.kind))
            {
            case exit_kind::syscall:
                return this->handle_syscall(exit);
            case exit_kind::interrupt:
                this->set_rip(exit.pc);
                this->run_interrupt_hooks(static_cast<int>(exit.code));
                return true;
            case exit_kind::fault:
                return this->handle_fault(exit);
            case exit_kind::unsupported:
                if (static_cast<unsupported_kind>(exit.code) == unsupported_kind::memory_watch)
                {
                    throw_unwatchable(exit);
                }
                this->run_interrupt_hooks(6);
                return true;
            case exit_kind::hook:
                this->run_execution_hooks(exit.pc);
                return true;
            case exit_kind::trap:
                this->handle_trap(exit);
                return true;
            case exit_kind::budget:
            case exit_kind::stopped:
                return false;
            case exit_kind::segment_load:
                this->reload_segment_base(static_cast<int>(exit.code), static_cast<uint16_t>(exit.detail));
                return true;
            case exit_kind::single_step:
                this->debug_registers_[6] |= dr6_single_step;
                this->run_interrupt_hooks(1);
                return true;
            case exit_kind::block:
                this->run_basic_block_hooks(exit);
                return true;
            case exit_kind::memory:
                this->run_memory_hooks();
                return true;
            }

            return false;
        }

        bool handle_syscall(const umi_exit& exit)
        {
            this->set_rip(exit.pc);
            const auto continuation = this->run_instruction_hooks(hook_record::kind::syscall);
            if (continuation != instruction_hook_continuation::finalized_instruction_pointer)
            {
                this->state().rip += exit.next - exit.pc;
            }

            return true;
        }

        void handle_trap(const umi_exit& exit)
        {
            auto& state = this->state();
            const auto type = static_cast<trap_kind>(exit.code);
            const auto hook_type = type == trap_kind::cpuid   ? hook_record::kind::cpuid
                                   : type == trap_kind::rdtsc ? hook_record::kind::rdtsc
                                                              : hook_record::kind::rdtscp;

            this->set_rip(exit.pc);
            const auto continuation = this->run_instruction_hooks(hook_type);
            if (continuation == instruction_hook_continuation::finalized_instruction_pointer)
            {
                return;
            }

            if (!continuation || continuation == instruction_hook_continuation::run_instruction)
            {
                execute_natively(type, state, this->index_);
            }

            state.rip += exit.next - exit.pc;
        }

        bool handle_fault(const umi_exit& exit)
        {
            this->set_rip(exit.pc);
            switch (static_cast<fault_kind>(exit.code))
            {
            case fault_kind::access:
#ifdef _WIN32
                // Windows delivers #GP as an access violation reading the all-ones address.
                if (exit.detail == 0 && exit.address == std::numeric_limits<uint64_t>::max())
                {
                    this->run_interrupt_hooks(13);
                    return true;
                }
#endif
                return this->handle_access_violation(exit);
            case fault_kind::divide:
                this->run_interrupt_hooks(0);
                return true;
            case fault_kind::overflow:
                this->run_interrupt_hooks(4);
                return true;
            case fault_kind::invalid_opcode:
                if (this->run_instruction_hooks(hook_record::kind::invalid))
                {
                    return true;
                }

                this->run_interrupt_hooks(6);
                return true;
            case fault_kind::privileged:
            case fault_kind::general_protection:
                this->run_interrupt_hooks(13);
                return true;
            case fault_kind::x87:
                this->run_interrupt_hooks(16);
                return true;
            case fault_kind::alignment:
                this->run_interrupt_hooks(17);
                return true;
            case fault_kind::simd:
                this->run_interrupt_hooks(19);
                return true;
            case fault_kind::other:
                break;
            }

            return false;
        }

        std::optional<descriptor> read_descriptor(const uint16_t selector) const
        {
            const auto index = selector & ~7u;
            if (index == 0 || index + 7 > this->gdt_limit_ || !this->gdt_base_)
            {
                return std::nullopt;
            }

            uint64_t raw{};
            if (!umi_read(this->engine(), this->gdt_base_ + index, &raw, sizeof(raw)))
            {
                return std::nullopt;
            }

            descriptor result{};
            result.base = ((raw >> 16) & 0xFFFFFF) | (((raw >> 56) & 0xFF) << 24);
            result.long_mode = (raw >> 53) & 1;
            return result;
        }

        void reload_segment_base(const int segment, const uint16_t selector)
        {
            const auto entry = this->read_descriptor(selector);
            const auto base = entry ? entry->base : 0;
            if (segment == 4)
            {
                this->state().fs_base = base;
            }
            else if (segment == 5)
            {
                this->state().gs_base = base;
            }
        }

        static void execute_natively(const trap_kind type, umi_cpu_state& state, const uint64_t processor)
        {
            auto& rax = state.gpr[0];
            auto& rcx = state.gpr[1];
            auto& rdx = state.gpr[2];
            auto& rbx = state.gpr[3];

            if (type == trap_kind::cpuid)
            {
                int regs[4]{};
                cpuid(regs, static_cast<int>(rax), static_cast<int>(rcx));
                rax = static_cast<uint32_t>(regs[0]);
                rbx = static_cast<uint32_t>(regs[1]);
                rcx = static_cast<uint32_t>(regs[2]);
                rdx = static_cast<uint32_t>(regs[3]);
                return;
            }

            unsigned int host_processor{};
            const auto tsc = type == trap_kind::rdtscp ? __rdtscp(&host_processor) : __rdtsc();
            rax = static_cast<uint32_t>(tsc);
            rdx = tsc >> 32;
            if (type == trap_kind::rdtscp)
            {
                rcx = processor;
            }
        }

        uint64_t& xsave_bv() const
        {
            return *reinterpret_cast<uint64_t*>(this->xsave_ + xsave_header);
        }

        void materialize(const uint64_t component) const
        {
            if (this->xsave_bv() & component)
            {
                return;
            }

            if (component == component_x87)
            {
                memset(this->xsave_, 0, fx_mxcsr);
                memset(this->xsave_ + fx_st, 0, fx_xmm - fx_st);
                *reinterpret_cast<uint16_t*>(this->xsave_ + fx_fcw) = 0x37F;
            }
            else if (component == component_sse)
            {
                memset(this->xsave_ + fx_xmm, 0, 16 * 16);
                if (!(this->xsave_bv() & component_avx))
                {
                    *reinterpret_cast<uint32_t*>(this->xsave_ + fx_mxcsr) = 0x1F80;
                }
            }
            else if (component == component_avx)
            {
                memset(this->xsave_ + this->ymm_offset_, 0, 16 * 16);
            }

            this->xsave_bv() |= component;
        }

        size_t access_bytes(void* storage, const size_t storage_size, void* value, const size_t size, const bool write) const
        {
            const auto count = std::min(size, storage_size);
            if (write)
            {
                memcpy(storage, value, count);
            }
            else
            {
                memset(value, 0, size);
                memcpy(value, storage, count);
            }

            return count;
        }

        size_t access_fx(const size_t offset, const size_t length, const uint64_t component, void* value, const size_t size,
                         const bool write) const
        {
            this->materialize(component);
            return this->access_bytes(this->xsave_ + offset, length, value, size, write);
        }

        size_t access_gpr(const int index, const size_t width, const size_t shift, void* value, const size_t size, const bool write) const
        {
            auto& reg = this->state().gpr[index];
            if (write)
            {
                uint64_t input{};
                memcpy(&input, value, std::min(size, width));
                if (width == 8)
                {
                    reg = input;
                }
                else if (width == 4)
                {
                    reg = static_cast<uint32_t>(input);
                }
                else
                {
                    const auto mask = ((1ULL << (width * 8)) - 1) << shift;
                    reg = (reg & ~mask) | ((input << shift) & mask);
                }

                return std::min(size, width);
            }

            const auto output = reg >> shift;
            memset(value, 0, size);
            memcpy(value, &output, std::min(size, width));
            return std::min(size, width);
        }

        size_t access_u64(uint64_t& storage, void* value, const size_t size, const bool write) const
        {
            return this->access_bytes(&storage, sizeof(storage), value, size, write);
        }

        size_t access_selector(const int index, void* value, const size_t size, const bool write)
        {
            auto& state = this->state();
            if (index == 1)
            {
                uint16_t selector = umi_vcpu_is_32bit(this->vcpu_) ? selector_code32 : selector_code64;
                const auto count = this->access_bytes(&selector, sizeof(selector), value, size, write);
                if (write)
                {
                    const auto entry = this->read_descriptor(selector);
                    const auto is_32bit = entry ? !entry->long_mode : selector == selector_code32;
                    umi_vcpu_set_32bit(this->vcpu_, is_32bit);
                }

                return count;
            }

            const auto count = this->access_bytes(&state.sel[index], sizeof(uint16_t), value, size, write);
            if (write && (index == 4 || index == 5))
            {
                this->reload_segment_base(index, state.sel[index]);
            }

            return count;
        }

        size_t access_register(const x86_register reg, void* value, const size_t size, const bool write)
        {
            auto& state = this->state();
            const auto in = [reg](const x86_register first, const x86_register last) { return reg >= first && reg <= last; };
            const auto offset = [reg](const x86_register first) { return static_cast<int>(reg) - static_cast<int>(first); };

            switch (reg)
            {
            case x86_register::rax:
                return this->access_gpr(0, 8, 0, value, size, write);
            case x86_register::rcx:
                return this->access_gpr(1, 8, 0, value, size, write);
            case x86_register::rdx:
                return this->access_gpr(2, 8, 0, value, size, write);
            case x86_register::rbx:
                return this->access_gpr(3, 8, 0, value, size, write);
            case x86_register::rsp:
                return this->access_gpr(4, 8, 0, value, size, write);
            case x86_register::rbp:
                return this->access_gpr(5, 8, 0, value, size, write);
            case x86_register::rsi:
                return this->access_gpr(6, 8, 0, value, size, write);
            case x86_register::rdi:
                return this->access_gpr(7, 8, 0, value, size, write);
            case x86_register::eax:
                return this->access_gpr(0, 4, 0, value, size, write);
            case x86_register::ecx:
                return this->access_gpr(1, 4, 0, value, size, write);
            case x86_register::edx:
                return this->access_gpr(2, 4, 0, value, size, write);
            case x86_register::ebx:
                return this->access_gpr(3, 4, 0, value, size, write);
            case x86_register::esp:
                return this->access_gpr(4, 4, 0, value, size, write);
            case x86_register::ebp:
                return this->access_gpr(5, 4, 0, value, size, write);
            case x86_register::esi:
                return this->access_gpr(6, 4, 0, value, size, write);
            case x86_register::edi:
                return this->access_gpr(7, 4, 0, value, size, write);
            case x86_register::ax:
                return this->access_gpr(0, 2, 0, value, size, write);
            case x86_register::cx:
                return this->access_gpr(1, 2, 0, value, size, write);
            case x86_register::dx:
                return this->access_gpr(2, 2, 0, value, size, write);
            case x86_register::bx:
                return this->access_gpr(3, 2, 0, value, size, write);
            case x86_register::sp:
                return this->access_gpr(4, 2, 0, value, size, write);
            case x86_register::bp:
                return this->access_gpr(5, 2, 0, value, size, write);
            case x86_register::si:
                return this->access_gpr(6, 2, 0, value, size, write);
            case x86_register::di:
                return this->access_gpr(7, 2, 0, value, size, write);
            case x86_register::al:
                return this->access_gpr(0, 1, 0, value, size, write);
            case x86_register::cl:
                return this->access_gpr(1, 1, 0, value, size, write);
            case x86_register::dl:
                return this->access_gpr(2, 1, 0, value, size, write);
            case x86_register::bl:
                return this->access_gpr(3, 1, 0, value, size, write);
            case x86_register::spl:
                return this->access_gpr(4, 1, 0, value, size, write);
            case x86_register::bpl:
                return this->access_gpr(5, 1, 0, value, size, write);
            case x86_register::sil:
                return this->access_gpr(6, 1, 0, value, size, write);
            case x86_register::dil:
                return this->access_gpr(7, 1, 0, value, size, write);
            case x86_register::ah:
                return this->access_gpr(0, 1, 8, value, size, write);
            case x86_register::ch:
                return this->access_gpr(1, 1, 8, value, size, write);
            case x86_register::dh:
                return this->access_gpr(2, 1, 8, value, size, write);
            case x86_register::bh:
                return this->access_gpr(3, 1, 8, value, size, write);
            case x86_register::rip:
                return this->access_u64(state.rip, value, size, write);
            case x86_register::eip:
                return this->access_gpr_like(state.rip, 4, value, size, write);
            case x86_register::ip:
                return this->access_gpr_like(state.rip, 2, value, size, write);
            case x86_register::rflags:
                return this->access_u64(state.rflags, value, size, write);
            case x86_register::eflags:
                return this->access_gpr_like(state.rflags, 4, value, size, write);
            case x86_register::flags:
                return this->access_gpr_like(state.rflags, 2, value, size, write);
            case x86_register::es:
                return this->access_selector(0, value, size, write);
            case x86_register::cs:
                return this->access_selector(1, value, size, write);
            case x86_register::ss:
                return this->access_selector(2, value, size, write);
            case x86_register::ds:
                return this->access_selector(3, value, size, write);
            case x86_register::fs:
                return this->access_selector(4, value, size, write);
            case x86_register::gs:
                return this->access_selector(5, value, size, write);
            case x86_register::fs_base:
                return this->access_u64(state.fs_base, value, size, write);
            case x86_register::gs_base:
                return this->access_u64(state.gs_base, value, size, write);
            case x86_register::fpcw:
                return this->access_fx(fx_fcw, 2, component_x87, value, size, write);
            case x86_register::fpsw:
                return this->access_fx(fx_fsw, 2, component_x87, value, size, write);
            case x86_register::fptag:
                return this->access_fx(fx_ftw, 1, component_x87, value, size, write);
            case x86_register::fop:
                return this->access_fx(fx_fop, 2, component_x87, value, size, write);
            case x86_register::fip:
                umi_vcpu_normalize_fip(this->vcpu_);
                return this->access_fx(fx_fip, 4, component_x87, value, size, write);
            case x86_register::fcs:
                return this->access_fx(fx_fcs, 2, component_x87, value, size, write);
            case x86_register::fdp:
                return this->access_fx(fx_fdp, 4, component_x87, value, size, write);
            case x86_register::fds:
                return this->access_fx(fx_fds, 2, component_x87, value, size, write);
            case x86_register::mxcsr:
                return this->access_fx(fx_mxcsr, 4, component_sse, value, size, write);
            case x86_register::gdtr:
                return this->access_descriptor_table(this->gdt_base_, this->gdt_limit_, value, size, write);
            case x86_register::idtr:
                return this->access_descriptor_table(this->idt_base_, this->idt_limit_, value, size, write);
            case x86_register::xcr0: {
                uint64_t xcr0 = read_xcr0();
                return write ? size : this->access_bytes(&xcr0, sizeof(xcr0), value, size, false);
            }
            default:
                break;
            }

            if (in(x86_register::r8, x86_register::r15))
            {
                return this->access_gpr(8 + offset(x86_register::r8), 8, 0, value, size, write);
            }

            if (in(x86_register::r8d, x86_register::r15d))
            {
                return this->access_gpr(8 + offset(x86_register::r8d), 4, 0, value, size, write);
            }

            if (in(x86_register::r8w, x86_register::r15w))
            {
                return this->access_gpr(8 + offset(x86_register::r8w), 2, 0, value, size, write);
            }

            if (in(x86_register::r8b, x86_register::r15b))
            {
                return this->access_gpr(8 + offset(x86_register::r8b), 1, 0, value, size, write);
            }

            if (in(x86_register::dr0, x86_register::dr7))
            {
                return this->access_u64(this->debug_registers_[offset(x86_register::dr0)], value, size, write);
            }

            if (in(x86_register::st0, x86_register::st7))
            {
                return this->access_fx(fx_st + 16 * offset(x86_register::st0), 10, component_x87, value, size, write);
            }

            if (in(x86_register::xmm0, x86_register::xmm15))
            {
                return this->access_fx(fx_xmm + 16 * offset(x86_register::xmm0), 16, component_sse, value, size, write);
            }

            if (in(x86_register::ymm0, x86_register::ymm15))
            {
                return this->access_ymm(offset(x86_register::ymm0), value, size, write);
            }

            return 0;
        }

        size_t access_gpr_like(uint64_t& storage, const size_t width, void* value, const size_t size, const bool write) const
        {
            if (write)
            {
                uint64_t input{};
                memcpy(&input, value, std::min(size, width));
                const auto mask = width == 8 ? ~0ULL : (1ULL << (width * 8)) - 1;
                storage = width == 4 ? input & mask : (storage & ~mask) | (input & mask);
                return std::min(size, width);
            }

            memset(value, 0, size);
            memcpy(value, &storage, std::min(size, width));
            return std::min(size, width);
        }

        size_t access_ymm(const int index, void* value, const size_t size, const bool write) const
        {
            if (!this->has_avx_state_)
            {
                return 0;
            }

            this->materialize(component_sse);
            this->materialize(component_avx);
            auto* low = this->xsave_ + fx_xmm + 16 * index;
            auto* high = this->xsave_ + this->ymm_offset_ + 16 * index;
            auto* bytes = static_cast<uint8_t*>(value);
            const auto count = std::min<size_t>(size, 32);
            if (write)
            {
                memcpy(low, bytes, std::min<size_t>(count, 16));
                if (count > 16)
                {
                    memcpy(high, bytes + 16, count - 16);
                }
            }
            else
            {
                memset(value, 0, size);
                memcpy(bytes, low, std::min<size_t>(count, 16));
                if (count > 16)
                {
                    memcpy(bytes + 16, high, count - 16);
                }
            }

            return count;
        }

        size_t access_descriptor_table(uint64_t& base, uint32_t& limit, void* value, const size_t size, const bool write)
        {
#pragma pack(push, 1)

            struct packed_table
            {
                uint32_t limit;
                uint64_t base;
            };

#pragma pack(pop)
            packed_table entry{.limit = limit, .base = base};
            const auto count = this->access_bytes(&entry, sizeof(entry), value, size, write);
            if (write)
            {
                base = entry.base;
                limit = entry.limit;
            }

            return count;
        }
    };

    class umi_machine final : public x86_64_emulator
    {
      public:
        explicit umi_machine(const size_t vcpu_count)
            : engine_(vcpu_count == 0 ? throw std::invalid_argument("At least one vCPU is required") : umi_engine_create())
        {
            if (!this->engine_)
            {
                throw std::runtime_error("This host cannot run the umi backend");
            }

            try
            {
                for (size_t i = 0; i < vcpu_count; ++i)
                {
                    this->cpus_.push_back(std::make_unique<umi_cpu>(*this, this->engine_, i));
                }
            }
            catch (...)
            {
                this->cpus_.clear();
                umi_engine_destroy(this->engine_);
                throw;
            }
        }

        ~umi_machine() override
        {
            // Hook callbacks may own scoped hooks that remove themselves on destruction: they find an empty table.
            std::shared_ptr<hook_table> hooks = std::make_shared<hook_table>();
            {
                const std::scoped_lock lock(this->hooks_mutex_);
                std::swap(hooks, this->hooks_);
            }
            hooks.reset();

            this->cpus_.clear();
#ifdef _WIN32
            for (const auto& entry : this->aliased_host_mappings_)
            {
                const auto address = entry.first;
                utils::shared_host_buffer::unmap_alias(reinterpret_cast<void*>(address));
            }
#endif
            umi_engine_destroy(this->engine_);
        }

        umi_machine(const umi_machine&) = delete;
        umi_machine& operator=(const umi_machine&) = delete;
        umi_machine(umi_machine&&) = delete;
        umi_machine& operator=(umi_machine&&) = delete;

        std::string get_name() const override
        {
            return "umi";
        }

        bool supports_multiple_vcpus() const override
        {
            return true;
        }

        size_t vcpu_count() const override
        {
            return this->cpus_.size();
        }

        x86_64_cpu& get_cpu(const size_t index) override
        {
            if (index >= this->cpus_.size())
            {
                throw std::out_of_range("Invalid vCPU index");
            }

            return *this->cpus_[index];
        }

        size_t index() const override
        {
            return 0;
        }

        bool supports_instruction_counting() const override
        {
            return true;
        }

        bool is_stop_thread_safe() const override
        {
            return true;
        }

        bool has_violation() const override
        {
            return false;
        }

        bool supports_native_timestamp_counter() const override
        {
            return true;
        }

        std::optional<uint64_t> read_native_timestamp_counter() override
        {
            return this->cpus_[0]->read_native_timestamp_counter();
        }

        bool guest_sees_host_shared_data() const override
        {
            return host_owns_shared_data;
        }

        bool reports_faults_without_a_writable_stack() const override
        {
#ifdef _WIN32
            return false;
#else
            return true;
#endif
        }

        void start(const size_t count) override
        {
            this->cpus_[0]->start(count);
        }

        void stop() override
        {
            this->cpus_[0]->stop();
        }

        size_t read_raw_register(const int reg, void* value, const size_t size) override
        {
            return this->cpus_[0]->read_raw_register(reg, value, size);
        }

        size_t write_raw_register(const int reg, const void* value, const size_t size) override
        {
            return this->cpus_[0]->write_raw_register(reg, value, size);
        }

        std::vector<std::byte> save_registers() const override
        {
            return this->cpus_[0]->save_registers();
        }

        void restore_registers(const std::vector<std::byte>& register_data) override
        {
            this->cpus_[0]->restore_registers(register_data);
        }

        bool read_descriptor_table(const int reg, descriptor_table_register& table) override
        {
            return this->cpus_[0]->read_descriptor_table(reg, table);
        }

        void load_gdt(const pointer_type address, const uint32_t limit) override
        {
            this->cpus_[0]->load_gdt(address, limit);
        }

        void set_segment_base(const x86_register base, const pointer_type value) override
        {
            this->cpus_[0]->set_segment_base(base, value);
        }

        pointer_type get_segment_base(const x86_register base) override
        {
            return this->cpus_[0]->get_segment_base(base);
        }

        void serialize_state(utils::buffer_serializer& buffer, const bool is_snapshot) const override
        {
            if (is_snapshot)
            {
                throw std::runtime_error("The umi backend does not support snapshots");
            }

            buffer.write_vector(this->cpus_[0]->save_registers());
        }

        void deserialize_state(utils::buffer_deserializer& buffer, const bool is_snapshot) override
        {
            if (is_snapshot)
            {
                throw std::runtime_error("The umi backend does not support snapshots");
            }

            this->cpus_[0]->restore_registers(buffer.read_vector<std::byte>());
        }

        void map_mmio(uint64_t, size_t, mmio_read_callback, mmio_write_callback) override
        {
            throw std::runtime_error("The umi backend does not support MMIO mappings");
        }

        void map_memory(const uint64_t address, const size_t size, const memory_permission permissions) override
        {
            if (overlaps_host_shared(address, size))
            {
                if (!inside_host_shared(address, size))
                {
                    throw host_memory_collision();
                }

                return;
            }

            const auto result = umi_map(this->engine_, address, size, to_umi_permissions(permissions));
            if (result == result_occupied)
            {
                throw host_memory_collision();
            }

            if (result != result_ok)
            {
                throw std::runtime_error("Failed to map memory");
            }
        }

        bool supports_host_memory_mapping() const override
        {
            return true;
        }

        bool host_memory_mapping_requires_identity() const override
        {
#ifdef _WIN32
            return false;
#else
            return true;
#endif
        }

        bool host_memory_can_stay_in_place() const override
        {
            return true;
        }

        bool map_host_memory(const uint64_t address, const size_t size, void* host_pointer, const memory_permission permissions) override
        {
            return address == reinterpret_cast<uint64_t>(host_pointer) &&
                   umi_map_external(this->engine_, address, size, to_umi_permissions(permissions)) == result_ok;
        }

#ifdef _WIN32
        uint64_t shared_host_memory_conflict_end(const uint64_t address, const size_t size) const override
        {
            // Windows retains a whole reservation while any part is live. A guest-free hole inside it
            // can be committed again, but cannot host the placeholder required by MapViewOfFile3.
            uint64_t end{};
            umi_owned_ranges(
                this->engine_, address, address + size, [](void* user, uint64_t, const uint64_t hi) { *static_cast<uint64_t*>(user) = hi; },
                &end);
            return end;
        }

        bool map_shared_host_memory(const uint64_t address, const size_t size, const utils::shared_host_buffer& buffer, const size_t offset,
                                    const memory_permission permissions) override
        {
            if (size == 0 || address > std::numeric_limits<uint64_t>::max() - size)
            {
                return false;
            }
            const std::scoped_lock lock(this->aliased_host_mappings_mutex_);
            const auto [entry, inserted] =
                this->aliased_host_mappings_.try_emplace(address, aliased_host_mapping{.size = size, .remaining = size});
            if (!inserted)
            {
                return false;
            }

            umi_release(this->engine_, address, size);
            if (!buffer.map_alias(reinterpret_cast<void*>(address), offset, size))
            {
                this->aliased_host_mappings_.erase(entry);
                this->restore_released_range(address, size);
                return false;
            }
            if (umi_map_external(this->engine_, address, size, to_umi_permissions(permissions)) != result_ok)
            {
                utils::shared_host_buffer::unmap_alias(reinterpret_cast<void*>(address));
                this->aliased_host_mappings_.erase(entry);
                this->restore_released_range(address, size);
                return false;
            }
            return true;
        }
#endif

        void unmap_memory(const uint64_t address, const size_t size) override
        {
            if (inside_host_shared(address, size))
            {
                return;
            }

            if (umi_unmap(this->engine_, address, size) != result_ok)
            {
                throw std::runtime_error("Failed to unmap memory");
            }
#ifdef _WIN32
            this->release_aliased_host_mappings(address, size);
#endif
        }

        void apply_memory_protection(const uint64_t address, const size_t size, const memory_permission permissions) override
        {
            if (inside_host_shared(address, size))
            {
                return;
            }

            if (umi_protect(this->engine_, address, size, to_umi_permissions(permissions)) != result_ok)
            {
                throw std::runtime_error("Failed to apply memory protection");
            }
        }

        bool try_read_memory(const uint64_t address, void* data, const size_t size) const override
        {
            if (inside_host_shared(address, size))
            {
                return read_host_shared(address, data, size);
            }

            return umi_read(this->engine_, address, data, size);
        }

        void read_memory(const uint64_t address, void* data, const size_t size) const override
        {
            if (!this->try_read_memory(address, data, size))
            {
                throw std::runtime_error("Failed to read memory at 0x" + to_hex(address));
            }
        }

        bool try_write_memory(const uint64_t address, const void* data, const size_t size) override
        {
            if (inside_host_shared(address, size))
            {
                return true;
            }

            return umi_write(this->engine_, address, data, size);
        }

        void write_memory(const uint64_t address, const void* data, const size_t size) override
        {
            if (!this->try_write_memory(address, data, size))
            {
                throw std::runtime_error("Failed to write memory at 0x" + to_hex(address));
            }
        }

        bool supports_restartable_faults() const override
        {
#ifdef _WIN32
            return false;
#else
            return true;
#endif
        }

        bool supports_concurrent_memory_writes() const override
        {
            return true;
        }

        uint64_t host_placement_address(const uint64_t address) const override
        {
            return address;
        }

        std::vector<host_reserved_range> reserved_host_ranges() const override
        {
            return this->host_ranges_in(0, std::numeric_limits<uint64_t>::max());
        }

        std::vector<host_reserved_range> reserved_host_ranges_in(const uint64_t address, const size_t size) const override
        {
            const auto end = size > std::numeric_limits<uint64_t>::max() - address ? std::numeric_limits<uint64_t>::max() : address + size;
            return this->host_ranges_in(address, end);
        }

        void reserve_guest_address_range(const uint64_t address, const size_t size) override
        {
            if (umi_reserve(this->engine_, address, size) != result_ok)
            {
                throw host_memory_collision();
            }
        }

        // map_shared_host_memory must answer bool, so reclaiming the range it released cannot throw the way
        // reserve_guest_address_range does: a concurrent host allocation taking the freed range loses it, not the caller.
        void restore_released_range(const uint64_t address, const size_t size) noexcept
        {
            (void)umi_reserve(this->engine_, address, size);
        }

#ifdef _WIN32
        void reserve_guest_placeholder(const uint64_t address, const size_t size) override
        {
            // A guest can split a placeholder and replace either half. VirtualFree releases only whole reservations.
            constexpr size_t granule = 0x10000;
            for (size_t offset = 0; offset < size; offset += granule)
            {
                this->reserve_guest_address_range(address + offset, std::min(granule, size - offset));
            }
        }
#endif

        void release_guest_address_range(const uint64_t address, const uint64_t size) override
        {
            umi_release(this->engine_, address, size);
        }

        void release_placed_host_range(const uint64_t address, const uint64_t size) override
        {
            umi_reclaim(this->engine_, address, size);
        }

        emulator_hook* hook_instruction(const int instruction_type, instruction_hook_callback callback) override
        {
            auto record = std::make_shared<hook_record>();
            record->instruction = std::move(callback);
            switch (static_cast<x86_hookable_instructions>(instruction_type))
            {
            case x86_hookable_instructions::syscall:
                record->type = hook_record::kind::syscall;
                break;
            case x86_hookable_instructions::cpuid:
                record->type = hook_record::kind::cpuid;
                break;
            case x86_hookable_instructions::rdtsc:
                record->type = hook_record::kind::rdtsc;
                break;
            case x86_hookable_instructions::rdtscp:
                record->type = hook_record::kind::rdtscp;
                break;
            case x86_hookable_instructions::invalid:
                record->type = hook_record::kind::invalid;
                break;
            default:
                return nullptr;
            }

            return this->add_hook(std::move(record));
        }

        emulator_hook* hook_interrupt(interrupt_hook_callback callback) override
        {
            auto record = std::make_shared<hook_record>();
            record->type = hook_record::kind::interrupt;
            record->interrupt = std::move(callback);
            return this->add_hook(std::move(record));
        }

        emulator_hook* hook_memory_violation(memory_violation_hook_callback callback) override
        {
            auto record = std::make_shared<hook_record>();
            record->type = hook_record::kind::violation;
            record->violation = std::move(callback);
            return this->add_hook(std::move(record));
        }

        emulator_hook* hook_memory_execution(memory_execution_hook_callback callback) override
        {
            return this->add_execution_hook(0, std::numeric_limits<uint64_t>::max(), std::move(callback));
        }

        emulator_hook* hook_memory_execution(const uint64_t address, memory_execution_hook_callback callback) override
        {
            return this->add_execution_hook(address, range_end(address, 1), std::move(callback));
        }

        emulator_hook* hook_memory_range_execution(const uint64_t address, const uint64_t size,
                                                   memory_execution_hook_callback callback) override
        {
            return this->add_execution_hook(address, range_end(address, size), std::move(callback));
        }

        emulator_hook* hook_memory_read(const uint64_t address, const uint64_t size, memory_access_hook_callback callback) override
        {
            return this->add_memory_access_hook(hook_record::kind::memory_read, address, size, std::move(callback));
        }

        emulator_hook* hook_memory_write(const uint64_t address, const uint64_t size, memory_access_hook_callback callback) override
        {
            return this->add_memory_access_hook(hook_record::kind::memory_write, address, size, std::move(callback));
        }

        emulator_hook* hook_basic_block(basic_block_hook_callback callback) override
        {
            auto record = std::make_shared<hook_record>();
            record->type = hook_record::kind::basic_block;
            record->basic_block = std::move(callback);
            return this->add_hook(std::move(record));
        }

        void delete_hook(emulator_hook* hook) override
        {
            // Released once the lock is: its callback may own scoped hooks that delete theirs.
            std::shared_ptr<hook_record> removed{};
            bool affects_policy{};
            {
                const std::scoped_lock lock(this->hooks_mutex_);
                const auto entry = this->hooks_->hooks.find(reinterpret_cast<uint64_t>(hook));
                if (entry == this->hooks_->hooks.end())
                {
                    return;
                }

                removed = entry->second;
                removed->deleted = true;
                affects_policy = entry->second->type != hook_record::kind::ignored;
                auto table = this->writable_hooks();
                table->hooks.erase(table->hooks.find(entry->first));
                this->publish(std::move(table), affects_policy);
            }

            if (affects_policy)
            {
                this->refresh_cpus();
            }
        }

        const umi_engine* engine() const
        {
            return this->engine_;
        }

        uint64_t hook_generation() const
        {
            return this->hook_generation_.load(std::memory_order_acquire);
        }

        std::shared_ptr<const hook_table> hooks() const
        {
            const std::scoped_lock lock(this->hooks_mutex_);
            this->hooks_->index();
            return this->hooks_;
        }

      private:
        umi_engine* engine_{};
#ifdef _WIN32
        struct aliased_host_mapping
        {
            size_t size{};
            size_t remaining{};
        };

        std::mutex aliased_host_mappings_mutex_{};
        std::map<uint64_t, aliased_host_mapping> aliased_host_mappings_{};

        void release_aliased_host_mappings(const uint64_t address, const size_t size)
        {
            const std::scoped_lock lock(this->aliased_host_mappings_mutex_);
            const auto end = range_end(address, size);
            auto entry = this->aliased_host_mappings_.upper_bound(address);
            if (entry != this->aliased_host_mappings_.begin())
            {
                --entry;
            }
            while (entry != this->aliased_host_mappings_.end() && entry->first < end)
            {
                const auto base = entry->first;
                const auto stop = base + entry->second.size;
                if (stop <= address)
                {
                    ++entry;
                    continue;
                }
                entry->second.remaining -= std::min(stop, end) - std::max(base, address);
                if (entry->second.remaining == 0)
                {
                    utils::shared_host_buffer::unmap_alias(reinterpret_cast<void*>(base));
                    entry = this->aliased_host_mappings_.erase(entry);
                }
                else
                {
                    ++entry;
                }
            }
        }
#endif
        std::vector<std::unique_ptr<umi_cpu>> cpus_{};

        mutable std::mutex hooks_mutex_{};
        std::shared_ptr<hook_table> hooks_{std::make_shared<hook_table>()};
        uint64_t next_hook_id_{1};
        std::atomic<uint64_t> hook_generation_{0};

        std::shared_ptr<hook_table> writable_hooks() const
        {
            if (this->hooks_.use_count() == 1)
            {
                return this->hooks_;
            }

            auto table = std::make_shared<hook_table>();
            table->hooks = this->hooks_->hooks;
            return table;
        }

        // Hooks that never fire leave the generation alone: vCPUs only need tables whose firing hooks changed.
        void publish(std::shared_ptr<hook_table> table, const bool affects_policy)
        {
            table->generation = this->hooks_->generation + (affects_policy ? 1 : 0);
            table->invalidate_index();
            this->hook_generation_.store(table->generation, std::memory_order_release);
            this->hooks_ = std::move(table);
        }

        emulator_hook* add_hook(std::shared_ptr<hook_record> record)
        {
            const auto affects_policy = record->type != hook_record::kind::ignored;
            uint64_t id{};
            {
                const std::scoped_lock lock(this->hooks_mutex_);
                id = this->next_hook_id_++;
                auto table = this->writable_hooks();
                table->hooks.emplace(id, std::move(record));
                this->publish(std::move(table), affects_policy);
            }

            if (affects_policy)
            {
                this->refresh_cpus();
            }

            return reinterpret_cast<emulator_hook*>(id);
        }

        emulator_hook* add_memory_access_hook(const hook_record::kind type, const uint64_t address, const uint64_t size,
                                              memory_access_hook_callback callback)
        {
            auto record = std::make_shared<hook_record>();
            record->type = type;
            record->start = address;
            record->end = end_of_range(address, size);
            record->memory_access = std::move(callback);
            return this->add_hook(std::move(record));
        }

        emulator_hook* add_ignored_hook()
        {
            auto record = std::make_shared<hook_record>();
            record->type = hook_record::kind::ignored;
            return this->add_hook(std::move(record));
        }

        emulator_hook* add_execution_hook(const uint64_t start, const uint64_t end, memory_execution_hook_callback callback)
        {
            auto record = std::make_shared<hook_record>();
            record->type = hook_record::kind::execution;
            record->start = start;
            record->end = end;
            record->execution = std::move(callback);
            return this->add_hook(std::move(record));
        }

        void refresh_cpus() const
        {
            for (const auto& cpu : this->cpus_)
            {
                cpu->refresh_hooks();
            }
        }

        static bool read_host_shared(const uint64_t address, void* data, const size_t size)
        {
#ifdef _WIN32
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) && info.State == MEM_COMMIT &&
                address + size <= reinterpret_cast<uint64_t>(info.BaseAddress) + info.RegionSize)
            {
                memcpy(data, reinterpret_cast<const void*>(address), size);
                return true;
            }
#else
            (void)address;
#endif
            memset(data, 0, size);
            return true;
        }

        void add_host_range(std::vector<host_reserved_range>& ranges, const uint64_t base, const uint64_t region_end, const uint64_t start,
                            const uint64_t end) const
        {
            if (umi_owns(this->engine_, base) || overlaps_host_shared(base, region_end - base))
            {
                return;
            }

            const auto clipped_start = std::max(base, start);
            const auto clipped_end = std::min(region_end, end);
            if (clipped_start >= clipped_end)
            {
                return;
            }

            if (!ranges.empty() && ranges.back().address + ranges.back().size == clipped_start)
            {
                ranges.back().size += static_cast<size_t>(clipped_end - clipped_start);
            }
            else
            {
                ranges.push_back({.address = clipped_start, .size = static_cast<size_t>(clipped_end - clipped_start)});
            }
        }

        std::vector<host_reserved_range> host_ranges_in(const uint64_t start, const uint64_t end) const
        {
            std::vector<host_reserved_range> ranges{};
#ifdef _WIN32
            auto address = start & ~static_cast<uint64_t>(page_size - 1);
            while (address < end)
            {
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)))
                {
                    break;
                }

                const auto base = reinterpret_cast<uint64_t>(info.BaseAddress);
                const auto region_end = base + info.RegionSize;
                if (info.State != MEM_FREE)
                {
                    this->add_host_range(ranges, base, region_end, start, end);
                }

                if (region_end <= address)
                {
                    break;
                }

                address = region_end;
            }
#else
            const auto mappings = utils::read_host_mappings(start, end);
            if (mappings.empty())
            {
                return ranges;
            }

            std::vector<std::pair<uint64_t, uint64_t>> owned{};
            umi_owned_ranges(
                this->engine_, mappings.front().start, mappings.back().end,
                [](void* user, const uint64_t lo, const uint64_t hi) {
                    static_cast<std::vector<std::pair<uint64_t, uint64_t>>*>(user)->emplace_back(lo, hi);
                },
                &owned);

            // The kernel merges adjacent mappings, so a mapping can hold host and guest memory: emit what of it lies
            // outside the engine's own ranges.
            auto next_owned = owned.begin();
            for (const auto& mapping : mappings)
            {
                auto position = mapping.start;
                while (next_owned != owned.end() && next_owned->second <= position)
                {
                    ++next_owned;
                }

                for (auto range = next_owned; range != owned.end() && range->first < mapping.end; ++range)
                {
                    this->add_host_range(ranges, position, std::max(position, range->first), start, end);
                    position = std::max(position, range->second);
                }

                this->add_host_range(ranges, position, mapping.end, start, end);
            }
#endif
            return ranges;
        }
    };

    memory_interface& umi_cpu::memory()
    {
        return this->machine_;
    }

    const memory_interface& umi_cpu::memory() const
    {
        return this->machine_;
    }

    const umi_engine* umi_cpu::engine() const
    {
        return this->machine_.engine();
    }

    const hook_list& umi_cpu::hooks_of(const hook_record::kind type) const
    {
        return this->hooks_->by_kind[static_cast<size_t>(type)];
    }

    void umi_cpu::apply_hooks()
    {
        if (this->hooks_ && this->hooks_->generation == this->machine_.hook_generation())
        {
            return;
        }

        auto table = this->machine_.hooks();

        bool global{};
        bool block{};
        bool traps[3]{};
        std::array<watch_ranges, 2> watched{};
        std::map<const hook_record*, uint64_t> execution{};
        for (const auto& [id, record] : table->hooks)
        {
            switch (record->type)
            {
            case hook_record::kind::execution:
                if (is_global_execution_hook(*record))
                {
                    global = true;
                }
                else if (const auto applied = this->applied_execution_hooks_.find(record.get());
                         applied != this->applied_execution_hooks_.end())
                {
                    execution.insert(this->applied_execution_hooks_.extract(applied));
                }
                else
                {
                    execution.emplace(record.get(), umi_vcpu_add_exec_hook(this->vcpu_, record->start, record->end));
                }
                break;
            case hook_record::kind::basic_block:
                block = true;
                break;
            case hook_record::kind::memory_read:
            case hook_record::kind::memory_write: {
                const auto kind = record->type == hook_record::kind::memory_read ? memory_access_kind::read : memory_access_kind::write;
                add_watch_range(watched[static_cast<size_t>(kind)], record->start, record->end);
                break;
            }
            case hook_record::kind::cpuid:
                traps[static_cast<int>(trap_kind::cpuid)] = true;
                break;
            case hook_record::kind::rdtsc:
                traps[static_cast<int>(trap_kind::rdtsc)] = true;
                break;
            case hook_record::kind::rdtscp:
                traps[static_cast<int>(trap_kind::rdtscp)] = true;
                break;
            default:
                break;
            }
        }

        for (const auto& [record, id] : this->applied_execution_hooks_)
        {
            umi_vcpu_remove_exec_hook(this->vcpu_, id);
        }

        this->applied_execution_hooks_ = std::move(execution);
        umi_vcpu_set_global_exec_hook(this->vcpu_, global);
        umi_vcpu_set_block_hook(this->vcpu_, block);
        for (size_t kind = 0; kind < watched.size(); ++kind)
        {
            umi_vcpu_set_memory_watch(this->vcpu_, static_cast<uint32_t>(kind), watched[kind].data(), watched[kind].size());
        }
        for (uint32_t trap = 0; trap < 3; ++trap)
        {
            umi_vcpu_set_trap(this->vcpu_, trap, traps[trap]);
        }

        this->hooks_ = std::move(table);
    }

    void umi_cpu::start(const size_t count)
    {
        umi_vcpu_set_budget(this->vcpu_, count != 0, count);
        this->publish_guest_stack();
        this->run_thread_ = std::this_thread::get_id();
        this->stop_requested_ = false;
        this->remote_stop_ = false;
        umi_stop_clear(this->stop_handle_);
        this->running_ = true;

        const auto _ = finally_reset(this->running_);

        while (!this->stop_requested_)
        {
            this->apply_hooks();

            umi_exit exit{};
            umi_vcpu_run(this->vcpu_, &exit);
            if (static_cast<exit_kind>(exit.kind) == exit_kind::stopped && !this->remote_stop_.exchange(false))
            {
                continue;
            }

            if (!this->handle_exit(exit))
            {
                break;
            }
        }
    }

    std::unique_ptr<x86_64_emulator> create_x86_64_emulator(const size_t vcpu_count)
    {
        return std::make_unique<umi_machine>(vcpu_count);
    }
}
