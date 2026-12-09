use icicle_cpu::ExceptionCode;
use icicle_cpu::ValueSource;
use std::collections::HashSet;
use std::{cell::RefCell, collections::HashMap, rc::Rc};

use crate::registers;

// Icicle's own helpers report a highest standard CPUID leaf of 0. On x86-64 hosts the guest sees the host processor
// instead, with its feature words limited to what the x86 specification can run: a feature whose instructions lower to
// user ops without a helper (AES-NI, SHA, RDRAND, SSSE3, SSE4.x, XSAVE, AVX and others) is not advertised.
#[cfg(target_arch = "x86_64")]
mod host_cpuid {
    use icicle_cpu::ValueSource;

    pub const USEROPS: [&str; 17] = [
        "cpuid",
        "cpuid_basic_info",
        "cpuid_Version_info",
        "cpuid_cache_tlb_info",
        "cpuid_serial_info",
        "cpuid_Deterministic_Cache_Parameters_info",
        "cpuid_MONITOR_MWAIT_Features_info",
        "cpuid_Thermal_Power_Management_info",
        "cpuid_Extended_Feature_Enumeration_info",
        "cpuid_Direct_Cache_Access_info",
        "cpuid_Architectural_Performance_Monitoring_info",
        "cpuid_Extended_Topology_info",
        "cpuid_Processor_Extended_States_info",
        "cpuid_Quality_of_Service_info",
        "cpuid_brand_part1_info",
        "cpuid_brand_part2_info",
        "cpuid_brand_part3_info",
    ];

    const EXTENDED_FEATURES: u32 = 0x8000_0001;
    const EXTENDED_ADDRESS_SIZES: u32 = 0x8000_0008;
    const HYPERVISOR_LEAVES: u32 = 0x4000_0000;

    // Leaf 1 EDX: the x86-64 baseline, and bits that describe the processor without adding instructions. SSE and SSE2
    // stay although some of their instructions (SQRTPS, MAXPS, RCPPS, SQRTPD, PSADBW) are user ops without a helper,
    // because x86-64 code assumes both.
    const FPU: u32 = 1 << 0;
    const VME: u32 = 1 << 1;
    const DE: u32 = 1 << 2;
    const PSE: u32 = 1 << 3;
    const TSC: u32 = 1 << 4;
    const MSR: u32 = 1 << 5;
    const PAE: u32 = 1 << 6;
    const MCE: u32 = 1 << 7;
    const CX8: u32 = 1 << 8;
    const APIC: u32 = 1 << 9;
    const MTRR: u32 = 1 << 12;
    const PGE: u32 = 1 << 13;
    const MCA: u32 = 1 << 14;
    const CMOV: u32 = 1 << 15;
    const PAT: u32 = 1 << 16;
    const PSE36: u32 = 1 << 17;
    const MMX: u32 = 1 << 23;
    const FXSR: u32 = 1 << 24;
    const SSE: u32 = 1 << 25;
    const SSE2: u32 = 1 << 26;
    const HTT: u32 = 1 << 28;
    const LEAF1_EDX: u32 = FPU
        | VME
        | DE
        | PSE
        | TSC
        | MSR
        | PAE
        | MCE
        | CX8
        | APIC
        | MTRR
        | PGE
        | MCA
        | CMOV
        | PAT
        | PSE36
        | MMX
        | FXSR
        | SSE
        | SSE2
        | HTT;

    const PCLMULQDQ: u32 = 1 << 1;
    const CX16: u32 = 1 << 13;
    const POPCNT: u32 = 1 << 23;
    const LEAF1_ECX: u32 = PCLMULQDQ | CX16 | POPCNT;

    const BMI1: u32 = 1 << 3;
    const BMI2: u32 = 1 << 8;
    const ERMS: u32 = 1 << 9;
    const ADX: u32 = 1 << 19;
    const LEAF7_EBX: u32 = BMI1 | BMI2 | ERMS | ADX;

    const LAHF_SAHF: u32 = 1 << 0;
    const LZCNT: u32 = 1 << 5;
    const PREFETCHW: u32 = 1 << 8;
    const EXTENDED_ECX: u32 = LAHF_SAHF | LZCNT | PREFETCHW;

    const SYSCALL: u32 = 1 << 11;
    const NX: u32 = 1 << 20;
    const PAGE_1GB: u32 = 1 << 26;
    const RDTSCP: u32 = 1 << 27;
    const LONG_MODE: u32 = 1 << 29;
    const EXTENDED_EDX: u32 = SYSCALL | NX | PAGE_1GB | RDTSCP | LONG_MODE;

    // `dst` holds EAX, EBX, EDX, ECX in that order.
    pub fn guest_cpuid(cpu: &mut icicle_cpu::Cpu, dst: pcode::VarNode, args: [pcode::Value; 2]) {
        let leaf: u32 = cpu.read(args[0]);
        let subleaf: u32 = cpu.read(args[1]);
        let host = std::arch::x86_64::__cpuid_count(leaf, subleaf);
        let (mut eax, mut ebx, mut ecx, mut edx) = (host.eax, host.ebx, host.ecx, host.edx);

        match (leaf, subleaf) {
            (1, _) => {
                ecx &= LEAF1_ECX;
                edx &= LEAF1_EDX;
            }
            (7, 0) => {
                ebx &= LEAF7_EBX;
                ecx = 0;
                edx = 0;
            }
            (7, _) | (0xD, _) => (eax, ebx, ecx, edx) = (0, 0, 0, 0),
            (EXTENDED_FEATURES, _) => {
                ecx &= EXTENDED_ECX;
                edx &= EXTENDED_EDX;
            }
            // EBX lists AMD extensions (CLZERO, RDPRU and others) that the specification cannot run.
            (EXTENDED_ADDRESS_SIZES, _) => ebx = 0,
            // The host's hypervisor, if it runs under one, is not the guest's.
            _ if leaf & 0xF000_0000 == HYPERVISOR_LEAVES => (eax, ebx, ecx, edx) = (0, 0, 0, 0),
            _ => {}
        }

        cpu.write_var(dst.slice(0, 4), eax);
        cpu.write_var(dst.slice(4, 4), ebx);
        cpu.write_var(dst.slice(8, 4), edx);
        cpu.write_var(dst.slice(12, 4), ecx);
    }
}

// RDTSC and RDTSCP leave the run loop, so that their hooks can answer from the embedder's clock.
const TIMESTAMP_COUNTER_EXIT: u64 = 0x7DC;

fn timestamp_counter_exit(cpu: &mut icicle_cpu::Cpu, _: pcode::VarNode, _: [pcode::Value; 2]) {
    cpu.exception.code = ExceptionCode::Environment as u32;
    cpu.exception.value = TIMESTAMP_COUNTER_EXIT;
}

struct TimestampCounterInstruction {
    length: u64,
    rdtscp: bool,
}

fn decode_timestamp_counter(code: &[u8]) -> Option<TimestampCounterInstruction> {
    let prefixes = code
        .iter()
        .take_while(|&&byte| {
            matches!(
                byte,
                0x26 | 0x2E | 0x36 | 0x3E | 0x64 | 0x65 | 0x66 | 0x67 | 0xF0 | 0xF2 | 0xF3
            ) || (0x40..=0x4F).contains(&byte)
        })
        .count();

    let (opcode_length, rdtscp) = match &code[prefixes..] {
        [0x0F, 0x31, ..] => (2, false),
        [0x0F, 0x01, 0xF9, ..] => (3, true),
        _ => return None,
    };

    return Some(TimestampCounterInstruction {
        length: prefixes as u64 + opcode_length,
        rdtscp,
    });
}

fn create_x64_vm() -> icicle_vm::Vm {
    let mut cpu_config = icicle_vm::cpu::Config::from_target_triple("x86_64-none");
    cpu_config.enable_jit = false;
    cpu_config.enable_jit_mem = true;
    cpu_config.enable_shadow_stack = false;
    cpu_config.enable_recompilation = true;
    cpu_config.track_uninitialized = false;
    cpu_config.optimize_instructions = true;
    cpu_config.optimize_block = false;

    let mut vm = icicle_vm::build(&cpu_config).unwrap();

    if let Some(id) = vm.cpu.arch.sleigh.get_userop("x87_restored_tag_word") {
        vm.cpu.set_helper(id, x87_restored_tag_word);
    }

    if let Some(id) = vm.cpu.arch.sleigh.get_userop("rdtsc") {
        vm.cpu.set_helper(id, timestamp_counter_exit);
    }

    #[cfg(target_arch = "x86_64")]
    for name in host_cpuid::USEROPS {
        if let Some(id) = vm.cpu.arch.sleigh.get_userop(name) {
            vm.cpu.set_helper(id, host_cpuid::guest_cpuid);
        }
    }

    vm
}

const FOREIGN_READ: u8 = 1 << 0;
const FOREIGN_WRITE: u8 = 1 << 1;
const FOREIGN_EXEC: u8 = 1 << 2;

// The x87 tag word (x87_tag_word.hpp). FSAVE's full form gives each physical register two bits; FXSAVE's abridged form,
// the one every backend gives, gives it one bit, set while the register holds a value.
const X87_REGISTER_COUNT: u16 = 8;
const X87_FULL_TAG_BITS: u16 = 2;
const X87_FULL_TAG_VALID: u16 = 0b00;
const X87_FULL_TAG_ZERO: u16 = 0b01;
const X87_FULL_TAG_SPECIAL: u16 = 0b10;
const X87_FULL_TAG_EMPTY: u16 = 0b11;

// FSW.TOP, the physical register that holds ST(0).
const X87_STATUS_TOP_SHIFT: u16 = 11;

// An 80-bit register: a 64-bit significand whose top bit is the integer (J) bit, then the sign and a 15-bit exponent.
const X87_INTEGER_BIT: u64 = 1 << 63;
const X87_EXPONENT_MASK: u16 = 0x7FFF;

const X87_STACK: [registers::X86Register; 8] = [
    registers::X86Register::St0,
    registers::X86Register::St1,
    registers::X86Register::St2,
    registers::X86Register::St3,
    registers::X86Register::St4,
    registers::X86Register::St5,
    registers::X86Register::St6,
    registers::X86Register::St7,
];

// FXSAVE keeps a 1 for a valid, zero or special tag and a 0 for an empty one.
fn x87_abridged_tag(full: u16) -> u16 {
    let mut abridged = 0;
    for i in 0..X87_REGISTER_COUNT {
        if (full >> (i * X87_FULL_TAG_BITS)) & X87_FULL_TAG_EMPTY != X87_FULL_TAG_EMPTY {
            abridged |= 1 << i;
        }
    }

    return abridged;
}

// The full tag of a register in use, from its value, as the SDM's table for recreating FSAVE's format gives it.
fn x87_full_tag_of(value: &[u8; 10]) -> u16 {
    let significand = u64::from_ne_bytes(value[..8].try_into().unwrap());
    let exponent = u16::from_ne_bytes(value[8..].try_into().unwrap()) & X87_EXPONENT_MASK;
    if exponent == 0 && significand == 0 {
        return X87_FULL_TAG_ZERO;
    }

    if exponent == 0 || exponent == X87_EXPONENT_MASK || significand & X87_INTEGER_BIT == 0 {
        return X87_FULL_TAG_SPECIAL;
    }

    return X87_FULL_TAG_VALID;
}

// FSAVE's form of an abridged tag word, from the registers. The abridged form is in physical register order, so
// physical register i is classified from ST((i - TOP) mod 8).
fn x87_full_tag_from_registers(
    cpu: &mut icicle_cpu::Cpu,
    status: pcode::VarNode,
    stack: &[pcode::VarNode; 8],
    abridged: u16,
) -> u16 {
    let top = (cpu.read_reg(status) as u16 >> X87_STATUS_TOP_SHIFT) % X87_REGISTER_COUNT;

    let mut full = 0;
    for i in 0..X87_REGISTER_COUNT {
        let mut tag = X87_FULL_TAG_EMPTY;
        if abridged & (1 << i) != 0 {
            let stack_index = (i + X87_REGISTER_COUNT - top) % X87_REGISTER_COUNT;
            let value: [u8; 32] = cpu
                .read_dynamic(pcode::Value::Var(stack[usize::from(stack_index)]))
                .zxt();
            tag = x87_full_tag_of(value[..10].try_into().unwrap());
        }

        full |= tag << (i * X87_FULL_TAG_BITS);
    }

    return full;
}

fn x87_restored_tag_word(cpu: &mut icicle_cpu::Cpu, dst: pcode::VarNode, args: [pcode::Value; 2]) {
    let abridged: u8 = cpu.read(args[0]);
    let node = |name: &str| cpu.arch.sleigh.get_reg(name).unwrap().get_raw_var();
    let status = node("FPUStatusWord");
    let stack = ["ST0", "ST1", "ST2", "ST3", "ST4", "ST5", "ST6", "ST7"].map(node);
    let full = x87_full_tag_from_registers(cpu, status, &stack, u16::from(abridged));
    cpu.write_var(dst, full);
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct IcicleStopInfo {
    pub kind: u32,
    pub code: u32,
    pub value: u64,
}

impl IcicleStopInfo {
    const NONE: u32 = 0;
    const INSTRUCTION_LIMIT: u32 = 1;
    const UNHANDLED_EXCEPTION: u32 = 2;
    const OTHER: u32 = 3;

    fn none() -> Self {
        Self {
            kind: Self::NONE,
            code: 0,
            value: 0,
        }
    }

    fn instruction_limit() -> Self {
        Self {
            kind: Self::INSTRUCTION_LIMIT,
            code: 0,
            value: 0,
        }
    }

    fn unhandled_exception(code: ExceptionCode, value: u64) -> Self {
        Self {
            kind: Self::UNHANDLED_EXCEPTION,
            code: code as u32,
            value,
        }
    }

    fn other() -> Self {
        Self {
            kind: Self::OTHER,
            code: 0,
            value: 0,
        }
    }
}

fn map_permissions(foreign_permissions: u8) -> u8 {
    let mut permissions: u8 = 0;

    if (foreign_permissions & FOREIGN_READ) != 0 {
        permissions |= icicle_vm::cpu::mem::perm::READ;
    }

    if (foreign_permissions & FOREIGN_WRITE) != 0 {
        permissions |= icicle_vm::cpu::mem::perm::WRITE;
    }

    if (foreign_permissions & FOREIGN_EXEC) != 0 {
        permissions |= icicle_vm::cpu::mem::perm::EXEC;
    }

    return permissions;
}

#[repr(u8)]
#[allow(dead_code)]
#[derive(PartialEq)]
enum HookType {
    Syscall = 1,
    Read,
    Write,
    ExecuteGeneric,
    ExecuteSpecific,
    ExecuteRange,
    Violation,
    Interrupt,
    Block,
    Rdtsc,
    Rdtscp,
    Unknown,
}

fn u8_to_hook_type_unsafe(value: u8) -> HookType {
    unsafe { std::mem::transmute(value) }
}

fn split_hook_id(id: u32) -> (u32, HookType) {
    let hook_id = id & 0xFFFFFF;
    let hook_type = u8_to_hook_type_unsafe((id >> 24) as u8);

    return (hook_id, hook_type);
}

fn qualify_hook_id(hook_id: u32, hook_type: HookType) -> u32 {
    let hook_type: u32 = (hook_type as u8).into();
    let hook_type_mask: u32 = hook_type << 24;
    return (hook_id | hook_type_mask).into();
}

fn is_within_start_and_length(value: u64, start: u64, length: u64) -> bool {
    return value >= start && value < start.wrapping_add(length);
}

pub struct HookContainer<Func: ?Sized> {
    hook_id: u32,
    is_iterating: bool,
    hooks: HashMap<u32, Box<Func>>,
    hooks_to_add: HashMap<u32, Box<Func>>,
    hooks_to_remove: HashSet<u32>,
}

impl<Func: ?Sized> HookContainer<Func> {
    pub fn new() -> Self {
        Self {
            hook_id: 0,
            is_iterating: false,
            hooks: HashMap::new(),
            hooks_to_add: HashMap::new(),
            hooks_to_remove: HashSet::new(),
        }
    }

    pub fn add_hook(&mut self, callback: Box<Func>) -> u32 {
        self.hook_id += 1;
        let id = self.hook_id;
        self.insert_hook(id, callback);
        return id;
    }

    pub fn insert_hook(&mut self, id: u32, callback: Box<Func>) {
        if self.is_iterating {
            self.hooks_to_add.insert(id, callback);
        } else {
            self.hooks.insert(id, callback);
        }
    }

    pub fn for_each_hook<F>(&mut self, mut callback: F)
    where
        F: FnMut(&Func),
    {
        let was_iterating = self.do_pre_access_work();

        for (_, func) in &self.hooks {
            callback(func.as_ref());
        }

        self.do_post_access_work(was_iterating);
    }

    pub fn access_hook<F>(&mut self, id: u32, mut callback: F)
    where
        F: FnMut(&Func),
    {
        let was_iterating = self.do_pre_access_work();

        let hook = self.hooks.get(&id);
        if hook.is_some() {
            callback(hook.unwrap().as_ref());
        }

        self.do_post_access_work(was_iterating);
    }

    pub fn is_empty(&self) -> bool {
        return self.hooks.is_empty();
    }

    pub fn remove_hook(&mut self, id: u32) {
        if self.is_iterating {
            self.hooks_to_remove.insert(id);
        } else {
            self.hooks.remove(&id);
        }
    }

    fn do_pre_access_work(&mut self) -> bool {
        let was_iterating = self.is_iterating;
        self.is_iterating = true;
        return was_iterating;
    }

    fn do_post_access_work(&mut self, was_iterating: bool) {
        self.is_iterating = was_iterating;
        if self.is_iterating {
            return;
        }

        let to_remove = std::mem::take(&mut self.hooks_to_remove);
        for id in &to_remove {
            self.hooks.remove(&id);
        }

        let to_add = std::mem::take(&mut self.hooks_to_add);
        for (id, func) in to_add {
            self.hooks.insert(id, func);
        }
    }
}

struct InstructionHookInjector {
    inst_hook: pcode::HookId,
    block_hook: pcode::HookId,
}

fn count_instructions(block: &icicle_cpu::lifter::Block) -> u64 {
    return block.pcode.instructions.iter().fold(0u64, |count, &stmt| {
        if let pcode::Op::InstructionMarker = stmt.op {
            return count + 1;
        }

        return count;
    });
}

impl icicle_vm::CodeInjector for InstructionHookInjector {
    fn inject(
        &mut self,
        _cpu: &mut icicle_vm::cpu::Cpu,
        group: &icicle_vm::cpu::BlockGroup,
        code: &mut icicle_vm::BlockTable,
    ) {
        for id in group.range() {
            let block = &mut code.blocks[id];

            let mut tmp_block = pcode::Block::new();
            tmp_block.next_tmp = block.pcode.next_tmp;

            let mut is_first_inst = true;
            let inst_count = count_instructions(&block);

            for stmt in block.pcode.instructions.drain(..) {
                tmp_block.push(stmt);
                if let pcode::Op::InstructionMarker = stmt.op {
                    if is_first_inst {
                        is_first_inst = false;
                        tmp_block.push((pcode::Op::Arg(0), pcode::Inputs::one(inst_count)));
                        tmp_block.push(pcode::Op::Hook(self.block_hook));
                    }

                    tmp_block.push(pcode::Op::Hook(self.inst_hook));
                    code.modified.insert(id);
                }
            }

            std::mem::swap(&mut tmp_block.instructions, &mut block.pcode.instructions);
        }
    }
}

type ExecutionHookChange = Box<dyn FnOnce(&mut ExecutionHooks)>;

struct ExecutionHooks {
    stop: Rc<RefCell<bool>>,
    generic_hooks: HookContainer<dyn Fn(u64)>,
    ranged_hooks: HookContainer<dyn Fn(u64)>,
    specific_hooks: HookContainer<dyn Fn(u64)>,
    block_hooks: HookContainer<dyn Fn(u64, u64)>,
    address_mapping: HashMap<u64, Vec<u32>>,
    one_time_callbacks: Vec<Box<dyn Fn()>>,
    pending_changes: Rc<RefCell<Vec<ExecutionHookChange>>>,
}

impl ExecutionHooks {
    pub fn new(
        stop_value: Rc<RefCell<bool>>,
        pending_changes: Rc<RefCell<Vec<ExecutionHookChange>>>,
    ) -> Self {
        Self {
            stop: stop_value,
            generic_hooks: HookContainer::new(),
            ranged_hooks: HookContainer::new(),
            specific_hooks: HookContainer::new(),
            block_hooks: HookContainer::new(),
            address_mapping: HashMap::new(),
            one_time_callbacks: Vec::new(),
            pending_changes,
        }
    }

    fn apply_pending_changes(&mut self) {
        let changes = std::mem::take(&mut *self.pending_changes.borrow_mut());
        for change in changes {
            change(self);
        }
    }

    fn run_hooks(&mut self, address: u64) {
        if !self.one_time_callbacks.is_empty() {
            let callbacks = std::mem::take(&mut self.one_time_callbacks);
            for cb in callbacks {
                cb.as_ref()();
            }
        }

        self.generic_hooks.for_each_hook(|func| {
            func(address);
        });

        self.ranged_hooks.for_each_hook(|func| {
            func(address);
        });

        let mapping = self.address_mapping.get(&address);
        if mapping.is_none() {
            return;
        }

        for id in mapping.unwrap() {
            self.specific_hooks.access_hook(*id, |func| {
                func(address);
            });
        }
    }

    pub fn on_block(&mut self, address: u64, instructions: u64) {
        self.apply_pending_changes();
        self.block_hooks.for_each_hook(|func| {
            func(address, instructions);
        });
    }

    pub fn execute(&mut self, cpu: &mut icicle_cpu::Cpu, address: u64) {
        self.apply_pending_changes();
        self.run_hooks(address);

        if *self.stop.borrow() {
            cpu.exception.code = ExceptionCode::InstructionLimit as u32;
            cpu.exception.value = address;
        }
    }

    pub fn add_block_hook(&mut self, id: u32, callback: Box<dyn Fn(u64, u64)>) {
        self.block_hooks.insert_hook(id, callback);
    }

    pub fn remove_block_hook(&mut self, id: u32) {
        self.block_hooks.remove_hook(id);
    }

    pub fn add_generic_hook(&mut self, id: u32, callback: Box<dyn Fn(u64)>) {
        self.generic_hooks.insert_hook(id, callback);
    }

    pub fn add_range_hook(&mut self, id: u32, start: u64, size: u64, callback: Box<dyn Fn(u64)>) {
        self.ranged_hooks.insert_hook(
            id,
            Box::new(move |address: u64| {
                if size != 0 && is_within_start_and_length(address, start, size) {
                    callback(address);
                }
            }),
        );
    }

    pub fn add_specific_hook(&mut self, id: u32, address: u64, callback: Box<dyn Fn(u64)>) {
        self.specific_hooks.insert_hook(id, callback);
        self.address_mapping
            .entry(address)
            .or_insert_with(Vec::new)
            .push(id);
    }

    pub fn schedule(&mut self, callback: Box<dyn Fn()>) {
        self.one_time_callbacks.push(callback);
    }

    pub fn remove_generic_hook(&mut self, id: u32) {
        self.generic_hooks.remove_hook(id);
    }

    pub fn remove_range_hook(&mut self, id: u32) {
        self.ranged_hooks.remove_hook(id);
    }

    pub fn remove_specific_hook(&mut self, id: u32) {
        self.address_mapping.retain(|_, vec| {
            vec.retain(|&x| x != id);
            !vec.is_empty()
        });

        self.specific_hooks.remove_hook(id);
    }
}

pub struct IcicleEmulator {
    executing_thread: std::thread::ThreadId,
    vm: icicle_vm::Vm,
    last_stop: IcicleStopInfo,
    reg: registers::X86RegisterNodes,
    syscall_hooks: HookContainer<dyn Fn()>,
    rdtsc_hooks: HookContainer<dyn Fn() -> bool>,
    rdtscp_hooks: HookContainer<dyn Fn() -> bool>,
    interrupt_hooks: HookContainer<dyn Fn(i32)>,
    violation_hooks: HookContainer<dyn Fn(u64, u8, bool) -> bool>,
    execution_hooks: Rc<RefCell<ExecutionHooks>>,
    execution_hook_changes: Rc<RefCell<Vec<ExecutionHookChange>>>,
    next_execution_hook_id: u32,
    stop: Rc<RefCell<bool>>,
    snapshots: Vec<Box<icicle_vm::Snapshot>>,
}

struct MemoryHook {
    callback: Box<dyn Fn(u64, &[u8])>,
}

impl icicle_cpu::mem::WriteHook for MemoryHook {
    fn write(&mut self, _mem: &mut icicle_cpu::Mmu, addr: u64, value: &[u8]) {
        (self.callback)(addr, value);
    }
}

impl icicle_cpu::mem::ReadAfterHook for MemoryHook {
    fn read(&mut self, _mem: &mut icicle_cpu::Mmu, addr: u64, value: &[u8]) {
        (self.callback)(addr, value);
    }
}

pub struct MmioHandler {
    read_handler: Box<dyn Fn(u64, &mut [u8])>,
    write_handler: Box<dyn Fn(u64, &[u8])>,
}

impl MmioHandler {
    pub fn new(
        read_function: Box<dyn Fn(u64, &mut [u8])>,
        write_function: Box<dyn Fn(u64, &[u8])>,
    ) -> Self {
        Self {
            read_handler: read_function,
            write_handler: write_function,
        }
    }
}

impl icicle_cpu::mem::IoMemory for MmioHandler {
    fn read(&mut self, addr: u64, buf: &mut [u8]) -> icicle_cpu::mem::MemResult<()> {
        (self.read_handler)(addr, buf);
        return Ok(());
    }

    fn write(&mut self, addr: u64, value: &[u8]) -> icicle_cpu::mem::MemResult<()> {
        (self.write_handler)(addr, value);
        return Ok(());
    }
}

impl IcicleEmulator {
    pub fn new() -> Self {
        let mut virtual_machine = create_x64_vm();
        let capacity_400mb = 50_000;

        let mut capacity = 8 * 2 * capacity_400mb; // ~8gb
        if cfg!(target_pointer_width = "32") {
            capacity = 2 * capacity_400mb; // ~1gb
        }

        virtual_machine.cpu.mem.set_capacity(capacity);

        let stop_value = Rc::new(RefCell::new(false));
        let execution_hook_changes = Rc::new(RefCell::new(Vec::new()));
        let exec_hooks = Rc::new(RefCell::new(ExecutionHooks::new(
            stop_value.clone(),
            execution_hook_changes.clone(),
        )));

        let inst_exec_hooks = Rc::clone(&exec_hooks);

        let inst_hook = icicle_cpu::InstHook::new(move |cpu: &mut icicle_cpu::Cpu, addr: u64| {
            inst_exec_hooks.borrow_mut().execute(cpu, addr);
        });

        let block_exec_hooks = Rc::clone(&exec_hooks);

        let block_hook = icicle_cpu::InstHook::new(move |cpu: &mut icicle_cpu::Cpu, addr: u64| {
            let instructions = cpu.args[0] as u64;
            block_exec_hooks.borrow_mut().on_block(addr, instructions);
        });

        let inst_hook_id = virtual_machine.cpu.add_hook(inst_hook);
        let block_hook_id = virtual_machine.cpu.add_hook(block_hook);
        virtual_machine.add_injector(InstructionHookInjector {
            inst_hook: inst_hook_id,
            block_hook: block_hook_id,
        });

        Self {
            stop: stop_value,
            executing_thread: std::thread::current().id(),
            last_stop: IcicleStopInfo::none(),
            reg: registers::X86RegisterNodes::new(&virtual_machine.cpu.arch),
            vm: virtual_machine,
            syscall_hooks: HookContainer::new(),
            rdtsc_hooks: HookContainer::new(),
            rdtscp_hooks: HookContainer::new(),
            interrupt_hooks: HookContainer::new(),
            violation_hooks: HookContainer::new(),
            execution_hooks: exec_hooks,
            execution_hook_changes,
            next_execution_hook_id: 0,
            snapshots: Vec::new(),
        }
    }

    fn get_mem(&mut self) -> &mut icicle_vm::cpu::Mmu {
        return &mut self.vm.cpu.mem;
    }

    pub fn start(&mut self, count: u64) {
        self.executing_thread = std::thread::current().id();
        self.last_stop = IcicleStopInfo::none();

        self.vm.icount_limit = match count {
            0 => u64::MAX,
            _ => self.vm.cpu.icount.saturating_add(count),
        };

        loop {
            self.vm.cpu.block_id = u64::MAX;
            self.vm.cpu.block_offset = 0;
            self.vm.cpu.pending_exception = None;
            self.vm.cpu.exception.clear();
            *self.stop.borrow_mut() = false;

            let reason = self.vm.run();

            match reason {
                icicle_vm::VmExit::InstructionLimit => {
                    self.last_stop = IcicleStopInfo::instruction_limit();
                    break;
                }
                icicle_vm::VmExit::UnhandledException((code, value)) => {
                    let continue_execution = self.handle_exception(code, value);
                    if !continue_execution {
                        self.last_stop = IcicleStopInfo::unhandled_exception(code, value);
                        break;
                    }
                }
                _ => {
                    self.last_stop = IcicleStopInfo::other();
                    break;
                }
            };
        }
    }

    pub fn last_stop_info(&self) -> IcicleStopInfo {
        return self.last_stop;
    }

    fn handle_interrupt(&mut self, code: i32) -> bool {
        // Resuming without a hook would run the faulting instruction again forever.
        if self.interrupt_hooks.is_empty() {
            return false;
        }

        self.interrupt_hooks.for_each_hook(|func| {
            func(code);
        });

        return true;
    }

    fn handle_exception(&mut self, code: ExceptionCode, value: u64) -> bool {
        let continue_execution = match code {
            ExceptionCode::Syscall => self.handle_syscall(value),
            ExceptionCode::Environment if value == TIMESTAMP_COUNTER_EXIT => {
                self.handle_timestamp_counter()
            }
            ExceptionCode::ReadPerm => self.handle_violation(value, FOREIGN_READ, false),
            ExceptionCode::WritePerm => self.handle_violation(value, FOREIGN_WRITE, false),
            ExceptionCode::ReadUnmapped => self.handle_violation(value, FOREIGN_READ, true),
            ExceptionCode::WriteUnmapped => self.handle_violation(value, FOREIGN_WRITE, true),
            ExceptionCode::ExecViolation => self.handle_violation(value, FOREIGN_EXEC, false),
            ExceptionCode::SelfModifyingCode => self.handle_self_modifying_code(),
            ExceptionCode::SoftwareBreakpoint => self.handle_interrupt(3),
            ExceptionCode::InvalidInstruction => self.handle_interrupt(6),
            // The specification decodes these instructions but cannot run them, so the guest gets the #UD a
            // processor without the extension raises, instead of the emulator stopping.
            ExceptionCode::UnimplementedOp => self.handle_interrupt(6),
            ExceptionCode::DivisionException => self.handle_interrupt(0),
            _ => false,
        };

        return continue_execution;
    }

    fn handle_self_modifying_code(&mut self) -> bool {
        self.vm.code.flush_code();
        self.vm.cpu.block_id = u64::MAX;
        return true;
    }

    fn handle_violation(&mut self, address: u64, permission: u8, unmapped: bool) -> bool {
        if self.violation_hooks.is_empty() {
            return false;
        }

        let mut continue_execution = true;

        self.violation_hooks.for_each_hook(|func| {
            continue_execution &= func(address, permission, unmapped);
        });

        return continue_execution;
    }

    fn handle_syscall(&mut self, value: u64) -> bool {
        if value != 0 {
            return self.handle_interrupt(value as i32);
        }

        self.syscall_hooks.for_each_hook(|func| {
            func();
        });

        self.vm.cpu.write_pc(self.vm.cpu.read_pc() + 2);
        return true;
    }

    // A hook that returns true has written the counter; otherwise the instruction reads 0, as Icicle's own RDTSC
    // helper does, and RDTSCP also clears RCX.
    fn handle_timestamp_counter(&mut self) -> bool {
        let pc = self.vm.cpu.read_pc();
        let mut code = [0u8; 15];
        self.read_memory(pc, &mut code);
        let Some(instruction) = decode_timestamp_counter(&code) else {
            return false;
        };

        let hooks = if instruction.rdtscp {
            &mut self.rdtscp_hooks
        } else {
            &mut self.rdtsc_hooks
        };

        let mut handled = false;
        hooks.for_each_hook(|func| {
            handled |= func();
        });

        if !handled {
            let zero = 0u64.to_ne_bytes();
            self.write_register(registers::X86Register::Rax, &zero);
            self.write_register(registers::X86Register::Rdx, &zero);
            if instruction.rdtscp {
                self.write_register(registers::X86Register::Rcx, &zero);
            }
        }

        self.vm.cpu.write_pc(pc + instruction.length);
        return true;
    }

    pub fn stop(&mut self) {
        self.vm.icount_limit = 0;

        if self.executing_thread == std::thread::current().id() {
            *self.stop.borrow_mut() = true;
        }
    }

    // Hooks run while the execution hooks are borrowed, so a change a hook makes to them waits for the next
    // instruction. Changes are applied in order, so a later direct change cannot overtake a queued one.
    fn change_execution_hooks(&mut self, change: impl FnOnce(&mut ExecutionHooks) + 'static) {
        match self.execution_hooks.try_borrow_mut() {
            Ok(mut hooks) => {
                hooks.apply_pending_changes();
                change(&mut hooks);
            }
            Err(_) => self
                .execution_hook_changes
                .borrow_mut()
                .push(Box::new(change)),
        }
    }

    fn allocate_execution_hook_id(&mut self) -> u32 {
        self.next_execution_hook_id += 1;
        return self.next_execution_hook_id;
    }

    pub fn add_block_hook(&mut self, callback: Box<dyn Fn(u64, u64)>) -> u32 {
        let hook_id = self.allocate_execution_hook_id();
        self.change_execution_hooks(move |hooks| hooks.add_block_hook(hook_id, callback));
        return qualify_hook_id(hook_id, HookType::Block);
    }

    pub fn add_violation_hook(&mut self, callback: Box<dyn Fn(u64, u8, bool) -> bool>) -> u32 {
        let hook_id = self.violation_hooks.add_hook(callback);
        return qualify_hook_id(hook_id, HookType::Violation);
    }

    pub fn add_execution_hook(&mut self, address: u64, callback: Box<dyn Fn(u64)>) -> u32 {
        let hook_id = self.allocate_execution_hook_id();
        self.change_execution_hooks(move |hooks| {
            hooks.add_specific_hook(hook_id, address, callback)
        });
        return qualify_hook_id(hook_id, HookType::ExecuteSpecific);
    }

    pub fn add_generic_execution_hook(&mut self, callback: Box<dyn Fn(u64)>) -> u32 {
        let hook_id = self.allocate_execution_hook_id();
        self.change_execution_hooks(move |hooks| hooks.add_generic_hook(hook_id, callback));
        return qualify_hook_id(hook_id, HookType::ExecuteGeneric);
    }

    pub fn add_ranged_execution_hook(
        &mut self,
        start: u64,
        size: u64,
        callback: Box<dyn Fn(u64)>,
    ) -> u32 {
        let hook_id = self.allocate_execution_hook_id();
        self.change_execution_hooks(move |hooks| {
            hooks.add_range_hook(hook_id, start, size, callback)
        });
        return qualify_hook_id(hook_id, HookType::ExecuteRange);
    }

    pub fn add_syscall_hook(&mut self, callback: Box<dyn Fn()>) -> u32 {
        let hook_id = self.syscall_hooks.add_hook(callback);
        return qualify_hook_id(hook_id, HookType::Syscall);
    }

    pub fn add_timestamp_counter_hook(
        &mut self,
        rdtscp: bool,
        callback: Box<dyn Fn() -> bool>,
    ) -> u32 {
        if rdtscp {
            let hook_id = self.rdtscp_hooks.add_hook(callback);
            return qualify_hook_id(hook_id, HookType::Rdtscp);
        }

        let hook_id = self.rdtsc_hooks.add_hook(callback);
        return qualify_hook_id(hook_id, HookType::Rdtsc);
    }

    pub fn add_interrupt_hook(&mut self, callback: Box<dyn Fn(i32)>) -> u32 {
        let hook_id = self.interrupt_hooks.add_hook(callback);
        return qualify_hook_id(hook_id, HookType::Interrupt);
    }

    pub fn add_read_hook(
        &mut self,
        start: u64,
        end: u64,
        callback: Box<dyn Fn(u64, &[u8])>,
    ) -> u32 {
        let id = self
            .get_mem()
            .add_read_after_hook(start, end, Box::new(MemoryHook { callback }));
        if id.is_none() {
            return 0;
        }

        return qualify_hook_id(id.unwrap(), HookType::Read);
    }

    pub fn add_write_hook(
        &mut self,
        start: u64,
        end: u64,
        callback: Box<dyn Fn(u64, &[u8])>,
    ) -> u32 {
        let id = self
            .get_mem()
            .add_write_hook(start, end, Box::new(MemoryHook { callback }));
        if id.is_none() {
            return 0;
        }

        return qualify_hook_id(id.unwrap(), HookType::Write);
    }

    pub fn remove_hook(&mut self, id: u32) {
        let (hook_id, hook_type) = split_hook_id(id);

        match hook_type {
            HookType::Syscall => self.syscall_hooks.remove_hook(hook_id),
            HookType::Rdtsc => self.rdtsc_hooks.remove_hook(hook_id),
            HookType::Rdtscp => self.rdtscp_hooks.remove_hook(hook_id),
            HookType::Violation => self.violation_hooks.remove_hook(hook_id),
            HookType::Interrupt => self.interrupt_hooks.remove_hook(hook_id),
            HookType::ExecuteGeneric => {
                self.change_execution_hooks(move |hooks| hooks.remove_generic_hook(hook_id))
            }
            HookType::ExecuteSpecific => {
                self.change_execution_hooks(move |hooks| hooks.remove_specific_hook(hook_id))
            }
            HookType::ExecuteRange => {
                self.change_execution_hooks(move |hooks| hooks.remove_range_hook(hook_id))
            }
            HookType::Block => {
                self.change_execution_hooks(move |hooks| hooks.remove_block_hook(hook_id))
            }
            HookType::Read => {
                self.get_mem().remove_read_after_hook(hook_id);
                ()
            }
            HookType::Write => {
                self.get_mem().remove_write_hook(hook_id);
                ()
            }
            _ => {}
        }
    }

    pub fn run_on_next_instruction(&mut self, callback: Box<dyn Fn()>) {
        self.change_execution_hooks(move |hooks| hooks.schedule(callback));
    }

    pub fn map_memory(&mut self, address: u64, length: u64, permissions: u8) -> bool {
        const MAPPING_PERMISSIONS: u8 = icicle_vm::cpu::mem::perm::MAP
            | icicle_vm::cpu::mem::perm::INIT
            | icicle_vm::cpu::mem::perm::IN_CODE_CACHE;

        let native_permissions = map_permissions(permissions);

        let mapping = icicle_vm::cpu::mem::Mapping {
            perm: native_permissions | MAPPING_PERMISSIONS,
            value: 0x0,
        };

        let mapped = self.get_mem().map_memory_len(address, length, mapping);

        // Translations that ran into this range while it was unmapped cached the failure (a block straddling into
        // a page that is now mapped keeps faulting otherwise), so newly executable memory invalidates the code cache.
        if mapped && (native_permissions & icicle_vm::cpu::mem::perm::EXEC) != 0 {
            self.vm.code.flush_code();
        }
        return mapped;
    }

    pub fn map_mmio(
        &mut self,
        address: u64,
        length: u64,
        read_function: Box<dyn Fn(u64, &mut [u8])>,
        write_function: Box<dyn Fn(u64, &[u8])>,
    ) -> bool {
        let mem = self.get_mem();

        let handler = MmioHandler::new(read_function, write_function);
        let handler_id = mem.register_io_handler(handler);

        return self.get_mem().map_memory_len(address, length, handler_id);
    }

    pub fn unmap_memory(&mut self, address: u64, length: u64) -> bool {
        return self.get_mem().unmap_memory_len(address, length);
    }

    pub fn protect_memory(&mut self, address: u64, length: u64, permissions: u8) -> bool {
        let native_permissions = map_permissions(permissions);
        let res = self
            .get_mem()
            .update_perm(address, length, native_permissions);
        if res.is_ok() && (native_permissions & icicle_vm::cpu::mem::perm::EXEC) != 0 {
            self.vm.code.flush_code();
        }
        return res.is_ok();
    }

    pub fn write_memory(&mut self, address: u64, data: &[u8]) -> bool {
        let res = self
            .get_mem()
            .write_bytes(address, data, icicle_vm::cpu::mem::perm::NONE);
        return res.is_ok();
    }

    pub fn read_memory(&mut self, address: u64, data: &mut [u8]) -> bool {
        let res = self
            .get_mem()
            .read_bytes(address, data, icicle_vm::cpu::mem::perm::NONE);
        return res.is_ok();
    }

    pub fn save_registers(&self) -> Vec<u8> {
        const REG_SIZE: usize = std::mem::size_of::<icicle_cpu::Regs>();
        unsafe {
            let data: [u8; REG_SIZE] = self.vm.cpu.regs.read_at(0);
            return data.to_vec();
        }
    }

    pub fn restore_registers(&mut self, data: &[u8]) {
        const REG_SIZE: usize = std::mem::size_of::<icicle_cpu::Regs>();

        let mut buffer: [u8; REG_SIZE] = [0; REG_SIZE];
        let size = std::cmp::min(REG_SIZE, data.len());
        buffer.copy_from_slice(&data[..size]);

        unsafe {
            self.vm.cpu.regs.write_at(0, buffer);
        };
    }

    // Deserializing reuses the live VM, so any execution state that a freshly built VM would not carry must be
    // dropped here. save_registers/restore_registers only round-trip the register space; the instruction counter
    // and the translated (and recompiled) code cache persist otherwise, so a restored run continues on state left
    // over from the previous one instead of matching a fresh VM.
    pub fn reset_volatile_state(&mut self) {
        self.vm.cpu.icount = 0;
        self.vm.code.flush_code();
    }

    fn read_generic_register(&mut self, reg: registers::X86Register, buffer: &mut [u8]) -> usize {
        let reg_node = self.reg.get_node(reg);

        let res = self.vm.cpu.read_dynamic(pcode::Value::Var(reg_node));
        let bytes: [u8; 32] = res.zxt();

        let len = std::cmp::min(bytes.len(), buffer.len());
        buffer[..len].copy_from_slice(&bytes[..len]);

        return reg_node.size.into();
    }

    fn read_flags<T>(&mut self, data: &mut [u8]) -> usize {
        const REAL_SIZE: usize = std::mem::size_of::<u64>();
        let limit: usize = std::mem::size_of::<T>();
        let size = std::cmp::min(REAL_SIZE, limit);

        let flags: u64 = self.reg.get_flags(&mut self.vm.cpu);

        let copy_size = std::cmp::min(data.len(), size);
        data[..copy_size].copy_from_slice(&flags.to_ne_bytes()[..copy_size]);

        return limit;
    }

    // SLEIGH keeps the x87 tag word in FSAVE's full form and stores it as it is given; the backends give FXSAVE's
    // abridged form. A written word keeps each register in use with the class FSAVE would report for its value.
    fn read_tag_word(&mut self, data: &mut [u8]) -> usize {
        let mut full = [0u8; 2];
        let size = self.read_generic_register(registers::X86Register::Fptag, &mut full);
        let abridged = x87_abridged_tag(u16::from_ne_bytes(full)).to_ne_bytes();

        data.fill(0);
        let copy_size = std::cmp::min(data.len(), abridged.len());
        data[..copy_size].copy_from_slice(&abridged[..copy_size]);

        return size;
    }

    fn write_tag_word(&mut self, data: &[u8]) -> usize {
        let mut abridged = [0u8; 2];
        let copy_size = std::cmp::min(data.len(), abridged.len());
        abridged[..copy_size].copy_from_slice(&data[..copy_size]);

        let full = self.x87_full_tag(u16::from_ne_bytes(abridged));
        return self.write_generic_register(registers::X86Register::Fptag, &full.to_ne_bytes());
    }

    fn x87_full_tag(&mut self, abridged: u16) -> u16 {
        let status = self.reg.get_node(registers::X86Register::Fpsw);
        let stack = X87_STACK.map(|reg| self.reg.get_node(reg));
        return x87_full_tag_from_registers(&mut self.vm.cpu, status, &stack, abridged);
    }

    pub fn read_register(&mut self, reg: registers::X86Register, data: &mut [u8]) -> usize {
        match reg {
            registers::X86Register::Rflags => self.read_flags::<u64>(data),
            registers::X86Register::Eflags => self.read_flags::<u32>(data),
            registers::X86Register::Flags => self.read_flags::<u16>(data),
            registers::X86Register::Fptag => self.read_tag_word(data),
            _ => self.read_generic_register(reg, data),
        }
    }

    pub fn create_snapshot(&mut self) -> u32 {
        let snap = self.vm.snapshot();

        let id = self.snapshots.len() as u32;
        self.snapshots.push(Box::new(snap));

        return id;
    }

    pub fn restore_snapshot(&mut self, id: u32) {
        let snap = self.snapshots[id as usize].as_ref();
        self.vm.restore(&snap);
    }

    fn write_flags<T>(&mut self, data: &[u8]) -> usize {
        const REAL_SIZE: usize = std::mem::size_of::<u64>();
        let limit: usize = std::mem::size_of::<T>();
        let size = std::cmp::min(REAL_SIZE, limit);
        let copy_size = std::cmp::min(data.len(), size);

        let mut buffer = [0u8; REAL_SIZE];
        self.read_flags::<u64>(&mut buffer);

        buffer[..copy_size].copy_from_slice(&data[..copy_size]);

        let flags = u64::from_ne_bytes(buffer);
        self.reg.set_flags(&mut self.vm.cpu, flags);

        return limit;
    }

    pub fn write_register(&mut self, reg: registers::X86Register, data: &[u8]) -> usize {
        match reg {
            registers::X86Register::Rflags => self.write_flags::<u64>(data),
            registers::X86Register::Eflags => self.write_flags::<u32>(data),
            registers::X86Register::Flags => self.write_flags::<u16>(data),
            registers::X86Register::Fptag => self.write_tag_word(data),
            _ => self.write_generic_register(reg, data),
        }
    }

    fn write_generic_register(&mut self, reg: registers::X86Register, data: &[u8]) -> usize {
        let reg_node = self.reg.get_node(reg);

        let mut buffer = [0u8; 32];
        let len = std::cmp::min(data.len(), buffer.len());
        buffer[..len].copy_from_slice(&data[..len]);

        //let value = icicle_cpu::regs::DynamicValue::new(buffer, reg_node.size.into());
        //self.vm.cpu.write_trunc(reg_node, value);

        let cpu = &mut self.vm.cpu;

        match reg_node.size {
            1 => cpu.write_var::<[u8; 1]>(reg_node, buffer[..1].try_into().unwrap()),
            2 => cpu.write_var::<[u8; 2]>(reg_node, buffer[..2].try_into().unwrap()),
            3 => cpu.write_var::<[u8; 3]>(reg_node, buffer[..3].try_into().unwrap()),
            4 => cpu.write_var::<[u8; 4]>(reg_node, buffer[..4].try_into().unwrap()),
            5 => cpu.write_var::<[u8; 5]>(reg_node, buffer[..5].try_into().unwrap()),
            6 => cpu.write_var::<[u8; 6]>(reg_node, buffer[..6].try_into().unwrap()),
            7 => cpu.write_var::<[u8; 7]>(reg_node, buffer[..7].try_into().unwrap()),
            8 => cpu.write_var::<[u8; 8]>(reg_node, buffer[..8].try_into().unwrap()),
            9 => cpu.write_var::<[u8; 9]>(reg_node, buffer[..9].try_into().unwrap()),
            10 => cpu.write_var::<[u8; 10]>(reg_node, buffer[..10].try_into().unwrap()),
            11 => cpu.write_var::<[u8; 11]>(reg_node, buffer[..11].try_into().unwrap()),
            12 => cpu.write_var::<[u8; 12]>(reg_node, buffer[..12].try_into().unwrap()),
            13 => cpu.write_var::<[u8; 13]>(reg_node, buffer[..13].try_into().unwrap()),
            14 => cpu.write_var::<[u8; 14]>(reg_node, buffer[..14].try_into().unwrap()),
            15 => cpu.write_var::<[u8; 15]>(reg_node, buffer[..15].try_into().unwrap()),
            16 => cpu.write_var::<[u8; 16]>(reg_node, buffer[..16].try_into().unwrap()),
            _ => panic!("invalid dynamic value size"),
        }

        return reg_node.size.into();
    }
}
