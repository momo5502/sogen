use std::sync::Arc;
use umi::{Access, CpuState, Engine, Error, Exit, Fault, HookId, MemAccess, Mode, Prot, Seg, StopHandle, TrapInsn, Vcpu};

pub struct UmiEngine(Arc<Engine>);

#[repr(C)]
#[derive(Default)]
pub struct UmiExit {
    pub kind: u32,
    pub code: u32,
    pub pc: u64,
    pub next: u64,
    pub address: u64,
    pub detail: u64,
}

const EXIT_SYSCALL: u32 = 0;
const EXIT_INTERRUPT: u32 = 1;
const EXIT_FAULT: u32 = 2;
const EXIT_UNSUPPORTED: u32 = 3;
const EXIT_HOOK: u32 = 4;
const EXIT_TRAP: u32 = 5;
const EXIT_BUDGET: u32 = 6;
const EXIT_STOPPED: u32 = 7;
const EXIT_SEGMENT_LOAD: u32 = 8;
const EXIT_SINGLE_STEP: u32 = 9;
const EXIT_BLOCK: u32 = 10;
const EXIT_MEMORY: u32 = 11;

const UNSUPPORTED_INSTRUCTION: u32 = 0;
const UNSUPPORTED_MEMORY_WATCH: u32 = 1;

const FAULT_ACCESS: u32 = 0;
const FAULT_DIVIDE: u32 = 1;
const FAULT_OVERFLOW: u32 = 2;
const FAULT_INVALID_OPCODE: u32 = 3;
const FAULT_PRIVILEGED: u32 = 4;
const FAULT_GENERAL_PROTECTION: u32 = 5;
const FAULT_X87: u32 = 6;
const FAULT_SIMD: u32 = 7;
const FAULT_ALIGNMENT: u32 = 8;
const FAULT_OTHER: u32 = 9;

const RESULT_OK: i32 = 0;
const RESULT_OCCUPIED: i32 = 1;
const RESULT_MISALIGNED: i32 = 2;
const RESULT_NOT_MAPPED: i32 = 3;
const RESULT_FAILED: i32 = 4;

fn result(r: Result<(), Error>) -> i32 {
    match r {
        Ok(()) => RESULT_OK,
        Err(Error::Occupied) => RESULT_OCCUPIED,
        Err(Error::Misaligned) => RESULT_MISALIGNED,
        Err(Error::NotMapped) => RESULT_NOT_MAPPED,
        Err(_) => RESULT_FAILED,
    }
}

/// sogen's memory_permission bits: read 1, write 2, exec 4.
fn prot(bits: u8) -> Prot {
    let mut p = Prot::NONE;
    if bits & 1 != 0 {
        p = p | Prot::R;
    }
    if bits & 2 != 0 {
        p = p | Prot::W;
    }
    if bits & 4 != 0 {
        p = p | Prot::X;
    }
    p
}

unsafe fn engine<'a>(e: *const UmiEngine) -> &'a Engine {
    unsafe { &(*e).0 }
}

unsafe fn vcpu<'a>(v: *mut Vcpu) -> &'a mut Vcpu {
    unsafe { &mut *v }
}

#[unsafe(no_mangle)]
pub extern "C" fn umi_engine_create() -> *mut UmiEngine {
    match Engine::new() {
        Ok(e) => Box::into_raw(Box::new(UmiEngine(e))),
        Err(_) => core::ptr::null_mut(),
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_engine_destroy(e: *mut UmiEngine) {
    if !e.is_null() {
        drop(unsafe { Box::from_raw(e) });
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_map(e: *const UmiEngine, address: u64, size: u64, permissions: u8) -> i32 {
    result(unsafe { engine(e) }.map(address, size, prot(permissions)))
}

/// Guest memory at `[address, address+size)` that the caller owns and keeps owning.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_map_external(e: *const UmiEngine, address: u64, size: u64, permissions: u8) -> i32 {
    result(unsafe { engine(e) }.map_external(address, size, prot(permissions)))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_unmap(e: *const UmiEngine, address: u64, size: u64) -> i32 {
    result(unsafe { engine(e) }.unmap_range(address, size))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_protect(e: *const UmiEngine, address: u64, size: u64, permissions: u8) -> i32 {
    result(unsafe { engine(e) }.protect_range(address, size, prot(permissions)))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_reserve(e: *const UmiEngine, address: u64, size: u64) -> i32 {
    result(unsafe { engine(e) }.reserve(address, size))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_release(e: *const UmiEngine, address: u64, size: u64) {
    unsafe { engine(e) }.release(address, size)
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_reclaim(e: *const UmiEngine, address: u64, size: u64) -> i32 {
    result(unsafe { engine(e) }.reclaim(address, size))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_owns(e: *const UmiEngine, address: u64) -> bool {
    unsafe { engine(e) }.owns(address)
}

/// Calls `f(user, start, end)` for each host range the engine holds for guest memory that overlaps `[lo, hi)`,
/// merged and in address order.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_owned_ranges(
    e: *const UmiEngine,
    lo: u64,
    hi: u64,
    f: extern "C" fn(*mut core::ffi::c_void, u64, u64),
    user: *mut core::ffi::c_void,
) {
    for (start, end) in unsafe { engine(e) }.owned_ranges(lo, hi) {
        f(user, start, end);
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_read(e: *const UmiEngine, address: u64, data: *mut u8, size: usize) -> bool {
    if size == 0 {
        return true;
    }
    let out = unsafe { core::slice::from_raw_parts_mut(data, size) };
    unsafe { engine(e) }.read(address, out).is_ok()
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_write(e: *const UmiEngine, address: u64, data: *const u8, size: usize) -> bool {
    if size == 0 {
        return true;
    }
    let input = unsafe { core::slice::from_raw_parts(data, size) };
    unsafe { engine(e) }.write(address, input).is_ok()
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_create(e: *const UmiEngine) -> *mut Vcpu {
    match Vcpu::new(&unsafe { &*e }.0) {
        Ok(v) => Box::into_raw(Box::new(v)),
        Err(_) => core::ptr::null_mut(),
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_destroy(v: *mut Vcpu) {
    if !v.is_null() {
        drop(unsafe { Box::from_raw(v) });
    }
}

/// The vCPU's architectural state, valid until the vCPU is destroyed and while it is not running.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_state(v: *mut Vcpu) -> *mut CpuState {
    unsafe { vcpu(v) }.state_mut() as *mut CpuState
}

/// The XSAVE (standard format) area holding x87/SSE/AVX state between runs.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_xsave_area(v: *mut Vcpu, size: *mut usize) -> *mut u8 {
    let area = unsafe { vcpu(v) }.xsave_area();
    unsafe { *size = area.len() };
    area.as_mut_ptr()
}

/// Maps an x87 instruction pointer that still addresses translated code back to the guest instruction.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_normalize_fip(v: *mut Vcpu) {
    unsafe { vcpu(v) }.normalize_fip();
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_is_32bit(v: *mut Vcpu) -> bool {
    unsafe { vcpu(v) }.mode() == Mode::X86
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_set_32bit(v: *mut Vcpu, is_32bit: bool) {
    unsafe { vcpu(v) }.set_mode(if is_32bit { Mode::X86 } else { Mode::X64 });
}

/// The guest stack's bounds for the host's per-thread stack checks (base, limit, deallocation base), or none.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_set_guest_stack(v: *mut Vcpu, enabled: bool, base: u64, limit: u64, deallocation: u64) {
    unsafe { vcpu(v) }.set_guest_stack(enabled.then_some((base, limit, deallocation)));
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_set_budget(v: *mut Vcpu, enabled: bool, count: u64) {
    unsafe { vcpu(v) }.set_budget(enabled.then_some(count));
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_set_stoppable(v: *mut Vcpu, on: bool) {
    unsafe { vcpu(v) }.set_stoppable(on);
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_stop_handle(v: *mut Vcpu) -> *mut StopHandle {
    Box::into_raw(Box::new(unsafe { vcpu(v) }.stop_handle()))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_stop_handle_destroy(h: *mut StopHandle) {
    if !h.is_null() {
        drop(unsafe { Box::from_raw(h) });
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_stop_clear(h: *const StopHandle) {
    unsafe { &*h }.clear();
}

/// Thread-safe: may be called while the vCPU runs on another thread.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_stop(h: *const StopHandle) {
    unsafe { &*h }.stop();
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_add_exec_hook(v: *mut Vcpu, start: u64, end: u64) -> u64 {
    unsafe { vcpu(v) }.add_exec_hook(start, end).0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_remove_exec_hook(v: *mut Vcpu, id: u64) {
    unsafe { vcpu(v) }.remove_exec_hook(HookId(id));
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_set_global_exec_hook(v: *mut Vcpu, on: bool) {
    unsafe { vcpu(v) }.set_global_exec_hook(on);
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_set_block_hook(v: *mut Vcpu, on: bool) {
    unsafe { vcpu(v) }.set_block_hook(on);
}

/// `kind`: 0 read, 1 write. `ranges`: `count` pairs of `[start, end)`, replacing that kind's.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_set_memory_watch(v: *mut Vcpu, kind: u32, ranges: *const [u64; 2], count: usize) {
    let kind = if kind == 0 { MemAccess::Read } else { MemAccess::Write };
    let ranges: Vec<(u64, u64)> =
        if count == 0 { Vec::new() } else { unsafe { std::slice::from_raw_parts(ranges, count) }.iter().map(|&[s, e]| (s, e)).collect() };
    unsafe { vcpu(v) }.set_memory_watch(kind, &ranges);
}

/// Calls `f` with each watched access of the instruction the last memory exit reported, in order.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_memory_events(
    v: *mut Vcpu,
    f: unsafe extern "C" fn(*mut std::ffi::c_void, u32, u64, *const u8, usize),
    user: *mut std::ffi::c_void,
) {
    for e in unsafe { vcpu(v) }.memory_events() {
        let kind = match e.kind {
            MemAccess::Read => 0,
            MemAccess::Write => 1,
        };
        unsafe { f(user, kind, e.addr, e.data.as_ptr(), e.size) };
    }
}

/// `instruction`: 0 cpuid, 1 rdtsc, 2 rdtscp.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_set_trap(v: *mut Vcpu, instruction: u32, on: bool) {
    let insn = match instruction {
        0 => TrapInsn::Cpuid,
        1 => TrapInsn::Rdtsc,
        2 => TrapInsn::Rdtscp,
        _ => return,
    };
    unsafe { vcpu(v) }.set_trap(insn, on);
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_flush(v: *mut Vcpu) {
    unsafe { vcpu(v) }.flush();
}

fn access_code(a: Access) -> u64 {
    match a {
        Access::Read => 0,
        Access::Write => 1,
        Access::Execute => 2,
    }
}

fn trap_code(t: TrapInsn) -> u32 {
    match t {
        TrapInsn::Cpuid => 0,
        TrapInsn::Rdtsc => 1,
        TrapInsn::Rdtscp => 2,
        TrapInsn::Xgetbv => 3,
    }
}

fn seg_code(s: Seg) -> u32 {
    s as u32
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn umi_vcpu_run(v: *mut Vcpu, out: *mut UmiExit) {
    let exit = unsafe { vcpu(v) }.run();
    let mut x = UmiExit::default();
    match exit {
        Exit::Syscall { pc, next } => (x.kind, x.pc, x.next) = (EXIT_SYSCALL, pc, next),
        Exit::Interrupt { vector, pc, next } => (x.kind, x.code, x.pc, x.next) = (EXIT_INTERRUPT, vector.into(), pc, next),
        Exit::Fault { pc, fault } => {
            x.kind = EXIT_FAULT;
            x.pc = pc;
            x.code = match fault {
                Fault::Access { addr, access } => {
                    x.address = addr;
                    x.detail = access_code(access);
                    FAULT_ACCESS
                }
                Fault::DivideError => FAULT_DIVIDE,
                Fault::Overflow => FAULT_OVERFLOW,
                Fault::InvalidOpcode => FAULT_INVALID_OPCODE,
                Fault::Privileged => FAULT_PRIVILEGED,
                Fault::GeneralProtection => FAULT_GENERAL_PROTECTION,
                Fault::X87 => FAULT_X87,
                Fault::Simd => FAULT_SIMD,
                Fault::Alignment => FAULT_ALIGNMENT,
                Fault::Other(code) => {
                    x.detail = code.into();
                    FAULT_OTHER
                }
            };
        }
        // `code`: whether a memory watch refused the instruction; `address`/`detail`: the reason (static UTF-8).
        Exit::Unsupported { pc, reason } => {
            let code = if reason.starts_with("memory watch") { UNSUPPORTED_MEMORY_WATCH } else { UNSUPPORTED_INSTRUCTION };
            (x.kind, x.code, x.pc, x.address, x.detail) = (EXIT_UNSUPPORTED, code, pc, reason.as_ptr() as u64, reason.len() as u64)
        }
        Exit::Hook { pc } => (x.kind, x.pc) = (EXIT_HOOK, pc),
        Exit::Trap { insn, pc, next } => (x.kind, x.code, x.pc, x.next) = (EXIT_TRAP, trap_code(insn), pc, next),
        Exit::BudgetExhausted => x.kind = EXIT_BUDGET,
        Exit::Stopped => x.kind = EXIT_STOPPED,
        Exit::SegmentLoad { seg, selector, pc, next } => {
            (x.kind, x.code, x.pc, x.next, x.detail) = (EXIT_SEGMENT_LOAD, seg_code(seg), pc, next, selector.into())
        }
        Exit::SingleStep { pc, next } => (x.kind, x.pc, x.next) = (EXIT_SINGLE_STEP, pc, next),
        // `code`: the block's instruction count, `detail`: its size in bytes.
        Exit::Block { pc, size, insns } => (x.kind, x.code, x.pc, x.detail) = (EXIT_BLOCK, insns, pc, size.into()),
        Exit::Memory { pc, next } => (x.kind, x.pc, x.next) = (EXIT_MEMORY, pc, next),
    }
    unsafe { *out = x };
}
