#pragma once

#include <syscall_utils.hpp>

namespace sogen::syscalls
{
    BOOL completion_NtUserSetForegroundWindow(const syscall_context& c);
}

namespace sogen::test
{
    template <typename OnCallback>
    BOOL complete_foreground_activation(const syscall_context& call, BOOL result, OnCallback on_callback)
    {
        auto callback_pending = call.run_callback;
        while (callback_pending)
        {
            const auto callback_result = on_callback();
            auto& callbacks = call.thread().callback_stack;
            auto frame = std::move(callbacks.back());
            callbacks.pop_back();
            frame.restore_registers(call.emu);

            const syscall_context completion{.win_emu = call.win_emu,
                                             .emu = call.emu,
                                             .vcpu = call.vcpu,
                                             .proc = call.proc,
                                             .is_callback_completion = true,
                                             .current_completion_state = frame.state.get(),
                                             .previous_callback_result = {.value = static_cast<uint64_t>(callback_result)}};
            result = syscalls::completion_NtUserSetForegroundWindow(completion);
            callback_pending = completion.run_callback;
        }
        return result;
    }
} // namespace sogen::test
