<div align="center">

# PetraOS

**A bare-metal 64-bit operating system that runs unmodified Windows programs natively — with custom AMD & NVIDIA GPU drivers, Vulkan/Direct3D, Wi-Fi 6, and built-in local AI.**

![Version 0.6.0](https://img.shields.io/badge/version-0.6.0-blue)
![Status: Experimental](https://img.shields.io/badge/status-experimental-orange)
![Platform: x86-64 UEFI](https://img.shields.io/badge/platform-x86--64%20UEFI-lightgrey)
![Written in C, C++ and MASM64](https://img.shields.io/badge/written%20in-C%20%7C%20C%2B%2B%20%7C%20MASM64-informational)
[![License: PolyForm Noncommercial 1.0.0](https://img.shields.io/badge/license-PolyForm%20Noncommercial%201.0.0-green)](LICENSE)
[![Ko-fi](https://img.shields.io/badge/Ko--fi-cgvanni-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/cgvanni)

[Overview](#at-a-glance) · [Features](#full-feature-list) · [AI Stack](#petra-ai) · [Hardware Support](#hardware-support) · [Windows Compatibility](#windows-program-compatibility) · [Quick Start](#try-it-in-qemu) · [Install](#install-petraos) · [Architecture](docs/ARCHITECTURE.md)

</div>

---

PetraOS is written from scratch for x86-64 UEFI PCs. It does not contain Windows, Linux, or Wine. The kernel, hardware drivers, compositing desktop, core Windows libraries (`ntdll`, `ucrtbase`, `vcruntime140`, `msvcrt`, `dwrite`, `vulkan-1`, `glu32`, plus 32-bit `SysWOW64`), and GPU winsys layers are built specifically for this OS.

> [!WARNING]
> **Experimental software.** PetraOS runs real unmodified Windows software on real PCs, including hardware-accelerated browsers, editors, and 3D games—but many Windows programs still do not work, and hardware support is narrow. Do not use PetraOS for important or confidential data.

## At a Glance

- **Native Windows binaries (x64 & 32-bit WoW64):** Runs unmodified 64-bit and 32-bit Windows `.exe` and `.dll` files directly on the CPU with PetraOS's own Win32 & C/C++ runtime—no Wine, no VM, no emulation.
- **Bare-metal AMD & NVIDIA GPU acceleration:** Custom kernel drivers for AMD Navi 21 (RX 6900 XT), AMD RDNA 3 APUs (Radeon 780M), and NVIDIA Ampere GA102 (RTX 3080 Ti via signed GSP-RM firmware), powering 64-bit and 32-bit **Vulkan** (Mesa RADV & NVK) and **Direct3D 8–11** (DXVK).
- **Modern compositing desktop:** Graphical UEFI boot screen, custom window theme, GPU desktop compositing on supported AMD and NVIDIA GPUs, zero-copy Vulkan WSI on Navi 21 and GA102, high-refresh displays up to 100 Hz (AMD), `Super+Space` command palette, and 15+ built-in apps including an HD screen recorder and a web browser.
- **Full networking, Wi-Fi 6 & audio:** Wired Gigabit Ethernet, vendor-neutral 802.11 Wi-Fi 6 (WPA2-PSK, Intel AX201/AX200 and MediaTek MT7922), IPv4/TCP/UDP/DHCP/DNS, and 48 kHz multi-stream audio over USB Audio, Intel HD Audio, and GPU HDMI/DisplayPort.
- **Built-in local AI with hard OS guardrails:** Run local GGUF models on GPU or CPU (PetraLLM), control desktop apps via kernel UI trees without screenshots, isolate programs in copy-on-write transactional sandboxes (`tx`), and block private files from network access at the kernel level.
- **Run from USB or install it:** Try PetraOS from a USB drive, or install it onto an internal NVMe or SATA drive. Installed systems get signed updates from **Settings > Updates**, and return to the previous version if a new one fails to start.
- **Careful with your other drives:** In normal use, PetraOS only writes to its own drive. The installer erases the entire drive you choose. Other exFAT drives mount read-only (`D:`–`K:`). Existing Windows NTFS drives stay unmounted by default and mount strictly read-only (`W:`) with WOF decompression only when explicitly turned on in Files or Settings.

```mermaid
flowchart TB
    A["Windows x64 & 32-bit Apps (Brave, VS Code, Aseprite, DXVK Games) + Built-in PetraOS Apps"]
    B["Ring-3 System DLLs: ntdll · ucrtbase · vcruntime140 · msvcrt · dwrite · vulkan-1 · glu32 · Mesa RADV / NVK · DXVK (x64 & SysWOW64)"]
    C["Kernel Win32, WoW64 & GUI Subsystem: kernel32 · user32 · gdi32 · ws2_32 · comdlg32 · WASAPI/WinMM · Compositing WM"]
    D["Bare-Metal Kernel: UEFI Boot · SMP (up to 64 CPUs) · 4-Level Paging · PE32+/PE32 Loader · kexec · LAN Dev Mode"]
    E["Drivers: AMD Navi 21 / Phoenix · NVIDIA GA102 GSP-RM · NVMe · AHCI · xHCI USB · Ethernet · Wi-Fi 6 · USB/HDA/HDMI Audio · exFAT & NTFS"]

    A --> B
    B -->|"SYSCALL / WoW64"| C
    C --> D
    D --> E
```

---

## Full Feature List

| Subsystem | What's Implemented |
|---|---|
| **Boot & CPU** | UEFI x86-64 single-binary bootloader (`BOOTX64.EFI`) with graphical boot progress screen (`Esc` toggles live file log); SMP up to 64 logical CPUs (ACPI MADT); AVX, AVX2, and AVX-512 (`XSAVEOPT`); 4-level paging; 1000 Hz preemptive scheduler with fair FIFO mutexes and priority inheritance; kernel ChaCha20 CSPRNG (`RDSEED`/`RDRAND` + fast key erasure); in-RAM `kexec` kernel hot-reload |
| **Install & Updates** | Separate Live and Installer USB images; full-screen installer for internal NVMe and SATA drives that checks every copied file; two system slots (A/B) with automatic rollback; signed updates from GitHub, checked before anything is written |
| **Windows Runtime** | Native PE32+ (64-bit) and PE32 (32-bit WoW64) loader; independently written Ring-3 `ntdll.dll` (SEH/VEH/x64 unwinding), `ucrtbase.dll`, `vcruntime140.dll`, `msvcrt.dll` (SSE2/AVX2 memory ops, table-driven math, C++ EH/RTTI), `dwrite.dll` (DirectWrite + Unicode fallback), `vulkan-1.dll`, `glu32.dll` (polygon tessellator), plus 32-bit `SysWOW64` equivalents; IOCP, overlapped named pipes, coherent memory-mapped sections, fibers, ConPTY, `ReadDirectoryChangesW`, registry, native Open/Save/Folder dialogs, custom title bars (`WM_NCCALCSIZE`/`WM_NCHITTEST`), raw mouse/keyboard input, DirectInput 8 keyboard & mouse state |
| **Graphics & 3D** | **AMD:** Navi 21 (RX 6900 XT) PSP/SMU bring-up, multi-VMID GPUVM, RDNA 2 Wave32 GPU desktop compositor, DCN 3.0 VSync page flips, zero-copy VRAM Vulkan WSI, high-refresh output up to 100 Hz, plus RDNA 3 Phoenix/Hawk Point (780M/760M/740M) support with GPU desktop compositing.<br>**NVIDIA:** Ampere GA102 (RTX 3080 Ti) signed GSP-RM 535.113.01 bring-up, 5-level GMMU, GPFIFO/2D/CE/3D channels, GPU desktop compositor (`FERMI_TWOD_A` + Copy Engine) with zero-copy VRAM Vulkan WSI and hardware bilinear resolution scaling, plus NVDisplay 5.0 EDID & HDMI/DP audio.<br>**APIs:** Mesa 26.3.1 RADV + ACO (`vulkan_radeon.dll`) and NVK + NAK (`vulkan_nouveau.dll`) in both 64-bit and 32-bit; Direct3D 8, 9, 10, and 11 via DXVK; automatic UEFI GOP CPU compositing fallback |
| **Desktop & Shell** | Kernel-native compositing window manager with custom window theme, rounded corners, shadows, translucent popups, taskbar, configurable Applications menu, `Super+Space` command palette (app launcher, window switcher, file search, calculator, shell commands, AI quick questions), clipboard, tear-free PNG screenshots, OS-wide Unicode font fallback, multi-terminal support with Tab completion, built-in `cmd.exe`, and `.cmd` / `.bat` / `.sh` script execution |
| **Storage & Filesystems** | Multi-controller NVMe, SATA (AHCI), and USB 2.0/3.x Mass Storage; read/write exFAT (`C:`) with read and write-back caches (only on the partition labeled `PETRAOS`); other exFAT drives mounted read-only as `D:`–`K:`; opt-in, strictly read-only NTFS (`W:`, off by default) with Windows WOF (`XPRESS` / `LZX`) decompression; unified `C:\Home` user directory layout |
| **Networking & Wi-Fi** | IPv4, ARP, UDP, TCP, DHCP, DNS, Winsock (`ws2_32`); Intel Gigabit Ethernet (`e1000`/`e1000e`/`igb`) and Qualcomm Atheros / Killer E2200–E2500 Gigabit Ethernet (`alc.c`); vendor-neutral 802.11 Wi-Fi stack with WPA2-PSK / AES-CCMP (hardened against KRACK, open-twin downgrade, and FragAttacks), Intel Wi-Fi 6 AX201/AX200 and MediaTek MT7922 / AMD RZ616 drivers, and Settings Wi-Fi UI |
| **Audio** | 48 kHz stereo fixed-point kernel mixer (up to 128 streams), WASAPI, WinMM (`waveOut`) and XAudio 2.7 (PCM/float source voices), USB Audio (UAC1/UAC2), Intel PCH HD Audio (analog), and GPU HDMI/DisplayPort HDA audio with monitor ELD detection and hot-plug switching |
| **Media & Recording** | Built-in HD screen recorder (`recorder.exe` — royalty-free VP9 via `libvpx` + Opus via `libopus` into `.webm`, GPU capture + mixed audio loopback, `Alt+F9` / `Win+Shift+R`) and Media Player (`player.exe`) |
| **AI & Sandboxing** | Local GGUF inference (PetraLLM on RX 6900 XT or AVX2 CPU), System AI Bus (`\\.\pipe\ai`), Petra AI Chat, kernel UI-tree Computer Use, live missing-API shim generator (`shimfix`), kernel Privacy Path Tags, and copy-on-write transactional sandboxes (`tx`) |
| **Dev Mode (LAN)** | Opt-in HMAC-SHA256 authenticated TCP control service (`dev on`, off by default) for file transfer, remote execution, window inspection, input injection, live PNG screenshots, and ~20-second `kexec` kernel hot-reloads over LAN |

### Included Programs

| Category | Programs |
|---|---|
| **Desktop & Utilities** | File Manager (`files.exe` with multi-select & recursive copy/delete), Text Editor (`edit.exe`), Settings (`settings.exe`, including system updates), Resource Monitor (`monitor.exe` with per-process CPU/RAM/VRAM telemetry), Calculator (`calc.exe`), Clock (`clock.exe`), Paint (`paint.exe`), ZIP utility (`zip.exe`) |
| **Web & Media** | Web Browser (`browser.exe` — litehtml, QuickJS-NG, TLS, PNG/JPEG/WebP/SVG), Image Viewer (`images.exe`), Media Player (`player.exe`), HD Screen Recorder (`recorder.exe`) |
| **Development & AI** | `cmd.exe`, TinyCC C compiler (`tcc.exe`), Petra AI Chat (`chat.exe`), Local LLM engine (`petrallm.exe`), Compatibility Shim Generator (`shimfix.exe`), Computer Use CLI (`cu.exe`), Vulkan & Direct3D demos (`vkdemo.exe`, `d3d11demo.exe`) |

---

## Petra AI

PetraOS ships with an optional, local-first AI stack built directly into the OS. Everything can be disabled globally in **Settings**.

| Feature | How It Works |
|---|---|
| **Chat & Quick Answers** | `chat.exe` saves conversations locally with token/context telemetry; typing `? your question` in `Super+Space` opens a quick answer popup |
| **Local Models (PetraLLM)** | Runs GGUF files from `C:\models` using custom RDNA 2 Wave32 GPU shaders on an RX 6900 XT (or AVX2 on CPU). Tested with **Qwen 2.5** and **Qwen4-35B-A3B** (hybrid VRAM + RAM + NVMe streaming) |
| **Cloud Providers (Optional)** | Supports OpenAI, Anthropic, Google Gemini, or any custom HTTP endpoint alongside local models |
| **Kernel Computer Use** | Reads window text, controls, and dialogs directly from the kernel (`PetraUiTreeQuery` / `PetraUiSendInput`) without screenshots—can open programs, click, type, edit files, and run commands |
| **Compatibility Shims** | When a Windows program hits an unimplemented API, **Settings > Compatibility** or `shimfix.exe` can generate a user-mode fallback shim DLL (`C:\PetraOS\shims\`) |
| **Program AI Bus** | Any app can talk to the shared AI daemon over the named pipe `\\.\pipe\ai` |

**Security & Privacy Guardrails:**
- **Explicit Permissions:** Action groups default to *Ask* (configurable to *Off*, *Ask*, or *Allow* in Settings). UIPI prevents any program from injecting input into `chat.exe` or `settings.exe`.
- **Kernel Privacy Path Tags:** `W:\` and `C:\private` (plus any custom paths you add in **Settings > Privacy**) are kernel-protected. Any process that reads a protected path loses outbound network access until it exits, and AI conversations referencing protected content are forced to stay strictly local.
- **Transactional Sandboxes:** Programs run under `tx run` execute in a copy-on-write sandbox with network access blocked by default; you inspect the diff and choose to Commit or Discard changes.

---

## Hardware Support

**Minimum requirement:** An x86-64 PC with UEFI firmware (Secure Boot and IOMMU disabled). Regular QEMU testing runs down to 1 GB RAM.

> [!NOTE]
> With any unsupported GPU, PetraOS still boots to the desktop using the UEFI GOP framebuffer and CPU compositing.

### Proven Supported Hardware (Verified on Real Bare-Metal PCs)

| Component | Hardware | Notes |
|---|---|---|
| **Platforms** | Intel X99 (6C/12T, 32 GB RAM), Intel Comet Lake-H desktop/workstation PCs, AMD Ryzen PC with Radeon 780M graphics, QEMU | Tested extensively on bare metal and in automated QEMU runs |
| **AMD GPU** | AMD Radeon RX 6900 XT (Navi 21) | Full RADV Vulkan (64/32-bit), DXVK D3D8–11, MEC0 GPU desktop compositor, DCN 3.0 VSync, PetraLLM GPU compute |
| **AMD APU** | AMD Radeon 780M (RDNA 3, GFX 11.0.1) | RADV Vulkan (64/32-bit), DXVK, GPU desktop compositor, HDMI audio |
| **NVIDIA GPU** | NVIDIA GeForce RTX 3080 Ti (Ampere GA102) | Signed GSP-RM 535.113.01, NVK Vulkan (64/32-bit), DXVK D3D8–11, GPU 2D/CE desktop compositor, zero-copy VRAM WSI, GPU-scaled resolution switching, HDMI/DP audio |
| **Storage** | NVMe SSDs, SATA (AHCI) drives, USB 2.0/3.x flash drives | Multi-controller support; exFAT R/W (`PETRAOS` label) & read-only NTFS |
| **USB** | USB 3.x / 2.x xHCI controllers, USB hubs, HID keyboards & mice | Runtime hotplug, BIOS legacy handoff, scratchpad buffers |
| **Audio** | USB Audio (UAC1/UAC2), Intel PCH HD Audio (analog), NVIDIA GPU HDMI/DP audio, Radeon 780M HDMI audio | 48 kHz stereo output, monitor ELD detection, hot-plug switching |
| **Ethernet** | Qualcomm Killer E2200 (`1969:e091`, bare metal); Intel 82540EM, 82574L, 82576 (verified in QEMU) | MSI / MSI-X interrupts and link state monitoring |
| **Wi-Fi** | Intel Wi-Fi 6 AX201 CNVi (`8086:06F0`) | 2.4 & 5 GHz scan, WPA2-PSK / AES-CCMP, DHCP, Settings Wi-Fi UI |
| **Wi-Fi** | MediaTek MT7922 / AMD RZ616 | 2.4 & 5 GHz, WPA2-PSK / AES-CCMP; firmware included in the USB images |

### Theoretically Supported Hardware (Drivers & PCI IDs Implemented, Untested on Real Silicon)

| Component | Hardware | Notes |
|---|---|---|
| **Platforms** | Other standard x86-64 UEFI PCs | Should boot cleanly with Secure Boot and IOMMU disabled |
| **AMD GPUs** | Radeon RX 6800, RX 6800 XT, RX 6900 XT XTXH, RX 6950 XT, Radeon PRO W6800, W6900X, V620 | Same Navi 21 (Sienna Cichlid) silicon and firmware path as RX 6900 XT |
| **AMD APUs** | Radeon 760M, 740M (Phoenix / Hawk Point — RDNA 3 GFX11.0.1 & 11.0.4) | Same driver as the Radeon 780M |
| **NVIDIA GPUs** | GeForce RTX 3080 (10 GB / 12 GB / LHR), RTX 3090, RTX 3090 Ti, RTX A4500, A5000, A6000 | Same Ampere GA102 silicon (`0x2200..0x223F`) and GSP-RM 535.113.01 path as RTX 3080 Ti |
| **Audio** | RX 6900 XT HDMI/DisplayPort audio, other standard HDA codecs | Supported by the shared HDA codec & ELD layer |
| **Ethernet** | Intel I210, I217-LM/V, I218-LM/V (`e1000.c`); Qualcomm Atheros AR8161/AR8162/AR8171/AR8172 & Killer E2400/E2500 (`alc.c`) | Device IDs and controller sequences implemented |
| **Wi-Fi** | Intel Wi-Fi 6 AX201 siblings (`02F0`, `34F0`, `3DF0`, `43F0`, `4DF0`, `A0F0`), discrete Intel AX200 (`2723`) | Same Gen2 TFH / API-77 firmware architecture in `iwl_ax201.c` |
| **Wi-Fi** | MediaTek MT7921 / AMD RZ608, MT7920 | Same driver as the MT7922 (`mt7922.c`); firmware is not included or downloaded |

### Unsupported Hardware

| Component | Unsupported Hardware | Notes |
|---|---|---|
| **GPUs** | Intel GPUs (integrated & Arc), non-GA102 NVIDIA GPUs (RTX 3060/3070 GA104/GA106, Turing, Ada, Blackwell, older), other AMD GPUs (Navi 22/23/24, discrete RX 7000, Polaris, Vega) | Falls back to UEFI GOP display with CPU compositing |
| **Ethernet** | Intel I219 and newer (I225/I226), Realtek, Broadcom, Aquantia/Marvell | No driver currently included |
| **Wireless** | Realtek, Qualcomm, Broadcom, and other MediaTek Wi-Fi, Intel AX210/AX211/BE200 (Gen3+), WPA3, Bluetooth | Only Intel 22000-series Gen2 and MediaTek MT792x Wi-Fi (WPA2-PSK) is supported |
| **Audio** | Microphone / audio input capture, non-HDA PCI sound cards | Playback only |
| **Platform / Boot** | Legacy BIOS (non-UEFI), ARM64, hardware RAID / Intel RST, Secure Boot or IOMMU (VT-d / AMD-Vi) enabled | Requires x86-64 UEFI with Secure Boot & IOMMU off |

---

## Windows Program Compatibility

These unmodified Windows applications have been run on PetraOS (individual features may still fail):

| Category | Tested Unmodified Programs |
|---|---|
| **Browsers** | Brave (hardware-accelerated via ANGLE + Vulkan), Pale Moon |
| **Development** | Visual Studio Code (multi-process + integrated terminal), 64-bit installers for Rust, Go, and Qt 6 |
| **Graphics & Games** | Aseprite, 32-bit World of Warcraft (DXVK on RTX 3080 Ti and Radeon 780M), 32-bit Cube World (DXVK + NVK on RTX 3080 Ti) |
| **Databases** | SQLite, DB Browser for SQLite |

| Target | Status | Notes |
|---|:---:|---|
| 64-bit Windows apps (x64) | ✅ Supported | Primary target; compatibility depends on the Win32 APIs used |
| 32-bit Windows apps (x86 / WoW64) | ✅ Supported | Runs via hardware compatibility mode + `SysWOW64` DLLs (including 32-bit Vulkan & DXVK) |
| Vulkan 1.4 | ✅ Supported | Hardware accelerated on supported AMD (RADV) and NVIDIA (NVK) GPUs |
| Direct3D 8 – 11 | 🟡 Experimental | Via DXVK (64-bit & 32-bit); requires a Vulkan-supported GPU |
| Direct3D 12 | ❌ Not supported | — |
| Windows kernel drivers | ❌ Not supported | PetraOS uses its own bare-metal driver architecture |

If a Windows program fails due to a missing API, open **Settings > Compatibility** to see the missing symbol and optionally generate a shim.

---

## Try It in QEMU

### Requirements (Windows Host)

- **Visual Studio Build Tools** with the *"Desktop development with C++"* workload (MSVC + Windows SDK + Ninja)
- **Python 3.12+**
- **QEMU for Windows**
- *(Optional)* **NASM** (for x86-64 SIMD assembly acceleration in `libvpx`), **Meson** + `glslang` + `winflexbison` (for building Mesa RADV), plus **Rust (`rustc` / `cbindgen` / `bindgen-cli`) + LLVM/libclang** (for building Mesa NVK)

### Build & Run

From Command Prompt in the repository root:

```bat
petra setup
petra build
petra run
```

- `petra setup` checks your toolchain and downloads third-party packages into `third_party/`.
- `petra build` (or `build.cmd`) builds the kernel, system DLLs, and built-in apps into `build\esp\`.
- `petra run` (or `run.cmd`) boots PetraOS in QEMU with an 8 GB sparse exFAT disk image (`local\disk.img`).
- `petra test` runs the headless QEMU regression suite and RDNA 2 Wave32 shader simulator.
- `petra help` lists all commands and environment options (`PETRA_CPUS`, `PETRA_MEM`, `QEMU_DIR`, etc.).

### Building Mesa Vulkan Drivers (RADV / NVK)

Hardware Vulkan drivers for bare-metal GPUs are built separately with `tools\build_mesa.py`:

```bat
:: AMD RADV (64-bit and 32-bit SysWOW64)
python tools\build_mesa.py --driver radv --arch both

:: NVIDIA NVK (64-bit and 32-bit SysWOW64; requires Rust + cbindgen + bindgen + libclang)
python tools\build_mesa.py --driver nvk --arch both

:: Build both drivers for both architectures
python tools\build_mesa.py --driver all --arch both
```

---

## Install PetraOS

Each release has two USB images:

| Image | What it does |
|---|---|
| `PetraOS-0.6.0-live.img.zip` | Runs PetraOS from the USB drive. Nothing is installed on your PC. |
| `PetraOS-0.6.0-installer.img.zip` | Installs PetraOS onto an internal drive, **erasing that whole drive**. |

Both include the Vulkan drivers for AMD and NVIDIA, plus firmware for the supported AMD GPUs and MediaTek MT7922 Wi-Fi. **NVIDIA GPUs and Intel Wi-Fi need firmware that is not included**; step 3 below adds it.

### Prepare the USB Drive

1. Download one of the images from **Releases** and extract the `.img` file.
2. Flash it to a USB drive (4 GB or larger) using [Rufus](https://rufus.ie/) (Windows), [balenaEtcher](https://etcher.balena.io/), or `dd`.
3. *(NVIDIA GPU or Intel Wi-Fi only)* Windows mounts the USB drive's `PETRAOS` partition (for example as `E:`). Run this from the repository to download the missing firmware onto it:
   ```bat
   :: NVIDIA RTX 3080 / 3080 Ti / 3090
   python tools\prep_baremetal.py --data-drive E: --gpu ga102

   :: Intel Wi-Fi
   python tools\prep_baremetal.py --data-drive E: --wifi
   ```
4. In your PC's UEFI firmware settings, disable **Secure Boot** and **IOMMU** (Intel VT-d or AMD-Vi).
5. Boot the PC from the USB drive.

The live image starts the desktop. The installer image starts the installer.

### Install on an Internal Drive

> [!CAUTION]
> The installer erases everything on the drive you choose, including any Windows installation on it. PetraOS cannot share a drive with another operating system. Back up your files first.

You need an internal NVMe or SATA drive of at least 2 GB. The installer asks you to pick the drive, shows which firmware your PC needs and whether it is on the USB drive, and makes you type `ERASE` before it changes anything. When it finishes, choose **Restart now** and unplug the USB drive when the screen goes dark.

### Updates

On an installed system, open **Settings > Updates** to check GitHub for a new version. PetraOS checks the update's signature and checksum before writing anything, then installs it next to the version you are running. If the new version fails to start, PetraOS returns to the previous one. You can also roll back yourself from the same page.

Updates are not available when running from USB. Flash a newer live image instead.

### Build & Install from Source

1. Build PetraOS (`petra build`, plus `tools\build_mesa.py` if using a supported AMD or NVIDIA GPU).
2. Either generate flashable USB images (`--zip` also makes a `.zip`):
   ```bat
   petra usb-img --mode live --zip
   petra usb-img --mode installer --zip
   ```
   Or copy boot files directly onto an existing FAT32 boot partition (`D:`):
   ```bat
   petra usb D:
   ```
   If partitioning manually, also create an **exFAT** partition labeled **`PETRAOS`** so PetraOS mounts it read/write as `C:`. (Other exFAT drives mount read-only on `D:`–`K:`; NTFS drives stay unmounted until explicitly turned on as read-only `W:` in Files or Settings.)

### Web Browsing & Development (Brave / VS Code)

PetraOS includes a lightweight built-in browser (`browser.exe`) and bundled launchers (`brave.cmd`, `vscode.cmd`) for full hardware-accelerated **Brave Browser** and **Visual Studio Code**. To add them to a live USB drive, run this on your Windows PC:

```bat
python tools\prep_baremetal.py --data-drive E: --brave --vscode
```

On an installed system, extract the official portable Windows x64 zips to `C:\Brave\` and `C:\VSCode\` instead. The installer does not copy programs from the USB drive. Then open Terminal in PetraOS and type:

```text
brave
vscode
```

Each command runs its bundled launcher in `C:\PetraOS\system\` with the required PetraOS flags automatically.

### Manual Firmware Paths (Bare Metal)

If you prefer copying firmware manually instead of using `--data-drive`, place blobs on `C:` (`PETRAOS` partition) as follows:

- **AMD GPUs** (`navi21`, `phoenix`, `phoenix2`): `C:\PetraOS\firmware\amdgpu\`
- **NVIDIA Ampere GA102 GPUs** (`ga102`): `C:\PetraOS\firmware\nvidia\ga102\gsp\`
- **Intel Wi-Fi 6 (AX201 / AX200):** `C:\PetraOS\firmware\iwlwifi\iwlwifi-*-77.ucode`
- **MediaTek Wi-Fi (MT7922):** `C:\PetraOS\firmware\mediatek\`

### LAN Dev Mode (Optional)

To push updated kernels and apps over your local network instead of moving a USB stick back and forth, run `dev on` at the PetraOS console (off by default). From your dev PC, set `PETRA_DEV_HOST` and `PETRA_DEV_KEY` (or store them in `local\settings.txt`) and run `petra push-os` to upload and hot-reload the kernel in RAM via `kexec`.

---

## Known Limits

- **Security:** The built-in browser does not enforce the same-origin policy, Chromium-based programs (VS Code, Brave) currently run without their sandbox (`--no-sandbox`), the kernel does not yet implement ASLR or SMAP, and the OS is early experimental software. Do not enter passwords or sensitive data.
- **Networking:** IPv4 only (no IPv6); Wi-Fi supports WPA2-PSK only (no WPA3).
- **Audio:** Playback only (no microphone recording).
- **Memory:** No swap/page file.
- **Filesystem:** exFAT has no journal; unexpected power loss can corrupt recent writes.

---

## Documentation

- [Architecture](docs/ARCHITECTURE.md) — System layers, repository layout, GPU/Win32/WoW64/AI internals
- [Changelog](CHANGELOG.md) — Release history and changes

---

## License

PetraOS is licensed under the [PolyForm Noncommercial License 1.0.0](LICENSE) (`Copyright 2026 cgvanni`). You may use, modify, and distribute PetraOS for noncommercial purposes (personal use, research, hobby projects, education, and noncommercial organizations). Commercial use is not permitted. Attribution notices, third-party license texts, and corresponding source notices (including TinyCC LGPL-2.1) for all bundled libraries, drivers, certificates, and fonts are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and `licenses/`, and are shipped inside every build and release image.
