.section .text.sogen_kvm_coverage_handler,"ax",@progbits
.balign 16
.global sogen_kvm_coverage_handler_start
.global sogen_kvm_coverage_breakpoint_handler
.global sogen_kvm_coverage_debug_handler
.global sogen_kvm_coverage_state_pointer
.global sogen_kvm_coverage_table_pointer
.global sogen_kvm_coverage_discovered_bitmap_pointer
.global sogen_kvm_coverage_range_start
.global sogen_kvm_coverage_range_end
.global sogen_kvm_coverage_breakpoint_fallback
.global sogen_kvm_coverage_debug_fallback
.global sogen_kvm_coverage_fast_ret32_load
.global sogen_kvm_coverage_fast_ret64_load
.global sogen_kvm_coverage_restore_label
.global sogen_kvm_coverage_handler_end
.hidden sogen_kvm_coverage_handler_start
.hidden sogen_kvm_coverage_breakpoint_handler
.hidden sogen_kvm_coverage_debug_handler
.hidden sogen_kvm_coverage_state_pointer
.hidden sogen_kvm_coverage_table_pointer
.hidden sogen_kvm_coverage_discovered_bitmap_pointer
.hidden sogen_kvm_coverage_range_start
.hidden sogen_kvm_coverage_range_end
.hidden sogen_kvm_coverage_breakpoint_fallback
.hidden sogen_kvm_coverage_debug_fallback
.hidden sogen_kvm_coverage_fast_ret32_load
.hidden sogen_kvm_coverage_fast_ret64_load
.hidden sogen_kvm_coverage_restore_label
.hidden sogen_kvm_coverage_handler_end

sogen_kvm_coverage_handler_start:
sogen_kvm_coverage_breakpoint_handler:
    pushq %rax
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    movq 40(%rsp), %rax
    subq $1, %rax
    movq %rax, %rcx
    shrq $4, %rcx
    xorq %rax, %rcx
    andl $524287, %ecx
    movl $524288, %esi
.Lcoverage_lookup:
    movq %rcx, %rdx
    shlq $5, %rdx
    addq sogen_kvm_coverage_table_pointer(%rip), %rdx
    cmpq %rax, (%rdx)
    je .Lcoverage_found
    cmpq $0, (%rdx)
    je .Lbreakpoint_fallback
    addl $1, %ecx
    andl $524287, %ecx
    subl $1, %esi
    jne .Lcoverage_lookup
    jmp .Lbreakpoint_fallback

.Lcoverage_found:
    movq %rdx, %rdi
    cmpb $0, 9(%rdx)
    je .Lbreakpoint_fallback
    cmpb $6, 9(%rdx)
    je .Lbreakpoint_flush_fallback
    movq sogen_kvm_coverage_state_pointer(%rip), %rsi
    cmpq $65530, (%rsi)
    jae .Lbreakpoint_flush_fallback
    cmpb $2, 9(%rdx)
    je .Lcoverage_fast_check
    cmpb $3, 9(%rdx)
    jne .Lcoverage_restore
.Lcoverage_fast_check:
    testq $0x100, 56(%rsp)
    jne .Lcoverage_restore
    movzbl 10(%rdx), %esi
    cmpl $16, %esi
    je .Lcoverage_fast_ret
    ja .Lcoverage_restore
    cmpw $0x33, 48(%rsp)
    je .Lcoverage_fast_dispatch
    cmpw $0x23, 48(%rsp)
    jne .Lcoverage_restore
    cmpl $8, %esi
    jae .Lcoverage_restore
.Lcoverage_fast_dispatch:
    testl %esi, %esi
    je .Lcoverage_fast_rax
    cmpl $1, %esi
    je .Lcoverage_fast_rcx
    cmpl $2, %esi
    je .Lcoverage_fast_rdx
    cmpl $3, %esi
    je .Lcoverage_fast_rbx
    cmpl $4, %esi
    je .Lcoverage_fast_rsp
    cmpl $5, %esi
    je .Lcoverage_fast_rbp
    cmpl $6, %esi
    je .Lcoverage_fast_rsi
    cmpl $7, %esi
    je .Lcoverage_fast_rdi
    cmpl $8, %esi
    je .Lcoverage_fast_r8
    cmpl $9, %esi
    je .Lcoverage_fast_r9
    cmpl $10, %esi
    je .Lcoverage_fast_r10
    cmpl $11, %esi
    je .Lcoverage_fast_r11
    cmpl $12, %esi
    je .Lcoverage_fast_r12
    cmpl $13, %esi
    je .Lcoverage_fast_r13
    cmpl $14, %esi
    je .Lcoverage_fast_r14
    movq %r15, %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_rax:
    movq 32(%rsp), %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_rcx:
    movq 24(%rsp), %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_rdx:
    movq 16(%rsp), %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_rbx:
    movq %rbx, %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_rsp:
    movq 64(%rsp), %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_rbp:
    movq %rbp, %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_rsi:
    movq 8(%rsp), %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_rdi:
    movq 0(%rsp), %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_r8:
    movq %r8, %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_r9:
    movq %r9, %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_r10:
    movq %r10, %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_r11:
    movq %r11, %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_r12:
    movq %r12, %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_r13:
    movq %r13, %rcx
    jmp .Lcoverage_fast_ready
.Lcoverage_fast_r14:
    movq %r14, %rcx
.Lcoverage_fast_ready:
    cmpw $0x23, 48(%rsp)
    je .Lcoverage_fast_ready32
    movq %rcx, %rsi
    shlq $16, %rsi
    sarq $16, %rsi
    cmpq %rcx, %rsi
    jne .Lcoverage_restore
    jmp .Lcoverage_fast_commit
.Lcoverage_fast_ready32:
    movl %ecx, %ecx
    jmp .Lcoverage_fast_commit

.Lcoverage_fast_ret:
    cmpw $0x23, 48(%rsp)
    je .Lcoverage_fast_ret32
    cmpw $0x33, 48(%rsp)
    jne .Lcoverage_restore
    movq 64(%rsp), %rsi
    movabsq $0x00007FFFFFFFFFF8, %rcx
    cmpq %rcx, %rsi
    ja .Lcoverage_restore
sogen_kvm_coverage_fast_ret64_load:
    movq (%rsi), %rcx
    movq %rcx, %rdx
    shlq $16, %rdx
    sarq $16, %rdx
    cmpq %rcx, %rdx
    jne .Lcoverage_fast_ret_restore
    addq $8, %rsi
    addq 16(%rdi), %rsi
    movq %rsi, 64(%rsp)
    movq %rdi, %rdx
    jmp .Lcoverage_fast_commit

.Lcoverage_fast_ret32:
    movl 64(%rsp), %esi
sogen_kvm_coverage_fast_ret32_load:
    movl (%rsi), %ecx
    addl $4, %esi
    addl 16(%rdi), %esi
    movq %rsi, 64(%rsp)
    jmp .Lcoverage_fast_commit

.Lcoverage_fast_ret_restore:
    movq %rdi, %rdx
sogen_kvm_coverage_restore_label:
    jmp .Lcoverage_restore

.Lcoverage_fast_commit:
    cmpb $3, 9(%rdi)
    jne .Lcoverage_fast_transition
    movq sogen_kvm_coverage_state_pointer(%rip), %rsi
    movq %rcx, 16(%rsi)
    xorq %rcx, %rcx
    call .Lcoverage_append_breakpoint
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    jc .Lcoverage_fast_source_dropped
    movb $2, 9(%rdi)
.Lcoverage_fast_source_dropped:
    movq 16(%rdx), %rcx
    movq $0, 16(%rdx)
.Lcoverage_fast_transition:
    movq %rcx, 40(%rsp)
    cmpq %rcx, 24(%rdi)
    je .Lcoverage_fast_same_target
    movw $0, 12(%rdi)
    movzwl 14(%rdi), %edx
    addl $1, %edx
    movw %dx, 14(%rdi)
    cmpl $256, %edx
    jae .Lcoverage_fast_new_target_saturate
    call .Lcoverage_append_breakpoint
    jc .Lcoverage_breakpoint_return
    movq 40(%rsp), %rcx
    movq %rcx, 24(%rdi)
    jmp .Lcoverage_fast_check_target_discovered
.Lcoverage_fast_new_target_saturate:
    movl $0, 12(%rdi)
    call .Lcoverage_append_breakpoint
    jc .Lcoverage_breakpoint_return
    movq 40(%rsp), %rcx
    movq %rcx, 24(%rdi)
    xorq %rcx, %rcx
    movq $0xFFFF, %rsi
    call .Lcoverage_append_common
    jc .Lcoverage_fast_check_target_discovered
    movzbl 8(%rdi), %ecx
    movb %cl, (%rax)
.Lcoverage_fast_check_target_discovered:
    movq 40(%rsp), %rcx
    cmpq sogen_kvm_coverage_range_start(%rip), %rcx
    jb .Lcoverage_breakpoint_return
    cmpq sogen_kvm_coverage_range_end(%rip), %rcx
    jae .Lcoverage_breakpoint_return
    movq %rcx, %rsi
    shrq $4, %rsi
    xorq %rcx, %rsi
    andl $1048575, %esi
    movq sogen_kvm_coverage_discovered_bitmap_pointer(%rip), %rdx
    btq %rsi, (%rdx)
    jc .Lcoverage_breakpoint_return
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    orq $1, 8(%rdx)
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rax
    jmp *sogen_kvm_coverage_debug_fallback(%rip)
.Lcoverage_fast_same_target:
    movzwl 12(%rdi), %ecx
    addl $1, %ecx
    movw %cx, 12(%rdi)
    movzwl 14(%rdi), %edx
    addl $1, %edx
    movw %dx, 14(%rdi)
    cmpl $32, %ecx
    jae .Lcoverage_fast_saturate
    cmpl $256, %edx
    jae .Lcoverage_fast_saturate
    jmp .Lcoverage_breakpoint_return
.Lcoverage_fast_saturate:
    movl $0, 12(%rdi)
    xorq %rcx, %rcx
    movq $0xFFFF, %rsi
    call .Lcoverage_append_common
    jc .Lcoverage_breakpoint_return
    movzbl 8(%rdi), %ecx
    movb %cl, (%rax)
    jmp .Lcoverage_breakpoint_return

.Lcoverage_restore:
    movzbl 8(%rdx), %ecx
    movb %cl, (%rax)
    movq %rax, 40(%rsp)
    cmpb $2, 9(%rdx)
    je .Lcoverage_transition
    cmpb $3, 9(%rdx)
    je .Lcoverage_block_transition
    cmpb $4, 9(%rdx)
    je .Lcoverage_one_shot_transition
    cmpb $5, 9(%rdx)
    je .Lcoverage_block_one_shot_transition
    movq %rdx, %rdi
    xorq %rcx, %rcx
    call .Lcoverage_append_breakpoint
    jc .Lcoverage_block_dropped
    movb $0, 9(%rdi)
.Lcoverage_block_dropped:
    jmp .Lcoverage_breakpoint_return

.Lcoverage_block_transition:
    movq %rdx, %rdi
    xorq %rcx, %rcx
    call .Lcoverage_append_breakpoint
    jc .Lcoverage_block_transition_dropped
    movb $2, 9(%rdi)
.Lcoverage_block_transition_dropped:
    jmp .Lcoverage_transition

.Lcoverage_block_one_shot_transition:
    movq %rdx, %rdi
    xorq %rcx, %rcx
    call .Lcoverage_append_breakpoint
    jc .Lcoverage_block_one_shot_dropped
    movb $4, 9(%rdi)
.Lcoverage_block_one_shot_dropped:

.Lcoverage_one_shot_transition:
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    movq %rax, %rcx
    btsq $63, %rcx
    movq %rcx, 16(%rdx)
    movq %rdi, 24(%rdx)
    orq $0x100, 56(%rsp)
    jmp .Lcoverage_breakpoint_return

.Lcoverage_transition:
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    movq %rax, 16(%rdx)
    movq %rdi, 24(%rdx)
    orq $0x100, 56(%rsp)
.Lcoverage_breakpoint_return:
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rax
    iretq

.Lbreakpoint_flush_fallback:
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    orq $1, 8(%rdx)
.Lbreakpoint_fallback:
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    movq %rax, 24(%rdx)
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rax
    jmp *sogen_kvm_coverage_breakpoint_fallback(%rip)

sogen_kvm_coverage_debug_handler:
    pushq %rax
    pushq %rcx
    pushq %rdx
    pushq %rsi
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    movq 16(%rdx), %rax
    testq %rax, %rax
    je .Ldebug_fallback
    btq $63, %rax
    jc .Lcoverage_debug_one_shot
    movq 24(%rdx), %rsi
    cmpq %rax, (%rsi)
    jne .Lcoverage_debug_rearm_append
    movq 32(%rsp), %rcx
    cmpq %rcx, 24(%rsi)
    je .Lcoverage_debug_same_target
    movw $0, 12(%rsi)
    movzwl 14(%rsi), %edx
    addl $1, %edx
    movw %dx, 14(%rsi)
    cmpl $256, %edx
    jae .Lcoverage_debug_new_target_saturate
    movb $0xCC, (%rax)
    call .Lcoverage_append
    jc .Lcoverage_debug_finish
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    movq 24(%rdx), %rsi
    movq 32(%rsp), %rcx
    movq %rcx, 24(%rsi)
    jmp .Lcoverage_debug_finish_check_target
.Lcoverage_debug_new_target_saturate:
    movw $0, 14(%rsi)
    call .Lcoverage_append
    jc .Lcoverage_debug_rearm_finish
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    movq 24(%rdx), %rsi
    movq 32(%rsp), %rcx
    movq %rcx, 24(%rsi)
    xorq %rcx, %rcx
    movq $0xFFFF, %rsi
    call .Lcoverage_append_common
    jnc .Lcoverage_debug_finish_check_target
.Lcoverage_debug_rearm_finish:
    movb $0xCC, (%rax)
    jmp .Lcoverage_debug_finish
.Lcoverage_debug_same_target:
    movzwl 12(%rsi), %ecx
    addl $1, %ecx
    movw %cx, 12(%rsi)
    movzwl 14(%rsi), %edx
    addl $1, %edx
    movw %dx, 14(%rsi)
    cmpl $32, %ecx
    jae .Lcoverage_debug_saturate
    cmpl $256, %edx
    jae .Lcoverage_debug_saturate
    movb $0xCC, (%rax)
    jmp .Lcoverage_debug_finish
.Lcoverage_debug_saturate:
    movl $0, 12(%rsi)
    xorq %rcx, %rcx
    movq $0xFFFF, %rsi
    call .Lcoverage_append_common
    jnc .Lcoverage_debug_finish
    movb $0xCC, (%rax)
    jmp .Lcoverage_debug_finish
.Lcoverage_debug_rearm_append:
    movb $0xCC, (%rax)
    jmp .Lcoverage_debug_append
.Lcoverage_debug_one_shot:
    btrq $63, %rax
.Lcoverage_debug_append:
    movq 32(%rsp), %rcx
    call .Lcoverage_append
    jc .Lcoverage_debug_finish
.Lcoverage_debug_finish_check_target:
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    movq $0, 16(%rdx)
    movq $0, 24(%rdx)
    andq $-257, 48(%rsp)
    movq 32(%rsp), %rcx
    cmpq sogen_kvm_coverage_range_start(%rip), %rcx
    jb .Lcoverage_debug_iret
    cmpq sogen_kvm_coverage_range_end(%rip), %rcx
    jae .Lcoverage_debug_iret
    movq %rcx, %rsi
    shrq $4, %rsi
    xorq %rcx, %rsi
    andl $1048575, %esi
    movq sogen_kvm_coverage_discovered_bitmap_pointer(%rip), %rdx
    btq %rsi, (%rdx)
    jc .Lcoverage_debug_iret
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    orq $1, 8(%rdx)
    jmp .Ldebug_fallback
.Lcoverage_debug_finish:
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    movq $0, 16(%rdx)
    movq $0, 24(%rdx)
    andq $-257, 48(%rsp)
.Lcoverage_debug_iret:
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rax
    iretq

.Ldebug_fallback:
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rax
    jmp *sogen_kvm_coverage_debug_fallback(%rip)

.Lcoverage_append_breakpoint:
    movzwq 56(%rsp), %rsi
    jmp .Lcoverage_append_common
.Lcoverage_append:
    movzwq 48(%rsp), %rsi
.Lcoverage_append_common:
    shlq $16, %rcx
    shrq $16, %rcx
    shlq $48, %rsi
    orq %rsi, %rcx
    movq sogen_kvm_coverage_state_pointer(%rip), %rdx
    movq (%rdx), %rsi
    cmpq $65534, %rsi
    jae .Lcoverage_overflow
    shlq $4, %rsi
    movq %rax, 32(%rdx,%rsi)
    movq %rcx, 40(%rdx,%rsi)
    addq $1, (%rdx)
    clc
    ret

.Lcoverage_overflow:
    orq $1, 8(%rdx)
    stc
    ret

.balign 8
sogen_kvm_coverage_state_pointer:
    .quad 0
sogen_kvm_coverage_table_pointer:
    .quad 0
sogen_kvm_coverage_discovered_bitmap_pointer:
    .quad 0
sogen_kvm_coverage_range_start:
    .quad 0
sogen_kvm_coverage_range_end:
    .quad 0
sogen_kvm_coverage_breakpoint_fallback:
    .quad 0
sogen_kvm_coverage_debug_fallback:
    .quad 0
sogen_kvm_coverage_handler_end:

.section .text.sogen_kvm_static_coverage_handler,"ax",@progbits
.balign 16
.global sogen_kvm_static_coverage_handler_start
.global sogen_kvm_static_coverage_breakpoint_handler
.global sogen_kvm_static_coverage_state_pointer
.global sogen_kvm_static_coverage_table_pointer
.global sogen_kvm_static_coverage_table_mask
.global sogen_kvm_static_coverage_breakpoint_fallback
.global sogen_kvm_static_coverage_handler_end
.hidden sogen_kvm_static_coverage_handler_start
.hidden sogen_kvm_static_coverage_breakpoint_handler
.hidden sogen_kvm_static_coverage_state_pointer
.hidden sogen_kvm_static_coverage_table_pointer
.hidden sogen_kvm_static_coverage_table_mask
.hidden sogen_kvm_static_coverage_breakpoint_fallback
.hidden sogen_kvm_static_coverage_handler_end

sogen_kvm_static_coverage_handler_start:
sogen_kvm_static_coverage_breakpoint_handler:
    pushq %rax
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    movq 40(%rsp), %rax
    subq $1, %rax
    movq %rax, %rcx
    shrq $4, %rcx
    xorq %rax, %rcx
    movq sogen_kvm_static_coverage_table_mask(%rip), %rdi
    andq %rdi, %rcx
    movq %rdi, %rsi
    addq $1, %rsi
.Lstatic_coverage_lookup:
    movq %rcx, %rdx
    shlq $4, %rdx
    addq sogen_kvm_static_coverage_table_pointer(%rip), %rdx
    cmpq %rax, (%rdx)
    je .Lstatic_coverage_found
    cmpq $0, (%rdx)
    je .Lstatic_coverage_fallback
    addq $1, %rcx
    andq %rdi, %rcx
    subq $1, %rsi
    jne .Lstatic_coverage_lookup
    jmp .Lstatic_coverage_fallback

.Lstatic_coverage_found:
    cmpb $0, 9(%rdx)
    je .Lstatic_coverage_fallback
    movq sogen_kvm_static_coverage_state_pointer(%rip), %rsi
    movq (%rsi), %rcx
    cmpq $131070, %rcx
    jae .Lstatic_coverage_overflow
    movq %rax, 16(%rsi,%rcx,8)
    addq $1, %rcx
    movq %rcx, (%rsi)
    movzbl 8(%rdx), %ecx
    movb %cl, (%rax)
    movq %rax, 40(%rsp)
    movb $0, 9(%rdx)
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rax
    iretq

.Lstatic_coverage_overflow:
    orq $1, 8(%rsi)
.Lstatic_coverage_fallback:
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rax
    jmp *sogen_kvm_static_coverage_breakpoint_fallback(%rip)

.balign 8
sogen_kvm_static_coverage_state_pointer:
    .quad 0
sogen_kvm_static_coverage_table_pointer:
    .quad 0
sogen_kvm_static_coverage_table_mask:
    .quad 0
sogen_kvm_static_coverage_breakpoint_fallback:
    .quad 0
sogen_kvm_static_coverage_handler_end:

.section .note.GNU-stack,"",@progbits
