<h1 align="center">
	<a href="https://github.com/momo5502/sogen"><img src="https://momo5502.com/sogen/sogen.svg" height="200" /></a>
	<br>
	<a href="https://discord.sogen.dev"><img src="https://img.shields.io/badge/discord-come%20chat-00B0F8?logo=discord&logoColor=white"/></a>
	<a href="https://github.com/momo5502/sogen/actions"><img src="https://img.shields.io/github/actions/workflow/status/momo5502/sogen/build-push.yml?branch=main&label=build"/></a>
	<a href="https://github.com/momo5502/sogen/issues"><img src="https://img.shields.io/github/issues/momo5502/sogen?color=F8B000"/></a>
	<img src="https://img.shields.io/github/commit-activity/m/momo5502/sogen?color=FF3131"/>
</h1>

Sogen is a user-space emulator for Windows, Linux and macOS programs. It emulates programs at the CPU and syscall level. For Windows programs, it runs the real system DLLs, including ntdll and kernel32, instead of reimplementing the Windows API.

You can use it to trace, hook and debug programs.

[Try it in your browser](https://sogen.dev/#/playground) · [Build it yourself](#quick-start) · [Use it from Python](#python-bindings) · [Wiki](https://github.com/momo5502/sogen/wiki) · [Discord](https://discord.sogen.dev)

<img src="https://momo5502.com/sogen/preview.svg" width="650" alt="Sogen logging the API calls and syscalls of a program" />

## Quick Start

You need Git, CMake 3.26.4 or newer, Ninja and a C++20 compiler. Rust is optional and adds the icicle and Umi backends. On Windows, run the commands in an x64 Developer Command Prompt.

1. Clone the code:

   ```bash
   git clone --recurse-submodules https://github.com/momo5502/sogen.git
   cd sogen
   ```

2. Build it:

   ```bash
   cmake --workflow --preset=release
   ```

3. Download an emulation root, which contains the system files and the registry of the emulated system. Extract [root.zip](https://sogen.dev/root.zip) into `build/release/artifacts`, where the built programs are, or [create your own](https://github.com/momo5502/sogen/wiki/Run-The-Emulator#emulation-root-environment).

4. Run the test sample, which is part of the root:

   ```bash
   cd build/release/artifacts
   ./analyzer -e root c:/test-sample.exe
   ```

   In a Windows command prompt, use `analyzer` instead of `./analyzer`. The sample reports a few failed tests, because programs have no network access and can't write files by default.

To run your own program, copy it to `root/filesys/c`.

Use `--network live` to allow network access. To let it write to a single folder, create the folder and use `--mount ./out:c:/out:rw`. `--root-mode rw` lets it change the emulation root. The [file system documentation](docs/filesystem.md) explains the details.

Windows ARM64 programs need an emulation root that was created with [create-root.bat](src/tools/create-root.bat) on a Windows ARM64 machine.

## Debugging

Sogen's debugger is part of the emulator and doesn't attach to the program, so checks for an attached debugger don't find it. Start the analyzer with `-d` and connect with IDA Pro, GDB or another client that supports the GDB protocol.

<img src="https://momo5502.com/sogen/debugger.png" width="650" alt="IDA Pro debugging a process that runs in Sogen" />

You can also save the state of a running program and restore it later, load the minidump of a Windows process with `--minidump`, and use `--reproducible` to replace clocks and other sources of randomness, if the backend supports it.

## Games

Sogen can use Hyper-V to run a game's code directly on your CPU, and [GPU paravirtualization](docs/gpu-paravirtualization.md) to render its graphics on your GPU. Direct3D 8 to 11 games run through [DXVK](https://github.com/doitsujin/dxvk).

On Android, you can install the [Sogen app from Google Play](https://play.google.com/store/apps/details?id=dev.sogen.app).

<img src="https://momo5502.com/sogen/game.png" width="650" alt="A game running in Sogen" />

## Python Bindings

```bash
pip install sogen
```

The bindings need the same emulation root as the [Quick Start](#quick-start). Extract [root.zip](https://sogen.dev/root.zip) into the folder you run your script from.

```python
import sogen

emu = sogen.windows.create_application("c:/test-sample.exe", emulation_root="./root")


def on_module_load(module):
    if module.name.lower() == "test-sample.exe":
        emu.hooks.memory_execution_at(module.entry_point, lambda address: print(f"hit entry point: 0x{address:x}"))

emu.callbacks.on_module_load = on_module_load
emu.start()
```

The defaults are the same as in the analyzer. [basic_usage.py](examples/python/basic_usage.py) shows how to allow network access and writing files.

See the [Python documentation](docs/python/README.md) and the [examples](examples/python/README.md). There are also unofficial [Dart bindings](https://github.com/Wdestroier/sogen_dart).

## Backends

The backend executes the program's code. It determines how fast a program runs and how closely you can analyze it. Select one with `--backend <name>` in the analyzer or `backend=` in Python.

| Type | Backends | Good for |
| --- | --- | --- |
| CPU emulation | Unicorn, icicle | Malware analysis and reverse engineering. You can hook every instruction and memory access, but programs run slowly. |
| Hypervisor | Hyper-V, KVM, Hypervisor.framework | Games and programs you don't trust. They run fast and isolated, but you can only hook certain events, such as syscalls. |
| In-process | Umi, FEX, seccomp | Games on Android and programs you trust. They run fast and don't need a hypervisor. |

> [!WARNING]
> Umi, FEX and seccomp run the program inside Sogen's own process, so it isn't isolated from Sogen. Don't use them for code you don't trust.

<details>
<summary>Compare all backends</summary>

- **Security**: whether guest memory is isolated from the Sogen host process.
- **Speed**: how guest code is executed.
- **Analysis**: suitability for fine-grained instrumentation that the guest cannot observe. Hook availability alone does not imply transparency: hypervisor backends rely on traps and page protection that the guest can notice.

| Backend | Description | Security | Speed | Analysis |
| --- | --- | --- | --- | --- |
| [Unicorn](https://github.com/unicorn-engine/unicorn) | CPU emulator built on QEMU's code translation. Available on all platforms except Windows ARM64. | 🟢 Software-isolated | 🔴 Emulated | 🟢 Fine-grained hooks |
| [icicle](https://github.com/icicle-emu/icicle-emu) | Rust CPU emulator with a JIT, designed for fuzzing. Available on all platforms in Rust-enabled builds. | 🟢 Software-isolated | 🔴 JIT-emulated | 🟢 Fine-grained hooks |
| [WHP](https://learn.microsoft.com/en-us/virtualization/api/hypervisor-platform/hypervisor-platform) (Hyper-V) | Windows Hypervisor Platform: runs guest code in a Hyper-V partition. Available on Windows. | 🟢 Hardware-isolated | 🟢 Native | 🔴 Selective hooks |
| [KVM](docs/kvm-backend.md) | Linux kernel hypervisor: runs guest code in a virtual machine. Available on x86-64 Linux. | 🟢 Hardware-isolated | 🟢 Native | 🔴 Syscall and CPU traps |
| [Hypervisor.framework](docs/hvf-backend.md) | Apple's hypervisor API: runs guest code in a virtual machine. Available on macOS. | 🟢 Hardware-isolated for native guests | 🟢 Native | 🔴 Selective execution hooks |
| [Umi](docs/umi-backend.md) | Same-ISA binary translator: runs guest code natively inside the Sogen process. Available on x86-64 Windows and Linux in Rust-enabled builds. | 🔴 Shared address space | 🟢 Translated native code | 🟡 Execution and CPU hooks; more planned |
| [FEX](docs/fex-backend.md) | Binary translator from x86 and x86-64 to ARM64, inside the Sogen process. Available on Apple Silicon and Android. | 🔴 Shared address space | 🟢 JIT-translated | 🟡 Execution and CPU hooks |
| [seccomp](docs/seccomp-backend.md) | Runs ARM64 guest code directly in the Sogen process and traps syscalls with seccomp. Available on ARM64 Linux and Android. | 🔴 Shared address space | 🟢 Native | 🟡 Execution hooks |

🟢 well suited · 🟡 limited · 🔴 not suited

</details>

## Contributing

Many programs don't work yet, usually because they need a syscall that isn't implemented. Pull requests are welcome, and you can ask for help on [Discord](https://discord.sogen.dev).
