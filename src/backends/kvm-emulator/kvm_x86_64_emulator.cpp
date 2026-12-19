#define KVM_EMULATOR_IMPL
#include "kvm_x86_64_emulator.hpp"
#include "kvm_x86_64_common.hpp"
#include "kvm_exception_context.hpp"

#include <fcntl.h>
#include <linux/kvm.h>
#include <pthread.h>
// NOLINTNEXTLINE(hicpp-deprecated-headers,modernize-deprecated-headers): POSIX sigaction/SIGRTMIN are not in <csignal>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cpuid.h>
#include <immintrin.h>

#include <capstone/capstone.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <utils/finally.hpp>
#include <utils/object.hpp>

extern "C"
{
    extern const uint8_t sogen_kvm_coverage_handler_start[];
    extern const uint8_t sogen_kvm_coverage_breakpoint_handler[];
    extern const uint8_t sogen_kvm_coverage_debug_handler[];
    extern const uint8_t sogen_kvm_coverage_state_pointer[];
    extern const uint8_t sogen_kvm_coverage_table_pointer[];
    extern const uint8_t sogen_kvm_coverage_discovered_bitmap_pointer[];
    extern const uint8_t sogen_kvm_coverage_range_start[];
    extern const uint8_t sogen_kvm_coverage_range_end[];
    extern const uint8_t sogen_kvm_coverage_breakpoint_fallback[];
    extern const uint8_t sogen_kvm_coverage_debug_fallback[];
    extern const uint8_t sogen_kvm_coverage_fast_ret32_load[];
    extern const uint8_t sogen_kvm_coverage_fast_ret64_load[];
    extern const uint8_t sogen_kvm_coverage_restore_label[];
    extern const uint8_t sogen_kvm_coverage_handler_end[];
    extern const uint8_t sogen_kvm_static_coverage_handler_start[];
    extern const uint8_t sogen_kvm_static_coverage_breakpoint_handler[];
    extern const uint8_t sogen_kvm_static_coverage_state_pointer[];
    extern const uint8_t sogen_kvm_static_coverage_table_pointer[];
    extern const uint8_t sogen_kvm_static_coverage_table_mask[];
    extern const uint8_t sogen_kvm_static_coverage_breakpoint_fallback[];
    extern const uint8_t sogen_kvm_static_coverage_handler_end[];
}

#ifndef MSR_LSTAR
#define MSR_LSTAR 0xC0000082
#endif

#ifndef MSR_STAR
#define MSR_STAR 0xC0000081
#endif

#ifndef MSR_SYSCALL_MASK
#define MSR_SYSCALL_MASK 0xC0000084
#endif

namespace sogen::kvm
{
    namespace
    {
        using detail::classify_gp_register_access;
        using detail::execution_hook_entry;
        using detail::instruction_hook_entry;
        using detail::internal_page_table_base;
        using detail::is_page_aligned;
        using detail::make_segment;
        using detail::mapped_page;
        using detail::memory_access_hook_entry;
        using detail::mmio_region;
        using detail::page_size;

        constexpr uint32_t vp_index = 0;
        constexpr uint32_t breakpoint_interrupt = 3;
        constexpr int invalid_opcode_interrupt = 6;
        constexpr std::byte int3_opcode{0xCC};
        constexpr uint64_t syscall_instruction_size = 2;

        constexpr uintptr_t cache_line_size = 64;
        constexpr uint64_t guest_physical_page_base = 0x0000000100000000ull;
        constexpr uint64_t internal_virtual_memory_base = 0xFFFF800000000000ull;

        enum class coverage_patch_kind : uint8_t
        {
            none = 0,
            block = 1,
            transition = 2,
            block_transition = 3,
            one_shot_transition = 4,
            block_one_shot_transition = 5,
            frontier = 6,
        };

        constexpr uint64_t coverage_ring_size = 0x100000;
        constexpr uint64_t coverage_table_offset = coverage_ring_size;
        constexpr uint64_t coverage_table_entries = 524288;
        constexpr uint64_t coverage_table_entry_size = 32;
        constexpr uint64_t coverage_discovered_bitmap_offset = coverage_table_offset + coverage_table_entries * coverage_table_entry_size;
        constexpr uint64_t coverage_discovered_bitmap_size = 0x20000;
        constexpr uint64_t coverage_discovered_bitmap_bits = coverage_discovered_bitmap_size * 8;
        constexpr uint64_t coverage_state_size = coverage_discovered_bitmap_offset + coverage_discovered_bitmap_size;
        constexpr uint64_t coverage_record_capacity = (coverage_ring_size - 32) / 16;
        static_assert(coverage_record_capacity == 65534);
        static_assert(coverage_discovered_bitmap_bits == (uint64_t{1} << 20));
        constexpr uint64_t coverage_target_address_mask = 0x0000FFFFFFFFFFFFull;
        constexpr uint64_t coverage_target_sign_bit = 1ull << 47;
        constexpr uint64_t retired_coverage_table_address = UINT64_MAX;
        constexpr uint16_t coverage_saturation_selector = 0xFFFFu;
        constexpr size_t max_coverage_block_bytes = 256;

        struct guest_coverage_record
        {
            uint64_t address{};
            uint64_t encoded_target{};
        };

        static_assert(sizeof(guest_coverage_record) == 16);

        struct guest_coverage_table_entry
        {
            uint64_t address{};
            std::byte original{};
            coverage_patch_kind kind{};
            uint8_t transition_register{0xFF};
            uint8_t reserved0{};
            uint16_t same_target_hits{};
            uint16_t total_hits{};
            uint64_t transition_imm{};
            uint64_t last_target{UINT64_MAX};
        };

        static_assert(offsetof(guest_coverage_table_entry, transition_register) == 10);
        static_assert(offsetof(guest_coverage_table_entry, same_target_hits) == 12);
        static_assert(offsetof(guest_coverage_table_entry, total_hits) == 14);
        static_assert(offsetof(guest_coverage_table_entry, transition_imm) == 16);
        static_assert(offsetof(guest_coverage_table_entry, last_target) == 24);
        static_assert(sizeof(guest_coverage_table_entry) == coverage_table_entry_size);

        struct coverage_patch
        {
            std::byte original{};
            coverage_patch_kind kind{coverage_patch_kind::none};
            uint16_t code_selector{0x33};
        };

        struct coverage_block_info
        {
            size_t size{};
            uint16_t code_selector{0x33};
            bool fired{};
            std::optional<uint64_t> dynamic_transition{};
            bool dynamic_transition_is_return{};
        };

        struct execution_coverage_hook_entry
        {
            uint64_t address{};
            uint64_t size{};
            execution_coverage_callback callback{};
        };

        constexpr uint64_t static_coverage_state_size = 0x100000;
        constexpr uint64_t static_coverage_record_capacity = (static_coverage_state_size - 16) / sizeof(uint64_t);
        static_assert(static_coverage_record_capacity == 131070);

        struct static_coverage_table_entry
        {
            uint64_t address{};
            std::byte original{};
            uint8_t active{};
            std::array<uint8_t, 6> reserved{};
        };

        static_assert(sizeof(static_coverage_table_entry) == 16);
        static_assert(offsetof(static_coverage_table_entry, original) == 8);
        static_assert(offsetof(static_coverage_table_entry, active) == 9);

        struct static_coverage_block
        {
            uint64_t address{};
            uint32_t table_slot{};
            std::byte original{};
            bool fired{};
            bool detached{};
        };

        struct execution_hook_patch
        {
            std::byte original{};
            bool planted{};
        };

        bool instruction_has_group(const cs_insn& instruction, const uint8_t group)
        {
            if (instruction.detail == nullptr)
            {
                return false;
            }
            for (uint8_t i = 0; i < instruction.detail->groups_count; ++i)
            {
                if (instruction.detail->groups[i] == group)
                {
                    return true;
                }
            }
            return false;
        }

        constexpr bool coverage_kind_has_block(const coverage_patch_kind kind)
        {
            return kind == coverage_patch_kind::block || kind == coverage_patch_kind::block_transition ||
                   kind == coverage_patch_kind::block_one_shot_transition;
        }

        constexpr bool coverage_kind_has_transition(const coverage_patch_kind kind)
        {
            return kind == coverage_patch_kind::transition || kind == coverage_patch_kind::one_shot_transition ||
                   kind == coverage_patch_kind::block_transition || kind == coverage_patch_kind::block_one_shot_transition;
        }

        constexpr bool coverage_kind_is_one_shot_transition(const coverage_patch_kind kind)
        {
            return kind == coverage_patch_kind::one_shot_transition || kind == coverage_patch_kind::block_one_shot_transition;
        }

        // clflushopt is unordered, so consecutive evictions pipeline instead of serializing like clflush does
        // on every line; for the bulk flushes the GPU bridge issues before each submit that is a meaningful
        // win. It needs a target attribute to compile on a generic x86-64 build and is only selected when the
        // CPU advertises it at runtime. Both variants leave ordering to the caller's sfence.
        __attribute__((target("clflushopt"))) void flush_cache_lines_clflushopt(uintptr_t first, uintptr_t last)
        {
            for (auto line = first; line < last; line += cache_line_size)
            {
                _mm_clflushopt(reinterpret_cast<void*>(line));
            }
        }

        void flush_cache_lines_clflush(uintptr_t first, uintptr_t last)
        {
            for (auto line = first; line < last; line += cache_line_size)
            {
                _mm_clflush(reinterpret_cast<const void*>(line));
            }
        }

        bool supports_clflushopt()
        {
            unsigned int eax{};
            unsigned int ebx{};
            unsigned int ecx{};
            unsigned int edx{};
            return __get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) && (ebx & bit_CLFLUSHOPT) != 0;
        }

        // Evict the CPU cache for [base, base + size) and order the evictions before subsequent device access.
        void flush_cache_line_range(const void* base, size_t size)
        {
            if (base == nullptr || size == 0)
            {
                return;
            }

            const auto first = reinterpret_cast<uintptr_t>(base) & ~(cache_line_size - 1);
            const auto last = reinterpret_cast<uintptr_t>(base) + size;

            static const bool has_clflushopt = supports_clflushopt();
            if (has_clflushopt)
            {
                flush_cache_lines_clflushopt(first, last);
            }
            else
            {
                flush_cache_lines_clflush(first, last);
            }

            _mm_sfence();
        }

        // Synthetic exception delivery: guest exceptions are routed through an internal IDT whose
        // gates point at single-HLT stubs running at CPL0. The HLT exit identifies the vector, and
        // the run loop reconstructs the faulting context from the pushed exception frame.
        constexpr uint32_t exception_vector_count = 32;
        constexpr uint64_t exception_stub_stride = 8;
        constexpr uint16_t kernel_code_selector = 0x08; // 64-bit ring-0 code segment in the guest GDT
        constexpr uint16_t task_state_selector = 0x38;
        constexpr uint16_t tss_descriptor_limit = 0x67;
        constexpr uint8_t exception_ist_index = 1;
        constexpr uint8_t coverage_ist_index = 2;

        constexpr bool is_compat_code_selector(const uint16_t selector)
        {
            return selector != kernel_code_selector && (selector | 3u) != 0x33;
        }

        kvm_segment make_kernel_code_segment()
        {
            kvm_segment segment{};
            segment.base = 0;
            segment.limit = 0xFFFFFFFF;
            segment.selector = kernel_code_selector;
            segment.type = 0xB;
            segment.present = 1;
            segment.dpl = 0;
            segment.db = 0;
            segment.s = 1;
            segment.l = 1;
            segment.g = 1;
            segment.avl = 0;
            segment.unusable = 0;
            return segment;
        }

        bool exception_has_error_code(const uint32_t vector)
        {
            switch (vector)
            {
            case 8:  // #DF
            case 10: // #TS
            case 11: // #NP
            case 12: // #SS
            case 13: // #GP
            case 14: // #PF
            case 17: // #AC
            case 21: // #CP
                return true;
            default:
                return false;
            }
        }

        [[noreturn]] void throw_errno(const char* action)
        {
            std::ostringstream stream;
            stream << action << " failed: " << std::strerror(errno);
            throw std::runtime_error(stream.str());
        }

        void check_ioctl_result(const int rc, const char* action)
        {
            if (rc < 0)
            {
                throw_errno(action);
            }
        }

#if defined(KVM_SET_GUEST_DEBUG) && defined(KVM_GUESTDBG_ENABLE) && defined(KVM_GUESTDBG_SINGLESTEP)
        void enable_guest_single_step(const int vcpu_fd)
        {
            kvm_guest_debug debug{};
            debug.control = KVM_GUESTDBG_ENABLE | KVM_GUESTDBG_SINGLESTEP;
            check_ioctl_result(::ioctl(vcpu_fd, KVM_SET_GUEST_DEBUG, &debug), "KVM_SET_GUEST_DEBUG");
        }

        void clear_guest_debug_control_noexcept(const int vcpu_fd) noexcept
        {
            kvm_guest_debug debug{};
            (void)::ioctl(vcpu_fd, KVM_SET_GUEST_DEBUG, &debug);
        }
#else
        void enable_guest_single_step(const int)
        {
            throw std::runtime_error("KVM backend single-step requires KVM guest debug support");
        }

        void clear_guest_debug_control_noexcept(const int) noexcept
        {
        }
#endif

        class scoped_guest_debug
        {
          public:
            scoped_guest_debug(const int vcpu_fd, const bool enable)
                : vcpu_fd_(vcpu_fd),
                  active_(enable)
            {
                if (this->active_)
                {
                    enable_guest_single_step(this->vcpu_fd_);
                }
            }

            scoped_guest_debug(const scoped_guest_debug&) = delete;
            scoped_guest_debug& operator=(const scoped_guest_debug&) = delete;

            ~scoped_guest_debug()
            {
                if (this->active_)
                {
                    clear_guest_debug_control_noexcept(this->vcpu_fd_);
                }
            }

          private:
            int vcpu_fd_ = -1;
            bool active_ = false;
        };

        // No-op handler whose only purpose is to interrupt a blocking KVM_RUN ioctl so the
        // run loop can observe a pending stop request. Installed without SA_RESTART so the
        // ioctl returns EINTR instead of being silently restarted.
        void vcpu_kick_handler(int)
        {
        }

        int install_vcpu_kick_signal()
        {
            const int signal_number = SIGRTMIN;

            struct sigaction action{};

            action.sa_handler = vcpu_kick_handler;
            sigemptyset(&action.sa_mask);
            action.sa_flags = 0;

            if (sigaction(signal_number, &action, nullptr) != 0)
            {
                throw_errno("sigaction");
            }

            return signal_number;
        }

        int vcpu_kick_signal()
        {
            static const int signal_number = install_vcpu_kick_signal();
            return signal_number;
        }

        class file_descriptor
        {
          public:
            file_descriptor() = default;

            explicit file_descriptor(const int fd)
                : fd_(fd)
            {
            }

            file_descriptor(const file_descriptor&) = delete;
            file_descriptor& operator=(const file_descriptor&) = delete;

            file_descriptor(file_descriptor&& other) noexcept
                : fd_(std::exchange(other.fd_, -1))
            {
            }

            file_descriptor& operator=(file_descriptor&& other) noexcept
            {
                if (this != &other)
                {
                    this->reset();
                    this->fd_ = std::exchange(other.fd_, -1);
                }
                return *this;
            }

            ~file_descriptor()
            {
                this->reset();
            }

            int get() const
            {
                return this->fd_;
            }

            explicit operator bool() const
            {
                return this->fd_ >= 0;
            }

            void reset(const int fd = -1)
            {
                if (this->fd_ >= 0)
                {
                    ::close(this->fd_);
                }

                this->fd_ = fd;
            }

          private:
            int fd_ = -1;
        };

        struct mapped_run_deleter
        {
            size_t size = 0;

            void operator()(uint8_t* page) const
            {
                if (page != nullptr)
                {
                    ::munmap(page, this->size);
                }
            }
        };

        std::shared_ptr<uint8_t> allocate_backing_memory(const size_t size)
        {
            auto* raw_memory = static_cast<uint8_t*>(::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            if (raw_memory == MAP_FAILED)
            {
                if (errno == ENOMEM)
                {
                    throw std::bad_alloc();
                }
                throw_errno("mmap");
            }

            std::memset(raw_memory, 0, size);
            return std::shared_ptr<uint8_t>(raw_memory, mapped_run_deleter{size});
        }

        enum class register_kind
        {
            reg64,
            segment,
            table,
            fp,
            fp_control,
            fp_metadata,
            constant_zero,
            xmm_control,
            reg128,
        };

        enum class register_name
        {
            rax,
            rbx,
            rcx,
            rdx,
            rsi,
            rdi,
            rbp,
            rsp,
            rip,
            r8,
            r9,
            r10,
            r11,
            r12,
            r13,
            r14,
            r15,
            rflags,
            cs,
            ss,
            ds,
            es,
            fs,
            gs,
            ldtr,
            tr,
            gdtr,
            idtr,
            cr0,
            cr2,
            cr3,
            cr4,
            dr0,
            dr1,
            dr2,
            dr3,
            dr6,
            dr7,
            efer,
            xmm0,
            fp0,
            fp_control_status,
            xmm_control_status,
        };

        struct register_mapping
        {
            register_name name{};
            register_kind kind = register_kind::reg64;
            size_t logical_size = sizeof(uint64_t);
        };

        // 4 KiB matches the base KVM_GET_XSAVE region (kvm_xsave::region[1024]); large enough for
        // x87 + SSE + AVX state. uint32_t keeps it 4-byte aligned for the ioctl copy.
        using xsave_area = std::array<uint32_t, 1024>;

        struct register_snapshot
        {
            kvm_regs regs{};
            kvm_sregs sregs{};
            xsave_area xsave{};
            uint64_t lstar{};
            uint64_t star{};
            uint64_t sfmask{};
        };

        register_mapping map_register(x86_register reg);

        class kvm_x86_64_emulator final : public x86_64_emulator
        {
          public:
            kvm_x86_64_emulator()
            {
                this->kick_signal_ = vcpu_kick_signal();
                this->ensure_platform_support();
                this->configure_partition();
                this->configure_virtual_processor();
                this->initialize_long_mode_page_tables();
                this->initialize_virtual_processor_state();
                this->initialize_syscall_intercept_page();
                this->initialize_exception_handling();
            }

            ~kvm_x86_64_emulator() override
            {
                utils::reset_object_with_delayed_destruction(this->memory_write_hooks_);
                utils::reset_object_with_delayed_destruction(this->memory_read_hooks_);
                utils::reset_object_with_delayed_destruction(this->memory_execution_hooks_);
                utils::reset_object_with_delayed_destruction(this->execution_coverage_hooks_);
                utils::reset_object_with_delayed_destruction(this->memory_violation_hooks_);
                utils::reset_object_with_delayed_destruction(this->interrupt_hooks_);
                utils::reset_object_with_delayed_destruction(this->basic_block_hooks_);
                utils::reset_object_with_delayed_destruction(this->instruction_hooks_);

                if (this->cs_insn_ != nullptr)
                {
                    cs_free(this->cs_insn_, 1);
                    this->cs_insn_ = nullptr;
                }
                if (this->cs_handle_64_ != 0)
                {
                    cs_close(&this->cs_handle_64_);
                }
                if (this->cs_handle_32_ != 0)
                {
                    cs_close(&this->cs_handle_32_);
                }

#if defined(KVM_CAP_DIRTY_LOG_RING) && defined(KVM_RESET_DIRTY_RINGS)
                if (this->dirty_ring_ != nullptr)
                {
                    ::munmap(this->dirty_ring_, this->dirty_ring_size_ * sizeof(kvm_dirty_gfn));
                }
#endif

                if (this->run_ != nullptr)
                {
                    ::munmap(this->run_, this->vcpu_mmap_size_);
                }
            }

            bool read_descriptor_table(int reg, descriptor_table_register& table) override
            {
                if (reg != static_cast<int>(x86_register::gdtr) && reg != static_cast<int>(x86_register::idtr))
                {
                    return false;
                }

                const auto sregs = this->get_sregs();
                const auto& value =
                    get_table_register(sregs, reg == static_cast<int>(x86_register::gdtr) ? register_name::gdtr : register_name::idtr);
                table.base = value.base;
                table.limit = value.limit;
                return true;
            }

            void start(size_t count) override
            {
                if (count > 1)
                {
                    throw std::runtime_error("KVM backend does not support exact instruction counts greater than one yet");
                }

                const bool single_step = count == 1;
                const scoped_guest_debug guest_debug(this->vcpu_fd_.get(), single_step);

                this->stop_requested_ = false;
                this->vcpu_thread_.store(pthread_self(), std::memory_order_release);
                this->run_->immediate_exit = 0;

                const auto finish_run = utils::finally([this] {
                    this->settle_internal_trampolines_on_stop();
                    if (this->pending_execution_hook_rearm_)
                    {
                        const auto rearm_address = *this->pending_execution_hook_rearm_;
                        const bool had_tf = this->pending_execution_hook_rearm_had_tf_;
                        if (!had_tf)
                        {
                            auto regs = this->get_regs();
                            if ((regs.rflags & (uint64_t{1} << 8)) != 0)
                            {
                                regs.rflags &= ~(uint64_t{1} << 8);
                                this->set_regs(regs);
                            }
                        }
                        if (this->read_instruction_pointer() != rearm_address)
                        {
                            this->pending_execution_hook_rearm_.reset();
                            this->pending_execution_hook_rearm_had_tf_ = false;
                            if (this->execution_hook_patches_.contains(rearm_address))
                            {
                                this->plant_execution_hook_patch(rearm_address);
                            }
                        }
                    }
                    if (this->execution_coverage_hooks_.empty())
                    {
                        return;
                    }
                    if (!this->is_inside_coverage_handler(this->read_instruction_pointer()))
                    {
                        this->collect_execution_coverage();
                    }
                });

                // The access of a KVM_EXIT_MMIO is only carried out by the next KVM_RUN, on whatever register state the
                // vCPU holds then. Returning before that would hand the access to the next thread scheduled on this vCPU,
                // so a stop waits for one more KVM_RUN: stop sets immediate_exit, and KVM completes pending MMIO before it
                // honours immediate_exit.
                bool mmio_completion_pending = false;
                while (!this->stop_requested_ || mmio_completion_pending)
                {
                    const auto step_rip = this->read_instruction_pointer();
                    if (this->pending_execution_hook_rearm_ && *this->pending_execution_hook_rearm_ != step_rip &&
                        step_rip != this->iretq_trampoline_)
                    {
                        this->pending_execution_hook_rearm_.reset();
                        this->pending_execution_hook_rearm_had_tf_ = false;
                    }
                    this->ensure_execution_hook_patches_planted();

                    if (!this->static_coverage_active_ && !this->execution_coverage_hooks_.empty() &&
                        this->should_discover_coverage_block(step_rip) && !this->coverage_blocks_.contains(step_rip))
                    {
                        this->discover_reachable_coverage_blocks(step_rip, this->code_selector());
                    }

                    const bool is_guest_coverage_patch =
                        this->coverage_patches_.contains(step_rip) || this->has_active_static_coverage_patch(step_rip);
                    const bool is_execution_hook_patch = this->is_execution_hook_planted(step_rip);
                    const bool is_execution_hook_rearm =
                        this->pending_execution_hook_rearm_ && *this->pending_execution_hook_rearm_ == step_rip;
                    if (!is_guest_coverage_patch && !is_execution_hook_patch && !is_execution_hook_rearm &&
                        this->handle_pre_run_instruction())
                    {
                        this->run_memory_execution_hooks(step_rip);
                        if (single_step)
                        {
                            return;
                        }

                        continue;
                    }

                    if (!single_step && is_execution_hook_rearm)
                    {
                        auto regs = this->get_regs();
                        regs.rflags |= (uint64_t{1} << 8);
                        this->set_regs(regs);
                    }

                    if (!single_step && this->compat_entry_pending_)
                    {
                        this->compat_entry_pending_ = false;
                        this->prepare_compat_entry_trampoline();
                    }

                    this->refresh_mmio_pages();
                    this->flush_dirty_mappings();
                    const bool flushing_tlb = this->tlb_flush_needed_;
                    if (flushing_tlb)
                    {
                        this->tlb_flush_needed_ = false;
                        this->flush_translation_cache();
                    }
                    this->flush_register_cache();

                    this->kick_sent_.store(false, std::memory_order_release);
                    this->run_active_.store(true, std::memory_order_seq_cst);
                    if (this->stop_requested_.load(std::memory_order_seq_cst))
                    {
                        this->run_->immediate_exit = 1;
                    }
                    this->vcpu_events_may_be_dirty_ = true;
                    const auto rc = ::ioctl(this->vcpu_fd_.get(), KVM_RUN, 0);
                    this->run_active_.store(false, std::memory_order_release);
                    mmio_completion_pending = false;
                    this->dirty_ring_harvested_ = false;
                    this->invalidate_register_cache(rc == 0);

                    if (rc < 0 && flushing_tlb)
                    {
                        this->tlb_flush_needed_ = true;
                    }

                    if (rc == 0 && !this->execution_coverage_hooks_.empty())
                    {
                        if (!this->is_inside_coverage_handler(this->read_instruction_pointer()))
                        {
                            this->collect_execution_coverage();
                        }
                    }

                    if (rc < 0)
                    {
                        if (errno == EINTR && this->stop_requested_)
                        {
                            return;
                        }

                        if (errno == EINTR)
                        {
                            continue;
                        }

                        throw_errno("KVM_RUN");
                    }

                    switch (this->run_->exit_reason)
                    {
                    case KVM_EXIT_HLT: {
                        const auto rip = this->read_instruction_pointer();
                        if (this->syscall_hook_ && rip == (this->syscall_hook_page_ + 1))
                        {
                            // A completed SYSCALL->HLT transition leaves no pending/injected exception
                            // or interrupt shadow in KVM vcpu_events.
                            this->vcpu_events_may_be_dirty_ = false;
                            if (const auto executed_rip = this->handle_syscall_halt())
                            {
                                if (single_step)
                                {
                                    this->run_memory_execution_hooks(*executed_rip);
                                    return;
                                }

                                continue;
                            }

                            return;
                        }

                        const auto stub_end = this->exception_stub_page_ + exception_vector_count * exception_stub_stride;
                        if (rip > this->exception_stub_page_ && rip <= stub_end)
                        {
                            if (this->handle_exception_trap(rip))
                            {
                                this->clear_pending_exception_state();
                                continue;
                            }
                        }

                        return;
                    }
                    case KVM_EXIT_MMIO:
                        if (this->handle_mmio_exit())
                        {
                            mmio_completion_pending = true;
                            continue;
                        }

                        return;
                    case KVM_EXIT_EXCEPTION:
                        if (this->handle_exception(this->run_->ex.exception, this->run_->ex.error_code))
                        {
                            this->clear_pending_exception_state();
                            continue;
                        }

                        return;
                    case KVM_EXIT_DEBUG:
                        if (single_step)
                        {
                            this->run_memory_execution_hooks(step_rip);
                            return;
                        }

                        if (this->handle_debug_exit())
                        {
                            continue;
                        }

                        return;
                    case KVM_EXIT_INTR:
                        if (this->stop_requested_)
                        {
                            return;
                        }

                        continue;
#if defined(KVM_EXIT_DIRTY_RING_FULL)
                    case KVM_EXIT_DIRTY_RING_FULL:
                        this->dirty_ring_harvested_ = false;
                        this->ensure_dirty_ring_harvested();
                        continue;
#endif
                    case KVM_EXIT_SHUTDOWN:
                        throw std::runtime_error("KVM guest triple-faulted (SHUTDOWN) at " +
                                                 std::to_string(this->read_instruction_pointer()));
                    case KVM_EXIT_FAIL_ENTRY:
                        throw std::runtime_error("KVM vCPU failed to enter guest mode");
                    case KVM_EXIT_INTERNAL_ERROR:
                        throw std::runtime_error("KVM reported an internal error");
                    default:
                        throw std::runtime_error("Unhandled KVM exit reason: " + std::to_string(this->run_->exit_reason));
                    }
                }
            }

            void stop() override
            {
                this->stop_requested_.store(true, std::memory_order_seq_cst);

                if (this->run_ != nullptr)
                {
                    // Honoured at the next KVM_RUN entry; covers the race where the vCPU has not
                    // entered guest mode yet.
                    this->run_->immediate_exit = 1;
                }

                if (this->run_active_.load(std::memory_order_seq_cst) && !this->kick_sent_.exchange(true, std::memory_order_acq_rel))
                {
                    // The vCPU may already be executing guest code, where immediate_exit no longer
                    // applies. Signal the vCPU thread once per KVM_RUN to force it to return EINTR.
                    pthread_kill(this->vcpu_thread_.load(std::memory_order_acquire), this->kick_signal_);
                }
            }

            size_t read_raw_register(int reg, void* value, size_t size) override
            {
                const auto xreg = static_cast<x86_register>(reg);
                const auto mapping = map_register(xreg);

                switch (mapping.kind)
                {
                case register_kind::reg64: {
                    if (mapping.name == register_name::efer || mapping.name == register_name::cr0 || mapping.name == register_name::cr2 ||
                        mapping.name == register_name::cr3 || mapping.name == register_name::cr4)
                    {
                        const auto sregs = this->get_sregs();
                        const void* source = nullptr;
                        switch (mapping.name)
                        {
                        case register_name::efer:
                            source = &sregs.efer;
                            break;
                        case register_name::cr0:
                            source = &sregs.cr0;
                            break;
                        case register_name::cr2:
                            source = &sregs.cr2;
                            break;
                        case register_name::cr3:
                            source = &sregs.cr3;
                            break;
                        case register_name::cr4:
                            source = &sregs.cr4;
                            break;
                        default:
                            break;
                        }
                        std::memcpy(value, source, (std::min)(size, sizeof(uint64_t)));
                        return size;
                    }

                    if (mapping.name == register_name::dr0 || mapping.name == register_name::dr1 || mapping.name == register_name::dr2 ||
                        mapping.name == register_name::dr3 || mapping.name == register_name::dr6 || mapping.name == register_name::dr7)
                    {
                        const auto debugregs = this->get_debugregs();
                        const void* source = nullptr;
                        switch (mapping.name)
                        {
                        case register_name::dr0:
                            source = &debugregs.db[0];
                            break;
                        case register_name::dr1:
                            source = &debugregs.db[1];
                            break;
                        case register_name::dr2:
                            source = &debugregs.db[2];
                            break;
                        case register_name::dr3:
                            source = &debugregs.db[3];
                            break;
                        case register_name::dr6:
                            source = &debugregs.dr6;
                            break;
                        case register_name::dr7:
                            source = &debugregs.dr7;
                            break;
                        default:
                            break;
                        }
                        std::memcpy(value, source, (std::min)(size, sizeof(uint64_t)));
                        return size;
                    }

                    const auto regs = this->get_regs();
                    const auto* reg_ptr = get_gp_register_pointer(regs, mapping.name);
                    if (const auto access = classify_gp_register_access(xreg))
                    {
                        const auto narrowed = *reg_ptr >> (access->offset * 8);
                        std::memcpy(value, &narrowed, (std::min)(size, access->width));
                    }
                    else
                    {
                        std::memcpy(value, reg_ptr, (std::min)(size, sizeof(*reg_ptr)));
                    }
                    return size;
                }
                case register_kind::segment: {
                    const auto sregs = this->get_sregs();
                    const auto& segment = get_segment_register(sregs, mapping.name);
                    if (xreg == x86_register::fs_base || xreg == x86_register::gs_base)
                    {
                        std::memcpy(value, &segment.base, (std::min)(size, sizeof(segment.base)));
                    }
                    else
                    {
                        std::memcpy(value, &segment.selector, (std::min)(size, sizeof(segment.selector)));
                    }
                    return size;
                }
                case register_kind::table: {
                    const auto sregs = this->get_sregs();
                    const auto& table = get_table_register(sregs, mapping.name);
                    std::memcpy(value, &table, (std::min)(size, sizeof(table)));
                    return size;
                }
                case register_kind::fp: {
                    const auto fpu = this->get_fpu();
                    const auto* fp = get_fp_register_pointer(fpu, mapping.name);
                    std::memcpy(value, fp, (std::min)(size, size_t{16}));
                    return size;
                }
                case register_kind::fp_control: {
                    const auto fpu = this->get_fpu();
                    if (xreg == x86_register::fpcw)
                    {
                        std::memcpy(value, &fpu.fcw, (std::min)(size, sizeof(fpu.fcw)));
                    }
                    else if (xreg == x86_register::fpsw)
                    {
                        std::memcpy(value, &fpu.fsw, (std::min)(size, sizeof(fpu.fsw)));
                    }
                    else
                    {
                        const auto fp_tag = static_cast<uint16_t>(fpu.ftwx);
                        std::memcpy(value, &fp_tag, (std::min)(size, sizeof(fp_tag)));
                    }
                    return size;
                }
                case register_kind::fp_metadata: {
                    const auto fpu = this->get_fpu();
                    const void* source = &fpu.last_dp;
                    if (xreg == x86_register::fop)
                    {
                        source = &fpu.last_opcode;
                    }
                    else if (xreg == x86_register::fip)
                    {
                        source = &fpu.last_ip;
                    }
                    std::memcpy(value, source, (std::min)(size, mapping.logical_size));
                    return size;
                }
                case register_kind::constant_zero:
                    std::memset(value, 0, size);
                    return size;
                case register_kind::xmm_control: {
                    const auto fpu = this->get_fpu();
                    std::memcpy(value, &fpu.mxcsr, (std::min)(size, sizeof(fpu.mxcsr)));
                    return size;
                }
                case register_kind::reg128: {
                    const auto fpu = this->get_fpu();
                    const auto* xmm = get_xmm_register_pointer(fpu, mapping.name);
                    std::memcpy(value, xmm, (std::min)(size, size_t{16}));
                    return size;
                }
                }

                return size;
            }

            size_t write_raw_register(int reg, const void* value, size_t size) override
            {
                const auto xreg = static_cast<x86_register>(reg);
                const auto mapping = map_register(xreg);

                switch (mapping.kind)
                {
                case register_kind::reg64: {
                    if (mapping.name == register_name::efer || mapping.name == register_name::cr0 || mapping.name == register_name::cr2 ||
                        mapping.name == register_name::cr3 || mapping.name == register_name::cr4)
                    {
                        auto sregs = this->get_sregs();
                        void* target = nullptr;
                        switch (mapping.name)
                        {
                        case register_name::efer:
                            target = &sregs.efer;
                            break;
                        case register_name::cr0:
                            target = &sregs.cr0;
                            break;
                        case register_name::cr2:
                            target = &sregs.cr2;
                            break;
                        case register_name::cr3:
                            target = &sregs.cr3;
                            break;
                        case register_name::cr4:
                            target = &sregs.cr4;
                            break;
                        default:
                            break;
                        }
                        std::memcpy(target, value, (std::min)(size, sizeof(uint64_t)));
                        this->set_sregs(sregs);
                        return size;
                    }

                    if (mapping.name == register_name::dr0 || mapping.name == register_name::dr1 || mapping.name == register_name::dr2 ||
                        mapping.name == register_name::dr3 || mapping.name == register_name::dr6 || mapping.name == register_name::dr7)
                    {
                        auto debugregs = this->get_debugregs();
                        void* target = nullptr;
                        switch (mapping.name)
                        {
                        case register_name::dr0:
                            target = &debugregs.db[0];
                            break;
                        case register_name::dr1:
                            target = &debugregs.db[1];
                            break;
                        case register_name::dr2:
                            target = &debugregs.db[2];
                            break;
                        case register_name::dr3:
                            target = &debugregs.db[3];
                            break;
                        case register_name::dr6:
                            target = &debugregs.dr6;
                            break;
                        case register_name::dr7:
                            target = &debugregs.dr7;
                            break;
                        default:
                            break;
                        }
                        std::memcpy(target, value, (std::min)(size, sizeof(uint64_t)));
                        this->set_debugregs(debugregs);
                        return size;
                    }

                    auto regs = this->get_regs();
                    auto* reg_ptr = get_gp_register_pointer(regs, mapping.name);
                    if (const auto access = classify_gp_register_access(xreg))
                    {
                        uint64_t incoming = 0;
                        std::memcpy(&incoming, value, (std::min)(size, access->width));

                        if (access->zero_extend_32)
                        {
                            *reg_ptr = static_cast<uint32_t>(incoming);
                        }
                        else if (access->width >= sizeof(*reg_ptr))
                        {
                            *reg_ptr = incoming;
                        }
                        else
                        {
                            const auto mask = ((uint64_t{1} << (access->width * 8)) - 1) << (access->offset * 8);
                            *reg_ptr = (*reg_ptr & ~mask) | ((incoming << (access->offset * 8)) & mask);
                        }
                    }
                    else
                    {
                        std::memcpy(reg_ptr, value, (std::min)(size, sizeof(*reg_ptr)));
                    }

                    this->set_regs(regs);
                    return size;
                }
                case register_kind::segment: {
                    auto sregs = this->get_sregs();
                    auto& segment = get_segment_register(sregs, mapping.name);
                    if (xreg == x86_register::fs_base || xreg == x86_register::gs_base)
                    {
                        std::memcpy(&segment.base, value, (std::min)(size, sizeof(segment.base)));
                    }
                    else
                    {
                        uint16_t selector{};
                        std::memcpy(&selector, value, (std::min)(size, sizeof(selector)));
                        if (mapping.name == register_name::cs)
                        {
                            segment = detail::make_segment(selector, true, (selector & 3u) == 3u);
                            this->compat_entry_pending_ = is_compat_code_selector(selector);
                        }
                        else
                        {
                            segment.selector = selector;
                        }
                    }
                    this->set_sregs(sregs);
                    return size;
                }
                case register_kind::table: {
                    auto sregs = this->get_sregs();
                    auto& table = get_table_register(sregs, mapping.name);
                    std::memcpy(&table, value, (std::min)(size, sizeof(table)));
                    this->set_sregs(sregs);
                    return size;
                }
                case register_kind::fp: {
                    auto fpu = this->get_fpu();
                    auto* fp = get_fp_register_pointer(fpu, mapping.name);
                    std::memcpy(fp, value, (std::min)(size, size_t{16}));
                    this->set_fpu(fpu);
                    return size;
                }
                case register_kind::fp_control: {
                    auto fpu = this->get_fpu();
                    if (xreg == x86_register::fpcw)
                    {
                        std::memcpy(&fpu.fcw, value, (std::min)(size, sizeof(fpu.fcw)));
                    }
                    else if (xreg == x86_register::fpsw)
                    {
                        std::memcpy(&fpu.fsw, value, (std::min)(size, sizeof(fpu.fsw)));
                    }
                    else
                    {
                        uint16_t fp_tag{};
                        std::memcpy(&fp_tag, value, (std::min)(size, sizeof(fp_tag)));
                        fpu.ftwx = static_cast<uint8_t>(fp_tag);
                    }
                    this->set_fpu(fpu);
                    return size;
                }
                case register_kind::fp_metadata: {
                    auto fpu = this->get_fpu();
                    void* target = &fpu.last_dp;
                    if (xreg == x86_register::fop)
                    {
                        target = &fpu.last_opcode;
                    }
                    else if (xreg == x86_register::fip)
                    {
                        target = &fpu.last_ip;
                    }
                    std::memcpy(target, value, (std::min)(size, mapping.logical_size));
                    this->set_fpu(fpu);
                    return size;
                }
                case register_kind::constant_zero:
                    return size;
                case register_kind::xmm_control: {
                    auto fpu = this->get_fpu();
                    std::memcpy(&fpu.mxcsr, value, (std::min)(size, sizeof(fpu.mxcsr)));
                    this->set_fpu(fpu);
                    return size;
                }
                case register_kind::reg128: {
                    auto fpu = this->get_fpu();
                    auto* xmm = get_xmm_register_pointer(fpu, mapping.name);
                    std::memcpy(xmm, value, (std::min)(size, size_t{16}));
                    this->set_fpu(fpu);
                    return size;
                }
                }

                return size;
            }

            void read_floating_point_state(floating_point_state& state) override
            {
                const auto fpu = this->get_fpu();
                state.control_word = fpu.fcw;
                state.status_word = fpu.fsw;
                state.tag_word = fpu.ftwx;
                state.mxcsr = fpu.mxcsr;
                for (size_t i = 0; i < state.st.size(); ++i)
                {
                    std::memcpy(state.st[i].data(), fpu.fpr[i], state.st[i].size());
                }
                for (size_t i = 0; i < state.xmm.size(); ++i)
                {
                    std::memcpy(state.xmm[i].data(), fpu.xmm[i], state.xmm[i].size());
                }
            }

            void write_floating_point_state(const floating_point_state& state) override
            {
                if (this->xcr0_mask_ != 0)
                {
                    auto xsave = this->get_xsave();
                    auto* raw = reinterpret_cast<uint8_t*>(xsave.data());
                    const auto ftwx = static_cast<uint8_t>(state.tag_word);
                    std::memcpy(raw + 0, &state.control_word, sizeof(state.control_word));
                    std::memcpy(raw + 2, &state.status_word, sizeof(state.status_word));
                    raw[4] = ftwx;
                    raw[5] = 0;
                    std::memcpy(raw + 24, &state.mxcsr, sizeof(state.mxcsr));
                    for (size_t i = 0; i < state.st.size(); ++i)
                    {
                        std::memcpy(raw + 32 + i * 16, state.st[i].data(), state.st[i].size());
                    }
                    for (size_t i = 0; i < state.xmm.size(); ++i)
                    {
                        std::memcpy(raw + 160 + i * 16, state.xmm[i].data(), state.xmm[i].size());
                    }
                    uint64_t xstate_bv{};
                    std::memcpy(&xstate_bv, raw + 512, sizeof(xstate_bv));
                    xstate_bv |= 0x3ull;
                    std::memcpy(raw + 512, &xstate_bv, sizeof(xstate_bv));
                    this->set_xsave(xsave);
                    return;
                }

                auto fpu = this->get_fpu();
                fpu.fcw = state.control_word;
                fpu.fsw = state.status_word;
                fpu.ftwx = static_cast<uint8_t>(state.tag_word);
                fpu.mxcsr = state.mxcsr;
                for (size_t i = 0; i < state.st.size(); ++i)
                {
                    std::memcpy(fpu.fpr[i], state.st[i].data(), state.st[i].size());
                }
                for (size_t i = 0; i < state.xmm.size(); ++i)
                {
                    std::memcpy(fpu.xmm[i], state.xmm[i].data(), state.xmm[i].size());
                }
                this->set_fpu(fpu);
            }

            std::vector<std::byte> save_registers() const override
            {
                register_snapshot snapshot{};
                snapshot.regs = this->get_regs();
                snapshot.sregs = this->get_sregs();
                snapshot.xsave = this->get_xsave();
                if (!this->syscall_msrs_cached_)
                {
                    this->cached_star_ = this->get_msr(MSR_STAR);
                    this->cached_lstar_ = this->get_msr(MSR_LSTAR);
                    this->cached_sfmask_ = this->get_msr(MSR_SYSCALL_MASK);
                    this->syscall_msrs_cached_ = true;
                }
                snapshot.star = this->cached_star_;
                snapshot.lstar = this->cached_lstar_;
                snapshot.sfmask = this->cached_sfmask_;

                std::vector<std::byte> bytes(sizeof(snapshot));
                std::memcpy(bytes.data(), &snapshot, sizeof(snapshot));
                return bytes;
            }

            void restore_registers(const std::vector<std::byte>& register_data) override
            {
                if (register_data.size() != sizeof(register_snapshot))
                {
                    throw std::runtime_error("Unexpected KVM register snapshot size");
                }

                register_snapshot snapshot{};
                std::memcpy(&snapshot, register_data.data(), sizeof(snapshot));
                snapshot.sregs.efer |= (1ull << 11); // NXE
                this->set_regs(snapshot.regs);
                this->set_sregs(snapshot.sregs);
                this->set_xsave(snapshot.xsave);
                if (!this->syscall_msrs_cached_ || this->cached_star_ != snapshot.star)
                {
                    this->set_msr(MSR_STAR, snapshot.star);
                    this->cached_star_ = snapshot.star;
                }
                if (!this->syscall_msrs_cached_ || this->cached_lstar_ != snapshot.lstar)
                {
                    this->set_msr(MSR_LSTAR, snapshot.lstar);
                    this->cached_lstar_ = snapshot.lstar;
                }
                if (!this->syscall_msrs_cached_ || this->cached_sfmask_ != snapshot.sfmask)
                {
                    this->set_msr(MSR_SYSCALL_MASK, snapshot.sfmask);
                    this->cached_sfmask_ = snapshot.sfmask;
                }
                this->syscall_msrs_cached_ = true;
                if (this->pending_writable_exec_page_replant_)
                {
                    const auto page_va = *this->pending_writable_exec_page_replant_;
                    this->pending_writable_exec_page_replant_.reset();
                    this->pending_writable_exec_page_had_tf_ = false;
                    this->replant_execution_hooks_on_page(page_va);
                }
                this->pending_execution_hook_rearm_.reset();
                this->pending_execution_hook_rearm_had_tf_ = false;
                this->compat_entry_pending_ = is_compat_code_selector(snapshot.sregs.cs.selector);
                if (this->pending_writable_exec_page_replant_)
                {
                    const auto page_va = *this->pending_writable_exec_page_replant_;
                    const bool had_tf = this->pending_writable_exec_page_had_tf_;
                    this->pending_writable_exec_page_replant_.reset();
                    this->pending_writable_exec_page_had_tf_ = false;
                    this->replant_execution_hooks_on_page(page_va);
                    if (!had_tf)
                    {
                        auto regs = this->get_regs();
                        if ((regs.rflags & (uint64_t{1} << 8)) != 0)
                        {
                            regs.rflags &= ~(uint64_t{1} << 8);
                            this->set_regs(regs);
                        }
                    }
                }

                this->clear_pending_exception_state();
            }

            bool has_violation() const override
            {
                return false;
            }

            bool supports_instruction_counting() const override
            {
                return false;
            }

            bool is_stop_thread_safe() const override
            {
                return true;
            }

            bool supports_multiple_vcpus() const override
            {
                // KVM could support multiple vCPUs per VM, but the backend is
                // single-vCPU for now (docs/multi-vcpu-design.md, Phase 5).
                return false;
            }

            std::string get_name() const override
            {
                return "Linux KVM";
            }

            void set_segment_base(x86_register base, pointer_type value) override
            {
                auto sregs = this->get_sregs();
                auto& segment = get_segment_register(sregs, map_register(base).name);
                segment.base = value;
                this->set_sregs(sregs);
            }

            pointer_type get_segment_base(x86_register base) override
            {
                const auto sregs = this->get_sregs();
                return get_segment_register(sregs, map_register(base).name).base;
            }

            void load_gdt(pointer_type address, uint32_t limit) override
            {
                auto sregs = this->get_sregs();
                sregs.gdt.base = address;
                sregs.gdt.limit = static_cast<uint16_t>(limit);
                this->set_sregs(sregs);
                this->install_exception_gdt_entries();
            }

            void read_memory(uint64_t address, void* data, size_t size) const override
            {
                if (!this->try_read_memory(address, data, size))
                {
                    throw std::runtime_error("Failed to read KVM guest memory");
                }
            }

            bool try_read_memory(uint64_t address, void* data, size_t size) const override
            {
                if (!detail::access_memory(this->mapped_pages_, address, data, size, false))
                {
                    return false;
                }

                if (!this->coverage_patches_.empty() && size > 0)
                {
                    auto* const bytes = static_cast<std::byte*>(data);
                    for (auto it = this->coverage_patches_.lower_bound(address);
                         it != this->coverage_patches_.end() && it->first - address < size; ++it)
                    {
                        bytes[it->first - address] = it->second.original;
                    }
                }

                if (!this->static_coverage_blocks_.empty() && size > 0)
                {
                    auto* const bytes = static_cast<std::byte*>(data);
                    for (auto it = this->lower_bound_static_coverage_block(address);
                         it != this->static_coverage_blocks_.end() && it->address - address < size; ++it)
                    {
                        if (!it->fired && !it->detached)
                        {
                            bytes[it->address - address] = it->original;
                        }
                    }
                }

                if (!this->execution_hook_patches_.empty() && size > 0)
                {
                    auto* const bytes = static_cast<std::byte*>(data);
                    for (auto it = this->execution_hook_patches_.lower_bound(address);
                         it != this->execution_hook_patches_.end() && it->first - address < size; ++it)
                    {
                        if (it->second.planted)
                        {
                            bytes[it->first - address] = it->second.original;
                        }
                    }
                }

                return true;
            }

            void write_memory(uint64_t address, const void* data, size_t size) override
            {
                if (!this->try_write_memory(address, data, size))
                {
                    throw std::runtime_error("Failed to write KVM guest memory");
                }
            }

            bool try_write_memory(uint64_t address, const void* data, size_t size) override
            {
                std::vector<std::pair<uint64_t, std::byte>> saved_originals{};
                if (!this->coverage_patches_.empty() && size > 0)
                {
                    const auto* const bytes = static_cast<const std::byte*>(data);
                    for (auto it = this->coverage_patches_.lower_bound(address);
                         it != this->coverage_patches_.end() && it->first - address < size; ++it)
                    {
                        saved_originals.emplace_back(it->first, it->second.original);
                        it->second.original = bytes[it->first - address];
                    }
                }

                std::vector<std::pair<size_t, std::byte>> saved_static_originals{};
                if (!this->static_coverage_blocks_.empty() && size > 0)
                {
                    const auto* const bytes = static_cast<const std::byte*>(data);
                    for (auto it = this->lower_bound_static_coverage_block(address);
                         it != this->static_coverage_blocks_.end() && it->address - address < size; ++it)
                    {
                        if (!it->fired && !it->detached)
                        {
                            saved_static_originals.emplace_back(static_cast<size_t>(it - this->static_coverage_blocks_.begin()),
                                                                it->original);
                            it->original = bytes[it->address - address];
                        }
                    }
                }

                std::vector<std::pair<uint64_t, std::byte>> saved_execution_originals{};
                if (!this->execution_hook_patches_.empty() && size > 0)
                {
                    const auto* const bytes = static_cast<const std::byte*>(data);
                    for (auto it = this->execution_hook_patches_.lower_bound(address);
                         it != this->execution_hook_patches_.end() && it->first - address < size; ++it)
                    {
                        if (it->second.planted)
                        {
                            saved_execution_originals.emplace_back(it->first, it->second.original);
                            it->second.original = bytes[it->first - address];
                        }
                    }
                }

                if (!detail::access_memory(this->mapped_pages_, address, const_cast<void*>(data), size, true))
                {
                    for (const auto& [patch_address, original] : saved_originals)
                    {
                        if (const auto it = this->coverage_patches_.find(patch_address); it != this->coverage_patches_.end())
                        {
                            it->second.original = original;
                        }
                    }
                    for (const auto& [index, original] : saved_static_originals)
                    {
                        this->static_coverage_blocks_[index].original = original;
                    }
                    for (const auto& [patch_address, original] : saved_execution_originals)
                    {
                        if (const auto it = this->execution_hook_patches_.find(patch_address); it != this->execution_hook_patches_.end())
                        {
                            it->second.original = original;
                        }
                    }
                    return false;
                }

                if (!saved_static_originals.empty())
                {
                    auto* const table = this->static_coverage_table();
                    for (const auto& [index, _] : saved_static_originals)
                    {
                        auto& block = this->static_coverage_blocks_[index];
                        if (block.original == int3_opcode)
                        {
                            block.fired = true;
                            if (table != nullptr)
                            {
                                table[block.table_slot].active = 0;
                            }
                            if (const auto page_va = detail::align_down_to_page(block.address);
                                this->rwx_write_protected_pages_.contains(page_va))
                            {
                                this->sync_patched_page_write_protection(page_va);
                            }
                        }
                        else if (!this->execution_hook_patches_.contains(block.address))
                        {
                            if (table != nullptr)
                            {
                                table[block.table_slot].original = block.original;
                                table[block.table_slot].active = 1;
                            }
                            auto opcode = int3_opcode;
                            (void)detail::access_memory(this->mapped_pages_, block.address, &opcode, 1, true);
                        }
                    }
                }

                for (const auto& [patch_address, _] : saved_originals)
                {
                    const auto it = this->coverage_patches_.find(patch_address);
                    if (it == this->coverage_patches_.end())
                    {
                        continue;
                    }

                    if (it->second.original == int3_opcode)
                    {
                        this->retire_guest_coverage_patch(patch_address);
                        this->coverage_patches_.erase(it);
                    }
                    else if (!this->execution_hook_patches_.contains(patch_address))
                    {
                        this->saturated_coverage_transitions_.erase(patch_address);
                        if (this->set_guest_coverage_patch(patch_address, it->second.original, it->second.kind, it->second.code_selector))
                        {
                            auto opcode = int3_opcode;
                            (void)detail::access_memory(this->mapped_pages_, patch_address, &opcode, 1, true);
                        }
                        else
                        {
                            this->coverage_patches_.erase(it);
                        }
                    }
                }

                for (const auto& [patch_address, _] : saved_execution_originals)
                {
                    const auto it = this->execution_hook_patches_.find(patch_address);
                    if (it != this->execution_hook_patches_.end() && it->second.planted)
                    {
                        auto opcode = int3_opcode;
                        (void)detail::access_memory(this->mapped_pages_, patch_address, &opcode, 1, true);
                    }
                }

                this->mark_dirty_range(address, size);
                return true;
            }

            bool enable_dirty_page_tracking() override
            {
                if (!this->manual_dirty_log_ && this->dirty_ring_ == nullptr)
                {
                    return false;
                }

                if (!this->log_dirty_pages_)
                {
                    this->log_dirty_pages_ = true;
                    this->rebuild_mappings();
                    this->flush_dirty_mappings();
                }

                return true;
            }

            bool get_dirty_pages(const uint64_t address, const size_t pages, uint8_t* const bitmap) override
            {
                if (!this->log_dirty_pages_)
                {
                    return false;
                }

                this->ensure_dirty_ring_harvested();

                auto slot = this->current_slots_.cend();
                uint64_t slot_end = 0;
                auto page_it = this->mapped_pages_.end();

                for (size_t i = 0; i < pages; ++i)
                {
                    const auto page_base = detail::align_down_to_page(address + i * page_size);
                    if (page_it != this->mapped_pages_.end() && std::next(page_it) != this->mapped_pages_.end() &&
                        std::next(page_it)->first == page_base)
                    {
                        ++page_it;
                    }
                    else
                    {
                        page_it = this->mapped_pages_.find(page_base);
                    }

                    const auto physical =
                        page_it != this->mapped_pages_.end() && page_it->second ? page_it->second->physical_page : std::nullopt;
                    if (!physical || slot == this->current_slots_.cend() || *physical < slot->first || *physical >= slot_end)
                    {
                        slot = physical ? this->find_memslot(*physical) : this->current_slots_.cend();
                        slot_end = slot != this->current_slots_.cend() ? slot->first + slot->second.size : 0;
                    }

                    if (slot == this->current_slots_.cend())
                    {
                        bitmap[i] = 1;
                        continue;
                    }

                    if (this->dirty_ring_ == nullptr && !this->queried_slots_.contains(slot->first))
                    {
                        this->query_dirty_slot(slot->first, slot->second.id, slot->second.size);
                        this->queried_slots_.insert(slot->first);
                    }

                    bitmap[i] = (this->dirty_gpas_.contains(*physical) || this->permanent_dirty_.contains(*physical)) ? 1 : 0;
                }

                return true;
            }

            bool get_dirty_page_addresses(std::vector<uint64_t>& addresses) override
            {
                if (!this->log_dirty_pages_)
                {
                    return false;
                }

                this->ensure_dirty_ring_harvested();

                if (this->dirty_ring_ == nullptr)
                {
                    for (const auto& [gpa, slot] : this->current_slots_)
                    {
                        if ((slot.flags & KVM_MEM_LOG_DIRTY_PAGES) != 0 && !this->queried_slots_.contains(gpa))
                        {
                            this->query_dirty_slot(gpa, slot.id, slot.size);
                            this->queried_slots_.insert(gpa);
                        }
                    }
                }

                addresses.clear();
                addresses.reserve(this->dirty_gpas_.size() + this->permanent_dirty_.size());
                const auto append_gpa = [&](const uint64_t gpa) {
                    const auto it = this->gpa_pages_.find(gpa);
                    if (it != this->gpa_pages_.end() && it->second != nullptr && it->second->active_guest_mapping &&
                        it->second->guest_address != 0)
                    {
                        addresses.push_back(it->second->guest_address);
                    }
                };
                for (const auto gpa : this->dirty_gpas_)
                {
                    append_gpa(gpa);
                }
                for (const auto gpa : this->permanent_dirty_)
                {
                    append_gpa(gpa);
                }
                return true;
            }

            void clear_dirty_pages() override
            {
                if (!this->log_dirty_pages_)
                {
                    return;
                }

                this->ensure_dirty_ring_harvested();

                if (this->dirty_ring_ == nullptr && this->manual_dirty_log_)
                {
                    for (const auto& [_, slot] : this->current_slots_)
                    {
                        if ((slot.flags & KVM_MEM_LOG_DIRTY_PAGES) != 0)
                        {
                            this->clear_dirty_slot(static_cast<uint32_t>(slot.id), slot.size);
                        }
                    }
                }

                this->dirty_gpas_.clear();
                this->queried_slots_.clear();
                this->dirty_ring_harvested_ = false;
            }

            bool unmap_memory_keeping(const uint64_t address, const size_t size) override
            {
                if (!is_page_aligned(address) || !is_page_aligned(size))
                {
                    throw std::runtime_error("KVM memory unmappings must be page aligned");
                }

                if (!this->coverage_patches_.empty() || !this->coverage_blocks_.empty())
                {
                    this->erase_coverage_range(address, size, true);
                }

                if (!this->static_coverage_blocks_.empty())
                {
                    this->erase_static_coverage_range(address, size, true);
                }

                if (!this->execution_hook_patches_.empty())
                {
                    this->unplant_execution_hook_range(address, size);
                }

                for (size_t offset = 0; offset < size; offset += page_size)
                {
                    const auto guest_address = address + offset;
                    this->rwx_write_protected_pages_.erase(guest_address);
                    this->dynamic_coverage_retired_pages_.erase(guest_address);
                    const auto entry = this->mapped_pages_.find(guest_address);
                    if (entry == this->mapped_pages_.end() || !entry->second)
                    {
                        continue;
                    }

                    if (entry->second->physical_page)
                    {
                        const auto physical_page = *entry->second->physical_page;
                        if (this->coverage_writable_gpas_.erase(physical_page) != 0)
                        {
                            this->rebuild_mappings_range(physical_page, physical_page + page_size);
                        }
                    }

                    if (auto* const pte = detail::find_page_table_entry(this->page_table_views_, this->pml4_gpa_, guest_address);
                        pte != nullptr && (*pte & detail::page_table_entry_present) != 0)
                    {
                        *pte = 0;
                        this->tlb_flush_needed_ = true;
                    }

                    entry->second->active_guest_mapping = false;
                    if (const auto existing = this->kept_pages_.find(guest_address); existing != this->kept_pages_.end())
                    {
                        this->release_detached_page(std::move(existing->second));
                        existing->second = std::move(entry->second);
                    }
                    else
                    {
                        this->kept_pages_.emplace(guest_address, std::move(entry->second));
                    }
                    this->mapped_pages_.erase(entry);
                }

                for (auto it = this->mmio_regions_.begin(); it != this->mmio_regions_.end();)
                {
                    if (it->first >= address && it->first < address + size)
                    {
                        it = this->mmio_regions_.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }

                return true;
            }

            bool remap_kept_memory(const uint64_t address, const size_t size, const memory_permission permissions) override
            {
                if (!is_page_aligned(address) || !is_page_aligned(size))
                {
                    throw std::runtime_error("KVM memory remappings must be page aligned");
                }

                for (size_t offset = 0; offset < size; offset += page_size)
                {
                    if (!this->kept_pages_.contains(address + offset))
                    {
                        return false;
                    }
                }

                for (size_t offset = 0; offset < size; offset += page_size)
                {
                    const auto guest_address = address + offset;
                    const auto kept = this->kept_pages_.find(guest_address);
                    auto page = std::move(kept->second);
                    this->kept_pages_.erase(kept);

                    const auto old_permissions = page->permissions;
                    page->permissions = permissions;
                    page->active_guest_mapping = true;
                    page->guest_address = guest_address;
                    const auto physical = this->ensure_guest_physical_page(*page, guest_address);
                    if (this->to_kvm_map_flags(old_permissions, physical) != this->to_kvm_map_flags(permissions, physical))
                    {
                        this->rebuild_mappings_range(physical, physical + page_size);
                    }
                    const bool no_execute = (permissions & memory_permission::exec) == memory_permission::none;
                    this->ensure_virtual_mapping(guest_address, physical, true, no_execute);
                    if (const auto existing = this->mapped_pages_.find(guest_address); existing != this->mapped_pages_.end())
                    {
                        this->release_detached_page(std::move(existing->second));
                        existing->second = std::move(page);
                    }
                    else
                    {
                        this->mapped_pages_.emplace(guest_address, std::move(page));
                    }
                    this->mark_dirty_range(guest_address, page_size);
                }

                return true;
            }

            bool supports_exit_free_execution_coverage() const override
            {
                return true;
            }

            emulator_hook* hook_execution_coverage(uint64_t address, uint64_t size, execution_coverage_callback callback) override
            {
                if (this->static_coverage_active_)
                {
                    this->teardown_static_coverage();
                }
                this->ensure_coverage_initialized();
                auto* hook = this->make_hook();
                this->execution_coverage_hooks_[hook] = execution_coverage_hook_entry{
                    .address = address,
                    .size = size,
                    .callback = std::move(callback),
                };
                this->refresh_coverage_handler_ranges();

                const auto resume = this->read_instruction_pointer();
                if (resume != 0 && this->should_discover_coverage_block(resume))
                {
                    this->discover_reachable_coverage_blocks(resume, this->code_selector());
                }
                return hook;
            }

            emulator_hook* hook_static_execution_coverage(uint64_t address, uint64_t size, const std::span<const uint64_t> block_addresses,
                                                          execution_coverage_callback callback) override
            {
                if (this->coverage_idt_installed_)
                {
                    this->teardown_dynamic_coverage();
                }

                auto* hook = this->make_hook();
                this->execution_coverage_hooks_[hook] = execution_coverage_hook_entry{
                    .address = address,
                    .size = size,
                    .callback = std::move(callback),
                };

                this->install_static_coverage_blocks(address, size, block_addresses);
                return hook;
            }

            void seed_execution_coverage(const std::span<const uint64_t> addresses) override
            {
                if (this->static_coverage_active_ || this->execution_coverage_hooks_.empty() || addresses.empty())
                {
                    return;
                }

                const auto selector = this->code_selector();
                for (const auto address : addresses)
                {
                    if (!this->has_execution_coverage_hook(address) || this->coverage_blocks_.contains(address) ||
                        this->is_coverage_data_address(address))
                    {
                        continue;
                    }
                    (void)this->patch_coverage_address(address, coverage_patch_kind::frontier, selector);
                }
            }

            void rearm_execution_coverage_blocks(const std::span<const uint64_t> addresses) override
            {
                if (this->execution_coverage_hooks_.empty() || addresses.empty())
                {
                    return;
                }

                if (this->static_coverage_active_)
                {
                    auto* const table = this->static_coverage_table();
                    for (const auto address : addresses)
                    {
                        auto* const block = this->find_static_coverage_block(address);
                        if (block == nullptr || !block->fired || block->detached)
                        {
                            continue;
                        }
                        block->fired = false;
                        if (!this->execution_hook_patches_.contains(address))
                        {
                            this->prepare_guest_coverage_page(address);
                            if (table != nullptr)
                            {
                                table[block->table_slot].active = 1;
                            }
                            auto opcode = int3_opcode;
                            (void)detail::access_memory(this->mapped_pages_, address, &opcode, 1, true);
                        }
                    }
                    return;
                }

                for (const auto address : addresses)
                {
                    const auto block = this->coverage_blocks_.find(address);
                    if (block == this->coverage_blocks_.end() || !block->second.fired)
                    {
                        continue;
                    }
                    block->second.fired = false;
                    (void)this->patch_coverage_address(address, coverage_patch_kind::block, block->second.code_selector);
                }
            }

            std::vector<uint64_t> begin_full_execution_coverage() override
            {
                std::vector<uint64_t> previously_fired{};
                if (this->execution_coverage_hooks_.empty())
                {
                    return previously_fired;
                }

                if (this->static_coverage_active_)
                {
                    auto* const table = this->static_coverage_table();
                    for (auto& block : this->static_coverage_blocks_)
                    {
                        if (!block.fired || block.detached)
                        {
                            continue;
                        }
                        previously_fired.push_back(block.address);
                        block.fired = false;
                        if (!this->execution_hook_patches_.contains(block.address))
                        {
                            this->prepare_guest_coverage_page(block.address);
                            if (table != nullptr)
                            {
                                table[block.table_slot].active = 1;
                            }
                            auto opcode = int3_opcode;
                            (void)detail::access_memory(this->mapped_pages_, block.address, &opcode, 1, true);
                        }
                    }
                    return previously_fired;
                }

                previously_fired.reserve(this->coverage_blocks_.size());
                for (auto& [address, info] : this->coverage_blocks_)
                {
                    if (!info.fired)
                    {
                        continue;
                    }
                    previously_fired.push_back(address);
                    info.fired = false;
                    (void)this->patch_coverage_address(address, coverage_patch_kind::block, info.code_selector);
                }
                return previously_fired;
            }

            void end_full_execution_coverage(const std::span<const uint64_t> previously_fired) override
            {
                if (this->execution_coverage_hooks_.empty() || previously_fired.empty())
                {
                    return;
                }

                if (this->static_coverage_active_)
                {
                    auto* const table = this->static_coverage_table();
                    for (const auto address : previously_fired)
                    {
                        auto* const block = this->find_static_coverage_block(address);
                        if (block == nullptr || block->fired || block->detached)
                        {
                            continue;
                        }
                        block->fired = true;
                        if (table != nullptr)
                        {
                            table[block->table_slot].active = 0;
                        }
                        if (!this->execution_hook_patches_.contains(address))
                        {
                            auto original = block->original;
                            (void)detail::access_memory(this->mapped_pages_, address, &original, 1, true);
                        }
                        if (const auto page_va = detail::align_down_to_page(address); this->rwx_write_protected_pages_.contains(page_va))
                        {
                            this->sync_patched_page_write_protection(page_va);
                        }
                    }
                    return;
                }

                for (const auto address : previously_fired)
                {
                    const auto block = this->coverage_blocks_.find(address);
                    if (block == this->coverage_blocks_.end() || block->second.fired)
                    {
                        continue;
                    }
                    block->second.fired = true;
                    this->retire_block_coverage_patch(address);
                }
            }

            // Fine-grained memory read/write/execution and basic-block hooks are registered for API
            // compatibility but never fire: the guest runs natively in the vCPU, so there is no
            // per-access/per-instruction instrumentation point without prohibitive single-stepping.
            // Callers that need these (some analyzer features) are unsupported under the KVM backend.
            emulator_hook* hook_memory_execution(memory_execution_hook_callback callback) override
            {
                auto* hook = this->make_hook();
                this->memory_execution_hooks_[hook] =
                    execution_hook_entry{.address = std::nullopt, .size = 0, .callback = std::move(callback)};
                return hook;
            }

            emulator_hook* hook_memory_execution(uint64_t address, memory_execution_hook_callback callback) override
            {
                auto* hook = this->make_hook();
                this->memory_execution_hooks_[hook] = execution_hook_entry{.address = address, .size = 1, .callback = std::move(callback)};
                this->ensure_execution_hook_patch(address);
                return hook;
            }

            emulator_hook* hook_memory_range_execution(uint64_t address, uint64_t size, memory_execution_hook_callback callback) override
            {
                auto* hook = this->make_hook();
                this->memory_execution_hooks_[hook] =
                    execution_hook_entry{.address = address, .size = size, .callback = std::move(callback)};
                return hook;
            }

            emulator_hook* hook_memory_read(uint64_t address, uint64_t size, memory_access_hook_callback callback) override
            {
                auto* hook = this->make_hook();
                this->memory_read_hooks_[hook] =
                    memory_access_hook_entry{.address = address, .size = size, .callback = std::move(callback)};
                return hook;
            }

            emulator_hook* hook_memory_write(uint64_t address, uint64_t size, memory_access_hook_callback callback) override
            {
                auto* hook = this->make_hook();
                this->memory_write_hooks_[hook] =
                    memory_access_hook_entry{.address = address, .size = size, .callback = std::move(callback)};
                return hook;
            }

            emulator_hook* hook_instruction(int instruction_type, instruction_hook_callback callback) override
            {
                auto* hook = this->make_hook();
                auto& entry = this->instruction_hooks_[hook];
                entry.type = static_cast<x86_hookable_instructions>(instruction_type);
                entry.callback = std::move(callback);
                if (entry.type == x86_hookable_instructions::syscall)
                {
                    this->syscall_hook_ = &entry;
                }
                return hook;
            }

            emulator_hook* hook_interrupt(interrupt_hook_callback callback) override
            {
                auto* hook = this->make_hook();
                this->interrupt_hooks_[hook] = std::move(callback);
                return hook;
            }

            emulator_hook* hook_memory_violation(memory_violation_hook_callback callback) override
            {
                auto* hook = this->make_hook();
                this->memory_violation_hooks_.emplace_back(hook, std::move(callback));
                return hook;
            }

            emulator_hook* hook_basic_block(basic_block_hook_callback callback) override
            {
                auto* hook = this->make_hook();
                this->basic_block_hooks_[hook] = std::move(callback);
                return hook;
            }

            void delete_hook(emulator_hook* hook) override
            {
                const auto instruction_it = this->instruction_hooks_.find(hook);
                if (instruction_it != this->instruction_hooks_.end() && &instruction_it->second == this->syscall_hook_)
                {
                    this->syscall_hook_ = nullptr;
                }

                this->instruction_hooks_.erase(hook);
                this->basic_block_hooks_.erase(hook);
                this->interrupt_hooks_.erase(hook);
                std::erase_if(this->memory_violation_hooks_, [hook](const auto& entry) { return entry.first == hook; });
                std::optional<uint64_t> erased_execution_address{};
                if (const auto exec_it = this->memory_execution_hooks_.find(hook); exec_it != this->memory_execution_hooks_.end())
                {
                    if (exec_it->second.address && exec_it->second.size == 1)
                    {
                        erased_execution_address = exec_it->second.address;
                    }
                    this->memory_execution_hooks_.erase(exec_it);
                }
                if (erased_execution_address && !this->has_single_address_execution_hook(*erased_execution_address))
                {
                    this->remove_execution_hook_patch(*erased_execution_address);
                }
                this->memory_read_hooks_.erase(hook);
                this->memory_write_hooks_.erase(hook);

                if (this->execution_coverage_hooks_.erase(hook) != 0)
                {
                    if (this->execution_coverage_hooks_.empty())
                    {
                        this->teardown_coverage();
                    }
                    else
                    {
                        this->refresh_coverage_handler_ranges();
                        this->prune_unowned_coverage_patches();
                    }
                }
            }

            void serialize_state(utils::buffer_serializer& buffer, bool) const override
            {
                buffer.write_vector(this->save_registers());
            }

            void deserialize_state(utils::buffer_deserializer& buffer, bool) override
            {
                if (this->static_coverage_active_ && this->static_coverage_state_backing_)
                {
                    std::memset(this->static_coverage_state_backing_.get(), 0, sizeof(uint64_t) * 2);
                    this->coverage_flush_requested_ = false;
                }
                else if (this->coverage_state_backing_)
                {
                    uint64_t count{};
                    std::memcpy(&count, this->coverage_state_backing_.get(), sizeof(count));
                    count = (std::min)(count, coverage_record_capacity);
                    for (uint64_t i = 0; i < count; ++i)
                    {
                        guest_coverage_record record{};
                        std::memcpy(&record, this->coverage_state_backing_.get() + 32 + i * sizeof(record), sizeof(record));
                        if (static_cast<uint16_t>(record.encoded_target >> 48) == coverage_saturation_selector)
                        {
                            this->saturated_coverage_transitions_.insert(record.address);
                        }
                    }

                    uint64_t pending{};
                    std::memcpy(&pending, this->coverage_state_backing_.get() + 16, sizeof(pending));
                    const bool is_one_shot = (pending & (uint64_t{1} << 63)) != 0;
                    const auto pending_address = pending & ~(uint64_t{1} << 63);
                    if (pending_address != 0 && !is_one_shot)
                    {
                        if (const auto patch = this->coverage_patches_.find(pending_address);
                            patch != this->coverage_patches_.end() && !this->execution_hook_patches_.contains(pending_address))
                        {
                            auto opcode = int3_opcode;
                            (void)detail::access_memory(this->mapped_pages_, pending_address, &opcode, 1, true);
                            this->mark_dirty_range(pending_address, 1);
                        }
                    }

                    for (const auto address : this->saturated_coverage_transitions_)
                    {
                        if (this->coverage_patches_.contains(address) && !this->execution_hook_patches_.contains(address))
                        {
                            auto opcode = int3_opcode;
                            (void)detail::access_memory(this->mapped_pages_, address, &opcode, 1, true);
                        }
                    }
                    this->saturated_coverage_transitions_.clear();

                    auto* const table = this->guest_coverage_table();
                    for (const auto slot : this->active_transition_table_slots_)
                    {
                        auto& entry = table[slot];
                        if (entry.address != 0 && entry.address != retired_coverage_table_address)
                        {
                            entry.same_target_hits = 0;
                            entry.total_hits = 0;
                        }
                    }

                    this->coverage_flush_requested_ = false;
                    this->reset_guest_coverage_state(true);
                }

                this->restore_registers(buffer.read_vector<std::byte>());
            }

            void run_memory_execution_hooks(const uint64_t address)
            {
                std::vector<memory_execution_hook_callback> callbacks{};
                for (const auto& [_, hook] : this->memory_execution_hooks_)
                {
                    if (!hook.address || (hook.size != 0 && address >= *hook.address && address - *hook.address < hook.size))
                    {
                        callbacks.push_back(hook.callback);
                    }
                }

                for (const auto& callback : callbacks)
                {
                    callback(*this, address);
                }
            }

          private:
            struct installed_memslot
            {
                int id = -1;
                size_t size = 0;
                void* host = nullptr;
                uint32_t flags = 0;
            };

            void map_mmio(uint64_t address, size_t size, mmio_read_callback read_cb, mmio_write_callback write_cb) override
            {
                if (!is_page_aligned(address) || !is_page_aligned(size))
                {
                    throw std::runtime_error("KVM MMIO mappings must be page aligned");
                }

                mmio_region region{.address = address, .size = size, .read_cb = std::move(read_cb), .write_cb = std::move(write_cb)};

                // Back MMIO with a read-only guest mapping rather than relying on KVM_EXIT_MMIO. KVM
                // services unmapped accesses by emulating the faulting instruction, but its emulator does
                // not support SSE/AVX, so a vectorized access (e.g. an SSE wcslen over a string in
                // KUSER_SHARED_DATA) would fault with #UD. A read-only memslot lets reads execute
                // natively; only writes trap and are routed through the write callback.
                for (size_t offset = 0; offset < size; offset += page_size)
                {
                    const auto guest_address = address + offset;
                    auto& page = this->mapped_pages_[guest_address];
                    if (!page)
                    {
                        page = std::make_unique<mapped_page>();
                    }

                    if (page->host_page == nullptr)
                    {
                        auto backing = allocate_backing_memory(page_size);
                        page->owned_page = std::move(backing);
                        page->host_page = page->owned_page.get();
                    }

                    page->permissions = memory_permission::read;
                    page->active_guest_mapping = true;
                    const auto chunk = (std::min)(static_cast<size_t>(page_size), size - offset);
                    region.read_cb(offset, page->host_page, chunk);
                    const auto physical = this->ensure_guest_physical_page(*page, guest_address);
                    this->permanent_dirty_.insert(physical);
                    this->ensure_virtual_mapping(guest_address, physical, true, true);
                }

                this->rebuild_mappings();
                this->mmio_regions_[address] = std::move(region);
            }

            void map_memory(uint64_t address, size_t size, memory_permission permissions) override
            {
                if (!is_page_aligned(address) || !is_page_aligned(size))
                {
                    throw std::runtime_error("KVM memory mappings must be page aligned");
                }

                const bool want_writable = (permissions & memory_permission::write) != memory_permission::none;
                auto& retained_pool = want_writable ? this->retained_rw_pages_ : this->retained_ro_pages_;
                const auto needed_pages = size / page_size;
                bool can_batch_map = permissions == memory_permission::none || retained_pool.size() < needed_pages;
                for (size_t offset = 0; can_batch_map && offset < size; offset += page_size)
                {
                    const auto guest_address = address + offset;
                    const auto entry = this->mapped_pages_.find(guest_address);
                    if (entry != this->mapped_pages_.end() && entry->second &&
                        (entry->second->host_page != nullptr || entry->second->physical_page.has_value()))
                    {
                        can_batch_map = false;
                        break;
                    }
                }

                if (can_batch_map)
                {
                    auto backing = allocate_backing_memory(size);
                    auto* backing_base = backing.get();
                    const auto batch_gpa = this->try_allocate_guest_physical_range(size);
                    size_t mapped_end = 0;
                    try
                    {
                        for (size_t offset = 0; offset < size; offset += page_size)
                        {
                            const auto guest_address = address + offset;
                            mapped_end = offset + page_size;
                            auto& page = this->mapped_pages_[guest_address];
                            if (!page)
                            {
                                page = std::make_unique<mapped_page>();
                            }

                            page->owned_page = backing;
                            page->backing_pages = needed_pages;
                            page->host_page = backing_base + offset;
                            page->permissions = permissions;
                            page->active_guest_mapping = true;
                            uint64_t physical{};
                            if (batch_gpa)
                            {
                                page->guest_address = guest_address;
                                const auto candidate_gpa = *batch_gpa + offset;
                                if (!this->gpa_pages_.emplace(candidate_gpa, page.get()).second)
                                {
                                    throw std::logic_error("Duplicate KVM guest physical page");
                                }
                                page->physical_page = candidate_gpa;
                                physical = candidate_gpa;
                            }
                            else
                            {
                                physical = this->ensure_guest_physical_page(*page, guest_address);
                                this->rebuild_mappings_range(physical, physical + page_size);
                            }
                            const bool no_execute = (permissions & memory_permission::exec) == memory_permission::none;
                            this->ensure_virtual_mapping(guest_address, physical, true, no_execute);
                        }

                        this->mark_dirty_range(address, size);
                        if (batch_gpa)
                        {
                            this->rebuild_mappings_range(*batch_gpa, *batch_gpa + size);
                        }
                        return;
                    }
                    catch (...)
                    {
                        // Pass 1 (zero-allocation): drop every reference to the backing slab and clear PTEs
                        // first so the large host mapping is munmap()'d before GPA/memslot bookkeeping runs.
                        for (size_t offset = 0; offset < mapped_end; offset += page_size)
                        {
                            const auto guest_address = address + offset;
                            if (auto* const pte = detail::find_page_table_entry(this->page_table_views_, this->pml4_gpa_, guest_address);
                                pte != nullptr && (*pte & detail::page_table_entry_present) != 0)
                            {
                                *pte = 0;
                                this->tlb_flush_needed_ = true;
                            }
                            if (const auto entry = this->mapped_pages_.find(guest_address);
                                entry != this->mapped_pages_.end() && entry->second)
                            {
                                entry->second->owned_page.reset();
                                entry->second->host_page = nullptr;
                                entry->second->active_guest_mapping = false;
                            }
                        }
                        backing.reset();

                        // Pass 2: erase partially installed page entries and return GPAs.
                        for (size_t offset = 0; offset < mapped_end; offset += page_size)
                        {
                            const auto guest_address = address + offset;
                            this->rwx_write_protected_pages_.erase(guest_address);
                            this->dynamic_coverage_retired_pages_.erase(guest_address);
                            const auto entry = this->mapped_pages_.find(guest_address);
                            if (entry == this->mapped_pages_.end())
                            {
                                continue;
                            }
                            if (entry->second && entry->second->physical_page)
                            {
                                const auto physical_page = *entry->second->physical_page;
                                this->coverage_writable_gpas_.erase(physical_page);
                                this->gpa_pages_.erase(physical_page);
                                this->dirty_gpas_.erase(physical_page);
                                this->permanent_dirty_.erase(physical_page);
                                if (!batch_gpa)
                                {
                                    try
                                    {
                                        if (physical_page >= guest_physical_page_base && physical_page < internal_page_table_base)
                                        {
                                            this->release_guest_physical_page(physical_page);
                                        }
                                        this->rebuild_mappings_range(physical_page, physical_page + page_size);
                                    }
                                    catch (...)
                                    {
                                    }
                                }
                            }
                            this->mapped_pages_.erase(entry);
                        }

                        if (batch_gpa)
                        {
                            const auto batch_end = *batch_gpa + size;
                            try
                            {
                                if (*batch_gpa >= guest_physical_page_base && batch_end <= internal_page_table_base)
                                {
                                    this->release_guest_physical_range(*batch_gpa, batch_end);
                                }
                            }
                            catch (...)
                            {
                            }
                        }

                        throw;
                    }
                }

                std::vector<uint64_t> newly_mapped_pages{};
                uint64_t current_guest_address = 0;
                bool current_is_new_mapping = false;
                try
                {
                    for (size_t offset = 0; offset < size; offset += page_size)
                    {
                        bool page_memslot_change = false;
                        const auto guest_address = address + offset;
                        current_guest_address = guest_address;
                        current_is_new_mapping = false;
                        auto& page = this->mapped_pages_[guest_address];
                        const bool was_unmapped = !page || page->host_page == nullptr;
                        current_is_new_mapping = was_unmapped;
                        if (!page && permissions != memory_permission::none && !retained_pool.empty())
                        {
                            page = std::move(retained_pool.back());
                            retained_pool.pop_back();
                            std::memset(page->host_page, 0, page_size);
                            if (this->to_kvm_map_flags(page->permissions) != this->to_kvm_map_flags(permissions))
                            {
                                page_memslot_change = true;
                            }
                        }
                        else
                        {
                            page_memslot_change = true;
                        }
                        if (!page)
                        {
                            page = std::make_unique<mapped_page>();
                        }

                        if (page->host_page == nullptr)
                        {
                            auto backing = allocate_backing_memory(page_size);
                            page->owned_page = std::move(backing);
                            page->backing_pages = 1;
                            page->host_page = page->owned_page.get();
                            page_memslot_change = true;
                        }

                        page->permissions = permissions;
                        page->active_guest_mapping = true;
                        if (was_unmapped)
                        {
                            newly_mapped_pages.push_back(guest_address);
                            current_is_new_mapping = false;
                        }
                        const auto physical = this->ensure_guest_physical_page(*page, guest_address);
                        if (page_memslot_change)
                        {
                            this->rebuild_mappings_range(physical, physical + page_size);
                        }
                        const bool no_execute = (permissions & memory_permission::exec) == memory_permission::none;
                        this->ensure_virtual_mapping(guest_address, physical, true, no_execute);
                    }
                }
                catch (...)
                {
                    try
                    {
                        if (current_is_new_mapping && current_guest_address != 0)
                        {
                            this->unmap_memory(current_guest_address, page_size);
                        }
                        for (const auto guest_address : newly_mapped_pages)
                        {
                            this->unmap_memory(guest_address, page_size);
                        }
                    }
                    catch (...)
                    {
                    }
                    throw;
                }

                this->mark_dirty_range(address, size);
            }

            bool supports_host_memory_mapping() const override
            {
                return true;
            }

            bool map_host_memory(uint64_t address, size_t size, void* host_pointer, memory_permission permissions) override
            {
                if (!is_page_aligned(address) || !is_page_aligned(size))
                {
                    throw std::runtime_error("KVM host memory mappings must be page aligned");
                }
                if ((reinterpret_cast<uintptr_t>(host_pointer) % page_size) != 0)
                {
                    throw std::runtime_error("KVM host memory mappings require a page-aligned host pointer");
                }

                // Alias the guest pages directly onto the caller's host memory (e.g. a GPU-shared buffer).
                // owned_page stays null so unmap never frees it; the KVM memslot maps the guest physical
                // page straight onto the host page, so guest and host see it coherently.
                auto* host_base = static_cast<uint8_t*>(host_pointer);
                for (size_t offset = 0; offset < size; offset += page_size)
                {
                    const auto guest_address = address + offset;
                    auto& page = this->mapped_pages_[guest_address];
                    if (!page)
                    {
                        page = std::make_unique<mapped_page>();
                    }

                    page->owned_page = nullptr;
                    page->host_page = host_base + offset;
                    page->permissions = permissions;
                    page->active_guest_mapping = true;
                    const auto physical = this->ensure_guest_physical_page(*page, guest_address);
                    this->permanent_dirty_.insert(physical);
                    const bool no_execute = (permissions & memory_permission::exec) == memory_permission::none;
                    this->ensure_virtual_mapping(guest_address, physical, true, no_execute);
                    this->rebuild_mappings_range(physical, physical + page_size);
                }

                this->mark_dirty_range(address, size);
                return true;
            }

            bool host_memory_aliasing_is_coherent() const override
            {
                // KVM aliases the host pages into the guest as write-back cacheable, but a device sharing the
                // same physical memory (e.g. a GPU reading a DXVK buffer) may map it write-combined. The
                // guest's cached writes are therefore not guaranteed visible without an explicit flush.
                return false;
            }

            void flush_host_memory_cache(const void* host_pointer, size_t size) override
            {
                flush_cache_line_range(host_pointer, size);
            }

            void unmap_memory(uint64_t address, size_t size) override
            {
                if (!is_page_aligned(address) || !is_page_aligned(size))
                {
                    throw std::runtime_error("KVM memory unmappings must be page aligned");
                }

                if (!this->coverage_patches_.empty() || !this->coverage_blocks_.empty())
                {
                    this->erase_coverage_range(address, size, true);
                }

                if (!this->static_coverage_blocks_.empty())
                {
                    this->erase_static_coverage_range(address, size, true);
                }

                if (!this->execution_hook_patches_.empty())
                {
                    this->unplant_execution_hook_range(address, size);
                }

                constexpr size_t max_retained_owned_pages = 16384;
                // Do not retain individual pages belonging to large multi-page backing slabs (> 1 MiB):
                // keeping even one page alive holds the shared_ptr to the entire slab and prevents munmap().
                constexpr size_t max_retainable_slab_pages = 256;
                for (size_t offset = 0; offset < size; offset += page_size)
                {
                    const auto guest_address = address + offset;
                    this->rwx_write_protected_pages_.erase(guest_address);
                    this->dynamic_coverage_retired_pages_.erase(guest_address);
                    const auto entry = this->mapped_pages_.find(guest_address);
                    if (entry == this->mapped_pages_.end())
                    {
                        continue;
                    }

                    if (auto* const pte = detail::find_page_table_entry(this->page_table_views_, this->pml4_gpa_, guest_address);
                        pte != nullptr && (*pte & detail::page_table_entry_present) != 0)
                    {
                        *pte = 0;
                        this->tlb_flush_needed_ = true;
                    }

                    if (entry->second && entry->second->physical_page)
                    {
                        const auto physical_page = *entry->second->physical_page;
                        const bool was_coverage_writable = this->coverage_writable_gpas_.erase(physical_page) != 0;
                        const bool is_writable_page = (entry->second->permissions & memory_permission::write) != memory_permission::none;
                        auto& retained_pool = is_writable_page ? this->retained_rw_pages_ : this->retained_ro_pages_;
                        const bool retainable =
                            !was_coverage_writable && entry->second->owned_page != nullptr &&
                            entry->second->backing_pages <= max_retainable_slab_pages &&
                            entry->second->permissions != memory_permission::none &&
                            (this->retained_rw_pages_.size() + this->retained_ro_pages_.size()) < max_retained_owned_pages &&
                            !this->permanent_dirty_.contains(physical_page);
                        if (retainable)
                        {
                            entry->second->active_guest_mapping = false;
                            entry->second->guest_address = 0;
                            this->dirty_gpas_.erase(physical_page);
                            retained_pool.push_back(std::move(entry->second));
                        }
                        else
                        {
                            this->gpa_pages_.erase(physical_page);
                            this->dirty_gpas_.erase(physical_page);
                            this->permanent_dirty_.erase(physical_page);
                            if (physical_page >= guest_physical_page_base && physical_page < internal_page_table_base)
                            {
                                this->release_guest_physical_page(physical_page);
                            }
                            this->rebuild_mappings_range(physical_page, physical_page + page_size);
                        }
                    }
                    this->mapped_pages_.erase(entry);
                }

                for (auto it = this->mmio_regions_.begin(); it != this->mmio_regions_.end();)
                {
                    if (it->first >= address && it->first < address + size)
                    {
                        it = this->mmio_regions_.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
            }

            void apply_memory_protection(uint64_t address, size_t size, memory_permission permissions) override
            {
                if (!is_page_aligned(address) || !is_page_aligned(size))
                {
                    throw std::runtime_error("KVM protection changes must be page aligned");
                }

                // Only presence and writability (read-only vs read-write) are projected into KVM memslots;
                // finer protection bits (NX, read-vs-execute) are enforced elsewhere and never change a memslot.
                // A protection change that leaves the memslot projection identical (the common case, e.g. the
                // game's frequent NtProtectVirtualMemory) needs no reconciliation, so skip the O(total mappings)
                // rebuild unless a page's memslot contribution actually changes.
                constexpr uint32_t absent = ~0u;
                bool memslot_change = false;
                for (size_t offset = 0; offset < size; offset += page_size)
                {
                    const auto it = this->mapped_pages_.find(address + offset);
                    if (it == this->mapped_pages_.end() || !it->second)
                    {
                        continue;
                    }

                    const auto page_va = address + offset;
                    const bool want_write = (permissions & memory_permission::write) != memory_permission::none;
                    const bool want_exec = (permissions & memory_permission::exec) != memory_permission::none;
                    if (want_write)
                    {
                        if (!this->coverage_patches_.empty() || !this->coverage_blocks_.empty())
                        {
                            this->erase_coverage_range(page_va, page_size, true);
                        }
                        if (!this->static_coverage_blocks_.empty())
                        {
                            this->retire_static_coverage_range(page_va, page_size);
                        }
                        if (!want_exec)
                        {
                            this->unplant_execution_hook_range(page_va, page_size);
                        }
                    }
                    else
                    {
                        this->dynamic_coverage_retired_pages_.erase(page_va);
                    }

                    auto& page = *it->second;
                    const bool present = page.host_page != nullptr;
                    const auto physical_page = page.physical_page.value_or(0);
                    const auto old_key = (present && page.permissions != memory_permission::none)
                                             ? this->to_kvm_map_flags(page.permissions, physical_page)
                                             : absent;
                    const auto new_key =
                        (present && permissions != memory_permission::none) ? this->to_kvm_map_flags(permissions, physical_page) : absent;
                    page.permissions = permissions;
                    if (old_key != new_key)
                    {
                        if (physical_page != 0)
                        {
                            this->rebuild_mappings_range(physical_page, physical_page + page_size);
                        }
                        else
                        {
                            memslot_change = true;
                        }
                    }

                    if (physical_page != 0)
                    {
                        if (auto* const pte = detail::find_page_table_entry(this->page_table_views_, this->pml4_gpa_, page_va);
                            pte != nullptr)
                        {
                            const bool want_nx = !want_exec;
                            const bool is_nx = (*pte & detail::page_table_entry_no_execute) != 0;
                            if (want_nx != is_nx)
                            {
                                if (want_nx)
                                {
                                    *pte |= detail::page_table_entry_no_execute;
                                }
                                else
                                {
                                    *pte &= ~detail::page_table_entry_no_execute;
                                }
                                this->tlb_flush_needed_ = true;
                            }
                        }
                    }

                    this->sync_patched_page_write_protection(page_va);
                    if (want_exec)
                    {
                        this->replant_execution_hooks_on_page(page_va);
                    }
                }

                if (memslot_change)
                {
                    this->rebuild_mappings();
                }
            }

            void ensure_platform_support()
            {
                this->kvm_fd_.reset(::open("/dev/kvm", O_RDWR | O_CLOEXEC));
                if (!this->kvm_fd_)
                {
                    throw_errno("open(/dev/kvm)");
                }

                const auto api_version = ::ioctl(this->kvm_fd_.get(), KVM_GET_API_VERSION, 0);
                check_ioctl_result(api_version, "KVM_GET_API_VERSION");
                if (api_version != KVM_API_VERSION)
                {
                    throw std::runtime_error("Unexpected KVM API version");
                }

                this->max_memslots_ = ::ioctl(this->kvm_fd_.get(), KVM_CHECK_EXTENSION, KVM_CAP_NR_MEMSLOTS);
                if (this->max_memslots_ <= 0)
                {
                    this->max_memslots_ = 32;
                }

                this->readonly_mem_supported_ = ::ioctl(this->kvm_fd_.get(), KVM_CHECK_EXTENSION, KVM_CAP_READONLY_MEM) > 0;
                static std::atomic_bool readonly_mem_warning_emitted{false};
                if (!this->readonly_mem_supported_ && !readonly_mem_warning_emitted.exchange(true, std::memory_order_relaxed))
                {
                    std::fputs("[WARN] KVM_CAP_READONLY_MEM is unavailable; MMIO writes and read-only memory protections may not trap.\n",
                               stderr);
                }

                // The thread-switch register snapshot relies on KVM_GET_XSAVE/KVM_SET_XSAVE.
                if (::ioctl(this->kvm_fd_.get(), KVM_CHECK_EXTENSION, KVM_CAP_XSAVE) <= 0)
                {
                    throw std::runtime_error("KVM does not support the required KVM_CAP_XSAVE extension");
                }

#if defined(KVM_CAP_SYNC_REGS) && defined(KVM_SYNC_X86_REGS) && defined(KVM_SYNC_X86_SREGS)
                const auto synchronized_registers = ::ioctl(this->kvm_fd_.get(), KVM_CHECK_EXTENSION, KVM_CAP_SYNC_REGS);
                constexpr auto required_synchronized_registers = KVM_SYNC_X86_REGS | KVM_SYNC_X86_SREGS;
                this->synchronized_registers_ =
                    synchronized_registers >= 0 &&
                    (static_cast<uint64_t>(synchronized_registers) & required_synchronized_registers) == required_synchronized_registers;
#endif

                this->vcpu_mmap_size_ = static_cast<size_t>(::ioctl(this->kvm_fd_.get(), KVM_GET_VCPU_MMAP_SIZE, 0));
                if (this->vcpu_mmap_size_ < sizeof(kvm_run))
                {
                    throw std::runtime_error("KVM vCPU mmap size is invalid");
                }
            }

            void configure_partition()
            {
                this->vm_fd_.reset(::ioctl(this->kvm_fd_.get(), KVM_CREATE_VM, 0));
                check_ioctl_result(this->vm_fd_.get(), "KVM_CREATE_VM");
                (void)::ioctl(this->vm_fd_.get(), KVM_SET_TSS_ADDR, 0xfffbd000);

#if defined(KVM_CAP_DIRTY_LOG_RING) && defined(KVM_ENABLE_CAP) && defined(KVM_RESET_DIRTY_RINGS)
                const auto max_ring_bytes = ::ioctl(this->vm_fd_.get(), KVM_CHECK_EXTENSION, KVM_CAP_DIRTY_LOG_RING);
                if (max_ring_bytes > 0)
                {
                    constexpr uint64_t desired_ring_bytes = 65536ull * sizeof(kvm_dirty_gfn);
                    const auto ring_bytes = (std::min)(static_cast<uint64_t>(max_ring_bytes), desired_ring_bytes);
                    kvm_enable_cap cap{};
                    cap.cap = KVM_CAP_DIRTY_LOG_RING;
                    cap.args[0] = ring_bytes;
                    if (::ioctl(this->vm_fd_.get(), KVM_ENABLE_CAP, &cap) == 0)
                    {
                        this->dirty_ring_size_ = static_cast<size_t>(ring_bytes / sizeof(kvm_dirty_gfn));
                    }
                }
#endif

#if defined(KVM_CAP_MANUAL_DIRTY_LOG_PROTECT2) && defined(KVM_ENABLE_CAP) && defined(KVM_DIRTY_LOG_MANUAL_PROTECT_ENABLE)
                if (this->dirty_ring_size_ == 0 && ::ioctl(this->vm_fd_.get(), KVM_CHECK_EXTENSION, KVM_CAP_MANUAL_DIRTY_LOG_PROTECT2) > 0)
                {
                    kvm_enable_cap cap{};
                    cap.cap = KVM_CAP_MANUAL_DIRTY_LOG_PROTECT2;
                    cap.args[0] = KVM_DIRTY_LOG_MANUAL_PROTECT_ENABLE;
                    this->manual_dirty_log_ = ::ioctl(this->vm_fd_.get(), KVM_ENABLE_CAP, &cap) == 0;
                }
#endif
            }

            void configure_virtual_processor()
            {
                this->vcpu_fd_.reset(::ioctl(this->vm_fd_.get(), KVM_CREATE_VCPU, vp_index));
                check_ioctl_result(this->vcpu_fd_.get(), "KVM_CREATE_VCPU");

                this->run_ = static_cast<kvm_run*>(
                    ::mmap(nullptr, this->vcpu_mmap_size_, PROT_READ | PROT_WRITE, MAP_SHARED, this->vcpu_fd_.get(), 0));
                if (this->run_ == MAP_FAILED)
                {
                    this->run_ = nullptr;
                    throw_errno("mmap(KVM_RUN)");
                }

#if defined(KVM_CAP_SYNC_REGS) && defined(KVM_SYNC_X86_REGS) && defined(KVM_SYNC_X86_SREGS)
                if (this->synchronized_registers_)
                {
                    this->run_->kvm_valid_regs = KVM_SYNC_X86_REGS | KVM_SYNC_X86_SREGS;
                }
#endif

#if defined(KVM_CAP_DIRTY_LOG_RING) && defined(KVM_RESET_DIRTY_RINGS)
                if (this->dirty_ring_size_ != 0)
                {
                    const auto ring_offset = static_cast<off_t>(KVM_DIRTY_LOG_PAGE_OFFSET * page_size);
                    auto* mapped = ::mmap(nullptr, this->dirty_ring_size_ * sizeof(kvm_dirty_gfn), PROT_READ | PROT_WRITE, MAP_SHARED,
                                          this->vcpu_fd_.get(), ring_offset);
                    if (mapped != MAP_FAILED)
                    {
                        this->dirty_ring_ = static_cast<kvm_dirty_gfn*>(mapped);
                    }
                    else
                    {
                        this->dirty_ring_size_ = 0;
                    }
                }
#endif

                this->initialize_cpuid();
            }

            void initialize_cpuid()
            {
                constexpr uint32_t cpuid_entries = 256;
                std::vector<std::byte> buffer(sizeof(kvm_cpuid2) + cpuid_entries * sizeof(kvm_cpuid_entry2));
                auto* cpuid = reinterpret_cast<kvm_cpuid2*>(buffer.data());
                cpuid->nent = cpuid_entries;
                check_ioctl_result(::ioctl(this->kvm_fd_.get(), KVM_GET_SUPPORTED_CPUID, cpuid), "KVM_GET_SUPPORTED_CPUID");
                check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_SET_CPUID2, cpuid), "KVM_SET_CPUID2");
                for (uint32_t i = 0; i < cpuid->nent; ++i)
                {
                    const auto& entry = cpuid->entries[i];
                    if (entry.function == 0xD && entry.index == 0 && (entry.eax & 3) == 3)
                    {
                        // Keep enabled components within the fixed-size register snapshot's x87/SSE/AVX layout.
                        this->xcr0_mask_ = entry.eax & 7;
                        break;
                    }
                }
                if (this->xcr0_mask_)
                {
                    if (::ioctl(this->kvm_fd_.get(), KVM_CHECK_EXTENSION, KVM_CAP_XCRS) <= 0)
                    {
                        throw std::runtime_error("KVM does not support the required KVM_CAP_XCRS extension");
                    }
                    kvm_xcrs xcrs{};
                    xcrs.nr_xcrs = 1;
                    xcrs.xcrs[0].xcr = 0;
                    xcrs.xcrs[0].value = this->xcr0_mask_;
                    check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_SET_XCRS, &xcrs), "KVM_SET_XCRS");
                }
            }

            void initialize_virtual_processor_state()
            {
                auto sregs = this->get_sregs();
                sregs.cs = make_segment(0x33, true, true);
                sregs.ss = make_segment(0x2B, false, true);
                sregs.ds = make_segment(0x2B, false, true);
                sregs.es = make_segment(0x2B, false, true);
                sregs.fs = make_segment(0x53, false, true);
                sregs.gs = make_segment(0x2B, false, true);
                sregs.cr0 = 0x80000033ull;                                    // PE | MP | ET | NE | PG
                sregs.cr4 = 0x620ull | (this->xcr0_mask_ ? (1ull << 18) : 0); // PAE | OSFXSR | OSXMMEXCPT | OSXSAVE
                sregs.cr3 = this->pml4_gpa_;
                sregs.efer = (1ull << 0) | (1ull << 8) | (1ull << 10) | (1ull << 11); // SCE | LME | LMA | NXE
                this->set_sregs(sregs);

                auto regs = this->get_regs();
                regs.rflags = 0x2ull;
                this->set_regs(regs);

                kvm_fpu fpu{};
                fpu.fcw = 0x037Fu;
                fpu.fsw = 0;
                fpu.ftwx = 0x0;
                fpu.mxcsr = 0x1F80u;
                this->set_fpu(fpu);

                this->set_msr(MSR_STAR, (0x23ull << 48) | (0x08ull << 32));
                this->set_msr(MSR_SYSCALL_MASK, 0);
            }

            void initialize_syscall_intercept_page()
            {
                this->syscall_hook_page_ = this->allocate_internal_page(true);
                auto* code = static_cast<uint8_t*>(this->mapped_pages_.at(this->syscall_hook_page_)->host_page);
                code[0] = 0xF4;
                this->set_msr(MSR_LSTAR, this->syscall_hook_page_);
            }

            void initialize_exception_handling()
            {
                this->exception_stub_page_ = this->allocate_internal_page(true);
                this->exception_idt_page_ = this->allocate_internal_page(false);
                this->exception_tss_page_ = this->allocate_internal_page(false);
                this->exception_stack_page_ = this->allocate_internal_page(false);

                // One HLT per vector; the faulting vector is derived from the trapping RIP.
                auto* stubs = static_cast<uint8_t*>(this->mapped_pages_.at(this->exception_stub_page_)->host_page);
                for (uint32_t vector = 0; vector < exception_vector_count; ++vector)
                {
                    stubs[vector * exception_stub_stride] = 0xF4;
                }

                // Trampoline used to return into a 32-bit compatibility-mode (WOW64) context past the per-vector
                // stubs. KVM_SET_SREGS sets segment descriptors but cannot switch the vCPU out of 64-bit mode,
                // so compat faults are returned through a real IRETQ which performs the hardware mode transition
                // from the frame's CS (and reloads SS from the GDT). DS/ES are not part of the IRET frame and a
                // 64-bit data-segment load on this host can leave their cached descriptor with G=0 (1 MB limit),
                // which faults once compat mode enforces the limit; reload them (KGDT64_R3_DATA 0x2B) from the
                // GDT here so the flat 4 GB descriptor persists across the IRETQ. Runs at CPL0; RAX is preserved.
                //   push rax; mov eax,0x2B; mov ds,ax; mov es,ax; pop rax; iretq
                constexpr uint32_t iretq_stub_offset = exception_vector_count * exception_stub_stride;
                static constexpr std::array<uint8_t, 13> iretq_trampoline_code = {0x50, 0xB8, 0x2B, 0x00, 0x00, 0x00, 0x8E,
                                                                                  0xD8, 0x8E, 0xC0, 0x58, 0x48, 0xCF};
                std::memcpy(stubs + iretq_stub_offset, iretq_trampoline_code.data(), iretq_trampoline_code.size());
                this->iretq_trampoline_ = this->exception_stub_page_ + iretq_stub_offset;

                // 64-bit interrupt gates (DPL 3 so software int instructions are also trapped) using IST1.
                auto* idt = static_cast<uint8_t*>(this->mapped_pages_.at(this->exception_idt_page_)->host_page);
                for (uint32_t vector = 0; vector < exception_vector_count; ++vector)
                {
                    const auto handler = this->exception_stub_page_ + vector * exception_stub_stride;
                    const uint64_t low = (handler & 0xFFFF) | (static_cast<uint64_t>(kernel_code_selector) << 16) |
                                         (static_cast<uint64_t>(exception_ist_index & 0x7) << 32) | (static_cast<uint64_t>(0xEE) << 40) |
                                         (((handler >> 16) & 0xFFFF) << 48);
                    const uint64_t high = (handler >> 32) & 0xFFFFFFFF;
                    std::memcpy(idt + vector * 16, &low, sizeof(low));
                    std::memcpy(idt + vector * 16 + 8, &high, sizeof(high));
                }

                // 64-bit TSS providing the stack the CPU switches to on a privilege-changing exception.
                // IST1 uses the upper half of exception_stack_page_ for host-handled faults (#PF, etc.)
                // and IST2 uses the lower half for the guest coverage #BP/#DB handler so a nested #PF
                // during fast ret emulation cannot clobber the #BP frame.
                const auto stack_top = this->exception_stack_page_ + page_size;
                const auto coverage_stack_top = this->exception_stack_page_ + (page_size / 2);
                auto* tss = static_cast<uint8_t*>(this->mapped_pages_.at(this->exception_tss_page_)->host_page);
                std::memcpy(tss + 0x04, &stack_top, sizeof(stack_top));                   // RSP0
                std::memcpy(tss + 0x24, &stack_top, sizeof(stack_top));                   // IST1
                std::memcpy(tss + 0x2C, &coverage_stack_top, sizeof(coverage_stack_top)); // IST2
                const uint16_t io_map_base = 0x68;
                std::memcpy(tss + 0x66, &io_map_base, sizeof(io_map_base));

                auto sregs = this->get_sregs();
                sregs.idt.base = this->exception_idt_page_;
                sregs.idt.limit = exception_vector_count * 16 - 1;
                sregs.tr.selector = task_state_selector;
                sregs.tr.base = this->exception_tss_page_;
                sregs.tr.limit = 0x67;
                sregs.tr.type = 11; // busy 64-bit TSS
                sregs.tr.s = 0;
                sregs.tr.present = 1;
                sregs.tr.dpl = 0;
                sregs.tr.db = 0;
                sregs.tr.l = 0;
                sregs.tr.g = 0;
                sregs.tr.avl = 0;
                sregs.tr.unusable = 0;
                this->set_sregs(sregs);
            }

            void install_exception_gdt_entries()
            {
                if (this->exception_tss_page_ == 0)
                {
                    return;
                }

                const auto sregs = this->get_sregs();
                const auto gdt_base = sregs.gdt.base;
                const auto gdt_limit = static_cast<uint64_t>(sregs.gdt.limit);
                const auto tss_offset = static_cast<uint64_t>(task_state_selector);
                if (gdt_base == 0 || gdt_limit < tss_offset + sizeof(uint64_t) * 2 - 1)
                {
                    return;
                }

                uint64_t code_descriptor = 0x00AF9B000000FFFFull;
                if (!detail::access_memory(this->mapped_pages_, gdt_base + kernel_code_selector, &code_descriptor, sizeof(code_descriptor),
                                           true))
                {
                    throw std::runtime_error("Failed to install KVM exception code descriptor");
                }

                const auto base = this->exception_tss_page_;
                const uint32_t limit = tss_descriptor_limit;
                uint64_t tss_low = (limit & 0xFFFFull) | ((base & 0xFFFFFFull) << 16) | (0x8Bull << 40) |
                                   (((static_cast<uint64_t>(limit) >> 16) & 0xFull) << 48) | (((base >> 24) & 0xFFull) << 56);
                uint64_t tss_high = base >> 32;
                const auto descriptor_address = gdt_base + task_state_selector;
                if (!detail::access_memory(this->mapped_pages_, descriptor_address, &tss_low, sizeof(tss_low), true) ||
                    !detail::access_memory(this->mapped_pages_, descriptor_address + sizeof(tss_low), &tss_high, sizeof(tss_high), true))
                {
                    throw std::runtime_error("Failed to install KVM exception TSS descriptor");
                }
            }

            void initialize_long_mode_page_tables()
            {
                this->pml4_gpa_ = this->allocate_internal_page(false, false);
            }

            uint64_t allocate_internal_page(bool executable = false, bool map_into_guest = true)
            {
                auto backing = allocate_backing_memory(page_size);
                auto* raw_page = backing.get();

                const auto page_gpa = this->next_internal_gpa_;
                this->next_internal_gpa_ += page_size;

                auto page = std::make_unique<mapped_page>();
                page->owned_page = std::move(backing);
                page->host_page = raw_page;
                page->permissions = executable ? memory_permission::read_exec : memory_permission::read_write;
                page->user_accessible = false;
                page->physical_page = page_gpa;

                uint64_t result = page_gpa;
                mapped_page* stored_page = nullptr;
                if (map_into_guest)
                {
                    result = this->next_internal_virtual_address_;
                    this->next_internal_virtual_address_ += page_size;
                    stored_page = page.get();
                    this->mapped_pages_[result] = std::move(page);
                }
                else
                {
                    stored_page = page.get();
                    this->internal_pages_[page_gpa] = std::move(page);
                    this->page_table_views_[page_gpa] = reinterpret_cast<uint64_t*>(raw_page);
                }

                if (!this->gpa_pages_.emplace(page_gpa, stored_page).second)
                {
                    throw std::logic_error("Duplicate KVM guest physical page");
                }

                if (map_into_guest)
                {
                    this->ensure_virtual_mapping(result, page_gpa, false);
                }

                this->rebuild_mappings_range(page_gpa, page_gpa + page_size);
                return result;
            }

            std::optional<uint64_t> try_allocate_guest_physical_range(const size_t size)
            {
                for (auto range = this->free_guest_physical_ranges_.begin(); range != this->free_guest_physical_ranges_.end(); ++range)
                {
                    if (range->second - range->first >= size)
                    {
                        const auto base = range->first;
                        const auto range_end = range->second;
                        if (base + size < range_end)
                        {
                            auto node = this->free_guest_physical_ranges_.extract(range);
                            node.key() = base + size;
                            this->free_guest_physical_ranges_.insert(std::move(node));
                        }
                        else
                        {
                            this->free_guest_physical_ranges_.erase(range);
                        }
                        return base;
                    }
                }

                const auto base = this->next_guest_physical_page_;
                if (base < internal_page_table_base && internal_page_table_base - base >= size)
                {
                    this->next_guest_physical_page_ += size;
                    return base;
                }

                return std::nullopt;
            }

            uint64_t allocate_guest_physical_page()
            {
                if (!this->free_guest_physical_ranges_.empty())
                {
                    const auto range = this->free_guest_physical_ranges_.begin();
                    const auto page_gpa = range->first;
                    const auto range_end = range->second;
                    if (page_gpa + page_size < range_end)
                    {
                        auto node = this->free_guest_physical_ranges_.extract(range);
                        node.key() = page_gpa + page_size;
                        this->free_guest_physical_ranges_.insert(std::move(node));
                    }
                    else
                    {
                        this->free_guest_physical_ranges_.erase(range);
                    }
                    return page_gpa;
                }

                const auto page_gpa = this->next_guest_physical_page_;
                if (page_gpa >= internal_page_table_base || internal_page_table_base - page_gpa < page_size)
                {
                    throw std::runtime_error("Exhausted KVM guest physical page range");
                }

                this->next_guest_physical_page_ += page_size;
                return page_gpa;
            }

            void release_guest_physical_range(const uint64_t range_begin, const uint64_t range_end)
            {
                if (range_end <= range_begin)
                {
                    return;
                }

                auto next = this->free_guest_physical_ranges_.lower_bound(range_begin);

                if (next != this->free_guest_physical_ranges_.begin())
                {
                    const auto previous = std::prev(next);
                    if (previous->second > range_begin)
                    {
                        throw std::logic_error("Duplicate KVM guest physical page release");
                    }
                    if (previous->second == range_begin)
                    {
                        if (next != this->free_guest_physical_ranges_.end())
                        {
                            if (next->first < range_end)
                            {
                                throw std::logic_error("Duplicate KVM guest physical page release");
                            }
                            if (next->first == range_end)
                            {
                                previous->second = next->second;
                                this->free_guest_physical_ranges_.erase(next);
                                return;
                            }
                        }
                        previous->second = range_end;
                        return;
                    }
                }

                if (next != this->free_guest_physical_ranges_.end())
                {
                    if (next->first < range_end)
                    {
                        throw std::logic_error("Duplicate KVM guest physical page release");
                    }
                    if (next->first == range_end)
                    {
                        auto node = this->free_guest_physical_ranges_.extract(next);
                        node.key() = range_begin;
                        this->free_guest_physical_ranges_.insert(std::move(node));
                        return;
                    }
                }

                this->free_guest_physical_ranges_.emplace(range_begin, range_end);
            }

            void release_guest_physical_page(const uint64_t page_gpa)
            {
                this->release_guest_physical_range(page_gpa, page_gpa + page_size);
            }

            void release_detached_page(std::unique_ptr<mapped_page> page)
            {
                if (!page || !page->physical_page)
                {
                    return;
                }
                const auto physical_page = *page->physical_page;
                this->coverage_writable_gpas_.erase(physical_page);
                this->gpa_pages_.erase(physical_page);
                this->dirty_gpas_.erase(physical_page);
                this->permanent_dirty_.erase(physical_page);
                if (physical_page >= guest_physical_page_base && physical_page < internal_page_table_base)
                {
                    this->release_guest_physical_page(physical_page);
                }
                this->rebuild_mappings_range(physical_page, physical_page + page_size);
            }

            uint64_t ensure_guest_physical_page(mapped_page& page, const uint64_t guest_address)
            {
                page.guest_address = guest_address;
                if (!page.physical_page)
                {
                    page.physical_page = this->allocate_guest_physical_page();
                    if (!this->gpa_pages_.emplace(*page.physical_page, &page).second)
                    {
                        throw std::logic_error("Duplicate KVM guest physical page");
                    }
                }

                return *page.physical_page;
            }

            void ensure_virtual_mapping(uint64_t guest_address, uint64_t physical_page, bool user_accessible = true,
                                        bool no_execute = false)
            {
                if (detail::ensure_virtual_mapping(
                        this->page_table_views_, this->pml4_gpa_,
                        [this](const bool executable, const bool map_into_guest) {
                            return this->allocate_internal_page(executable, map_into_guest);
                        },
                        guest_address, physical_page, user_accessible, no_execute))
                {
                    this->tlb_flush_needed_ = true;
                }
            }

            // Defer the (O(total mappings)) memslot reconciliation. A single high-level memory operation can
            // allocate several page-table pages, each of which would otherwise trigger its own full rebuild,
            // making memory mapping quadratic. Mark the layout dirty here and flush it once before the next
            // KVM_RUN: the memslots are only consumed by the guest (the emulator accesses guest memory through
            // host pointers, not memslots), so they need only be current when the vCPU actually runs.
            void rebuild_mappings()
            {
                this->full_memslot_sync_needed_ = true;
                this->mappings_dirty_ = true;
            }

            void rebuild_mappings_range(const uint64_t gpa_begin, const uint64_t gpa_end)
            {
                if (gpa_end <= gpa_begin)
                {
                    return;
                }

                this->mappings_dirty_ = true;
                if (!this->dirty_memslot_ranges_.empty())
                {
                    auto& last = this->dirty_memslot_ranges_.back();
                    if (gpa_begin <= last.second && gpa_end >= last.first)
                    {
                        last.first = (std::min)(last.first, gpa_begin);
                        last.second = (std::max)(last.second, gpa_end);
                        return;
                    }
                }
                this->dirty_memslot_ranges_.emplace_back(gpa_begin, gpa_end);
            }

            void flush_dirty_mappings()
            {
                if (!this->mappings_dirty_)
                {
                    return;
                }

                this->mappings_dirty_ = false;
                this->synchronize_memslots();
            }

            void synchronize_memslots_in_range(const uint64_t range_begin, const uint64_t range_end, const bool full_scan)
            {
                const auto gpa_start = full_scan ? this->gpa_pages_.cbegin() : this->gpa_pages_.lower_bound(range_begin);
                const auto gpa_stop = full_scan ? this->gpa_pages_.cend() : this->gpa_pages_.lower_bound(range_end);

                std::map<uint64_t, installed_memslot> desired{};
                bool have_run = false;
                uint64_t run_gpa = 0;
                uint8_t* run_host = nullptr;
                uint32_t run_flags = 0;
                size_t run_size = 0;
                const auto flush_run = [&] {
                    if (have_run)
                    {
                        desired[run_gpa] = installed_memslot{.size = run_size, .host = run_host, .flags = run_flags};
                        have_run = false;
                    }
                };

                for (auto it = gpa_start; it != gpa_stop; ++it)
                {
                    const auto gpa = it->first;
                    const auto* const page = it->second;
                    if (!page || page->host_page == nullptr || page->permissions == memory_permission::none)
                    {
                        continue;
                    }

                    auto* const host = static_cast<uint8_t*>(page->host_page);
                    const auto flags = this->to_kvm_map_flags(page->permissions, gpa);
                    if (have_run && gpa == run_gpa + run_size && host == run_host + run_size && flags == run_flags)
                    {
                        run_size += page_size;
                        continue;
                    }

                    flush_run();
                    run_gpa = gpa;
                    run_host = host;
                    run_flags = flags;
                    run_size = page_size;
                    have_run = true;
                }
                flush_run();

                const auto slot_start = full_scan ? this->current_slots_.begin() : this->current_slots_.lower_bound(range_begin);
                const auto slot_stop = full_scan ? this->current_slots_.end() : this->current_slots_.lower_bound(range_end);

                bool has_slot_deletions = false;
                for (auto it = slot_start; it != slot_stop; ++it)
                {
                    const auto entry = desired.find(it->first);
                    if (entry == desired.end() || entry->second.size != it->second.size || entry->second.host != it->second.host ||
                        entry->second.flags != it->second.flags)
                    {
                        has_slot_deletions = true;
                        break;
                    }
                }

                if (has_slot_deletions && this->log_dirty_pages_)
                {
                    this->ensure_dirty_ring_harvested();
                    if (this->dirty_ring_ == nullptr)
                    {
                        for (auto it = slot_start; it != slot_stop; ++it)
                        {
                            if ((it->second.flags & KVM_MEM_LOG_DIRTY_PAGES) != 0 && !this->queried_slots_.contains(it->first))
                            {
                                this->query_dirty_slot(it->first, it->second.id, it->second.size);
                                this->queried_slots_.insert(it->first);
                            }
                        }
                    }
                }

                for (auto it = slot_start; it != slot_stop;)
                {
                    const auto entry = desired.find(it->first);
                    if (entry != desired.end() && entry->second.size == it->second.size && entry->second.host == it->second.host &&
                        entry->second.flags == it->second.flags)
                    {
                        desired.erase(entry);
                        ++it;
                    }
                    else
                    {
                        this->queried_slots_.erase(it->first);
                        this->delete_memslot(it->second.id);
                        it = this->current_slots_.erase(it);
                    }
                }

                for (const auto& [run_gpa, run] : desired)
                {
                    const auto slot = this->allocate_slot_id();
                    this->set_memslot(slot, run_gpa, run.size, run.host, run.flags);
                    this->current_slots_[run_gpa] = installed_memslot{.id = slot, .size = run.size, .host = run.host, .flags = run.flags};
                    this->slot_gpas_[static_cast<uint32_t>(slot)] = run_gpa;
                    if (this->log_dirty_pages_ && (run.flags & KVM_MEM_LOG_DIRTY_PAGES) != 0)
                    {
                        if (this->dirty_ring_ == nullptr && this->manual_dirty_log_)
                        {
                            this->clear_dirty_slot(static_cast<uint32_t>(slot), run.size);
                        }
                    }
                }
            }

            void synchronize_memslots()
            {
                const bool full_scan = this->full_memslot_sync_needed_ || this->dirty_memslot_ranges_.empty();
                this->full_memslot_sync_needed_ = false;
                auto dirty_ranges = std::move(this->dirty_memslot_ranges_);
                this->dirty_memslot_ranges_.clear();

                if (full_scan)
                {
                    this->synchronize_memslots_in_range(0, UINT64_MAX, true);
                    return;
                }

                // Expand each dirty range to cover existing memslots that overlap it. Avoid coalescing
                // merely abutting valid slots unless slot pressure is high, since deleting a valid memslot
                // forces KVM's synchronize_srcu() (~0.3-1 ms) solely to merge adjacent slots.
                const bool coalesce_abutting =
                    this->max_memslots_ > 0 && this->current_slots_.size() > static_cast<size_t>(this->max_memslots_) / 2;
                std::vector<std::pair<uint64_t, uint64_t>> expanded{};
                expanded.reserve(dirty_ranges.size());
                for (auto [lo, hi] : dirty_ranges)
                {
                    if (!this->current_slots_.empty())
                    {
                        auto before = this->current_slots_.upper_bound(lo);
                        if (before != this->current_slots_.begin())
                        {
                            --before;
                            const auto prev_end = before->first + before->second.size;
                            if (coalesce_abutting ? (prev_end >= lo) : (prev_end > lo))
                            {
                                lo = (std::min)(lo, before->first);
                                hi = (std::max)(hi, prev_end);
                            }
                        }

                        auto at_end = this->current_slots_.upper_bound(hi);
                        if (at_end != this->current_slots_.begin())
                        {
                            --at_end;
                            const auto end_slot_end = at_end->first + at_end->second.size;
                            if ((coalesce_abutting ? (at_end->first <= hi) : (at_end->first < hi)) && end_slot_end > hi)
                            {
                                hi = end_slot_end;
                            }
                        }
                    }
                    expanded.emplace_back(lo, hi);
                }

                std::ranges::sort(expanded);
                std::vector<std::pair<uint64_t, uint64_t>> merged{};
                for (const auto& [lo, hi] : expanded)
                {
                    if (!merged.empty() && lo <= merged.back().second)
                    {
                        merged.back().second = (std::max)(merged.back().second, hi);
                    }
                    else
                    {
                        merged.emplace_back(lo, hi);
                    }
                }

                for (const auto& [lo, hi] : merged)
                {
                    this->synchronize_memslots_in_range(lo, hi, false);
                }
            }

            int allocate_slot_id()
            {
                if (!this->free_slot_ids_.empty())
                {
                    const auto slot = this->free_slot_ids_.back();
                    this->free_slot_ids_.pop_back();
                    return slot;
                }

                if (this->next_slot_id_ >= this->max_memslots_)
                {
                    throw std::runtime_error("Exhausted KVM memory slots");
                }

                return this->next_slot_id_++;
            }

            void set_memslot(int slot, uint64_t guest_address, size_t size, void* host_base, uint32_t flags)
            {
                kvm_userspace_memory_region region{};
                region.slot = static_cast<uint32_t>(slot);
                region.flags = flags;
                region.guest_phys_addr = guest_address;
                region.memory_size = size;
                region.userspace_addr = reinterpret_cast<uint64_t>(host_base);
                if (::ioctl(this->vm_fd_.get(), KVM_SET_USER_MEMORY_REGION, &region) < 0)
                {
                    std::ostringstream stream;
                    stream << "KVM_SET_USER_MEMORY_REGION failed for slot " << slot << " gpa 0x" << std::hex << guest_address << " size 0x"
                           << size << " host 0x" << reinterpret_cast<uintptr_t>(host_base) << " flags 0x" << flags << ": "
                           << std::strerror(errno);
                    throw std::runtime_error(stream.str());
                }
            }

            void delete_memslot(int slot)
            {
                kvm_userspace_memory_region region{};
                region.slot = static_cast<uint32_t>(slot);
                region.memory_size = 0;
                check_ioctl_result(::ioctl(this->vm_fd_.get(), KVM_SET_USER_MEMORY_REGION, &region), "KVM_SET_USER_MEMORY_REGION");
                this->slot_gpas_.erase(static_cast<uint32_t>(slot));
                this->free_slot_ids_.push_back(slot);
            }

            uint32_t to_kvm_map_flags(memory_permission permissions, const uint64_t physical_page = 0) const
            {
                if (permissions == memory_permission::none)
                {
                    return 0;
                }

                uint32_t flags = 0;
                const bool writable = (permissions & memory_permission::write) != memory_permission::none;
                const bool coverage_writable = physical_page != 0 && this->coverage_writable_gpas_.contains(physical_page);
                if (!writable && !coverage_writable && this->readonly_mem_supported_)
                {
                    flags |= KVM_MEM_READONLY;
                }
                else if (writable && this->log_dirty_pages_)
                {
                    flags |= KVM_MEM_LOG_DIRTY_PAGES;
                }

                return flags;
            }

            void mark_dirty_range(const uint64_t address, const size_t size)
            {
                if (!this->log_dirty_pages_ || size == 0)
                {
                    return;
                }

                const auto first = detail::align_down_to_page(address);
                const auto last = detail::align_down_to_page(address + size - 1);
                for (uint64_t page = first;; page += page_size)
                {
                    const auto it = this->mapped_pages_.find(page);
                    if (it != this->mapped_pages_.end() && it->second && it->second->physical_page)
                    {
                        this->dirty_gpas_.insert(*it->second->physical_page);
                    }
                    if (page == last)
                    {
                        break;
                    }
                }
            }

            std::map<uint64_t, installed_memslot>::const_iterator find_memslot(const uint64_t gpa) const
            {
                auto it = this->current_slots_.upper_bound(gpa);
                if (it == this->current_slots_.begin())
                {
                    return this->current_slots_.end();
                }

                --it;
                if (gpa >= it->first && gpa < it->first + it->second.size)
                {
                    return it;
                }

                return this->current_slots_.end();
            }

            void ensure_dirty_ring_harvested()
            {
                if (this->dirty_ring_ == nullptr || this->dirty_ring_harvested_)
                {
                    return;
                }

#if defined(KVM_CAP_DIRTY_LOG_RING) && defined(KVM_RESET_DIRTY_RINGS)
                bool harvested = false;
                while (true)
                {
                    auto& entry = this->dirty_ring_[this->dirty_ring_index_ % this->dirty_ring_size_];
                    const auto flags = std::atomic_ref<uint32_t>(entry.flags).load(std::memory_order_acquire);
                    if ((flags & KVM_DIRTY_GFN_F_DIRTY) == 0)
                    {
                        break;
                    }

                    if (const auto slot = this->slot_gpas_.find(entry.slot); slot != this->slot_gpas_.end())
                    {
                        this->dirty_gpas_.insert(slot->second + static_cast<uint64_t>(entry.offset) * page_size);
                    }
                    std::atomic_ref<uint32_t>(entry.flags).store(flags | KVM_DIRTY_GFN_F_RESET, std::memory_order_release);
                    this->dirty_ring_index_ = (this->dirty_ring_index_ + 1) % this->dirty_ring_size_;
                    harvested = true;
                }

                if (harvested)
                {
                    check_ioctl_result(::ioctl(this->vm_fd_.get(), KVM_RESET_DIRTY_RINGS, 0), "KVM_RESET_DIRTY_RINGS");
                }
#endif
                this->dirty_ring_harvested_ = true;
            }

            void query_dirty_slot(const uint64_t slot_gpa, const int id, const size_t size)
            {
                const auto pages = (size + page_size - 1) / page_size;
                auto& words = this->dirty_buffers_[slot_gpa];
                words.assign((pages + 63) / 64, 0);

                kvm_dirty_log log{};
                log.slot = static_cast<uint32_t>(id);
                log.dirty_bitmap = words.data();
                if (::ioctl(this->vm_fd_.get(), KVM_GET_DIRTY_LOG, &log) < 0)
                {
                    throw_errno("KVM_GET_DIRTY_LOG");
                }

                for (size_t word_index = 0; word_index < words.size(); ++word_index)
                {
                    auto word = words[word_index];
                    while (word != 0)
                    {
                        const auto bit = static_cast<size_t>(std::countr_zero(word));
                        const auto page_index = word_index * 64 + bit;
                        if (page_index < pages)
                        {
                            this->dirty_gpas_.insert(slot_gpa + page_index * page_size);
                        }
                        word &= word - 1;
                    }
                }
            }

            void clear_dirty_slot(const uint32_t id, const size_t size)
            {
#if defined(KVM_CLEAR_DIRTY_LOG)
                const auto pages = static_cast<uint32_t>((size + page_size - 1) / page_size);
                this->clear_dirty_buffer_.assign((pages + 63) / 64, ~uint64_t{0});

                kvm_clear_dirty_log log{};
                log.slot = id;
                log.num_pages = pages;
                log.first_page = 0;
                log.dirty_bitmap = this->clear_dirty_buffer_.data();
                if (::ioctl(this->vm_fd_.get(), KVM_CLEAR_DIRTY_LOG, &log) < 0)
                {
                    throw_errno("KVM_CLEAR_DIRTY_LOG");
                }
#else
                (void)id;
                (void)size;
#endif
            }

            void refresh_mmio_pages()
            {
                for (auto& [base, region] : this->mmio_regions_)
                {
                    for (size_t offset = 0; offset < region.size; offset += page_size)
                    {
                        const auto it = this->mapped_pages_.find(base + offset);
                        if (it != this->mapped_pages_.end() && it->second && it->second->host_page != nullptr)
                        {
                            const auto chunk = (std::min)(static_cast<size_t>(page_size), region.size - offset);
                            region.read_cb(offset, it->second->host_page, chunk);
                        }
                    }
                }
            }

            bool handle_pre_run_instruction()
            {
                std::array<std::byte, 3> opcode{};
                const auto rip = this->read_instruction_pointer();
                if (!detail::access_memory(this->mapped_pages_, rip, opcode.data(), opcode.size(), false))
                {
                    return false;
                }

                if (opcode[0] == std::byte{0x0F} && opcode[1] == std::byte{0xA2})
                {
                    return this->handle_instruction_hook(x86_hookable_instructions::cpuid, 2);
                }

                if (opcode[0] == std::byte{0x0F} && opcode[1] == std::byte{0x31})
                {
                    return this->handle_instruction_hook(x86_hookable_instructions::rdtsc, 2);
                }

                if (opcode[0] == std::byte{0x0F} && opcode[1] == std::byte{0x01} && opcode[2] == std::byte{0xF9})
                {
                    return this->handle_instruction_hook(x86_hookable_instructions::rdtscp, 3);
                }

                if (opcode[0] == int3_opcode)
                {
                    return this->handle_breakpoint_instruction();
                }

                if (opcode[0] == std::byte{0x0F} && opcode[1] == std::byte{0x0B})
                {
                    return this->handle_invalid_instruction_hook();
                }

                return false;
            }

            bool handle_breakpoint_instruction()
            {
                const auto rip = this->read_instruction_pointer();
                bool handled = false;
                bool rip_changed = false;
                for (auto& [_, hook] : this->interrupt_hooks_)
                {
                    hook(*this, static_cast<int>(breakpoint_interrupt));
                    handled = true;
                    rip_changed = rip_changed || this->read_instruction_pointer() != rip;
                }

                if (handled && !rip_changed && !this->stop_requested_)
                {
                    this->advance_rip(1);
                }

                return handled;
            }

            bool handle_instruction_hook(x86_hookable_instructions type, uint64_t instruction_size)
            {
                // Capture RIP before the callbacks so the post-callback comparison can tell whether a
                // callback redirected execution; only advance past the instruction if it did not.
                const auto rip = this->read_instruction_pointer();

                bool handled = false;
                bool skip = false;
                for (auto& [_, hook] : this->instruction_hooks_)
                {
                    if (hook.type != type)
                    {
                        continue;
                    }

                    handled = true;
                    if (hook.callback(*this, 0) == instruction_hook_continuation::skip_instruction)
                    {
                        skip = true;
                    }
                }

                if (handled && skip)
                {
                    if (this->read_instruction_pointer() == rip)
                    {
                        this->advance_rip(instruction_size);
                    }

                    return true;
                }

                return false;
            }

            bool handle_invalid_instruction_hook()
            {
                bool consumed = false;
                const auto rip = this->read_instruction_pointer();
                for (auto& [_, hook] : this->instruction_hooks_)
                {
                    if (hook.type != x86_hookable_instructions::invalid)
                    {
                        continue;
                    }

                    if (hook.callback(*this, 0) == instruction_hook_continuation::skip_instruction)
                    {
                        consumed = true;
                    }
                }

                if (consumed && this->read_instruction_pointer() == rip)
                {
                    this->advance_rip(2);
                }

                return consumed;
            }

            std::optional<std::pair<mmio_region*, uint64_t>> find_mmio_region_for_physical_address(uint64_t physical_address)
            {
                for (auto& [base, region] : this->mmio_regions_)
                {
                    for (size_t offset = 0; offset < region.size; offset += page_size)
                    {
                        const auto it = this->mapped_pages_.find(base + offset);
                        if (it == this->mapped_pages_.end() || !it->second || !it->second->physical_page)
                        {
                            continue;
                        }

                        const auto page_gpa = *it->second->physical_page;
                        if (physical_address >= page_gpa && physical_address < page_gpa + page_size)
                        {
                            return std::make_pair(&region, offset + (physical_address - page_gpa));
                        }
                    }
                }

                return std::nullopt;
            }

            std::optional<uint64_t> translate_guest_physical_address(uint64_t physical_address)
            {
                for (auto& [guest_page, page] : this->mapped_pages_)
                {
                    if (!page || !page->physical_page)
                    {
                        continue;
                    }

                    const auto page_gpa = *page->physical_page;
                    if (physical_address >= page_gpa && physical_address < page_gpa + page_size)
                    {
                        return guest_page + (physical_address - page_gpa);
                    }
                }

                return std::nullopt;
            }

            bool maps_page_for(const uint64_t address, const memory_operation operation) const
            {
                const auto entry = this->mapped_pages_.find(detail::align_down_to_page(address));
                if (entry == this->mapped_pages_.end() || !entry->second || entry->second->host_page == nullptr)
                {
                    return false;
                }

                const auto required = operation == memory_operation::write ? memory_permission::write : memory_permission::read;
                return (entry->second->permissions & required) == required;
            }

            // KVM_EXIT_MMIO arrives in the middle of KVM's emulation of the instruction: KVM splits the access into
            // exits of at most 8 bytes, and the next KVM_RUN completes each one with run->mmio.data instead of
            // executing the access again. Once the page is accessible, every remaining exit of that access has to be
            // carried out here on the guest memory.
            void complete_mmio_from_guest_memory(const uint64_t address)
            {
                auto& mmio = this->run_->mmio;
                if (mmio.is_write)
                {
                    this->write_memory(address, mmio.data, mmio.len);
                }
                else
                {
                    this->read_memory(address, mmio.data, mmio.len);
                }
            }

            bool handle_mmio_exit()
            {
                const auto& mmio = this->run_->mmio;
                if (const auto mapping = this->find_mmio_region_for_physical_address(mmio.phys_addr))
                {
                    auto* const region = mapping->first;
                    const auto offset = mapping->second;
                    if (mmio.is_write)
                    {
                        region->write_cb(offset, mmio.data, mmio.len);
                    }
                    else
                    {
                        region->read_cb(offset, this->run_->mmio.data, mmio.len);
                    }

                    return true;
                }

                const auto translated_guest_address = this->translate_guest_physical_address(mmio.phys_addr);
                const auto violation_address = translated_guest_address.value_or(mmio.phys_addr);
                const auto violation_type = translated_guest_address ? memory_violation_type::protection : memory_violation_type::unmapped;
                const auto operation = mmio.is_write ? memory_operation::write : memory_operation::read;
                const auto is_accessible = [&] { return translated_guest_address && this->maps_page_for(violation_address, operation); };

                if (is_accessible())
                {
                    this->complete_mmio_from_guest_memory(violation_address);
                    return true;
                }

                for (size_t i = this->memory_violation_hooks_.size(); i > 0; --i)
                {
                    const auto result =
                        this->memory_violation_hooks_[i - 1].second(*this, violation_address, mmio.len, operation, violation_type);
                    if (result == memory_violation_continuation::restart && is_accessible())
                    {
                        this->complete_mmio_from_guest_memory(violation_address);
                        return true;
                    }

                    if (result == memory_violation_continuation::resume || result == memory_violation_continuation::restart)
                    {
                        return true;
                    }
                }

                return false;
            }

            bool handle_exception(uint32_t exception, uint64_t error_code)
            {
                if (exception == invalid_opcode_interrupt && this->handle_invalid_instruction_hook())
                {
                    return true;
                }

                if (exception == 14 && !this->memory_violation_hooks_.empty())
                {
                    const auto fault_address = this->reg<uint64_t>(x86_register::cr2);
                    memory_operation operation = memory_operation::read;
                    if ((error_code & 0x10) != 0)
                    {
                        operation = memory_operation::exec;
                    }
                    else if ((error_code & 0x2) != 0)
                    {
                        operation = memory_operation::write;
                    }
                    const auto type = (error_code & 0x1) ? memory_violation_type::protection : memory_violation_type::unmapped;
                    for (size_t i = this->memory_violation_hooks_.size(); i > 0; --i)
                    {
                        const auto result = this->memory_violation_hooks_[i - 1].second(*this, fault_address, 1, operation, type);
                        if (result == memory_violation_continuation::resume || result == memory_violation_continuation::restart)
                        {
                            return true;
                        }
                    }
                }

                bool handled = false;
                for (auto& [_, hook] : this->interrupt_hooks_)
                {
                    hook(*this, static_cast<int>(exception));
                    handled = true;
                }

                return handled;
            }

            bool handle_exception_trap(uint64_t stub_rip)
            {
                const auto vector = static_cast<uint32_t>((stub_rip - 1 - this->exception_stub_page_) / exception_stub_stride);

                // The CPU pushed the exception frame onto the IST stack; RSP now points at its base.
                auto regs = this->get_regs();
                auto frame_address = regs.rsp;

                uint64_t error_code = 0;
                if (exception_has_error_code(vector))
                {
                    this->read_memory(frame_address, &error_code, sizeof(error_code));
                    frame_address += sizeof(uint64_t);
                }

                detail::exception_frame frame{};
                this->read_memory(frame_address, &frame, sizeof(frame));

                // Recover from a page fault during fast CPL0 ret emulation (corrupted guest ESP/RSP) by
                // redirecting back to .Lcoverage_restore so ring-3 takes the native #PF at the ret instruction.
                if (vector == 14 && frame.cs == kernel_code_selector && this->coverage_handler_page_ != 0 &&
                    (frame.rip == this->coverage_fast_ret32_load_rip_ || frame.rip == this->coverage_fast_ret64_load_rip_))
                {
                    frame.rip = this->coverage_restore_rip_;
                    this->write_memory(frame_address, &frame, sizeof(frame));
                    regs.rsp = frame_address;
                    regs.rip = this->iretq_trampoline_ + 11;
                    this->set_regs(regs);
                    return true;
                }

                if ((vector == breakpoint_interrupt || vector == 1) && this->coverage_flush_requested_)
                {
                    this->coverage_flush_requested_ = false;
                    if (this->static_coverage_active_)
                    {
                        if (vector == breakpoint_interrupt && frame.rip > 0)
                        {
                            frame.rip -= 1;
                        }
                        return this->resume_from_exception_frame(frame, frame_address, regs);
                    }
                    if (vector == breakpoint_interrupt && frame.rip > 0)
                    {
                        const auto bp_address = frame.rip - 1;
                        frame.rip = bp_address;
                        const auto patch = this->coverage_patches_.find(bp_address);
                        if (patch != this->coverage_patches_.end() && patch->second.kind == coverage_patch_kind::frontier)
                        {
                            this->discover_reachable_coverage_blocks(bp_address, static_cast<uint16_t>(frame.cs));
                            if (this->coverage_blocks_.contains(bp_address))
                            {
                                this->report_execution_coverage(bp_address);
                            }
                            else
                            {
                                this->retire_block_coverage_patch(bp_address);
                            }
                        }
                    }
                    else if (vector == 1)
                    {
                        this->mark_coverage_target_discovered(frame.rip);
                    }
                    return this->resume_from_exception_frame(frame, frame_address, regs);
                }

                if (vector == 1 && this->pending_writable_exec_page_replant_)
                {
                    if (this->handle_writable_exec_page_replant_debug(frame, frame_address, regs))
                    {
                        return true;
                    }
                }

                if (vector == 14 && (error_code & 0x1B) == 0x3)
                {
                    const auto fault_address = this->reg<uint64_t>(x86_register::cr2);
                    const auto page_va = detail::align_down_to_page(fault_address);
                    if (const auto page_it = this->mapped_pages_.find(page_va);
                        page_it != this->mapped_pages_.end() && page_it->second &&
                        ((error_code & 0x4) == 0 || page_it->second->user_accessible) &&
                        (page_it->second->permissions & memory_permission::write) != memory_permission::none)
                    {
                        const bool had_coverage = this->has_planted_coverage_patch_on_page(page_va);
                        const bool had_exec_hook = this->has_planted_execution_hook_on_page(page_va);
                        const bool was_rwx_protected = this->rwx_write_protected_pages_.contains(page_va);
                        const auto* const pte = detail::find_page_table_entry(this->page_table_views_, this->pml4_gpa_, page_va);
                        const bool pte_now_writable = pte != nullptr && (*pte & detail::page_table_entry_writable) != 0;
                        if (had_coverage || had_exec_hook || was_rwx_protected || pte_now_writable)
                        {
                            if (had_coverage)
                            {
                                if (!this->coverage_patches_.empty() || !this->coverage_blocks_.empty())
                                {
                                    this->erase_coverage_range(page_va, page_size, true);
                                    this->dynamic_coverage_retired_pages_.insert(page_va);
                                }
                                if (!this->static_coverage_blocks_.empty())
                                {
                                    this->retire_static_coverage_range(page_va, page_size);
                                }
                            }
                            if (had_exec_hook)
                            {
                                this->unplant_execution_hook_range(page_va, page_size);
                                this->pending_writable_exec_page_replant_ = page_va;
                                this->pending_writable_exec_page_had_tf_ = (frame.rflags & (uint64_t{1} << 8)) != 0;
                                frame.rflags |= (uint64_t{1} << 8);
                            }
                            else
                            {
                                this->sync_patched_page_write_protection(page_va);
                            }
                            return this->resume_from_exception_frame(frame, frame_address, regs);
                        }
                    }
                }

                if (vector == 1 && this->pending_execution_hook_rearm_)
                {
                    if (this->handle_execution_hook_rearm_debug(frame, frame_address, regs))
                    {
                        return true;
                    }
                }

                if (vector == breakpoint_interrupt && frame.rip > 0)
                {
                    const auto bp_address = frame.rip - 1;
                    if (const auto patch_it = this->execution_hook_patches_.find(bp_address);
                        patch_it != this->execution_hook_patches_.end() && patch_it->second.planted)
                    {
                        return this->handle_execution_hook_breakpoint(bp_address, frame, frame_address, regs);
                    }
                }

                const bool had_pending_rearm = this->pending_execution_hook_rearm_.has_value();
                const auto pending_rearm_addr = this->pending_execution_hook_rearm_.value_or(0);
                const bool pending_rearm_had_tf = this->pending_execution_hook_rearm_had_tf_;
                if (had_pending_rearm && !pending_rearm_had_tf)
                {
                    frame.rflags &= ~(uint64_t{1} << 8);
                }

                this->set_regs(regs);
                this->set_sregs(this->get_sregs());
                // Compatibility selectors are exposed only through the cache while callbacks run.
                const auto result =
                    detail::dispatch_exception_context(this->regs_cache_, this->sregs_cache_, frame, vector, frame_address,
                                                       this->iretq_trampoline_, [&] { return this->handle_exception(vector, error_code); });
                if (result.return_frame)
                {
                    this->write_memory(frame_address, &*result.return_frame, sizeof(*result.return_frame));
                    this->compat_entry_pending_ = false;
                }

                if (had_pending_rearm && this->pending_execution_hook_rearm_ == pending_rearm_addr)
                {
                    const auto resume_rip = result.return_frame ? result.return_frame->rip : this->regs_cache_.rip;
                    if (resume_rip != pending_rearm_addr)
                    {
                        this->pending_execution_hook_rearm_.reset();
                        this->pending_execution_hook_rearm_had_tf_ = false;
                        if (this->execution_hook_patches_.contains(pending_rearm_addr))
                        {
                            this->plant_execution_hook_patch(pending_rearm_addr);
                        }
                    }
                    else if (!this->stop_requested_)
                    {
                        if (result.return_frame)
                        {
                            auto updated_frame = *result.return_frame;
                            updated_frame.rflags |= (uint64_t{1} << 8);
                            this->write_memory(frame_address, &updated_frame, sizeof(updated_frame));
                        }
                        else
                        {
                            this->regs_cache_.rflags |= (uint64_t{1} << 8);
                            this->regs_cache_dirty_ = true;
                        }
                    }
                }
                return result.handled;
            }

            void clear_pending_exception_state()
            {
                if (!this->vcpu_events_may_be_dirty_)
                {
                    return;
                }

                // After the synthetic IDT has delivered an exception and we have rewound the vCPU to the
                // faulting context, KVM may still hold a pending exception/interrupt event. On AMD (SVM)
                // that stale event gets re-injected on the next entry, cascading into a triple fault;
                // Intel (VMX) happens to tolerate it. Drop the pending event explicitly. Mirrors the WHP
                // backend fix for AMD hosts (PR #808).
                kvm_vcpu_events events{};
                if (::ioctl(this->vcpu_fd_.get(), KVM_GET_VCPU_EVENTS, &events) < 0)
                {
                    return;
                }

                // Linux KVM hides exception.injected/pending in KVM_GET_VCPU_EVENTS for software
                // exceptions (#BP=3, #OF=4) and interrupt.injected for software interrupts (INT n),
                // while leaving .nr populated. If the caller subsequently changes RIP (e.g. on a
                // thread switch), that hidden event would be injected into the new thread at RIP+1.
                // Check .nr and interrupt.shadow too, and zero them when clearing.
                if (events.exception.injected == 0 && events.exception.pending == 0 && events.exception.nr == 0 &&
                    events.exception.has_error_code == 0 && events.exception_has_payload == 0 && events.interrupt.injected == 0 &&
                    events.interrupt.nr == 0 && events.interrupt.soft == 0 && events.interrupt.shadow == 0 && events.nmi.injected == 0 &&
                    events.nmi.pending == 0)
                {
                    this->vcpu_events_may_be_dirty_ = false;
                    return;
                }

                events.exception.injected = 0;
                events.exception.pending = 0;
                events.exception.nr = 0;
                events.exception.has_error_code = 0;
                events.exception.error_code = 0;
                events.exception_has_payload = 0;
                events.exception_payload = 0;
                events.interrupt.injected = 0;
                events.interrupt.nr = 0;
                events.interrupt.soft = 0;
                events.interrupt.shadow = 0;
                events.nmi.injected = 0;
                events.nmi.pending = 0;

                if (::ioctl(this->vcpu_fd_.get(), KVM_SET_VCPU_EVENTS, &events) == 0)
                {
                    this->vcpu_events_may_be_dirty_ = false;
                }
            }

            bool handle_debug_exit()
            {
                const auto rip = this->read_instruction_pointer();
                auto vector = 1;
                std::byte opcode{};
                if (detail::access_memory(this->mapped_pages_, rip, &opcode, sizeof(opcode), false) && opcode == int3_opcode)
                {
                    vector = static_cast<int>(breakpoint_interrupt);
                }
                else if (rip > 0 && detail::access_memory(this->mapped_pages_, rip - 1, &opcode, sizeof(opcode), false) &&
                         opcode == int3_opcode)
                {
                    vector = static_cast<int>(breakpoint_interrupt);
                }

                bool handled = false;
                for (auto& [_, hook] : this->interrupt_hooks_)
                {
                    hook(*this, vector);
                    handled = true;
                }

                return handled;
            }

            std::optional<uint64_t> handle_syscall_halt()
            {
                if (!this->syscall_hook_)
                {
                    return std::nullopt;
                }

                auto regs = this->get_regs();
                auto sregs = this->get_sregs();

                const auto post_syscall_rcx = regs.rcx;
                const auto post_syscall_r10 = regs.r10;
                auto saved_rflags = regs.r11;
                const auto pre_syscall_rip = post_syscall_rcx - syscall_instruction_size;

                if (this->pending_execution_hook_rearm_ && *this->pending_execution_hook_rearm_ == pre_syscall_rip)
                {
                    if (!this->pending_execution_hook_rearm_had_tf_)
                    {
                        saved_rflags &= ~(uint64_t{1} << 8);
                    }
                    const auto rearm_address = *this->pending_execution_hook_rearm_;
                    this->pending_execution_hook_rearm_.reset();
                    this->pending_execution_hook_rearm_had_tf_ = false;
                    if (this->execution_hook_patches_.contains(rearm_address))
                    {
                        this->plant_execution_hook_patch(rearm_address);
                    }
                }

                regs.rip = pre_syscall_rip;
                regs.rcx = post_syscall_r10;
                regs.rflags = saved_rflags;
                sregs.cs = make_segment(0x33, true, true);
                sregs.ss = make_segment(0x2B, false, true);
                this->set_regs(regs);
                this->set_sregs(sregs);

                const auto continuation = this->syscall_hook_->callback(*this, 0);

                regs = this->get_regs();
                if (continuation != instruction_hook_continuation::finalized_instruction_pointer)
                {
                    if (continuation == instruction_hook_continuation::skip_instruction && regs.rip == pre_syscall_rip)
                    {
                        regs.rip = post_syscall_rcx;
                    }
                    else
                    {
                        regs.rip += syscall_instruction_size;
                    }
                }

                sregs = this->get_sregs();
                sregs.cs = make_segment(0x33, true, true);
                sregs.ss = make_segment(0x2B, false, true);
                this->set_regs(regs);
                this->set_sregs(sregs);
                return pre_syscall_rip;
            }

            void advance_rip(uint64_t amount)
            {
                auto regs = this->get_regs();
                regs.rip += amount;
                this->set_regs(regs);
            }

            emulator_hook* make_hook()
            {
                return reinterpret_cast<emulator_hook*>(this->next_hook_id_++);
            }

            uint64_t get_msr(uint32_t msr) const
            {
                alignas(kvm_msrs) std::array<std::byte, sizeof(kvm_msrs) + sizeof(kvm_msr_entry)> storage{};
                auto* msrs = reinterpret_cast<kvm_msrs*>(storage.data());
                auto* entry = reinterpret_cast<kvm_msr_entry*>(storage.data() + offsetof(kvm_msrs, entries));
                msrs->nmsrs = 1;
                entry->index = msr;

                const auto rc = ::ioctl(this->vcpu_fd_.get(), KVM_GET_MSRS, msrs);
                if (rc != 1)
                {
                    throw std::runtime_error("KVM_GET_MSRS failed");
                }

                return entry->data;
            }

            void set_msr(uint32_t msr, uint64_t value)
            {
                alignas(kvm_msrs) std::array<std::byte, sizeof(kvm_msrs) + sizeof(kvm_msr_entry)> storage{};
                auto* msrs = reinterpret_cast<kvm_msrs*>(storage.data());
                auto* entry = reinterpret_cast<kvm_msr_entry*>(storage.data() + offsetof(kvm_msrs, entries));
                msrs->nmsrs = 1;
                entry->index = msr;
                entry->data = value;

                const auto rc = ::ioctl(this->vcpu_fd_.get(), KVM_SET_MSRS, msrs);
                if (rc != 1)
                {
                    throw std::runtime_error("KVM_SET_MSRS failed");
                }
            }

            // The general and segment registers are accessed many times per exit (syscall arguments,
            // results, the run loop's RIP checks, ...). KVM_GET_REGS/KVM_SET_REGS fetch and store the
            // whole register file, so doing one ioctl per single-register access is the dominant cost.
            // Cache both register sets: read fetches once and serves subsequent reads from the cache,
            // write updates the cache and marks it dirty, and the run loop flushes dirty state once
            // before KVM_RUN and invalidates the cache afterwards (the guest may have changed it).
            kvm_regs get_regs() const
            {
                if (!this->regs_cache_valid_)
                {
                    check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_GET_REGS, &this->regs_cache_), "KVM_GET_REGS");
                    this->regs_cache_valid_ = true;
                }
                return this->regs_cache_;
            }

            void set_regs(const kvm_regs& regs)
            {
                this->regs_cache_ = regs;
                this->regs_cache_valid_ = true;
                this->regs_cache_dirty_ = true;
            }

            kvm_sregs get_sregs() const
            {
                if (!this->sregs_cache_valid_)
                {
                    check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_GET_SREGS, &this->sregs_cache_), "KVM_GET_SREGS");
                    this->sregs_cache_valid_ = true;
                    this->kvm_live_cr4_ = this->sregs_cache_.cr4;
                    this->kvm_live_cr4_valid_ = true;
                }
                return this->sregs_cache_;
            }

            void set_sregs(const kvm_sregs& sregs)
            {
                this->sregs_cache_ = sregs;
                this->sregs_cache_valid_ = true;
                this->sregs_cache_dirty_ = true;
            }

            void flush_translation_cache()
            {
                if (!this->kvm_live_cr4_valid_)
                {
                    kvm_sregs live{};
                    check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_GET_SREGS, &live), "KVM_GET_SREGS");
                    this->kvm_live_cr4_ = live.cr4;
                    this->kvm_live_cr4_valid_ = true;
                }

                // Toggling CR4.PGE relative to KVM's currently loaded CR4 forces KVM_REQ_TLB_FLUSH_GUEST
                // on both Intel VMX and AMD SVM even when CR3 is unchanged (Linux 6.x+/7.0 skip TLB flush
                // on identical CR3). Sogen never sets PTE_GLOBAL, so leaving PGE flipped until the next
                // flush avoids the extra KVM_SET_SREGS round-trip and rides on KVM_SYNC_X86_SREGS.
                auto sregs = this->get_sregs();
                if (((sregs.cr4 ^ this->kvm_live_cr4_) & (1ull << 7)) == 0)
                {
                    sregs.cr4 ^= (1ull << 7);
                }
                this->set_sregs(sregs);
            }

            void flush_register_cache()
            {
                if (this->regs_cache_dirty_)
                {
#if defined(KVM_CAP_SYNC_REGS) && defined(KVM_SYNC_X86_REGS)
                    if (this->synchronized_registers_)
                    {
                        this->run_->s.regs.regs = this->regs_cache_;
                        this->run_->kvm_dirty_regs |= KVM_SYNC_X86_REGS;
                    }
                    else
#endif
                    {
                        check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_SET_REGS, &this->regs_cache_), "KVM_SET_REGS");
                    }
                    this->regs_cache_dirty_ = false;
                }
                if (this->sregs_cache_dirty_)
                {
#if defined(KVM_CAP_SYNC_REGS) && defined(KVM_SYNC_X86_SREGS)
                    if (this->synchronized_registers_)
                    {
                        this->run_->s.regs.sregs = this->sregs_cache_;
                        this->run_->kvm_dirty_regs |= KVM_SYNC_X86_SREGS;
                    }
                    else
#endif
                    {
                        check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_SET_SREGS, &this->sregs_cache_), "KVM_SET_SREGS");
                        this->kvm_live_cr4_ = this->sregs_cache_.cr4;
                        this->kvm_live_cr4_valid_ = true;
                    }
                    this->sregs_cache_dirty_ = false;
                }
                if (this->debugregs_cache_dirty_)
                {
                    check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_SET_DEBUGREGS, &this->debugregs_cache_), "KVM_SET_DEBUGREGS");
                    this->debugregs_cache_dirty_ = false;
                }
            }

            void invalidate_register_cache(const bool sync_from_run = false)
            {
                this->debugregs_cache_valid_ = false;
#if defined(KVM_CAP_SYNC_REGS) && defined(KVM_SYNC_X86_REGS) && defined(KVM_SYNC_X86_SREGS)
                if (this->synchronized_registers_)
                {
                    // If KVM_RUN returned early (e.g. -EINTR from immediate_exit or a pending signal
                    // before sync_regs() consumed kvm_dirty_regs), reclaim any unconsumed register sets
                    // back into the dirty cache so subsequent KVM_GET_REGS/KVM_GET_SREGS reads cannot
                    // clobber them with stale kernel state from a previously scheduled thread.
                    const auto unconsumed_dirty = this->run_->kvm_dirty_regs;
                    if ((unconsumed_dirty & KVM_SYNC_X86_REGS) != 0)
                    {
                        this->regs_cache_ = this->run_->s.regs.regs;
                        this->regs_cache_valid_ = true;
                        this->regs_cache_dirty_ = true;
                        this->run_->kvm_dirty_regs &= ~KVM_SYNC_X86_REGS;
                    }
                    if ((unconsumed_dirty & KVM_SYNC_X86_SREGS) != 0)
                    {
                        this->sregs_cache_ = this->run_->s.regs.sregs;
                        this->sregs_cache_valid_ = true;
                        this->sregs_cache_dirty_ = true;
                        this->kvm_live_cr4_valid_ = false;
                        this->run_->kvm_dirty_regs &= ~KVM_SYNC_X86_SREGS;
                    }

                    if (sync_from_run)
                    {
                        if (!this->regs_cache_dirty_)
                        {
                            if ((this->run_->kvm_valid_regs & KVM_SYNC_X86_REGS) != 0)
                            {
                                this->regs_cache_ = this->run_->s.regs.regs;
                                this->regs_cache_valid_ = true;
                            }
                            else
                            {
                                this->regs_cache_valid_ = false;
                            }
                        }

                        if (!this->sregs_cache_dirty_)
                        {
                            if ((this->run_->kvm_valid_regs & KVM_SYNC_X86_SREGS) != 0)
                            {
                                this->sregs_cache_ = this->run_->s.regs.sregs;
                                this->sregs_cache_valid_ = true;
                                this->kvm_live_cr4_ = this->sregs_cache_.cr4;
                                this->kvm_live_cr4_valid_ = true;
                            }
                            else
                            {
                                this->sregs_cache_valid_ = false;
                                this->kvm_live_cr4_valid_ = false;
                            }
                        }
                        return;
                    }
                }
#else
                (void)sync_from_run;
#endif
                if (!this->regs_cache_dirty_)
                {
                    this->regs_cache_valid_ = false;
                }
                if (!this->sregs_cache_dirty_)
                {
                    this->sregs_cache_valid_ = false;
                    this->kvm_live_cr4_valid_ = false;
                }
            }

            kvm_fpu get_fpu() const
            {
                kvm_fpu fpu{};
                check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_GET_FPU, &fpu), "KVM_GET_FPU");
                if (this->xcr0_mask_ != 0)
                {
                    const auto xsave = this->get_xsave();
                    const auto* raw = reinterpret_cast<const uint8_t*>(xsave.data());
                    uint64_t xstate_bv{};
                    std::memcpy(&xstate_bv, raw + 512, sizeof(xstate_bv));
                    if ((xstate_bv & 0x2ull) != 0)
                    {
                        std::memcpy(&fpu.mxcsr, raw + 24, sizeof(fpu.mxcsr));
                    }
                }
                return fpu;
            }

            void set_fpu(const kvm_fpu& fpu)
            {
                if (this->xcr0_mask_ != 0)
                {
                    auto xsave = this->get_xsave();
                    auto* raw = reinterpret_cast<uint8_t*>(xsave.data());
                    std::memcpy(raw + 0, &fpu.fcw, sizeof(fpu.fcw));
                    std::memcpy(raw + 2, &fpu.fsw, sizeof(fpu.fsw));
                    raw[4] = fpu.ftwx;
                    raw[5] = 0;
                    std::memcpy(raw + 6, &fpu.last_opcode, sizeof(fpu.last_opcode));
                    std::memcpy(raw + 8, &fpu.last_ip, sizeof(fpu.last_ip));
                    std::memcpy(raw + 16, &fpu.last_dp, sizeof(fpu.last_dp));
                    std::memcpy(raw + 24, &fpu.mxcsr, sizeof(fpu.mxcsr));
                    std::memcpy(raw + 32, fpu.fpr, sizeof(fpu.fpr));
                    std::memcpy(raw + 160, fpu.xmm, sizeof(fpu.xmm));
                    uint64_t xstate_bv{};
                    std::memcpy(&xstate_bv, raw + 512, sizeof(xstate_bv));
                    xstate_bv |= 0x3ull;
                    std::memcpy(raw + 512, &xstate_bv, sizeof(xstate_bv));
                    this->set_xsave(xsave);
                    return;
                }

                auto mutable_fpu = fpu;
                check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_SET_FPU, &mutable_fpu), "KVM_SET_FPU");
            }

            xsave_area get_xsave() const
            {
                // Captures the full extended state (x87, SSE, and the AVX YMM upper halves), unlike
                // KVM_GET_FPU which only sees the legacy fxsave area. Required so a thread preempted
                // mid-AVX keeps its complete vector state across a context switch.
                xsave_area xsave{};
                check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_GET_XSAVE, xsave.data()), "KVM_GET_XSAVE");
                return xsave;
            }

            void set_xsave(const xsave_area& xsave)
            {
                auto mutable_xsave = xsave;
                check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_SET_XSAVE, mutable_xsave.data()), "KVM_SET_XSAVE");
            }

            kvm_debugregs get_debugregs() const
            {
                if (!this->debugregs_cache_valid_)
                {
                    check_ioctl_result(::ioctl(this->vcpu_fd_.get(), KVM_GET_DEBUGREGS, &this->debugregs_cache_), "KVM_GET_DEBUGREGS");
                    this->debugregs_cache_valid_ = true;
                }
                return this->debugregs_cache_;
            }

            void set_debugregs(const kvm_debugregs& debugregs)
            {
                if (this->debugregs_cache_valid_ && std::memcmp(&this->debugregs_cache_, &debugregs, sizeof(debugregs)) == 0)
                {
                    return;
                }
                this->debugregs_cache_ = debugregs;
                this->debugregs_cache_valid_ = true;
                this->debugregs_cache_dirty_ = true;
            }

            static __u64* get_gp_register_pointer(kvm_regs& regs, register_name name)
            {
                switch (name)
                {
                case register_name::rax:
                    return &regs.rax;
                case register_name::rbx:
                    return &regs.rbx;
                case register_name::rcx:
                    return &regs.rcx;
                case register_name::rdx:
                    return &regs.rdx;
                case register_name::rsi:
                    return &regs.rsi;
                case register_name::rdi:
                    return &regs.rdi;
                case register_name::rbp:
                    return &regs.rbp;
                case register_name::rsp:
                    return &regs.rsp;
                case register_name::rip:
                    return &regs.rip;
                case register_name::r8:
                    return &regs.r8;
                case register_name::r9:
                    return &regs.r9;
                case register_name::r10:
                    return &regs.r10;
                case register_name::r11:
                    return &regs.r11;
                case register_name::r12:
                    return &regs.r12;
                case register_name::r13:
                    return &regs.r13;
                case register_name::r14:
                    return &regs.r14;
                case register_name::r15:
                    return &regs.r15;
                case register_name::rflags:
                    return &regs.rflags;
                default:
                    throw std::runtime_error("Unsupported KVM GP register");
                }
            }

            static const __u64* get_gp_register_pointer(const kvm_regs& regs, register_name name)
            {
                return get_gp_register_pointer(const_cast<kvm_regs&>(regs), name);
            }

            static kvm_segment& get_segment_register(kvm_sregs& sregs, register_name name)
            {
                switch (name)
                {
                case register_name::cs:
                    return sregs.cs;
                case register_name::ss:
                    return sregs.ss;
                case register_name::ds:
                    return sregs.ds;
                case register_name::es:
                    return sregs.es;
                case register_name::fs:
                    return sregs.fs;
                case register_name::gs:
                    return sregs.gs;
                case register_name::ldtr:
                    return sregs.ldt;
                case register_name::tr:
                    return sregs.tr;
                default:
                    throw std::runtime_error("Unsupported KVM segment register");
                }
            }

            static const kvm_segment& get_segment_register(const kvm_sregs& sregs, register_name name)
            {
                return get_segment_register(const_cast<kvm_sregs&>(sregs), name);
            }

            static kvm_dtable& get_table_register(kvm_sregs& sregs, register_name name)
            {
                switch (name)
                {
                case register_name::gdtr:
                    return sregs.gdt;
                case register_name::idtr:
                    return sregs.idt;
                default:
                    throw std::runtime_error("Unsupported KVM table register");
                }
            }

            static const kvm_dtable& get_table_register(const kvm_sregs& sregs, register_name name)
            {
                return get_table_register(const_cast<kvm_sregs&>(sregs), name);
            }

            static uint8_t* get_fp_register_pointer(kvm_fpu& fpu, register_name name)
            {
                const auto index = static_cast<int>(name) - static_cast<int>(register_name::fp0);
                if (index < 0 || index >= 8)
                {
                    throw std::runtime_error("Unsupported KVM FP register");
                }

                return fpu.fpr[index];
            }

            static const uint8_t* get_fp_register_pointer(const kvm_fpu& fpu, register_name name)
            {
                return get_fp_register_pointer(const_cast<kvm_fpu&>(fpu), name);
            }

            static uint8_t* get_xmm_register_pointer(kvm_fpu& fpu, register_name name)
            {
                const auto index = static_cast<int>(name) - static_cast<int>(register_name::xmm0);
                if (index < 0 || index >= 16)
                {
                    throw std::runtime_error("Unsupported KVM XMM register");
                }

                return fpu.xmm[index];
            }

            static const uint8_t* get_xmm_register_pointer(const kvm_fpu& fpu, register_name name)
            {
                return get_xmm_register_pointer(const_cast<kvm_fpu&>(fpu), name);
            }

            uint16_t code_selector() const
            {
                return static_cast<uint16_t>(this->get_sregs().cs.selector);
            }

            void write_idt_gate(const uint32_t vector, const uint64_t handler, const uint8_t gate_type,
                                const uint8_t ist_index = exception_ist_index)
            {
                auto* idt = static_cast<uint8_t*>(this->mapped_pages_.at(this->exception_idt_page_)->host_page);
                const uint64_t low = (handler & 0xFFFF) | (static_cast<uint64_t>(kernel_code_selector) << 16) |
                                     (static_cast<uint64_t>(ist_index & 0x7) << 32) | (static_cast<uint64_t>(gate_type) << 40) |
                                     (((handler >> 16) & 0xFFFF) << 48);
                const uint64_t high = (handler >> 32) & 0xFFFFFFFF;
                std::memcpy(idt + vector * 16, &low, sizeof(low));
                std::memcpy(idt + vector * 16 + 8, &high, sizeof(high));
            }

            bool is_inside_coverage_handler(const uint64_t rip) const
            {
                if (this->coverage_handler_page_ != 0)
                {
                    const auto handler_size = static_cast<uint64_t>(sogen_kvm_coverage_handler_end - sogen_kvm_coverage_handler_start);
                    if (rip >= this->coverage_handler_page_ && rip < this->coverage_handler_page_ + handler_size)
                    {
                        return true;
                    }
                }
                if (this->static_coverage_handler_page_ != 0)
                {
                    const auto static_size =
                        static_cast<uint64_t>(sogen_kvm_static_coverage_handler_end - sogen_kvm_static_coverage_handler_start);
                    if (rip >= this->static_coverage_handler_page_ && rip < this->static_coverage_handler_page_ + static_size)
                    {
                        return true;
                    }
                }
                return false;
            }

            static_coverage_table_entry* static_coverage_table()
            {
                if (!this->static_coverage_table_backing_)
                {
                    return nullptr;
                }
                return reinterpret_cast<static_coverage_table_entry*>(this->static_coverage_table_backing_.get());
            }

            std::vector<static_coverage_block>::iterator lower_bound_static_coverage_block(const uint64_t address)
            {
                return std::ranges::lower_bound(this->static_coverage_blocks_, address, {}, &static_coverage_block::address);
            }

            std::vector<static_coverage_block>::const_iterator lower_bound_static_coverage_block(const uint64_t address) const
            {
                return std::ranges::lower_bound(this->static_coverage_blocks_, address, {}, &static_coverage_block::address);
            }

            static_coverage_block* find_static_coverage_block(const uint64_t address)
            {
                const auto it = this->lower_bound_static_coverage_block(address);
                if (it != this->static_coverage_blocks_.end() && it->address == address)
                {
                    return &*it;
                }
                return nullptr;
            }

            const static_coverage_block* find_static_coverage_block(const uint64_t address) const
            {
                const auto it = this->lower_bound_static_coverage_block(address);
                if (it != this->static_coverage_blocks_.end() && it->address == address)
                {
                    return &*it;
                }
                return nullptr;
            }

            bool has_active_static_coverage_patch(const uint64_t address) const
            {
                if (!this->static_coverage_active_)
                {
                    return false;
                }
                const auto* block = this->find_static_coverage_block(address);
                return block != nullptr && !block->fired && !block->detached && !this->execution_hook_patches_.contains(address);
            }

            struct mapped_internal_region
            {
                std::shared_ptr<uint8_t> backing{};
                uint64_t va_start = 0;
                uint64_t gpa_start = 0;
                size_t size = 0;
            };

            mapped_internal_region allocate_internal_region(const size_t size)
            {
                mapped_internal_region region{};
                region.backing = allocate_backing_memory(size);
                region.va_start = this->next_internal_virtual_address_;
                region.gpa_start = this->next_internal_gpa_;
                region.size = size;
                // Reserve the full VA and GPA spans up front so page-table pages allocated inside
                // ensure_virtual_mapping() cannot interleave into [gpa_start, gpa_start + size).
                this->next_internal_virtual_address_ += size;
                this->next_internal_gpa_ += size;

                auto* const raw = region.backing.get();
                for (uint64_t offset = 0; offset < size; offset += page_size)
                {
                    const auto page_gpa = region.gpa_start + offset;
                    const auto page_va = region.va_start + offset;

                    auto page = std::make_unique<mapped_page>();
                    page->owned_page = region.backing;
                    page->host_page = raw + offset;
                    page->permissions = memory_permission::read_write;
                    page->user_accessible = false;
                    page->physical_page = page_gpa;

                    auto* const stored = page.get();
                    this->mapped_pages_[page_va] = std::move(page);
                    if (!this->gpa_pages_.emplace(page_gpa, stored).second)
                    {
                        throw std::logic_error("Duplicate KVM guest physical page");
                    }
                    this->ensure_virtual_mapping(page_va, page_gpa, false);
                }

                this->rebuild_mappings_range(region.gpa_start, region.gpa_start + size);
                return region;
            }

            void unmap_internal_region(mapped_internal_region& region)
            {
                if (!region.backing || region.size == 0)
                {
                    region = {};
                    return;
                }

                for (uint64_t offset = 0; offset < region.size; offset += page_size)
                {
                    const auto page_va = region.va_start + offset;
                    const auto page_gpa = region.gpa_start + offset;
                    if (auto* const pte = detail::find_page_table_entry(this->page_table_views_, this->pml4_gpa_, page_va);
                        pte != nullptr && (*pte & detail::page_table_entry_present) != 0)
                    {
                        *pte = 0;
                        this->tlb_flush_needed_ = true;
                    }
                    this->gpa_pages_.erase(page_gpa);
                    this->mapped_pages_.erase(page_va);
                }
                this->rebuild_mappings_range(region.gpa_start, region.gpa_start + region.size);
                region = {};
            }

            uint32_t insert_static_coverage_table_entry(const uint64_t address, const std::byte original, const bool active)
            {
                auto* const table = this->static_coverage_table();
                const auto mask = this->static_coverage_table_entries_ - 1;
                auto index = ((address >> 4) ^ address) & mask;
                for (uint64_t probes = 0; probes < this->static_coverage_table_entries_; ++probes)
                {
                    auto& entry = table[index];
                    if (entry.address == 0 || entry.address == address)
                    {
                        entry.address = address;
                        entry.original = original;
                        entry.active = active ? 1 : 0;
                        return static_cast<uint32_t>(index);
                    }
                    index = (index + 1) & mask;
                }
                throw std::runtime_error("Static KVM coverage table is full");
            }

            void ensure_static_coverage_initialized(const size_t expected_blocks)
            {
                if (this->static_coverage_handler_page_ == 0)
                {
                    const auto handler_size =
                        static_cast<size_t>(sogen_kvm_static_coverage_handler_end - sogen_kvm_static_coverage_handler_start);
                    if (handler_size > page_size)
                    {
                        throw std::runtime_error("KVM static coverage handler exceeds one page");
                    }

                    this->static_coverage_handler_page_ = this->allocate_internal_page(true);
                    this->static_coverage_state_region_ = this->allocate_internal_region(static_coverage_state_size);
                    this->static_coverage_state_backing_ = this->static_coverage_state_region_.backing;

                    auto* const handler = static_cast<uint8_t*>(this->mapped_pages_.at(this->static_coverage_handler_page_)->host_page);
                    std::memcpy(handler, sogen_kvm_static_coverage_handler_start, handler_size);

                    const auto patch_pointer = [&](const uint8_t* symbol, const uint64_t value) {
                        const auto offset = static_cast<size_t>(symbol - sogen_kvm_static_coverage_handler_start);
                        std::memcpy(handler + offset, &value, sizeof(value));
                    };
                    patch_pointer(sogen_kvm_static_coverage_state_pointer, this->static_coverage_state_region_.va_start);
                    patch_pointer(sogen_kvm_static_coverage_breakpoint_fallback, this->exception_stub_page_ + 3 * exception_stub_stride);
                    this->rebuild_mappings();
                }

                const auto needed_entries = std::bit_ceil(std::max<size_t>(1024, expected_blocks + (expected_blocks / 8) + 64));
                if (this->static_coverage_table_entries_ < needed_entries)
                {
                    this->unmap_internal_region(this->static_coverage_table_region_);
                    const auto table_bytes = needed_entries * sizeof(static_coverage_table_entry);
                    this->static_coverage_table_region_ = this->allocate_internal_region(table_bytes);
                    this->static_coverage_table_backing_ = this->static_coverage_table_region_.backing;
                    this->static_coverage_table_entries_ = needed_entries;

                    auto* const handler = static_cast<uint8_t*>(this->mapped_pages_.at(this->static_coverage_handler_page_)->host_page);
                    const auto table_off =
                        static_cast<size_t>(sogen_kvm_static_coverage_table_pointer - sogen_kvm_static_coverage_handler_start);
                    const auto mask_off =
                        static_cast<size_t>(sogen_kvm_static_coverage_table_mask - sogen_kvm_static_coverage_handler_start);
                    const uint64_t table_va = this->static_coverage_table_region_.va_start;
                    const uint64_t table_mask = needed_entries - 1;
                    std::memcpy(handler + table_off, &table_va, sizeof(table_va));
                    std::memcpy(handler + mask_off, &table_mask, sizeof(table_mask));

                    for (auto& block : this->static_coverage_blocks_)
                    {
                        const bool active = !block.fired && !block.detached && !this->execution_hook_patches_.contains(block.address);
                        block.table_slot = this->insert_static_coverage_table_entry(block.address, block.original, active);
                    }
                }

                if (!this->static_coverage_active_)
                {
                    const auto bp_offset =
                        static_cast<uint64_t>(sogen_kvm_static_coverage_breakpoint_handler - sogen_kvm_static_coverage_handler_start);
                    this->write_idt_gate(3, this->static_coverage_handler_page_ + bp_offset, 0xEF, coverage_ist_index);
                    this->static_coverage_active_ = true;
                }
            }

            void install_static_coverage_blocks(const uint64_t range_start, const uint64_t range_size,
                                                const std::span<const uint64_t> block_addresses)
            {
                bool already_sorted_unique = true;
                size_t valid_count = 0;
                uint64_t prev_addr = 0;
                for (const auto addr : block_addresses)
                {
                    if (addr >= internal_virtual_memory_base || addr < range_start || addr - range_start >= range_size)
                    {
                        already_sorted_unique = false;
                        continue;
                    }
                    if (valid_count > 0 && addr <= prev_addr)
                    {
                        already_sorted_unique = false;
                    }
                    prev_addr = addr;
                    ++valid_count;
                }

                std::vector<uint64_t> owned_candidates{};
                std::span<const uint64_t> candidates = block_addresses;
                if (!already_sorted_unique)
                {
                    owned_candidates.reserve(valid_count);
                    for (const auto addr : block_addresses)
                    {
                        if (addr < internal_virtual_memory_base && addr >= range_start && addr - range_start < range_size)
                        {
                            owned_candidates.push_back(addr);
                        }
                    }
                    std::ranges::sort(owned_candidates);
                    const auto duplicates = std::ranges::unique(owned_candidates);
                    owned_candidates.erase(duplicates.begin(), duplicates.end());
                    candidates = owned_candidates;
                }

                this->ensure_static_coverage_initialized(this->static_coverage_blocks_.size() + candidates.size());
                if (candidates.empty())
                {
                    return;
                }

                const size_t existing_count = this->static_coverage_blocks_.size();
                const bool had_existing = existing_count > 0;
                this->static_coverage_blocks_.reserve(existing_count + candidates.size());
                auto* const table = this->static_coverage_table();

                uint64_t last_page_va = UINT64_MAX;
                mapped_page* last_page = nullptr;
                for (const auto addr : candidates)
                {
                    static_coverage_block* existing_block = nullptr;
                    if (had_existing)
                    {
                        const auto existing_end = this->static_coverage_blocks_.begin() + static_cast<std::ptrdiff_t>(existing_count);
                        const auto it = std::lower_bound(
                            this->static_coverage_blocks_.begin(), existing_end, addr,
                            [](const static_coverage_block& block, const uint64_t target) { return block.address < target; });
                        if (it != existing_end && it->address == addr)
                        {
                            if (!it->detached)
                            {
                                continue;
                            }
                            existing_block = &*it;
                        }
                    }

                    const auto page_va = detail::align_down_to_page(addr);
                    if (page_va != last_page_va)
                    {
                        last_page_va = page_va;
                        last_page = nullptr;
                        if (const auto page_it = this->mapped_pages_.find(page_va);
                            page_it != this->mapped_pages_.end() && page_it->second && page_it->second->host_page != nullptr &&
                            page_it->second->user_accessible &&
                            (page_it->second->permissions & memory_permission::exec) != memory_permission::none)
                        {
                            last_page = page_it->second.get();
                            this->prepare_guest_coverage_page(page_va);
                        }
                    }

                    if (last_page == nullptr)
                    {
                        continue;
                    }

                    const auto page_offset = static_cast<size_t>(addr - page_va);
                    auto* const host_byte = static_cast<std::byte*>(last_page->host_page) + page_offset;

                    std::byte original{};
                    bool has_exec_hook = false;
                    if (const auto exec_it = this->execution_hook_patches_.find(addr); exec_it != this->execution_hook_patches_.end())
                    {
                        has_exec_hook = true;
                        original = exec_it->second.planted ? exec_it->second.original : *host_byte;
                    }
                    else
                    {
                        original = *host_byte;
                    }

                    if (original == int3_opcode)
                    {
                        continue;
                    }

                    if (existing_block != nullptr)
                    {
                        existing_block->original = original;
                        existing_block->detached = false;
                        const bool arm = !existing_block->fired && !has_exec_hook;
                        if (table != nullptr)
                        {
                            table[existing_block->table_slot].original = original;
                            table[existing_block->table_slot].active = arm ? 1 : 0;
                        }
                        if (arm)
                        {
                            *host_byte = int3_opcode;
                        }
                        continue;
                    }

                    const auto slot = this->insert_static_coverage_table_entry(addr, original, !has_exec_hook);
                    if (!has_exec_hook)
                    {
                        *host_byte = int3_opcode;
                    }

                    this->static_coverage_blocks_.push_back(static_coverage_block{
                        .address = addr,
                        .table_slot = slot,
                        .original = original,
                        .fired = false,
                        .detached = false,
                    });
                }

                if (had_existing && this->static_coverage_blocks_.size() > existing_count)
                {
                    std::ranges::sort(this->static_coverage_blocks_,
                                      [](const static_coverage_block& a, const static_coverage_block& b) { return a.address < b.address; });
                }
            }

            void report_static_execution_coverage(const uint64_t address)
            {
                if (auto* const block = this->find_static_coverage_block(address); block != nullptr)
                {
                    block->fired = true;
                    if (auto* const table = this->static_coverage_table(); table != nullptr)
                    {
                        table[block->table_slot].active = 0;
                    }
                    if (!this->rwx_write_protected_pages_.empty())
                    {
                        if (const auto page_va = detail::align_down_to_page(address); this->rwx_write_protected_pages_.contains(page_va))
                        {
                            this->sync_patched_page_write_protection(page_va);
                        }
                    }
                }

                std::vector<execution_coverage_callback> callbacks{};
                for (const auto& [_, hook] : this->execution_coverage_hooks_)
                {
                    if (address >= hook.address && address - hook.address < hook.size)
                    {
                        callbacks.push_back(hook.callback);
                    }
                }
                for (auto& callback : callbacks)
                {
                    callback(address);
                }
            }

            void collect_static_execution_coverage()
            {
                if (!this->static_coverage_state_backing_ || this->execution_coverage_hooks_.empty())
                {
                    return;
                }

                std::array<uint64_t, 2> header{};
                std::memcpy(header.data(), this->static_coverage_state_backing_.get(), sizeof(header));
                uint64_t count = header[0];
                const uint64_t flags = header[1];
                if ((flags & 1u) != 0)
                {
                    this->coverage_flush_requested_ = true;
                }
                if (count == 0)
                {
                    if ((flags & 1u) != 0)
                    {
                        std::memset(this->static_coverage_state_backing_.get(), 0, sizeof(header));
                    }
                    return;
                }

                count = (std::min)(count, static_coverage_record_capacity);
                std::vector<uint64_t> records(static_cast<size_t>(count));
                std::memcpy(records.data(), this->static_coverage_state_backing_.get() + sizeof(header), records.size() * sizeof(uint64_t));
                std::memset(this->static_coverage_state_backing_.get(), 0, sizeof(header));

                for (const auto address : records)
                {
                    this->report_static_execution_coverage(address);
                }
            }

            void erase_static_coverage_range(const uint64_t address, const size_t size, const bool restore_bytes)
            {
                if (this->static_coverage_blocks_.empty() || size == 0)
                {
                    return;
                }

                auto* const table = this->static_coverage_table();
                for (auto it = this->lower_bound_static_coverage_block(address);
                     it != this->static_coverage_blocks_.end() && it->address - address < size; ++it)
                {
                    if (!it->detached)
                    {
                        if (!it->fired && restore_bytes && !this->execution_hook_patches_.contains(it->address))
                        {
                            auto original = it->original;
                            (void)detail::access_memory(this->mapped_pages_, it->address, &original, 1, true);
                        }
                        it->detached = true;
                        if (table != nullptr)
                        {
                            table[it->table_slot].active = 0;
                        }
                    }
                }
            }

            void teardown_static_coverage()
            {
                auto* const table = this->static_coverage_table();
                for (const auto& block : this->static_coverage_blocks_)
                {
                    if (!block.fired && !block.detached && !this->execution_hook_patches_.contains(block.address))
                    {
                        auto original = block.original;
                        (void)detail::access_memory(this->mapped_pages_, block.address, &original, 1, true);
                        this->mark_dirty_range(block.address, 1);
                    }
                    if (table != nullptr)
                    {
                        table[block.table_slot].active = 0;
                    }
                }
                this->static_coverage_blocks_.clear();
                this->coverage_flush_requested_ = false;
                if (this->static_coverage_state_backing_)
                {
                    std::memset(this->static_coverage_state_backing_.get(), 0, sizeof(uint64_t) * 2);
                }
                if (this->static_coverage_table_backing_ && this->static_coverage_table_entries_ > 0)
                {
                    std::memset(this->static_coverage_table_backing_.get(), 0,
                                this->static_coverage_table_entries_ * sizeof(static_coverage_table_entry));
                }
                if (this->static_coverage_active_)
                {
                    this->write_idt_gate(3, this->exception_stub_page_ + 3 * exception_stub_stride, 0xEE);
                    this->static_coverage_active_ = false;
                }
                this->sync_rwx_write_protected_pages();
            }

            void teardown_dynamic_coverage()
            {
                for (const auto& [address, patch] : this->coverage_patches_)
                {
                    if (!this->execution_hook_patches_.contains(address))
                    {
                        auto original = patch.original;
                        (void)detail::access_memory(this->mapped_pages_, address, &original, 1, true);
                        this->mark_dirty_range(address, 1);
                    }
                }
                this->coverage_patches_.clear();
                this->coverage_blocks_.clear();
                this->coverage_data_ranges_.clear();
                this->dynamic_coverage_retired_pages_.clear();
                this->retired_one_shot_transitions_.clear();
                this->saturated_coverage_transitions_.clear();
                this->active_transition_table_slots_.clear();
                this->coverage_flush_requested_ = false;
                this->coverage_target_discovered_ = false;
                this->refresh_coverage_handler_ranges();

                if (this->coverage_state_backing_)
                {
                    std::memset(this->coverage_state_backing_.get() + coverage_table_offset, 0,
                                coverage_table_entries * coverage_table_entry_size + coverage_discovered_bitmap_size);
                    this->reset_guest_coverage_state(true);
                    this->coverage_table_slots_used_ = 0;
                }

                if (this->coverage_idt_installed_)
                {
                    this->write_idt_gate(3, this->exception_stub_page_ + 3 * exception_stub_stride, 0xEE);
                    this->write_idt_gate(1, this->exception_stub_page_ + 1 * exception_stub_stride, 0xEE);
                    this->coverage_idt_installed_ = false;
                }
                this->sync_rwx_write_protected_pages();
            }

            void ensure_coverage_initialized()
            {
                if (this->coverage_handler_page_ == 0)
                {
                    const auto handler_size = static_cast<size_t>(sogen_kvm_coverage_handler_end - sogen_kvm_coverage_handler_start);
                    if (handler_size > page_size)
                    {
                        throw std::runtime_error("KVM guest coverage handler exceeds one page");
                    }

                    this->coverage_handler_page_ = this->allocate_internal_page(true);
                    this->coverage_state_backing_ = allocate_backing_memory(coverage_state_size);
                    auto* const raw_state = this->coverage_state_backing_.get();
                    const auto state_gpa_start = this->next_internal_gpa_;
                    this->coverage_state_address_ = this->next_internal_virtual_address_;
                    this->next_internal_gpa_ += coverage_state_size;
                    this->next_internal_virtual_address_ += coverage_state_size;
                    for (uint64_t offset = 0; offset < coverage_state_size; offset += page_size)
                    {
                        const auto page_gpa = state_gpa_start + offset;
                        const auto page_va = this->coverage_state_address_ + offset;

                        auto page = std::make_unique<mapped_page>();
                        page->owned_page = this->coverage_state_backing_;
                        page->host_page = raw_state + offset;
                        page->permissions = memory_permission::read_write;
                        page->user_accessible = false;
                        page->physical_page = page_gpa;

                        auto* const stored = page.get();
                        this->mapped_pages_[page_va] = std::move(page);
                        if (!this->gpa_pages_.emplace(page_gpa, stored).second)
                        {
                            throw std::logic_error("Duplicate KVM guest physical page");
                        }
                        this->ensure_virtual_mapping(page_va, page_gpa, false);
                    }

                    auto* const handler = static_cast<uint8_t*>(this->mapped_pages_.at(this->coverage_handler_page_)->host_page);
                    std::memcpy(handler, sogen_kvm_coverage_handler_start, handler_size);

                    const auto patch_pointer = [&](const uint8_t* symbol, const uint64_t value) {
                        const auto offset = static_cast<size_t>(symbol - sogen_kvm_coverage_handler_start);
                        std::memcpy(handler + offset, &value, sizeof(value));
                    };
                    patch_pointer(sogen_kvm_coverage_state_pointer, this->coverage_state_address_);
                    patch_pointer(sogen_kvm_coverage_table_pointer, this->coverage_state_address_ + coverage_table_offset);
                    patch_pointer(sogen_kvm_coverage_discovered_bitmap_pointer,
                                  this->coverage_state_address_ + coverage_discovered_bitmap_offset);
                    patch_pointer(sogen_kvm_coverage_range_start, 0);
                    patch_pointer(sogen_kvm_coverage_range_end, 0);
                    patch_pointer(sogen_kvm_coverage_breakpoint_fallback, this->exception_stub_page_ + 3 * exception_stub_stride);
                    patch_pointer(sogen_kvm_coverage_debug_fallback, this->exception_stub_page_ + 1 * exception_stub_stride);
                    this->coverage_fast_ret32_load_rip_ =
                        this->coverage_handler_page_ +
                        static_cast<uint64_t>(sogen_kvm_coverage_fast_ret32_load - sogen_kvm_coverage_handler_start);
                    this->coverage_fast_ret64_load_rip_ =
                        this->coverage_handler_page_ +
                        static_cast<uint64_t>(sogen_kvm_coverage_fast_ret64_load - sogen_kvm_coverage_handler_start);
                    this->coverage_restore_rip_ = this->coverage_handler_page_ + static_cast<uint64_t>(sogen_kvm_coverage_restore_label -
                                                                                                       sogen_kvm_coverage_handler_start);

                    if (cs_open(CS_ARCH_X86, CS_MODE_64, &this->cs_handle_64_) != CS_ERR_OK ||
                        cs_option(this->cs_handle_64_, CS_OPT_DETAIL, CS_OPT_ON) != CS_ERR_OK)
                    {
                        throw std::runtime_error("Failed to initialize Capstone 64-bit disassembler for KVM coverage");
                    }
                    if (cs_open(CS_ARCH_X86, CS_MODE_32, &this->cs_handle_32_) != CS_ERR_OK ||
                        cs_option(this->cs_handle_32_, CS_OPT_DETAIL, CS_OPT_ON) != CS_ERR_OK)
                    {
                        throw std::runtime_error("Failed to initialize Capstone 32-bit disassembler for KVM coverage");
                    }
                    this->cs_insn_ = cs_malloc(this->cs_handle_64_);
                    if (this->cs_insn_ == nullptr)
                    {
                        throw std::runtime_error("Failed to allocate Capstone instruction buffer for KVM coverage");
                    }

                    this->rebuild_mappings();
                }

                if (!this->coverage_idt_installed_)
                {
                    const auto bp_offset = static_cast<uint64_t>(sogen_kvm_coverage_breakpoint_handler - sogen_kvm_coverage_handler_start);
                    const auto db_offset = static_cast<uint64_t>(sogen_kvm_coverage_debug_handler - sogen_kvm_coverage_handler_start);
                    this->write_idt_gate(3, this->coverage_handler_page_ + bp_offset, 0xEF, coverage_ist_index);
                    this->write_idt_gate(1, this->coverage_handler_page_ + db_offset, 0xEF, coverage_ist_index);
                    this->coverage_idt_installed_ = true;
                }
            }

            bool has_execution_coverage_hook(const uint64_t address) const
            {
                return std::ranges::any_of(this->execution_coverage_hooks_, [address](const auto& entry) {
                    return address >= entry.second.address && address - entry.second.address < entry.second.size;
                });
            }

            bool is_coverage_data_address(const uint64_t address) const
            {
                auto it = this->coverage_data_ranges_.upper_bound(address);
                if (it == this->coverage_data_ranges_.begin())
                {
                    return false;
                }
                --it;
                return address < it->second;
            }

            void mark_coverage_data_range(const uint64_t start, const uint64_t end)
            {
                if (end <= start)
                {
                    return;
                }

                uint64_t merged_start = start;
                uint64_t merged_end = end;
                auto it = this->coverage_data_ranges_.lower_bound(start);
                if (it != this->coverage_data_ranges_.begin())
                {
                    auto prev = std::prev(it);
                    if (prev->second >= merged_start)
                    {
                        merged_start = prev->first;
                        merged_end = (std::max)(merged_end, prev->second);
                        it = this->coverage_data_ranges_.erase(prev);
                    }
                }
                while (it != this->coverage_data_ranges_.end() && it->first <= merged_end)
                {
                    merged_end = (std::max)(merged_end, it->second);
                    it = this->coverage_data_ranges_.erase(it);
                }
                this->coverage_data_ranges_.emplace(merged_start, merged_end);

                // Heal any speculative coverage patches that were planted inside this data range.
                for (auto patch = this->coverage_patches_.lower_bound(start); patch != this->coverage_patches_.end() && patch->first < end;)
                {
                    if (!this->execution_hook_patches_.contains(patch->first))
                    {
                        auto original = patch->second.original;
                        (void)detail::access_memory(this->mapped_pages_, patch->first, &original, 1, true);
                        this->mark_dirty_range(patch->first, 1);
                    }
                    this->saturated_coverage_transitions_.erase(patch->first);
                    this->retire_guest_coverage_patch(patch->first);
                    patch = this->coverage_patches_.erase(patch);
                }
                for (auto block = this->coverage_blocks_.lower_bound(start); block != this->coverage_blocks_.end() && block->first < end;)
                {
                    block = this->coverage_blocks_.erase(block);
                }
            }

            bool should_discover_coverage_block(const uint64_t address) const
            {
                if (address >= internal_virtual_memory_base || this->is_coverage_data_address(address) ||
                    this->dynamic_coverage_retired_pages_.contains(detail::align_down_to_page(address)))
                {
                    return false;
                }
                return this->has_execution_coverage_hook(address) || !this->coverage_target_discovered_;
            }

            void refresh_coverage_target_discovered()
            {
                this->coverage_target_discovered_ = std::ranges::any_of(
                    this->coverage_blocks_, [this](const auto& block) { return this->has_execution_coverage_hook(block.first); });
            }

            guest_coverage_table_entry* guest_coverage_table()
            {
                return reinterpret_cast<guest_coverage_table_entry*>(this->coverage_state_backing_.get() + coverage_table_offset);
            }

            void reset_guest_coverage_state(const bool reset_pending)
            {
                if (!this->coverage_state_backing_)
                {
                    return;
                }

                uint64_t pending{};
                uint64_t pending_entry{};
                if (!reset_pending)
                {
                    std::memcpy(&pending, this->coverage_state_backing_.get() + 16, sizeof(pending));
                    if (pending != 0)
                    {
                        std::memcpy(&pending_entry, this->coverage_state_backing_.get() + 24, sizeof(pending_entry));
                    }
                }
                const std::array<uint64_t, 4> header{0, 0, pending, pending_entry};
                std::memcpy(this->coverage_state_backing_.get(), header.data(), sizeof(header));
            }

            void refresh_coverage_handler_ranges()
            {
                if (this->coverage_handler_page_ == 0)
                {
                    return;
                }

                uint64_t range_start = 0;
                uint64_t range_end = 0;
                if (!this->execution_coverage_hooks_.empty())
                {
                    range_start = UINT64_MAX;
                    for (const auto& [_, hook] : this->execution_coverage_hooks_)
                    {
                        range_start = (std::min)(range_start, hook.address);
                        range_end = (std::max)(range_end, hook.address + hook.size);
                    }
                }

                auto* const handler = static_cast<uint8_t*>(this->mapped_pages_.at(this->coverage_handler_page_)->host_page);
                const auto start_off = static_cast<size_t>(sogen_kvm_coverage_range_start - sogen_kvm_coverage_handler_start);
                const auto end_off = static_cast<size_t>(sogen_kvm_coverage_range_end - sogen_kvm_coverage_handler_start);
                std::memcpy(handler + start_off, &range_start, sizeof(range_start));
                std::memcpy(handler + end_off, &range_end, sizeof(range_end));
            }

            void mark_coverage_target_discovered(const uint64_t address)
            {
                if (!this->coverage_state_backing_)
                {
                    return;
                }
                const auto bit = ((address >> 4) ^ address) & (coverage_discovered_bitmap_bits - 1);
                auto* const bitmap = this->coverage_state_backing_.get() + coverage_discovered_bitmap_offset;
                bitmap[bit / 8] |= static_cast<uint8_t>(1u << (bit % 8));
            }

            void rebuild_coverage_discovered_bitmap()
            {
                if (!this->coverage_state_backing_)
                {
                    return;
                }
                std::memset(this->coverage_state_backing_.get() + coverage_discovered_bitmap_offset, 0, coverage_discovered_bitmap_size);
                for (const auto& [address, _] : this->coverage_blocks_)
                {
                    this->mark_coverage_target_discovered(address);
                }
            }

            bool is_executable_coverage_address(const uint64_t address) const
            {
                if (!this->has_execution_coverage_hook(address))
                {
                    return false;
                }
                const auto page = this->mapped_pages_.find(detail::align_down_to_page(address));
                return page != this->mapped_pages_.end() && page->second && page->second->host_page != nullptr &&
                       (page->second->permissions & memory_permission::exec) != memory_permission::none;
            }

            bool is_likely_compat_jump_table(const uint64_t address) const
            {
                if (this->is_coverage_data_address(address))
                {
                    return true;
                }

                uint64_t cursor = address;
                const uint64_t aligned = (address + 3u) & ~uint64_t{3};
                if (aligned > address)
                {
                    std::array<uint8_t, 3> pad{};
                    const auto pad_len = static_cast<size_t>(aligned - address);
                    if (this->try_read_memory(address, pad.data(), pad_len))
                    {
                        bool all_pad = true;
                        for (size_t i = 0; i < pad_len; ++i)
                        {
                            if (pad[i] != 0x90 && pad[i] != 0xCC)
                            {
                                all_pad = false;
                                break;
                            }
                        }
                        if (all_pad)
                        {
                            cursor = aligned;
                        }
                    }
                }

                if (this->is_coverage_data_address(cursor))
                {
                    return true;
                }

                std::array<uint32_t, 2> entries{};
                if (!this->try_read_memory(cursor, entries.data(), sizeof(entries)))
                {
                    return false;
                }
                return this->is_executable_coverage_address(entries[0]) && this->is_executable_coverage_address(entries[1]);
            }

            void rehash_guest_coverage_table()
            {
                std::memset(this->coverage_state_backing_.get() + coverage_table_offset, 0,
                            coverage_table_entries * coverage_table_entry_size);
                this->coverage_table_slots_used_ = 0;
                this->active_transition_table_slots_.clear();
                for (const auto& [address, patch] : this->coverage_patches_)
                {
                    (void)this->set_guest_coverage_patch(address, patch.original, patch.kind, patch.code_selector, false);
                }
            }

            guest_coverage_table_entry* find_guest_coverage_table_entry(const uint64_t address, bool& used_fresh_slot)
            {
                used_fresh_slot = false;
                auto* const table = this->guest_coverage_table();
                auto index = ((address >> 4) ^ address) & (coverage_table_entries - 1);
                guest_coverage_table_entry* retired = nullptr;
                for (uint64_t probes = 0; probes < coverage_table_entries; ++probes)
                {
                    auto* const entry = &table[index];
                    if (entry->address == address)
                    {
                        return entry;
                    }
                    if (entry->address == 0)
                    {
                        if (retired != nullptr)
                        {
                            return retired;
                        }
                        used_fresh_slot = true;
                        return entry;
                    }
                    if (entry->address == retired_coverage_table_address && retired == nullptr)
                    {
                        retired = entry;
                    }
                    index = (index + 1) & (coverage_table_entries - 1);
                }
                return retired;
            }

            guest_coverage_table_entry* lookup_guest_coverage_table_entry(const uint64_t address)
            {
                if (!this->coverage_state_backing_)
                {
                    return nullptr;
                }
                auto* const table = this->guest_coverage_table();
                auto index = ((address >> 4) ^ address) & (coverage_table_entries - 1);
                for (uint64_t probes = 0; probes < coverage_table_entries; ++probes)
                {
                    auto* const entry = &table[index];
                    if (entry->address == address)
                    {
                        return entry;
                    }
                    if (entry->address == 0)
                    {
                        return nullptr;
                    }
                    index = (index + 1) & (coverage_table_entries - 1);
                }
                return nullptr;
            }

            void prepare_guest_coverage_page(const uint64_t address)
            {
                const auto page = this->mapped_pages_.find(detail::align_down_to_page(address));
                if (page == this->mapped_pages_.end() || !page->second || !page->second->physical_page)
                {
                    return;
                }

                if ((page->second->permissions & memory_permission::write) != memory_permission::none)
                {
                    // Keep already-writable (RWX) code pages write-protected at the guest PTE while
                    // INT3 coverage patches are active so native guest writes trap and retire stale patches.
                    if (auto* const pte = detail::find_page_table_entry(this->page_table_views_, this->pml4_gpa_, page->first);
                        pte != nullptr)
                    {
                        if ((*pte & detail::page_table_entry_writable) != 0)
                        {
                            *pte &= ~detail::page_table_entry_writable;
                            this->tlb_flush_needed_ = true;
                        }
                        this->rwx_write_protected_pages_.insert(page->first);
                    }
                    return;
                }

                const auto target_gpa = *page->second->physical_page;
                if (this->coverage_writable_gpas_.contains(target_gpa))
                {
                    return;
                }

                // Promote the entire containing read-only memslot together so patching scattered code pages does
                // not split a module's text section into hundreds of tiny memslots.
                uint64_t range_begin = target_gpa;
                uint64_t range_end = target_gpa + page_size;
                if (const auto slot = this->find_memslot(target_gpa); slot != this->current_slots_.cend())
                {
                    range_begin = slot->first;
                    range_end = slot->first + slot->second.size;
                }

                bool any_inserted = false;
                bool any_pte_changed = false;
                for (auto it = this->gpa_pages_.lower_bound(range_begin); it != this->gpa_pages_.end() && it->first < range_end; ++it)
                {
                    const auto* mapped = it->second;
                    if (mapped == nullptr || !mapped->active_guest_mapping ||
                        (mapped->permissions & memory_permission::write) != memory_permission::none)
                    {
                        continue;
                    }

                    if (auto* const pte = detail::find_page_table_entry(this->page_table_views_, this->pml4_gpa_, mapped->guest_address);
                        pte != nullptr)
                    {
                        if ((*pte & detail::page_table_entry_writable) != 0)
                        {
                            *pte &= ~detail::page_table_entry_writable;
                            any_pte_changed = true;
                        }
                    }

                    if (this->coverage_writable_gpas_.insert(it->first).second)
                    {
                        any_inserted = true;
                    }
                }

                if (any_inserted)
                {
                    this->rebuild_mappings_range(range_begin, range_end);
                }
                if (any_pte_changed)
                {
                    this->tlb_flush_needed_ = true;
                }
            }

            std::pair<uint8_t, uint64_t> decode_fast_transition(const uint64_t address, const std::byte original,
                                                                const coverage_patch_kind kind, const uint16_t selector) const
            {
                if ((selector != 0x33 && selector != 0x23) ||
                    (kind != coverage_patch_kind::transition && kind != coverage_patch_kind::block_transition))
                {
                    return {0xFF, 0};
                }

                const auto first = std::to_integer<uint8_t>(original);
                if (first == 0xC3)
                {
                    return {16, 0};
                }
                if (first == 0xF3)
                {
                    uint8_t next = 0;
                    if (this->try_read_memory(address + 1, &next, sizeof(next)) && next == 0xC3)
                    {
                        return {16, 0};
                    }
                }
                if (first == 0xC2)
                {
                    uint16_t imm16 = 0;
                    if (!this->try_read_memory(address + 1, &imm16, sizeof(imm16)))
                    {
                        return {0xFF, 0};
                    }
                    return {16, imm16};
                }

                std::array<uint8_t, 2> tail{};
                if (!this->try_read_memory(address + 1, tail.data(), tail.size()))
                {
                    return {0xFF, 0};
                }

                uint8_t rex{};
                uint8_t modrm{};
                if (first == 0xFF)
                {
                    modrm = tail[0];
                }
                else if (selector == 0x33 && first >= 0x40 && first <= 0x4F && (first & 0x06) == 0 && tail[0] == 0xFF)
                {
                    rex = first;
                    modrm = tail[1];
                }
                else
                {
                    return {0xFF, 0};
                }

                if ((modrm & 0xF8) != 0xE0)
                {
                    return {0xFF, 0};
                }

                return {static_cast<uint8_t>((modrm & 0x07) | ((rex & 0x01) << 3)), 0};
            }

            bool set_guest_coverage_patch(const uint64_t address, const std::byte original, const coverage_patch_kind kind,
                                          const uint16_t selector, const bool allow_rehash = true)
            {
                if (this->execution_hook_patches_.contains(address))
                {
                    this->retire_guest_coverage_patch(address);
                    return true;
                }

                // Only rehash when tombstones account for at least 12.5% of the table so a genuinely large
                // live patch set cannot trigger an O(N^2) rehash on every subsequent patch.
                if (allow_rehash && this->coverage_table_slots_used_ >= (coverage_table_entries * 3) / 4 &&
                    this->coverage_table_slots_used_ > this->coverage_patches_.size() + (coverage_table_entries / 8))
                {
                    this->rehash_guest_coverage_table();
                }

                bool fresh_slot = false;
                auto* entry = this->find_guest_coverage_table_entry(address, fresh_slot);
                if (entry == nullptr)
                {
                    if (!allow_rehash)
                    {
                        return false;
                    }
                    this->rehash_guest_coverage_table();
                    entry = this->find_guest_coverage_table_entry(address, fresh_slot);
                    if (entry == nullptr)
                    {
                        return false;
                    }
                }

                if (fresh_slot)
                {
                    ++this->coverage_table_slots_used_;
                }
                const bool was_transition = entry->address == address && coverage_kind_has_transition(entry->kind);
                if (entry->address != address)
                {
                    entry->last_target = UINT64_MAX;
                }
                entry->address = address;
                entry->original = original;
                entry->kind = kind;
                const auto [fast_mode, fast_imm] = this->decode_fast_transition(address, original, kind, selector);
                entry->transition_register = fast_mode;
                entry->transition_imm = fast_imm;
                entry->same_target_hits = 0;
                entry->total_hits = 0;
                if (coverage_kind_has_transition(kind) && !was_transition)
                {
                    const auto slot_index = static_cast<uint32_t>(entry - this->guest_coverage_table());
                    this->active_transition_table_slots_.push_back(slot_index);
                }
                if (kind != coverage_patch_kind::none)
                {
                    this->prepare_guest_coverage_page(address);
                }
                return true;
            }

            void retire_guest_coverage_patch(const uint64_t address)
            {
                auto* const entry = this->lookup_guest_coverage_table_entry(address);
                if (entry == nullptr)
                {
                    return;
                }
                entry->original = {};
                entry->kind = coverage_patch_kind::none;
                entry->transition_register = 0xFF;
                entry->transition_imm = 0;
                entry->last_target = UINT64_MAX;
                entry->address = retired_coverage_table_address;
            }

            bool patch_coverage_address(const uint64_t address, coverage_patch_kind kind, const uint16_t selector)
            {
                if (kind == coverage_patch_kind::none || address >= internal_virtual_memory_base || this->is_coverage_data_address(address))
                {
                    return false;
                }

                bool newly_inserted = false;
                auto patch = this->coverage_patches_.find(address);
                if (patch == this->coverage_patches_.end())
                {
                    const auto page = this->mapped_pages_.find(detail::align_down_to_page(address));
                    if (page == this->mapped_pages_.end() || !page->second || page->second->host_page == nullptr ||
                        !page->second->user_accessible || (page->second->permissions & memory_permission::exec) == memory_permission::none)
                    {
                        return false;
                    }

                    std::byte original{};
                    if (!this->try_read_memory(address, &original, 1) || original == int3_opcode)
                    {
                        return false;
                    }
                    patch = this->coverage_patches_
                                .emplace(address, coverage_patch{.original = original, .kind = kind, .code_selector = selector})
                                .first;
                    newly_inserted = true;
                }
                else
                {
                    const auto old_kind = patch->second.kind;
                    if (kind == coverage_patch_kind::frontier && old_kind != coverage_patch_kind::frontier)
                    {
                        return true;
                    }
                    if (old_kind == coverage_patch_kind::frontier)
                    {
                        patch->second.kind = kind;
                        patch->second.code_selector = selector;
                    }
                    else
                    {
                        if ((coverage_kind_has_block(old_kind) || coverage_kind_has_block(kind)) &&
                            (coverage_kind_has_transition(old_kind) || coverage_kind_has_transition(kind)))
                        {
                            kind = (coverage_kind_is_one_shot_transition(old_kind) || coverage_kind_is_one_shot_transition(kind))
                                       ? coverage_patch_kind::block_one_shot_transition
                                       : coverage_patch_kind::block_transition;
                        }
                        else if (coverage_kind_has_transition(old_kind) && !coverage_kind_has_transition(kind))
                        {
                            kind = old_kind;
                        }
                        patch->second.kind = kind;
                        patch->second.code_selector = selector;
                    }
                }

                if (this->execution_hook_patches_.contains(address))
                {
                    return true;
                }

                this->saturated_coverage_transitions_.erase(address);
                if (!this->set_guest_coverage_patch(address, patch->second.original, patch->second.kind, selector))
                {
                    if (newly_inserted)
                    {
                        this->coverage_patches_.erase(patch);
                    }
                    return false;
                }
                auto opcode = int3_opcode;
                if (!detail::access_memory(this->mapped_pages_, address, &opcode, 1, true))
                {
                    return false;
                }
                this->mark_dirty_range(address, 1);
                return true;
            }

            std::vector<uint64_t> decode_coverage_block_successors(const uint64_t address, const uint16_t selector,
                                                                   coverage_block_info& info)
            {
                std::array<uint8_t, max_coverage_block_bytes> code{};
                const auto page_offset = static_cast<size_t>(address & (page_size - 1));
                size_t available = (std::min)(code.size(), static_cast<size_t>(page_size) - page_offset);
                if (!this->try_read_memory(address, code.data(), available))
                {
                    return {};
                }
                if (available < code.size())
                {
                    const auto next_page_addr = detail::align_down_to_page(address) + page_size;
                    const auto next_page = this->mapped_pages_.find(next_page_addr);
                    if (next_page != this->mapped_pages_.end() && next_page->second && next_page->second->host_page != nullptr &&
                        (next_page->second->permissions & memory_permission::exec) != memory_permission::none)
                    {
                        const auto extra = code.size() - available;
                        if (this->try_read_memory(next_page_addr, code.data() + available, extra))
                        {
                            available += extra;
                        }
                    }
                }

                const csh handle = selector == 0x23 ? this->cs_handle_32_ : this->cs_handle_64_;
                const uint8_t* code_ptr = code.data();
                size_t remaining = available;
                uint64_t pc = address;

                std::vector<uint64_t> successors{};
                size_t size = 0;
                bool decoded_any = false;
                bool ended_with_terminator = false;
                while (remaining > 0 && !this->is_coverage_data_address(pc) &&
                       cs_disasm_iter(handle, &code_ptr, &remaining, &pc, this->cs_insn_))
                {
                    decoded_any = true;
                    const auto& insn = *this->cs_insn_;
                    size += insn.size;
                    info.size = size;

                    const bool is_jump = instruction_has_group(insn, CS_GRP_JUMP);
                    const bool is_call = instruction_has_group(insn, CS_GRP_CALL);
                    const bool return_opcode = insn.bytes[0] == 0xC2 || insn.bytes[0] == 0xC3;
                    const bool is_far_ret = insn.id == X86_INS_RETF || insn.id == X86_INS_RETFQ;
                    const bool is_ret =
                        !is_far_ret && (return_opcode || insn.id == X86_INS_RET || instruction_has_group(insn, CS_GRP_RET) ||
                                        instruction_has_group(insn, CS_GRP_IRET));
                    const bool is_int = instruction_has_group(insn, CS_GRP_INT);
                    const bool is_syscall = insn.id == X86_INS_SYSCALL || insn.id == X86_INS_SYSENTER;
                    const bool is_terminal = is_ret || is_far_ret || insn.id == X86_INS_HLT || insn.id == X86_INS_UD2;
                    const bool unconditional = insn.id == X86_INS_JMP || insn.id == X86_INS_LJMP || is_terminal;
                    const bool has_direct_target =
                        insn.detail != nullptr && insn.detail->x86.op_count > 0 && insn.detail->x86.operands[0].type == X86_OP_IMM;

                    if ((is_jump || is_call) && has_direct_target)
                    {
                        const auto target = static_cast<uint64_t>(insn.detail->x86.operands[0].imm);
                        successors.push_back(target);
                        const auto fallthrough = insn.address + insn.size;
                        if (is_jump && !unconditional)
                        {
                            successors.push_back(fallthrough);
                        }
                        else if (is_call && (selector != 0x23 || !this->is_likely_compat_jump_table(fallthrough)))
                        {
                            successors.push_back(fallthrough);
                        }
                        ended_with_terminator = true;
                        break;
                    }

                    // Protect 32-bit .text-embedded switch jump tables (jmp dword ptr [index*4 + table]) from being
                    // patched as code and eagerly add their validated target cases as successors.
                    if (is_jump && selector == 0x23 && insn.detail != nullptr && insn.detail->x86.op_count == 1 &&
                        insn.detail->x86.operands[0].type == X86_OP_MEM)
                    {
                        const auto& mem = insn.detail->x86.operands[0].mem;
                        if (mem.base == X86_REG_INVALID && mem.index != X86_REG_INVALID && mem.scale == 4 && mem.segment == X86_REG_INVALID)
                        {
                            const uint64_t table_base = static_cast<uint32_t>(mem.disp);
                            if (this->has_execution_coverage_hook(table_base))
                            {
                                constexpr size_t max_jump_table_entries = 512;
                                size_t entry_count = 0;
                                while (entry_count < max_jump_table_entries)
                                {
                                    const auto slot_addr = table_base + entry_count * sizeof(uint32_t);
                                    uint32_t target32 = 0;
                                    if (!this->try_read_memory(slot_addr, &target32, sizeof(target32)) ||
                                        !this->is_executable_coverage_address(target32))
                                    {
                                        break;
                                    }
                                    successors.push_back(target32);
                                    ++entry_count;
                                }
                                if (entry_count > 0)
                                {
                                    this->mark_coverage_data_range(table_base, table_base + entry_count * sizeof(uint32_t));
                                }
                            }
                        }
                    }

                    // Resolve static read-only IAT memory-indirect calls/jumps (call/jmp [disp32] in 32-bit
                    // or call/jmp [rip+disp32] in 64-bit), avoiding permanent traps on immutable imports while
                    // keeping writable function pointers and delay-load slots instrumented as dynamic transitions.
                    if ((is_jump || is_call) && insn.detail != nullptr && insn.detail->x86.op_count == 1 &&
                        insn.detail->x86.operands[0].type == X86_OP_MEM)
                    {
                        const auto& mem = insn.detail->x86.operands[0].mem;
                        std::optional<uint64_t> ptr_address{};
                        if (selector == 0x23 && mem.base == X86_REG_INVALID && mem.index == X86_REG_INVALID &&
                            mem.segment == X86_REG_INVALID)
                        {
                            ptr_address = static_cast<uint32_t>(mem.disp);
                        }
                        else if (selector == 0x33 && mem.base == X86_REG_RIP && mem.index == X86_REG_INVALID &&
                                 mem.segment == X86_REG_INVALID)
                        {
                            ptr_address = insn.address + insn.size + static_cast<uint64_t>(mem.disp);
                        }

                        if (ptr_address)
                        {
                            uint64_t resolved = 0;
                            const bool read_ok = selector == 0x23 ? this->try_read_memory(*ptr_address, &resolved, sizeof(uint32_t))
                                                                  : this->try_read_memory(*ptr_address, &resolved, sizeof(uint64_t));
                            if (read_ok && resolved != 0)
                            {
                                const auto ptr_page = this->mapped_pages_.find(detail::align_down_to_page(*ptr_address));
                                const bool ptr_readonly =
                                    ptr_page != this->mapped_pages_.end() && ptr_page->second &&
                                    (ptr_page->second->permissions & memory_permission::write) == memory_permission::none;
                                if (ptr_readonly)
                                {
                                    successors.push_back(resolved);
                                    const auto fallthrough = insn.address + insn.size;
                                    if (is_jump && !unconditional)
                                    {
                                        successors.push_back(fallthrough);
                                    }
                                    else if (is_call && (selector != 0x23 || !this->is_likely_compat_jump_table(fallthrough)))
                                    {
                                        successors.push_back(fallthrough);
                                    }
                                    ended_with_terminator = true;
                                    break;
                                }
                            }
                        }
                    }

                    if (is_jump || is_call || is_ret)
                    {
                        info.dynamic_transition = insn.address;
                        info.dynamic_transition_is_return = is_ret;
                        if (is_call)
                        {
                            const auto fallthrough = insn.address + insn.size;
                            if (selector != 0x23 || !this->is_likely_compat_jump_table(fallthrough))
                            {
                                successors.push_back(fallthrough);
                            }
                        }
                        ended_with_terminator = true;
                        break;
                    }

                    if (is_terminal || is_int || is_syscall)
                    {
                        if (is_syscall)
                        {
                            successors.push_back(insn.address + insn.size);
                        }
                        ended_with_terminator = true;
                        break;
                    }
                }

                if (!decoded_any)
                {
                    info.size = 1;
                }
                else if (!ended_with_terminator && !this->is_coverage_data_address(pc))
                {
                    successors.push_back(pc);
                }

                return successors;
            }

            std::vector<uint64_t> discover_coverage_block(const uint64_t address, const uint16_t selector)
            {
                if (this->coverage_blocks_.contains(address))
                {
                    return {};
                }

                coverage_block_info info{.code_selector = selector};
                auto successors = this->decode_coverage_block_successors(address, selector, info);
                if (!this->patch_coverage_address(address, coverage_patch_kind::block, selector))
                {
                    return {};
                }

                this->coverage_blocks_.emplace(address, info);
                this->mark_coverage_target_discovered(address);
                if (this->has_execution_coverage_hook(address))
                {
                    this->coverage_target_discovered_ = true;
                }

                for (const auto successor : successors)
                {
                    if (this->should_discover_coverage_block(successor))
                    {
                        const auto block = this->coverage_blocks_.find(successor);
                        if (block == this->coverage_blocks_.end())
                        {
                            (void)this->patch_coverage_address(successor, coverage_patch_kind::frontier, selector);
                        }
                        else if (!block->second.fired)
                        {
                            (void)this->patch_coverage_address(successor, coverage_patch_kind::block, selector);
                        }
                    }
                }

                if (info.dynamic_transition)
                {
                    (void)this->patch_coverage_address(*info.dynamic_transition, coverage_patch_kind::transition, selector);
                }

                return successors;
            }

            void discover_reachable_coverage_blocks(const uint64_t start, const uint16_t selector)
            {
                static constexpr size_t discovery_limit = 4096;
                std::vector<uint64_t> pending{start};
                std::unordered_set<uint64_t> visited{};
                size_t discovered = 0;

                while (!pending.empty() && discovered < discovery_limit)
                {
                    const auto address = pending.back();
                    pending.pop_back();
                    if (!visited.insert(address).second || !this->should_discover_coverage_block(address))
                    {
                        continue;
                    }

                    const auto successors = this->discover_coverage_block(address, selector);
                    ++discovered;
                    pending.insert(pending.end(), successors.begin(), successors.end());
                }
            }

            void retire_block_coverage_patch(const uint64_t address)
            {
                if (const auto patch = this->coverage_patches_.find(address); patch != this->coverage_patches_.end())
                {
                    const auto remaining_kind = [&] {
                        switch (patch->second.kind)
                        {
                        case coverage_patch_kind::block:
                        case coverage_patch_kind::frontier:
                            return coverage_patch_kind::none;
                        case coverage_patch_kind::block_transition:
                            return coverage_patch_kind::transition;
                        case coverage_patch_kind::block_one_shot_transition:
                            return coverage_patch_kind::one_shot_transition;
                        default:
                            return patch->second.kind;
                        }
                    }();
                    if (remaining_kind != patch->second.kind)
                    {
                        patch->second.kind = remaining_kind;
                        if (remaining_kind == coverage_patch_kind::none)
                        {
                            if (!this->execution_hook_patches_.contains(address))
                            {
                                std::byte current{};
                                if (detail::access_memory(this->mapped_pages_, address, &current, 1, false) && current == int3_opcode)
                                {
                                    auto original = patch->second.original;
                                    (void)detail::access_memory(this->mapped_pages_, address, &original, 1, true);
                                    this->mark_dirty_range(address, 1);
                                }
                            }
                            this->retire_guest_coverage_patch(address);
                            this->coverage_patches_.erase(patch);
                            if (const auto page_va = detail::align_down_to_page(address);
                                this->rwx_write_protected_pages_.contains(page_va))
                            {
                                this->sync_patched_page_write_protection(page_va);
                            }
                        }
                        else
                        {
                            (void)this->set_guest_coverage_patch(address, patch->second.original, remaining_kind,
                                                                 patch->second.code_selector);
                        }
                    }
                }
            }

            void report_execution_coverage(const uint64_t address)
            {
                if (const auto block = this->coverage_blocks_.find(address); block != this->coverage_blocks_.end())
                {
                    block->second.fired = true;
                }

                this->retire_block_coverage_patch(address);

                std::vector<execution_coverage_callback> callbacks{};
                for (const auto& [_, hook] : this->execution_coverage_hooks_)
                {
                    if (address >= hook.address && address - hook.address < hook.size)
                    {
                        callbacks.push_back(hook.callback);
                    }
                }
                for (auto& callback : callbacks)
                {
                    callback(address);
                }
            }

            void collect_execution_coverage()
            {
                if (this->static_coverage_active_)
                {
                    this->collect_static_execution_coverage();
                    return;
                }

                if (!this->coverage_state_backing_ || this->execution_coverage_hooks_.empty())
                {
                    return;
                }

                std::array<uint64_t, 2> header{};
                std::memcpy(header.data(), this->coverage_state_backing_.get(), sizeof(header));
                uint64_t count = header[0];
                const uint64_t flags = header[1];
                if ((flags & 1u) != 0)
                {
                    this->coverage_flush_requested_ = true;
                }
                if (count == 0)
                {
                    if ((flags & 1u) != 0)
                    {
                        this->reset_guest_coverage_state(false);
                    }
                    return;
                }

                count = (std::min)(count, coverage_record_capacity);
                std::vector<guest_coverage_record> records(static_cast<size_t>(count));
                std::memcpy(records.data(), this->coverage_state_backing_.get() + 32, records.size() * sizeof(guest_coverage_record));
                this->reset_guest_coverage_state(false);

                for (const auto& record : records)
                {
                    const auto selector = static_cast<uint16_t>(record.encoded_target >> 48);
                    if (selector == coverage_saturation_selector)
                    {
                        this->saturated_coverage_transitions_.insert(record.address);
                        continue;
                    }

                    auto target = record.encoded_target & coverage_target_address_mask;
                    if ((target & coverage_target_sign_bit) != 0)
                    {
                        target |= ~coverage_target_address_mask;
                    }

                    if (target != 0)
                    {
                        if (const auto patch = this->coverage_patches_.find(record.address);
                            patch != this->coverage_patches_.end() &&
                            (patch->second.kind == coverage_patch_kind::one_shot_transition ||
                             patch->second.kind == coverage_patch_kind::block_one_shot_transition))
                        {
                            if (!this->execution_hook_patches_.contains(record.address))
                            {
                                std::byte current{};
                                if (detail::access_memory(this->mapped_pages_, record.address, &current, 1, false) &&
                                    current == int3_opcode)
                                {
                                    auto original = patch->second.original;
                                    (void)detail::access_memory(this->mapped_pages_, record.address, &original, 1, true);
                                    this->mark_dirty_range(record.address, 1);
                                }
                            }
                            this->retired_one_shot_transitions_.insert(record.address);
                            this->retire_guest_coverage_patch(record.address);
                            this->coverage_patches_.erase(patch);
                            if (const auto page_va = detail::align_down_to_page(record.address);
                                this->rwx_write_protected_pages_.contains(page_va))
                            {
                                this->sync_patched_page_write_protection(page_va);
                            }
                        }
                        if (!this->coverage_blocks_.contains(target) && this->should_discover_coverage_block(target))
                        {
                            this->discover_reachable_coverage_blocks(target, selector);
                            if (this->coverage_blocks_.contains(target))
                            {
                                this->report_execution_coverage(target);
                            }
                        }
                        this->mark_coverage_target_discovered(target);
                        continue;
                    }

                    if (!this->coverage_blocks_.contains(record.address) && this->should_discover_coverage_block(record.address))
                    {
                        this->discover_reachable_coverage_blocks(record.address, selector);
                    }
                    this->report_execution_coverage(record.address);
                }
            }

            void erase_coverage_range(const uint64_t address, const size_t size, const bool restore_bytes = false)
            {
                for (auto it = this->coverage_patches_.lower_bound(address);
                     it != this->coverage_patches_.end() && it->first - address < size;)
                {
                    if (restore_bytes && !this->execution_hook_patches_.contains(it->first))
                    {
                        auto original = it->second.original;
                        (void)detail::access_memory(this->mapped_pages_, it->first, &original, 1, true);
                    }
                    this->saturated_coverage_transitions_.erase(it->first);
                    this->retire_guest_coverage_patch(it->first);
                    it = this->coverage_patches_.erase(it);
                }
                bool erased_block = false;
                for (auto it = this->coverage_blocks_.lower_bound(address);
                     it != this->coverage_blocks_.end() && it->first - address < size;)
                {
                    it = this->coverage_blocks_.erase(it);
                    erased_block = true;
                }
                if (erased_block)
                {
                    this->rebuild_coverage_discovered_bitmap();
                }
                for (auto it = this->retired_one_shot_transitions_.begin(); it != this->retired_one_shot_transitions_.end();)
                {
                    if (*it >= address && *it - address < size)
                    {
                        it = this->retired_one_shot_transitions_.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
                for (auto it = this->coverage_data_ranges_.begin(); it != this->coverage_data_ranges_.end();)
                {
                    if (it->second > address && it->first < address + size)
                    {
                        it = this->coverage_data_ranges_.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
                this->refresh_coverage_target_discovered();
            }

            void prune_unowned_coverage_patches()
            {
                if (this->static_coverage_active_)
                {
                    auto* const table = this->static_coverage_table();
                    for (auto& block : this->static_coverage_blocks_)
                    {
                        if (!block.detached && !this->has_execution_coverage_hook(block.address))
                        {
                            if (!block.fired && !this->execution_hook_patches_.contains(block.address))
                            {
                                auto original = block.original;
                                (void)detail::access_memory(this->mapped_pages_, block.address, &original, 1, true);
                                this->mark_dirty_range(block.address, 1);
                            }
                            block.detached = true;
                            if (table != nullptr)
                            {
                                table[block.table_slot].active = 0;
                            }
                        }
                    }
                    this->sync_rwx_write_protected_pages();
                    return;
                }

                for (auto it = this->coverage_patches_.begin(); it != this->coverage_patches_.end();)
                {
                    if (!this->has_execution_coverage_hook(it->first))
                    {
                        if (!this->execution_hook_patches_.contains(it->first))
                        {
                            auto original = it->second.original;
                            (void)detail::access_memory(this->mapped_pages_, it->first, &original, 1, true);
                            this->mark_dirty_range(it->first, 1);
                        }
                        this->saturated_coverage_transitions_.erase(it->first);
                        this->retire_guest_coverage_patch(it->first);
                        it = this->coverage_patches_.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
                this->sync_rwx_write_protected_pages();
            }

            void retire_static_coverage_range(const uint64_t address, const size_t size)
            {
                auto* const table = this->static_coverage_table();
                for (auto& block : this->static_coverage_blocks_)
                {
                    if (!block.detached && block.address >= address && block.address - address < size)
                    {
                        if (!block.fired && !this->execution_hook_patches_.contains(block.address))
                        {
                            auto original = block.original;
                            (void)detail::access_memory(this->mapped_pages_, block.address, &original, 1, true);
                            this->mark_dirty_range(block.address, 1);
                        }
                        block.detached = true;
                        if (table != nullptr)
                        {
                            table[block.table_slot].active = 0;
                        }
                    }
                }
            }

            bool has_planted_coverage_patch_on_page(const uint64_t page_va) const
            {
                if (!this->coverage_patches_.empty())
                {
                    const auto it = this->coverage_patches_.lower_bound(page_va);
                    if (it != this->coverage_patches_.end() && it->first - page_va < page_size)
                    {
                        return true;
                    }
                }
                if (this->static_coverage_active_)
                {
                    for (auto it = this->lower_bound_static_coverage_block(page_va);
                         it != this->static_coverage_blocks_.end() && it->address - page_va < page_size; ++it)
                    {
                        if (!it->fired && !it->detached)
                        {
                            return true;
                        }
                    }
                }
                return false;
            }

            bool has_planted_execution_hook_on_page(const uint64_t page_va) const
            {
                for (auto it = this->execution_hook_patches_.lower_bound(page_va);
                     it != this->execution_hook_patches_.end() && it->first - page_va < page_size; ++it)
                {
                    if (it->second.planted)
                    {
                        return true;
                    }
                }
                return false;
            }

            void sync_patched_page_write_protection(const uint64_t page_va)
            {
                const auto page_it = this->mapped_pages_.find(page_va);
                if (page_it == this->mapped_pages_.end() || !page_it->second || !page_it->second->physical_page)
                {
                    return;
                }

                auto* const pte = detail::find_page_table_entry(this->page_table_views_, this->pml4_gpa_, page_va);
                if (pte == nullptr)
                {
                    return;
                }

                const auto physical_page = *page_it->second->physical_page;
                const bool page_writable = (page_it->second->permissions & memory_permission::write) != memory_permission::none;
                const bool has_patches =
                    this->has_planted_execution_hook_on_page(page_va) || this->has_planted_coverage_patch_on_page(page_va);
                const bool want_pte_writable = page_writable ? !has_patches : !this->coverage_writable_gpas_.contains(physical_page);
                const bool is_pte_writable = (*pte & detail::page_table_entry_writable) != 0;
                if (want_pte_writable != is_pte_writable)
                {
                    if (want_pte_writable)
                    {
                        *pte |= detail::page_table_entry_writable;
                    }
                    else
                    {
                        *pte &= ~detail::page_table_entry_writable;
                    }
                    this->tlb_flush_needed_ = true;
                }
                if (page_writable && !want_pte_writable)
                {
                    this->rwx_write_protected_pages_.insert(page_va);
                }
                else
                {
                    this->rwx_write_protected_pages_.erase(page_va);
                }
            }

            void sync_rwx_write_protected_pages()
            {
                if (this->rwx_write_protected_pages_.empty())
                {
                    return;
                }
                std::vector<uint64_t> pages(this->rwx_write_protected_pages_.begin(), this->rwx_write_protected_pages_.end());
                for (const auto page_va : pages)
                {
                    this->sync_patched_page_write_protection(page_va);
                }
            }

            void replant_execution_hooks_on_page(const uint64_t page_va)
            {
                for (auto it = this->execution_hook_patches_.lower_bound(page_va);
                     it != this->execution_hook_patches_.end() && it->first - page_va < page_size; ++it)
                {
                    if (it->second.planted)
                    {
                        continue;
                    }
                    if (this->pending_execution_hook_rearm_ && *this->pending_execution_hook_rearm_ == it->first)
                    {
                        continue;
                    }
                    this->plant_execution_hook_patch(it->first);
                }
                this->sync_patched_page_write_protection(page_va);
            }

            bool handle_writable_exec_page_replant_debug(detail::exception_frame& frame, const uint64_t frame_address, kvm_regs& trap_regs)
            {
                const auto page_va = *this->pending_writable_exec_page_replant_;
                const bool had_tf = this->pending_writable_exec_page_had_tf_;
                this->pending_writable_exec_page_replant_.reset();
                this->pending_writable_exec_page_had_tf_ = false;

                this->replant_execution_hooks_on_page(page_va);

                if (had_tf)
                {
                    return false;
                }

                frame.rflags &= ~(uint64_t{1} << 8);
                return this->resume_from_exception_frame(frame, frame_address, trap_regs);
            }

            void teardown_coverage()
            {
                if (this->static_coverage_active_ || !this->static_coverage_blocks_.empty())
                {
                    this->teardown_static_coverage();
                }
                if (this->coverage_idt_installed_ || !this->coverage_patches_.empty() || !this->coverage_blocks_.empty())
                {
                    this->teardown_dynamic_coverage();
                }

                if (!this->coverage_writable_gpas_.empty())
                {
                    for (const auto gpa : this->coverage_writable_gpas_)
                    {
                        const auto gpa_it = this->gpa_pages_.find(gpa);
                        if (gpa_it != this->gpa_pages_.end() && gpa_it->second != nullptr && gpa_it->second->active_guest_mapping)
                        {
                            if (auto* const pte =
                                    detail::find_page_table_entry(this->page_table_views_, this->pml4_gpa_, gpa_it->second->guest_address);
                                pte != nullptr)
                            {
                                *pte |= detail::page_table_entry_writable;
                                this->tlb_flush_needed_ = true;
                            }
                        }
                    }
                    this->coverage_writable_gpas_.clear();
                    this->rebuild_mappings();
                }

                this->sync_rwx_write_protected_pages();
            }

            bool has_single_address_execution_hook(const uint64_t address) const
            {
                for (const auto& [_, hook] : this->memory_execution_hooks_)
                {
                    if (hook.address && hook.size == 1 && *hook.address == address)
                    {
                        return true;
                    }
                }
                return false;
            }

            bool is_execution_hook_planted(const uint64_t address) const
            {
                const auto it = this->execution_hook_patches_.find(address);
                return it != this->execution_hook_patches_.end() && it->second.planted;
            }

            void ensure_execution_hook_patch(const uint64_t address)
            {
                this->execution_hook_patches_.try_emplace(address);
                if (!this->pending_execution_hook_rearm_ || *this->pending_execution_hook_rearm_ != address)
                {
                    this->plant_execution_hook_patch(address);
                }
            }

            void plant_execution_hook_patch(const uint64_t address)
            {
                const auto it = this->execution_hook_patches_.find(address);
                if (it == this->execution_hook_patches_.end() || it->second.planted)
                {
                    return;
                }

                const auto page_va = detail::align_down_to_page(address);
                if (this->pending_writable_exec_page_replant_ && *this->pending_writable_exec_page_replant_ == page_va)
                {
                    return;
                }

                const auto page = this->mapped_pages_.find(page_va);
                if (page == this->mapped_pages_.end() || !page->second || page->second->host_page == nullptr)
                {
                    return;
                }

                const bool page_writable = (page->second->permissions & memory_permission::write) != memory_permission::none;
                const bool page_executable = (page->second->permissions & memory_permission::exec) != memory_permission::none;
                if (page_writable && !page_executable)
                {
                    return;
                }

                std::byte original{};
                if (const auto cov_it = this->coverage_patches_.find(address); cov_it != this->coverage_patches_.end())
                {
                    original = cov_it->second.original;
                }
                else if (const auto* static_block = this->find_static_coverage_block(address);
                         static_block != nullptr && !static_block->fired && !static_block->detached)
                {
                    original = static_block->original;
                }
                else if (!detail::access_memory(this->mapped_pages_, address, &original, 1, false))
                {
                    return;
                }

                if (this->coverage_state_backing_)
                {
                    this->retire_guest_coverage_patch(address);
                }
                if (auto* const static_block = this->find_static_coverage_block(address); static_block != nullptr)
                {
                    if (auto* const table = this->static_coverage_table(); table != nullptr)
                    {
                        table[static_block->table_slot].active = 0;
                    }
                }

                auto opcode = int3_opcode;
                if (!detail::access_memory(this->mapped_pages_, address, &opcode, 1, true))
                {
                    return;
                }

                it->second.original = original;
                it->second.planted = true;
                this->sync_patched_page_write_protection(page_va);
            }

            void ensure_execution_hook_patches_planted()
            {
                for (const auto& [address, patch] : this->execution_hook_patches_)
                {
                    if (patch.planted)
                    {
                        continue;
                    }
                    if (this->pending_execution_hook_rearm_ && *this->pending_execution_hook_rearm_ == address)
                    {
                        continue;
                    }
                    this->plant_execution_hook_patch(address);
                }
            }

            void remove_execution_hook_patch(const uint64_t address)
            {
                if (this->pending_execution_hook_rearm_ && *this->pending_execution_hook_rearm_ == address)
                {
                    this->pending_execution_hook_rearm_.reset();
                    this->pending_execution_hook_rearm_had_tf_ = false;
                }

                const auto it = this->execution_hook_patches_.find(address);
                if (it == this->execution_hook_patches_.end())
                {
                    return;
                }

                const auto original = it->second.original;
                const bool was_planted = it->second.planted;
                this->execution_hook_patches_.erase(it);

                if (const auto cov_it = this->coverage_patches_.find(address); cov_it != this->coverage_patches_.end())
                {
                    if (was_planted)
                    {
                        cov_it->second.original = original;
                    }
                    if (this->set_guest_coverage_patch(address, cov_it->second.original, cov_it->second.kind, cov_it->second.code_selector))
                    {
                        auto opcode = int3_opcode;
                        (void)detail::access_memory(this->mapped_pages_, address, &opcode, 1, true);
                        this->mark_dirty_range(address, 1);
                    }
                    else
                    {
                        auto restored = cov_it->second.original;
                        (void)detail::access_memory(this->mapped_pages_, address, &restored, 1, true);
                        this->coverage_patches_.erase(cov_it);
                    }
                }
                else if (auto* const static_block = this->find_static_coverage_block(address);
                         static_block != nullptr && !static_block->fired && !static_block->detached)
                {
                    if (was_planted)
                    {
                        static_block->original = original;
                    }
                    if (auto* const table = this->static_coverage_table(); table != nullptr)
                    {
                        table[static_block->table_slot].original = static_block->original;
                        table[static_block->table_slot].active = 1;
                    }
                    auto opcode = int3_opcode;
                    (void)detail::access_memory(this->mapped_pages_, address, &opcode, 1, true);
                    this->mark_dirty_range(address, 1);
                }
                else if (was_planted)
                {
                    auto restored = original;
                    (void)detail::access_memory(this->mapped_pages_, address, &restored, 1, true);
                    this->sync_patched_page_write_protection(detail::align_down_to_page(address));
                }
            }

            void unplant_execution_hook_range(const uint64_t address, const size_t size)
            {
                std::set<uint64_t> affected_pages{};
                for (auto it = this->execution_hook_patches_.lower_bound(address);
                     it != this->execution_hook_patches_.end() && it->first - address < size; ++it)
                {
                    if (it->second.planted)
                    {
                        auto restored = it->second.original;
                        (void)detail::access_memory(this->mapped_pages_, it->first, &restored, 1, true);
                        it->second.planted = false;
                        affected_pages.insert(detail::align_down_to_page(it->first));
                    }
                }
                for (const auto page_va : affected_pages)
                {
                    this->sync_patched_page_write_protection(page_va);
                }
                if (this->pending_execution_hook_rearm_ && *this->pending_execution_hook_rearm_ >= address &&
                    *this->pending_execution_hook_rearm_ - address < size)
                {
                    this->pending_execution_hook_rearm_.reset();
                    this->pending_execution_hook_rearm_had_tf_ = false;
                }
                if (this->pending_writable_exec_page_replant_ && *this->pending_writable_exec_page_replant_ >= address &&
                    *this->pending_writable_exec_page_replant_ - address < size)
                {
                    this->pending_writable_exec_page_replant_.reset();
                    this->pending_writable_exec_page_had_tf_ = false;
                }
            }

            void prepare_compat_entry_trampoline()
            {
                if (this->iretq_trampoline_ == 0 || this->exception_stack_page_ == 0)
                {
                    return;
                }

                auto sregs = this->get_sregs();
                if (sregs.gdt.base == 0 || !is_compat_code_selector(sregs.cs.selector))
                {
                    return;
                }

                auto regs = this->get_regs();
                const auto frame_address = this->exception_stack_page_ + page_size - sizeof(detail::exception_frame);
                const detail::exception_frame frame{
                    .rip = regs.rip,
                    .cs = sregs.cs.selector,
                    .rflags = regs.rflags,
                    .rsp = regs.rsp,
                    .ss = sregs.ss.selector,
                };
                this->write_memory(frame_address, &frame, sizeof(frame));

                sregs.cs = make_kernel_code_segment();
                sregs.ss = detail::make_segment(0, false, false);
                regs.rsp = frame_address;
                regs.rip = this->iretq_trampoline_;
                regs.rflags &= ~(uint64_t{1} << 8);
                this->set_regs(regs);
                this->set_sregs(sregs);
            }

            void settle_internal_trampolines_on_stop()
            {
                constexpr uint64_t iretq_trampoline_size = 13;

                const auto is_at_internal_iretq = [&](const uint64_t rip) {
                    if (!this->is_inside_coverage_handler(rip))
                    {
                        return false;
                    }
                    std::array<uint8_t, 2> opcodes{};
                    return this->try_read_memory(rip, opcodes.data(), opcodes.size()) && opcodes[0] == 0x48 && opcodes[1] == 0xCF;
                };

                const auto unwind_exception_frame = [&](kvm_regs& regs, const uint64_t frame_address, const bool reload_data_segments) {
                    detail::exception_frame frame{};
                    if (!this->try_read_memory(frame_address, &frame, sizeof(frame)))
                    {
                        return false;
                    }
                    auto sregs = this->get_sregs();
                    regs.rip = frame.rip;
                    regs.rsp = frame.rsp;
                    regs.rflags = frame.rflags;
                    const auto frame_cs = static_cast<uint16_t>(frame.cs);
                    const auto frame_ss = static_cast<uint16_t>(frame.ss);
                    sregs.cs = frame_cs == kernel_code_selector ? make_kernel_code_segment()
                                                                : detail::make_segment(frame_cs, true, (frame_cs & 3u) == 3u);
                    sregs.ss = detail::make_segment(frame_ss, false, (frame_ss & 3u) == 3u);
                    if (reload_data_segments)
                    {
                        sregs.ds = detail::make_segment(0x2B, false, true);
                        sregs.es = detail::make_segment(0x2B, false, true);
                    }
                    this->set_regs(regs);
                    this->set_sregs(sregs);
                    this->compat_entry_pending_ = is_compat_code_selector(sregs.cs.selector);
                    return true;
                };

                // Unwind the compat/exception iretq trampoline directly in software without KVM_RUN.
                // Stepping a CPL0->CPL3 iretq under KVM_GUESTDBG_SINGLESTEP clears GUEST_RFLAGS.TF=0
                // and lets ring-3 code execute past iretq (e.g. into syscall_hook_page_ + 1) while
                // the settle loop ignores non-debug exits.
                auto current_rip = this->read_instruction_pointer();
                if (this->iretq_trampoline_ != 0 && current_rip >= this->iretq_trampoline_ &&
                    current_rip < this->iretq_trampoline_ + iretq_trampoline_size)
                {
                    const auto offset = current_rip - this->iretq_trampoline_;
                    auto regs = this->get_regs();
                    auto frame_address = regs.rsp;
                    // Offsets 1..10 lie between `push rax` (0) and `pop rax` (10), so saved rax sits on top.
                    if (offset >= 1 && offset <= 10)
                    {
                        uint64_t saved_rax = 0;
                        if (this->try_read_memory(frame_address, &saved_rax, sizeof(saved_rax)))
                        {
                            regs.rax = saved_rax;
                            frame_address += sizeof(uint64_t);
                        }
                    }
                    if (unwind_exception_frame(regs, frame_address, true))
                    {
                        this->clear_pending_exception_state();
                    }
                    current_rip = this->read_instruction_pointer();
                }

                // Step any interrupted CPL0 coverage handler up to its `iretq` (never executing `iretq`
                // under KVM_GUESTDBG_SINGLESTEP, and never stepping user-mode pending exceptions which
                // would push KVM's injected TF=1 onto the IST frame).
                if (this->is_inside_coverage_handler(current_rip) && !is_at_internal_iretq(current_rip))
                {
                    {
                        const scoped_guest_debug step_guard(this->vcpu_fd_.get(), true);
                        for (size_t steps = 0; steps < 65536; ++steps)
                        {
                            const auto rip = this->read_instruction_pointer();
                            if (!this->is_inside_coverage_handler(rip) || is_at_internal_iretq(rip))
                            {
                                break;
                            }
                            this->run_->immediate_exit = 0;
                            const bool flushing_tlb = this->tlb_flush_needed_;
                            if (flushing_tlb)
                            {
                                this->tlb_flush_needed_ = false;
                                this->flush_translation_cache();
                            }
                            this->flush_register_cache();
                            this->vcpu_events_may_be_dirty_ = true;
                            const auto rc = ::ioctl(this->vcpu_fd_.get(), KVM_RUN, 0);
                            this->dirty_ring_harvested_ = false;
                            this->invalidate_register_cache(rc == 0);
                            if (rc < 0)
                            {
                                if (flushing_tlb)
                                {
                                    this->tlb_flush_needed_ = true;
                                }
                                if (errno == EINTR)
                                {
                                    continue;
                                }
                                break;
                            }
#if defined(KVM_EXIT_DIRTY_RING_FULL)
                            if (this->run_->exit_reason == KVM_EXIT_DIRTY_RING_FULL)
                            {
                                this->ensure_dirty_ring_harvested();
                                continue;
                            }
#endif
                            if (this->run_->exit_reason == KVM_EXIT_HLT && this->coverage_handler_page_ != 0 &&
                                this->exception_stub_page_ != 0)
                            {
                                const auto hlt_rip = this->read_instruction_pointer();
                                const auto pf_stub_end = this->exception_stub_page_ + 14 * exception_stub_stride + 1;
                                if (hlt_rip == pf_stub_end)
                                {
                                    auto regs = this->get_regs();
                                    const auto frame_address = regs.rsp + sizeof(uint64_t);
                                    detail::exception_frame frame{};
                                    if (this->try_read_memory(frame_address, &frame, sizeof(frame)) && frame.cs == kernel_code_selector &&
                                        (frame.rip == this->coverage_fast_ret32_load_rip_ ||
                                         frame.rip == this->coverage_fast_ret64_load_rip_))
                                    {
                                        regs.rip = this->coverage_restore_rip_;
                                        regs.rsp = frame.rsp;
                                        regs.rflags = frame.rflags & ~(uint64_t{1} << 8);
                                        this->set_regs(regs);
                                        continue;
                                    }
                                }
                            }
                            if (this->run_->exit_reason != KVM_EXIT_DEBUG && this->run_->exit_reason != KVM_EXIT_INTR)
                            {
                                break;
                            }
                        }
                    }
                    this->invalidate_register_cache(false);
                    current_rip = this->read_instruction_pointer();
                }

                if (is_at_internal_iretq(current_rip))
                {
                    auto regs = this->get_regs();
                    if (unwind_exception_frame(regs, regs.rsp, false))
                    {
                        this->clear_pending_exception_state();
                    }
                    current_rip = this->read_instruction_pointer();
                }

                // If preemption arrived after syscall entered LSTAR (before or right after its HLT),
                // rewind to the user syscall instruction so the thread cleanly re-executes it on resume.
                if (this->syscall_hook_page_ != 0 &&
                    (current_rip == this->syscall_hook_page_ || current_rip == this->syscall_hook_page_ + 1))
                {
                    auto regs = this->get_regs();
                    auto sregs = this->get_sregs();
                    regs.rip = regs.rcx - syscall_instruction_size;
                    regs.rcx = regs.r10;
                    regs.rflags = regs.r11;
                    sregs.cs = make_segment(0x33, true, true);
                    sregs.ss = make_segment(0x2B, false, true);
                    this->set_regs(regs);
                    this->set_sregs(sregs);
                    this->compat_entry_pending_ = false;
                    this->clear_pending_exception_state();
                    current_rip = this->read_instruction_pointer();
                }

                // If stepping out of a coverage handler landed at an exception HLT stub (fallback path),
                // unwind the IST1 exception frame back to the faulting user instruction so the thread can
                // resume cleanly without leaking CPL0 state.
                const auto stub_end = this->exception_stub_page_ + exception_vector_count * exception_stub_stride;
                if (this->exception_stub_page_ != 0 && current_rip >= this->exception_stub_page_ && current_rip < stub_end)
                {
                    const auto vector = static_cast<uint32_t>((current_rip - this->exception_stub_page_) / exception_stub_stride);
                    auto regs = this->get_regs();
                    auto frame_address = regs.rsp + (exception_has_error_code(vector) ? sizeof(uint64_t) : 0);
                    detail::exception_frame frame{};
                    if (this->try_read_memory(frame_address, &frame, sizeof(frame)))
                    {
                        auto sregs = this->get_sregs();
                        regs.rip = frame.rip - (vector == breakpoint_interrupt ? 1 : 0);
                        regs.rsp = frame.rsp;
                        regs.rflags = frame.rflags;
                        sregs.cs = detail::make_segment(static_cast<uint16_t>(frame.cs), true, (frame.cs & 3u) == 3u);
                        sregs.ss = detail::make_segment(static_cast<uint16_t>(frame.ss), false, (frame.ss & 3u) == 3u);
                        this->set_regs(regs);
                        this->set_sregs(sregs);
                        this->compat_entry_pending_ = is_compat_code_selector(sregs.cs.selector);
                        this->clear_pending_exception_state();
                    }
                }

                // If a thread preemption or timeout arrived while a guest coverage transition single-step
                // (RFLAGS.TF=1 + pending_transition!=0) was in flight, settle it now so neither TF=1 nor
                // the global pending_transition leaks across a thread switch.
                if (this->coverage_state_backing_)
                {
                    uint64_t pending{};
                    std::memcpy(&pending, this->coverage_state_backing_.get() + 16, sizeof(pending));
                    if (pending != 0)
                    {
                        const bool is_one_shot = (pending & (uint64_t{1} << 63)) != 0;
                        const auto pending_address = pending & ~(uint64_t{1} << 63);
                        const auto user_rip = this->read_instruction_pointer();

                        if (pending_address != 0)
                        {
                            if (!is_one_shot || user_rip == pending_address)
                            {
                                if (this->coverage_patches_.contains(pending_address) &&
                                    !this->execution_hook_patches_.contains(pending_address))
                                {
                                    auto opcode = int3_opcode;
                                    (void)detail::access_memory(this->mapped_pages_, pending_address, &opcode, 1, true);
                                    this->mark_dirty_range(pending_address, 1);
                                }
                            }
                            else
                            {
                                this->retired_one_shot_transitions_.insert(pending_address);
                                this->retire_guest_coverage_patch(pending_address);
                                this->coverage_patches_.erase(pending_address);
                            }
                        }

                        std::memset(this->coverage_state_backing_.get() + 16, 0, sizeof(uint64_t) * 2);
                        auto regs = this->get_regs();
                        regs.rflags &= ~(uint64_t{1} << 8);
                        this->set_regs(regs);
                        this->compat_entry_pending_ = is_compat_code_selector(this->get_sregs().cs.selector);
                        this->clear_pending_exception_state();
                    }
                }

                if (this->pending_writable_exec_page_replant_)
                {
                    const auto page_va = *this->pending_writable_exec_page_replant_;
                    const bool had_tf = this->pending_writable_exec_page_had_tf_;
                    this->pending_writable_exec_page_replant_.reset();
                    this->pending_writable_exec_page_had_tf_ = false;
                    this->replant_execution_hooks_on_page(page_va);
                    if (!had_tf)
                    {
                        auto regs = this->get_regs();
                        if ((regs.rflags & (uint64_t{1} << 8)) != 0)
                        {
                            regs.rflags &= ~(uint64_t{1} << 8);
                            this->set_regs(regs);
                        }
                    }
                }

                this->clear_pending_exception_state();
            }

            bool handle_execution_hook_breakpoint(const uint64_t bp_address, const detail::exception_frame& frame,
                                                  const uint64_t frame_address, const kvm_regs& trap_regs)
            {
                auto& patch = this->execution_hook_patches_.at(bp_address);
                auto original = patch.original;
                (void)detail::access_memory(this->mapped_pages_, bp_address, &original, 1, true);
                patch.planted = false;

                const auto entry_sregs = this->get_sregs();
                const auto entry_cs = entry_sregs.cs;
                const auto entry_ss = entry_sregs.ss;
                const auto frame_cs = static_cast<uint16_t>(frame.cs);
                const bool entry_compat = is_compat_code_selector(frame_cs);

                auto user_regs = trap_regs;
                user_regs.rip = bp_address;
                user_regs.rsp = frame.rsp;
                user_regs.rflags = frame.rflags;

                auto user_sregs = entry_sregs;
                user_sregs.cs = frame_cs == kernel_code_selector ? make_kernel_code_segment()
                                                                 : detail::make_segment(frame_cs, true, (frame_cs & 3u) == 3u);
                user_sregs.ss = detail::make_segment(static_cast<uint16_t>(frame.ss), false, (frame.ss & 3u) == 3u);
                if (user_sregs.ds.selector & ~3u)
                {
                    user_sregs.ds = detail::make_segment(user_sregs.ds.selector, false, (user_sregs.ds.selector & 3u) == 3u);
                }
                if (user_sregs.es.selector & ~3u)
                {
                    user_sregs.es = detail::make_segment(user_sregs.es.selector, false, (user_sregs.es.selector & 3u) == 3u);
                }
                this->set_regs(user_regs);
                this->set_sregs(user_sregs);

                if (!this->execution_coverage_hooks_.empty())
                {
                    if (this->static_coverage_active_)
                    {
                        if (const auto* block = this->find_static_coverage_block(bp_address);
                            block != nullptr && !block->fired && !block->detached)
                        {
                            this->report_static_execution_coverage(bp_address);
                        }
                    }
                    else
                    {
                        if (this->should_discover_coverage_block(bp_address) && !this->coverage_blocks_.contains(bp_address))
                        {
                            this->discover_reachable_coverage_blocks(bp_address, frame_cs);
                        }
                        if (const auto block = this->coverage_blocks_.find(bp_address);
                            block != this->coverage_blocks_.end() && !block->second.fired)
                        {
                            this->report_execution_coverage(bp_address);
                        }
                    }
                }

                this->run_memory_execution_hooks(bp_address);

                const auto after_regs = this->get_regs();
                const auto after_sregs = this->get_sregs();
                const bool still_hooked = this->execution_hook_patches_.contains(bp_address);
                const bool rip_unchanged = after_regs.rip == bp_address;
                const bool target_compat = entry_compat || is_compat_code_selector(after_sregs.cs.selector);

                if (still_hooked)
                {
                    if (rip_unchanged)
                    {
                        this->pending_execution_hook_rearm_ = bp_address;
                        this->pending_execution_hook_rearm_had_tf_ = (after_regs.rflags & (uint64_t{1} << 8)) != 0;
                        this->sync_patched_page_write_protection(detail::align_down_to_page(bp_address));
                    }
                    else
                    {
                        this->plant_execution_hook_patch(bp_address);
                    }
                }
                else
                {
                    this->sync_patched_page_write_protection(detail::align_down_to_page(bp_address));
                }

                if (this->stop_requested_)
                {
                    this->compat_entry_pending_ = target_compat;
                    return true;
                }

                auto resume_regs = after_regs;
                if (this->pending_execution_hook_rearm_ && *this->pending_execution_hook_rearm_ == bp_address)
                {
                    resume_regs.rflags |= (uint64_t{1} << 8);
                }

                if (target_compat)
                {
                    const detail::exception_frame return_frame{
                        .rip = resume_regs.rip,
                        .cs = after_sregs.cs.selector,
                        .rflags = resume_regs.rflags,
                        .rsp = resume_regs.rsp,
                        .ss = after_sregs.ss.selector,
                    };
                    this->write_memory(frame_address, &return_frame, sizeof(return_frame));
                    auto kernel_sregs = after_sregs;
                    kernel_sregs.cs = entry_cs;
                    kernel_sregs.ss = entry_ss;
                    resume_regs.rsp = frame_address;
                    resume_regs.rip = this->iretq_trampoline_;
                    resume_regs.rflags &= ~(uint64_t{1} << 8);
                    this->set_regs(resume_regs);
                    this->set_sregs(kernel_sregs);
                    this->compat_entry_pending_ = false;
                }
                else
                {
                    this->set_regs(resume_regs);
                }

                return true;
            }

            bool handle_execution_hook_rearm_debug(detail::exception_frame& frame, const uint64_t frame_address, kvm_regs& trap_regs)
            {
                const auto rearm_address = *this->pending_execution_hook_rearm_;
                const bool had_tf = this->pending_execution_hook_rearm_had_tf_;
                this->pending_execution_hook_rearm_.reset();
                this->pending_execution_hook_rearm_had_tf_ = false;

                if (this->execution_hook_patches_.contains(rearm_address))
                {
                    this->plant_execution_hook_patch(rearm_address);
                }

                if (had_tf)
                {
                    return false;
                }

                frame.rflags &= ~(uint64_t{1} << 8);
                return this->resume_from_exception_frame(frame, frame_address, trap_regs);
            }

            bool resume_from_exception_frame(const detail::exception_frame& frame, const uint64_t frame_address, kvm_regs& trap_regs)
            {
                const auto frame_cs = static_cast<uint16_t>(frame.cs);
                const bool compat_mode = is_compat_code_selector(frame_cs);
                auto sregs = this->get_sregs();

                if (this->stop_requested_)
                {
                    trap_regs.rip = frame.rip;
                    trap_regs.rsp = frame.rsp;
                    trap_regs.rflags = frame.rflags;
                    sregs.cs = frame_cs == kernel_code_selector ? make_kernel_code_segment()
                                                                : detail::make_segment(frame_cs, true, (frame_cs & 3u) == 3u);
                    sregs.ss = detail::make_segment(static_cast<uint16_t>(frame.ss), false, (frame.ss & 3u) == 3u);
                    this->set_regs(trap_regs);
                    this->set_sregs(sregs);
                    this->compat_entry_pending_ = compat_mode;
                    return true;
                }

                if (compat_mode)
                {
                    this->write_memory(frame_address, &frame, sizeof(frame));
                    trap_regs.rsp = frame_address;
                    trap_regs.rip = this->iretq_trampoline_;
                    trap_regs.rflags &= ~(uint64_t{1} << 8);
                    this->set_regs(trap_regs);
                    this->set_sregs(sregs);
                    this->compat_entry_pending_ = false;
                }
                else
                {
                    trap_regs.rip = frame.rip;
                    trap_regs.rsp = frame.rsp;
                    trap_regs.rflags = frame.rflags;
                    sregs.cs = frame_cs == kernel_code_selector ? make_kernel_code_segment()
                                                                : detail::make_segment(frame_cs, true, (frame_cs & 3u) == 3u);
                    sregs.ss = detail::make_segment(static_cast<uint16_t>(frame.ss), false, (frame.ss & 3u) == 3u);
                    if (sregs.ds.selector & ~3u)
                    {
                        sregs.ds = detail::make_segment(sregs.ds.selector, false, (sregs.ds.selector & 3u) == 3u);
                    }
                    if (sregs.es.selector & ~3u)
                    {
                        sregs.es = detail::make_segment(sregs.es.selector, false, (sregs.es.selector & 3u) == 3u);
                    }
                    this->set_regs(trap_regs);
                    this->set_sregs(sregs);
                }

                return true;
            }

            file_descriptor kvm_fd_{};
            file_descriptor vm_fd_{};
            file_descriptor vcpu_fd_{};
            size_t vcpu_mmap_size_ = 0;
            kvm_run* run_ = nullptr;
            uint64_t xcr0_mask_ = 0;

            mutable kvm_regs regs_cache_{};
            mutable kvm_sregs sregs_cache_{};
            mutable kvm_debugregs debugregs_cache_{};
            mutable bool regs_cache_valid_ = false;
            mutable bool sregs_cache_valid_ = false;
            mutable bool debugregs_cache_valid_ = false;
            bool regs_cache_dirty_ = false;
            bool sregs_cache_dirty_ = false;
            bool debugregs_cache_dirty_ = false;
            mutable bool syscall_msrs_cached_ = false;
            mutable uint64_t cached_star_ = 0;
            mutable uint64_t cached_lstar_ = 0;
            mutable uint64_t cached_sfmask_ = 0;
            bool synchronized_registers_ = false;
            bool tlb_flush_needed_ = false;
            mutable uint64_t kvm_live_cr4_ = 0;
            mutable bool kvm_live_cr4_valid_ = false;
            bool vcpu_events_may_be_dirty_ = true;
            bool manual_dirty_log_ = false;
            bool log_dirty_pages_ = false;
            bool dirty_ring_harvested_ = false;
#if defined(KVM_CAP_DIRTY_LOG_RING) && defined(KVM_RESET_DIRTY_RINGS)
            kvm_dirty_gfn* dirty_ring_ = nullptr;
#else
            void* dirty_ring_ = nullptr;
#endif
            size_t dirty_ring_size_ = 0;
            size_t dirty_ring_index_ = 0;
            std::unordered_map<uint32_t, uint64_t> slot_gpas_{};
            std::unordered_set<uint64_t> dirty_gpas_{};
            std::unordered_set<uint64_t> permanent_dirty_{};
            std::unordered_set<uint64_t> queried_slots_{};
            std::vector<uint64_t> clear_dirty_buffer_{};
            std::unordered_map<uint64_t, std::vector<uint64_t>> dirty_buffers_{};
            std::map<uint64_t, uint64_t> free_guest_physical_ranges_{};
            std::vector<std::unique_ptr<mapped_page>> retained_rw_pages_{};
            std::vector<std::unique_ptr<mapped_page>> retained_ro_pages_{};
            std::map<uint64_t, std::unique_ptr<mapped_page>> kept_pages_{};

            int max_memslots_ = 0;
            bool readonly_mem_supported_ = false;
            int next_slot_id_ = 0;
            std::map<uint64_t, installed_memslot> current_slots_{};
            bool mappings_dirty_ = false;
            bool full_memslot_sync_needed_ = false;
            std::vector<std::pair<uint64_t, uint64_t>> dirty_memslot_ranges_{};
            std::vector<int> free_slot_ids_{};
            std::map<uint64_t, std::unique_ptr<mapped_page>> mapped_pages_{};
            std::map<uint64_t, std::unique_ptr<mapped_page>> internal_pages_{};
            // GPA-sorted view of mapped_pages_ (guest physical address -> page), kept in sync so
            // synchronize_memslots can project in memslot order without re-sorting every flush.
            std::map<uint64_t, mapped_page*> gpa_pages_{};
            std::unordered_map<uint64_t, uint64_t*> page_table_views_{};
            uint64_t pml4_gpa_ = 0;
            uint64_t next_guest_physical_page_ = guest_physical_page_base;
            uint64_t next_internal_gpa_ = internal_page_table_base;
            uint64_t next_internal_virtual_address_ = internal_virtual_memory_base;
            std::atomic_bool stop_requested_ = false;
            std::atomic_bool run_active_ = false;
            std::atomic_bool kick_sent_ = false;
            std::atomic<pthread_t> vcpu_thread_{};
            int kick_signal_ = 0;
            uint64_t syscall_hook_page_ = 0;
            uint64_t exception_stub_page_ = 0;
            uint64_t iretq_trampoline_ = 0;
            uint64_t exception_idt_page_ = 0;
            uint64_t exception_tss_page_ = 0;
            uint64_t exception_stack_page_ = 0;
            uint64_t coverage_handler_page_ = 0;
            uint64_t coverage_fast_ret32_load_rip_ = 0;
            uint64_t coverage_fast_ret64_load_rip_ = 0;
            uint64_t coverage_restore_rip_ = 0;
            uint64_t coverage_state_address_ = 0;
            std::shared_ptr<uint8_t> coverage_state_backing_{};
            size_t coverage_table_slots_used_ = 0;
            bool coverage_idt_installed_ = false;
            uint64_t static_coverage_handler_page_ = 0;
            mapped_internal_region static_coverage_state_region_{};
            mapped_internal_region static_coverage_table_region_{};
            std::shared_ptr<uint8_t> static_coverage_state_backing_{};
            std::shared_ptr<uint8_t> static_coverage_table_backing_{};
            size_t static_coverage_table_entries_ = 0;
            bool static_coverage_active_ = false;
            std::vector<static_coverage_block> static_coverage_blocks_{};
            csh cs_handle_64_ = 0;
            csh cs_handle_32_ = 0;
            cs_insn* cs_insn_ = nullptr;
            std::map<uint64_t, coverage_patch> coverage_patches_{};
            std::unordered_set<uint64_t> saturated_coverage_transitions_{};
            std::vector<uint32_t> active_transition_table_slots_{};
            bool coverage_flush_requested_ = false;
            std::map<uint64_t, execution_hook_patch> execution_hook_patches_{};
            std::optional<uint64_t> pending_execution_hook_rearm_{};
            bool pending_execution_hook_rearm_had_tf_ = false;
            std::optional<uint64_t> pending_writable_exec_page_replant_{};
            bool pending_writable_exec_page_had_tf_ = false;
            bool compat_entry_pending_ = false;
            std::map<uint64_t, coverage_block_info> coverage_blocks_{};
            std::map<uint64_t, uint64_t> coverage_data_ranges_{};
            std::unordered_set<uint64_t> retired_one_shot_transitions_{};
            bool coverage_target_discovered_ = false;
            std::unordered_set<uint64_t> coverage_writable_gpas_{};
            std::unordered_set<uint64_t> rwx_write_protected_pages_{};
            std::unordered_set<uint64_t> dynamic_coverage_retired_pages_{};
            size_t next_hook_id_ = 1;

            std::unordered_map<emulator_hook*, instruction_hook_entry> instruction_hooks_{};
            std::unordered_map<emulator_hook*, basic_block_hook_callback> basic_block_hooks_{};
            std::unordered_map<emulator_hook*, interrupt_hook_callback> interrupt_hooks_{};
            std::vector<std::pair<emulator_hook*, memory_violation_hook_callback>> memory_violation_hooks_{};
            std::unordered_map<emulator_hook*, execution_hook_entry> memory_execution_hooks_{};
            std::unordered_map<emulator_hook*, execution_coverage_hook_entry> execution_coverage_hooks_{};
            std::unordered_map<emulator_hook*, memory_access_hook_entry> memory_read_hooks_{};
            std::unordered_map<emulator_hook*, memory_access_hook_entry> memory_write_hooks_{};
            std::map<uint64_t, mmio_region> mmio_regions_{};
            instruction_hook_entry* syscall_hook_ = nullptr;
        };

        register_mapping map_register(const x86_register reg)
        {
            switch (reg)
            {
            case x86_register::al:
            case x86_register::ah:
            case x86_register::ax:
            case x86_register::eax:
            case x86_register::rax:
                return {.name = register_name::rax, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::bl:
            case x86_register::bh:
            case x86_register::bx:
            case x86_register::ebx:
            case x86_register::rbx:
                return {.name = register_name::rbx, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::cl:
            case x86_register::ch:
            case x86_register::cx:
            case x86_register::ecx:
            case x86_register::rcx:
                return {.name = register_name::rcx, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::dl:
            case x86_register::dh:
            case x86_register::dx:
            case x86_register::edx:
            case x86_register::rdx:
                return {.name = register_name::rdx, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::si:
            case x86_register::sil:
            case x86_register::esi:
            case x86_register::rsi:
                return {.name = register_name::rsi, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::di:
            case x86_register::dil:
            case x86_register::edi:
            case x86_register::rdi:
                return {.name = register_name::rdi, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::bp:
            case x86_register::bpl:
            case x86_register::ebp:
            case x86_register::rbp:
                return {.name = register_name::rbp, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::sp:
            case x86_register::spl:
            case x86_register::esp:
            case x86_register::rsp:
                return {.name = register_name::rsp, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::ip:
            case x86_register::eip:
            case x86_register::rip:
                return {.name = register_name::rip, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::r8:
            case x86_register::r8d:
            case x86_register::r8w:
            case x86_register::r8b:
                return {.name = register_name::r8, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::r9:
            case x86_register::r9d:
            case x86_register::r9w:
            case x86_register::r9b:
                return {.name = register_name::r9, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::r10:
            case x86_register::r10d:
            case x86_register::r10w:
            case x86_register::r10b:
                return {.name = register_name::r10, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::r11:
            case x86_register::r11d:
            case x86_register::r11w:
            case x86_register::r11b:
                return {.name = register_name::r11, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::r12:
            case x86_register::r12d:
            case x86_register::r12w:
            case x86_register::r12b:
                return {.name = register_name::r12, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::r13:
            case x86_register::r13d:
            case x86_register::r13w:
            case x86_register::r13b:
                return {.name = register_name::r13, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::r14:
            case x86_register::r14d:
            case x86_register::r14w:
            case x86_register::r14b:
                return {.name = register_name::r14, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::r15:
            case x86_register::r15d:
            case x86_register::r15w:
            case x86_register::r15b:
                return {.name = register_name::r15, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::flags:
            case x86_register::eflags:
            case x86_register::rflags:
                return {.name = register_name::rflags, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::cs:
                return {.name = register_name::cs, .kind = register_kind::segment, .logical_size = sizeof(uint16_t)};
            case x86_register::ss:
                return {.name = register_name::ss, .kind = register_kind::segment, .logical_size = sizeof(uint16_t)};
            case x86_register::ds:
                return {.name = register_name::ds, .kind = register_kind::segment, .logical_size = sizeof(uint16_t)};
            case x86_register::es:
                return {.name = register_name::es, .kind = register_kind::segment, .logical_size = sizeof(uint16_t)};
            case x86_register::fs:
            case x86_register::fs_base:
                return {.name = register_name::fs, .kind = register_kind::segment, .logical_size = sizeof(uint16_t)};
            case x86_register::gs:
            case x86_register::gs_base:
                return {.name = register_name::gs, .kind = register_kind::segment, .logical_size = sizeof(uint16_t)};
            case x86_register::ldtr:
                return {.name = register_name::ldtr, .kind = register_kind::segment, .logical_size = sizeof(uint16_t)};
            case x86_register::tr:
                return {.name = register_name::tr, .kind = register_kind::segment, .logical_size = sizeof(uint16_t)};
            case x86_register::gdtr:
                return {.name = register_name::gdtr, .kind = register_kind::table, .logical_size = sizeof(kvm_dtable)};
            case x86_register::idtr:
                return {.name = register_name::idtr, .kind = register_kind::table, .logical_size = sizeof(kvm_dtable)};
            case x86_register::cr0:
                return {.name = register_name::cr0, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::cr2:
                return {.name = register_name::cr2, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::cr3:
                return {.name = register_name::cr3, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::cr4:
                return {.name = register_name::cr4, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::dr0:
                return {.name = register_name::dr0, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::dr1:
                return {.name = register_name::dr1, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::dr2:
                return {.name = register_name::dr2, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::dr3:
                return {.name = register_name::dr3, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::dr6:
                return {.name = register_name::dr6, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::dr7:
                return {.name = register_name::dr7, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            case x86_register::fpcw:
            case x86_register::fpsw:
            case x86_register::fptag:
                return {.name = register_name::fp_control_status, .kind = register_kind::fp_control, .logical_size = sizeof(uint16_t)};
            case x86_register::fop:
                return {.name = register_name::fp_control_status, .kind = register_kind::fp_metadata, .logical_size = sizeof(uint16_t)};
            case x86_register::fip:
            case x86_register::fdp:
                return {.name = register_name::fp_control_status, .kind = register_kind::fp_metadata, .logical_size = sizeof(uint64_t)};
            case x86_register::fcs:
            case x86_register::fds:
                return {.name = register_name::fp_control_status, .kind = register_kind::constant_zero, .logical_size = sizeof(uint16_t)};
            case x86_register::mxcsr:
                return {.name = register_name::xmm_control_status, .kind = register_kind::xmm_control, .logical_size = sizeof(uint32_t)};
            case x86_register::msr:
                return {.name = register_name::efer, .kind = register_kind::reg64, .logical_size = sizeof(uint64_t)};
            default:
                break;
            }

            if (reg >= x86_register::xmm0 && reg <= x86_register::xmm15)
            {
                return {.name = static_cast<register_name>(static_cast<int>(register_name::xmm0) +
                                                           (static_cast<int>(reg) - static_cast<int>(x86_register::xmm0))),
                        .kind = register_kind::reg128,
                        .logical_size = 16};
            }

            if (reg >= x86_register::st0 && reg <= x86_register::st7)
            {
                return {.name = static_cast<register_name>(static_cast<int>(register_name::fp0) +
                                                           (static_cast<int>(reg) - static_cast<int>(x86_register::st0))),
                        .kind = register_kind::fp,
                        .logical_size = 16};
            }

            throw std::runtime_error("Unsupported KVM register");
        }

    }

    std::unique_ptr<x86_64_emulator> create_x86_64_emulator()
    {
        return std::make_unique<kvm_x86_64_emulator>();
    }
} // namespace sogen::kvm
