# PetraOS Architecture

PetraOS is a bare-metal x86-64 UEFI operating system written in C, C++, and MASM64. It does not use the Linux kernel, Windows binaries, or Wine. The kernel, hardware drivers, window manager, core Windows runtime DLLs, and GPU winsys layers are implemented directly in this repository.

## High-Level Stack

```mermaid
flowchart TB
    A["User Programs<br/>Built-in Apps · Unmodified Windows x64 & x86 (.exe / .dll)"]
    B["Ring-3 Runtime & Graphics Libraries<br/>ntdll · ucrtbase · vcruntime140 · msvcrt · dwrite · vulkan-1 · glu32 · Mesa RADV / NVK · DXVK (x64 & SysWOW64)"]
    C["Win32, WoW64 & GUI Subsystem (Ring 0)<br/>kernel32 · user32 · gdi32 · advapi32 · ws2_32 · comdlg32 · WASAPI/WinMM · Compositing WM & Desktop"]
    D["Core Kernel<br/>UEFI Boot & Boot Screen · SMP & Scheduler · 4-Level Paging · PE32+/PE32 Loader · kexec · Dev Mode"]
    E["Hardware Drivers, Storage & Network<br/>PCIe · NVMe · AHCI · xHCI USB · Intel Ethernet · Intel Wi-Fi 6 · USB/HDA/HDMI Audio · exFAT & NTFS"]
    F["Bare-Metal GPU Stack<br/>AMD Navi 21 (RDNA 2) · AMD Phoenix/Hawk Point (RDNA 3) · NVIDIA Ampere (GA102 GSP-RM)"]

    A --> B
    B -->|"SYSCALL / WoW64 Thunks"| C
    C --> D
    D --> E
    D --> F
```

---

## Repository Layout

| Folder | What lives here |
|---|---|
| `kernel/core` | UEFI entry (`boot.c`), graphical boot screen (`bootscreen.c`), ChaCha20 CSPRNG (`csprng.c`), processes, PE loader, scheduler, console, input, `kexec` hot-reload, LAN Dev Mode (`dev.c`) |
| `kernel/cpu` | Per-CPU GDT/TSS, interrupts, Local APIC, `SYSCALL` / context-switch assembly (`arch.asm`), ACPI MADT multiprocessor bring-up (`smp.c`) |
| `kernel/mm` | Physical page allocator, 4-level virtual paging, MMIO/WC mappings, contiguous DMA allocator, user page pinning, TLB shootdowns |
| `kernel/drivers` | PCIe ECAM/MSI/MSI-X/ReBAR, NVMe, SATA AHCI, USB 3.x xHCI (hubs, HID, mass storage, USB audio), Intel & Qualcomm Atheros/Killer Ethernet (`e1000.c`, `alc.c`), kernel audio mixer, Intel HDA + HDMI/DP audio codecs |
| `kernel/wifi` | Vendor-neutral 802.11 STA core, WPA2-PSK & AES-CCMP crypto, Intel 22000-series Wi-Fi 6 driver (`iwl_ax201.c`) |
| `kernel/gpu` | Shared GPU dispatch (`gpudev.c`), AMD Navi 21 & Phoenix/Hawk Point driver (`amdgpu*.c`), NVIDIA Ampere GA102 GSP-RM driver (`nvgpu*.c`), Ring-3 ABI headers (`petragpu_abi.h`, `petranv_abi.h`) |
| `kernel/fs` | Block device registry, read/write exFAT with read & write-back caches, strictly read-only NTFS with WOF decompression (`XPRESS` / `LZX`) |
| `kernel/net` | Ethernet, ARP, IPv4, UDP, TCP, DHCP, DNS, interface configuration |
| `kernel/win32` | Kernel-side Win32 APIs (files, mappings, transactional sandboxes, sync, IOCP, ConPTY, Winsock, registry, audio incl. XAudio 2.7, DirectInput 8, capture, file dialogs, syscall table) and 32-bit WoW64 thunking (`wow64.c`) |
| `kernel/gui` | Kernel compositing window manager (`wm.c`, `wm_gpu.inl`), desktop/taskbar/Applications menu/`Super+Space` palette, `user32`, `gdi32`, native file dialogs |
| `user/ntdll` | Ring-3 `ntdll.dll`: x64 `.pdata`/`.xdata` unwinding, SEH/VEH exception dispatch, user-mode heap, shared-page fast paths |
| `user/ucrt` | Independently written `ucrtbase.dll`, `vcruntime140.dll`, and `msvcrt.dll` (SSE2/AVX2 memory ops, table-driven math, C++ EH & RTTI) |
| `user/dwrite` | Ring-3 `dwrite.dll` (DirectWrite text shaping and Unicode font fallback over `stb_truetype`) |
| `user/vulkan` | Minimal Ring-3 `vulkan-1.dll` ICD loader (64-bit and 32-bit `SysWOW64` builds) |
| `user/glu32` | Ring-3 `glu32.dll`: OpenGL Utility polygon tessellator (`gluTess*`; 64-bit and 32-bit `SysWOW64` builds) |
| `user/radv_petra` | PetraOS winsys backend compiled into Mesa RADV (`vulkan_radeon.dll`) |
| `user/nvk_petra` | PetraOS `nvkmd` winsys backend compiled into Mesa NVK (`vulkan_nouveau.dll`) |
| `user/wow64` | 32-bit Ring-3 runtime DLLs (`ntdll32`, `vcruntime32`, `msvcrt32`, CRT helpers) staged under `SysWOW64` |
| `user/crt` | Startup code and C++ runtime glue linked into PetraOS's own `/nodefaultlib` binaries |
| `apps/programs` | Built-in desktop and CLI apps (`files`, `edit`, `settings`, `chat`, `ai`, `monitor`, `player`, `recorder`, `images`, `paint`, `calc`, `clock`, `cmd`, `zip`, `tcc`, `shimfix`, `cu`, etc.) |
| `apps/browser` | Built-in web browser (litehtml, QuickJS-NG, TLS, PNG/JPEG/WebP/SVG decoders) |
| `apps/petrallm` | Local GGUF LLM inference engine (custom RDNA 2 Wave32 GPU backend + AVX2 CPU backend) |
| `apps/demos` | Graphical and API demos (`vkdemo`, `d3d11demo`, `gdidemo`, `plasma`, `mandel`, etc.) |
| `apps/shared` | Shared header-only UI toolkit (`ui_kit.h`), TLS, image decoders, AI client helpers |
| `tests/` | In-OS test executables (`tests/programs/`) and headless QEMU test harness (`tests/suite/`) |
| `tools/` | Build system (`petra.py`, `ninja_gen.py`, `targets.py`), package fetcher (`fetch.py`, `packages.json`), Mesa RADV/NVK builder (`build_mesa.py`, `mesa.patch`), bare-metal USB/firmware prep (`prep_baremetal.py`), RDNA 2 assembler & Wave32 simulator (`rdna2_asm.py`, `rdna2/`), Dev Mode LAN client (`dev_client.py`) |
| `assets/` | Static boot assets (Vulkan ICD manifests for RADV and NVK, x64 and i686) |

---

## Core Design

### 1. Boot, CPU & Memory

- **UEFI Boot (`kernel/core/boot.c`, `bootscreen.c`):** The firmware loads a single PE binary (`EFI\BOOT\BOOTX64.EFI`). While boot services are active, PetraOS draws a graphical boot screen (press `Esc` to inspect the live file load log), reads the boot files into a RAM disk, captures the memory map, ACPI tables, and UEFI GOP framebuffer, and calls `ExitBootServices()`.
- **SMP & Scheduling (`kernel/cpu/smp.c`, `kernel/core/sched.c`):** Parses ACPI MADT to wake secondary cores (up to 64 logical CPUs) with AVX, AVX2, and AVX-512 enabled via `XSAVEOPT`. User threads run in parallel across all cores under a 1000 Hz preemptive scheduler with priorities and CPU affinity. Inside the kernel, a Big Kernel Lock (BKL) serializes kernel data structures and releases automatically on sleep/wait; fair FIFO `KMutex` handoffs with priority inheritance protect disk, network, and GPU paths.
- **Virtual Memory (`kernel/mm/mm.c`):** Every process gets its own 4-level x86-64 page table (`CR3`). Physical memory above 4 GB is direct-mapped; hardware registers and VRAM apertures use 2 MB / 1 GB MMIO and write-combining mappings; DMA buffers use contiguous physical allocation or pinned user pages with cross-CPU TLB shootdowns.

### 2. Running Unmodified Windows Programs (x64 & 32-bit WoW64)

Windows programs expect a valid PE memory layout, `TEB`/`PEB` structures reachable via segment registers, and resolved Win32/CRT imports. PetraOS provides this directly without an emulation layer:

- **PE32+ (x64) and PE32 (x86) Loader (`kernel/core/pe.c`):** Maps sections with W^X protections, applies relocations, initializes static and dynamic TLS, and binds imports.
- **Kernel Virtual DLLs (`kernel/win32/win32_table.c`):** Core Win32 DLLs (`kernel32`, `user32`, `gdi32`, `advapi32`, `ws2_32`, `comdlg32`, `petragpu`, `petranv`, etc.) are backed directly by the kernel. At load time, the PE loader patches each import with a small `SYSCALL` thunk that enters the kernel handler directly.
- **Real Ring-3 DLLs (`user/`):** Components that belong in user space—exception unwinding (`ntdll.dll`), C/C++ standard libraries (`ucrtbase.dll`, `vcruntime140.dll`, `msvcrt.dll`), DirectWrite (`dwrite.dll`), the Vulkan loader (`vulkan-1.dll`), the GLU tessellator (`glu32.dll`), Mesa RADV/NVK, and DXVK—load as normal PE DLLs.
- **32-Bit WoW64 (`kernel/win32/wow64.c`, `user/wow64/`):** 32-bit x86 binaries run in hardware compatibility mode (`CS=0x23`), using 32-bit system DLLs under `SysWOW64` (including 32-bit `vulkan-1.dll`, Mesa RADV/NVK, and DXVK) and kernel-side marshalers that translate 32-bit Win32 structs, callbacks, and pointers to the 64-bit kernel.
- **Live Compatibility Diagnostics & Shims:** Unimplemented imports and faults are recorded into a per-process diagnostic ring. `shimfix.exe` and **Settings > Compatibility** can generate and load user-mode fallback shims (`C:\PetraOS\shims\<dll>_shim.dll`) without modifying the OS.

### 3. Safety-Isolated Storage & Filesystems

- **`C:\PetraOS\system\` (Immutable Boot Layer + Extras):** The boot RAM disk (including any `kexec` overlays) takes precedence under `C:\PetraOS\system\`, so stale copies on disk cannot shadow or untrust OS executables and system DLLs. Additional files on disk (such as Mesa/DXVK drivers or fonts) are merged seamlessly, and the system can still boot without any writable disk attached.
- **`C:` (Read/Write exFAT):** `kernel/fs/exfat.c` inspects discovered NVMe, SATA, and USB block devices read-only and mounts a partition read/write **only** if it is an exFAT volume explicitly labeled `PETRAOS`. Includes both a read cache and a write-back cache.
- **`W:` (Strictly Read-Only NTFS, Off by Default):** `kernel/fs/ntfs.c` and `ntfs_wof.c` keep the Windows NTFS partition completely unmounted at startup until explicitly enabled by the user (in Files, Settings -> Security, or local console `privacy w: on|always`). When enabled, it mounts strictly read-only with zero write code paths, full WOF (`XPRESS4K`/`8K`/`16K`/`LZX`) decompression, and outbound network blocking (`protect_nvme=1`) for processes that read `W:\*`.

### 4. Kernel Compositor & Display

- **Window Manager (`kernel/gui/wm.c`, `wm_gpu.inl`):** Each window owns an off-screen ARGB surface drawn via `gdi32` or presented directly from GPU VRAM. Supports custom title bars (`WM_NCCALCSIZE` / `WM_NCHITTEST`), rounded corners, shadows, translucent popups, and configurable refresh rates up to 100 Hz.
- **GPU Compositing & Fallback:** On AMD Navi 21 hardware, five hand-assembled RDNA 2 Wave32 compute shaders composite windows directly into double-buffered DCN 3.0 scanout surfaces with VSync page flips and zero-copy Vulkan WSI. On NVIDIA GA102 hardware, `kernel/gpu/nvgpu_comp.c` drives a dedicated `FERMI_TWOD_A` + `AMPERE_DMA_COPY_B` channel to composite windows, shadows, rounded corners, and zero-copy VRAM Vulkan swapchains into high VRAM, flipping to the active GOP scanout via Copy Engine (native resolution) or hardware bilinear scaling (reduced resolutions). On unsupported GPUs or QEMU, PetraOS automatically falls back to CPU dirty-rectangle compositing into the UEFI GOP framebuffer.

### 5. Bare-Metal GPU Stack

`kernel/gpu/gpudev.c` provides a vendor-neutral interface to the window manager, Settings, and Dev Mode, backed by two native kernel drivers:

- **AMD (`kernel/gpu/amdgpu*.c` + `user/radv_petra/`):**
  - **Navi 21 (RDNA 2 / GFX10.3):** IP Discovery, PSP 11.0.7 + SMU 11.0.7 firmware loading from `C:\PetraOS\firmware\amdgpu\`, 4-level GFXHUB GPUVM with isolated per-process VMIDs `1..7` (shared concurrently by Mesa 26.3.1 RADV + ACO Vulkan, DXVK, and `petrallm` compute) plus VMID `0` for kernel display/diagnostics, SDMA 5.2, MEC0/GFX0 rings, DCN 3.0 display, and VBIOS `PPTable` thermal management.
  - **Phoenix / Hawk Point (RDNA 3 / GFX11.0.1 & 11.0.4):** Per-ASIC register map, PSP 13.0.4/13.0.11 bring-up, RS64 microcode loading, GFXHUB 3.0.3, SDMA 6.0.1, and RADV winsys support.
- **NVIDIA (`kernel/gpu/nvgpu*.c` + `user/nvk_petra/`):**
  - **Ampere GA102:** Multi-image PROM VBIOS extraction, RSA-3K PKC Falcon/SEC2 loading (`FWSEC-FRTS`, `booter_load`/`booter_unload`), full signed `r535.113.01` GSP-RM bring-up (Radix-3 page tables, WPR2 carveout, cmdq/msgq RPC transport), 5-level 49-bit GMMU page tables, GPFIFO/2D/DMA Copy/3D channels, GPU desktop compositor (`nvgpu_comp.c`) with zero-copy VRAM WSI and hardware resolution scaling, NVDisplay 5.0 EDID & HDMI/DP audio activation, and 64-bit + 32-bit Mesa 26.3.1 NVK + NAK Vulkan / DXVK support.

### 6. Networking, Wi-Fi & Audio

- **Wired & Wireless Networking (`kernel/drivers/e1000.c`, `kernel/drivers/alc.c`, `kernel/wifi/`, `kernel/net/`):** All adapters expose a common `NetDev` interface into PetraOS's IPv4/ARP/UDP/TCP/DHCP/DNS stack and Winsock (`ws2_32`). Wired drivers cover Intel Gigabit Ethernet (`e1000.c`) and Qualcomm Atheros AR816x/AR817x / Killer E2200–E2500 (`alc.c`). The Wi-Fi subsystem cleanly splits 802.11 STA state management and WPA2-PSK / AES-CCMP crypto (`wifi_core.c`, `wifi_crypto.c`, hardened against KRACK, open-twin downgrade, and FragAttacks) from hardware drivers (`iwl_ax201.c` for Intel AX201/AX200).
- **Audio (`kernel/drivers/{audio,hda,hda_codec}.c`, `xhci_audio.inl`):** Fixed-point integer 48 kHz stereo kernel mixer supporting up to 128 concurrent streams via WASAPI, WinMM (`waveOut`), and XAudio 2.7 source voices (PCM and float; compressed formats keep time silently). Backends cover USB Audio Class 1 & 2, Intel PCH HD Audio analog codecs, and GPU HDMI/DisplayPort HDA audio with monitor ELD detection and hot-plug switching.

### 7. AI-Native OS Stack

- **System AI Bus (`apps/programs/ai.c`):** Daemon listening on `\\.\pipe\ai` that routes requests to either a resident local `petrallm --serve` instance or optional cloud providers (OpenAI, Anthropic, Google Gemini, or a custom HTTP endpoint).
- **Local LLM Engine (`apps/petrallm/`, `tools/rdna2_asm.py`):** Runs GGUF models directly on an AMD RX 6900 XT (custom RDNA 2 Wave32 shaders verified in a built-in ISA simulator) or on CPU (AVX2), including batched prefill and hybrid VRAM/RAM/NVMe execution for large MoE models.
- **OS Integration & Security Controls:**
  - **Computer Use (`PetraUiTreeQuery` / `PetraUiSendInput`):** Reads live window controls and rendered GDI text directly from the kernel without taking screenshots, with password masking and UIPI protection so no program can spoof input into `chat.exe` or `settings.exe`.
  - **Privacy Path Tags:** Reading any protected path (`W:\` and `C:\private` by default, configurable in **Settings > Privacy**) taints the process monotonically—revoking its outbound network access and forcing AI conversations referencing that data to stay strictly local.
  - **Transactional Sandboxes (`kernel/win32/file32_tx.c`):** Copy-on-write filesystem staging (`tx run/diff/commit/discard`) with configurable network isolation and taskbar diff/commit/discard popups.

### 8. Testing & Dev Mode

- **Headless QEMU Verification (`tests/suite/test.py`):** Boots PetraOS in QEMU without a window, drives console commands over serial and GUI tests through the QEMU monitor, verifies zero leaked physical pages, checks exFAT filesystem integrity, verifies read-only NTFS immutability bit-for-bit, and runs the RDNA 2 Wave32 shader simulator.
- **LAN Dev Mode (`kernel/core/dev.c`, `kernel/core/kexec.c`, `tools/dev_client.py`):** Opt-in, off by default (`dev on`). Uses HMAC-SHA256 challenge-response authentication over TCP for file upload/download, remote command execution, window inspection, live PNG screenshots, and in-RAM `kexec` kernel hot-reloads over the local network (~20 seconds on bare metal).
