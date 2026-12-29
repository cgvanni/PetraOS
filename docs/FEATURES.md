# PetraOS Features

The full list of what is implemented. For how it works inside, see [Architecture](ARCHITECTURE.md).

## Boot & CPU

- UEFI x86-64 single-binary bootloader (`BOOTX64.EFI`) with graphical boot progress screen (`Esc` toggles live file log)
- SMP up to 64 logical CPUs (ACPI MADT)
- AVX, AVX2, and AVX-512 (`XSAVEOPT`)
- 4-level paging
- 1000 Hz preemptive scheduler with fair FIFO mutexes and priority inheritance
- Kernel ChaCha20 CSPRNG (`RDSEED`/`RDRAND` + fast key erasure)
- In-RAM `kexec` kernel hot-reload

## Install & Updates

- Separate Live and Installer USB images
- Full-screen installer for internal NVMe and SATA drives that checks every copied file
- Two system slots (A/B) with automatic rollback
- Signed updates from GitHub, checked before anything is written

## Windows Runtime

- Native PE32+ (64-bit) and PE32 (32-bit WoW64) loader
- Independently written Ring-3 `ntdll.dll` (SEH/VEH/x64 unwinding), `ucrtbase.dll`, `vcruntime140.dll`, `msvcrt.dll` (SSE2/AVX2 memory ops, table-driven math, C++ EH/RTTI), `dwrite.dll` (DirectWrite + Unicode fallback), `vulkan-1.dll`, `glu32.dll` (polygon tessellator), plus 32-bit `SysWOW64` equivalents
- IOCP
- Overlapped named pipes
- Coherent memory-mapped sections
- Fibers
- ConPTY
- `ReadDirectoryChangesW`
- Registry
- Native Open/Save/Folder dialogs
- Custom title bars (`WM_NCCALCSIZE`/`WM_NCHITTEST`)
- Raw mouse/keyboard input
- DirectInput 8 keyboard & mouse state

## Graphics & 3D

**AMD**

- Navi 21 (RX 6900 XT) PSP/SMU bring-up
- Multi-VMID GPUVM
- RDNA 2 Wave32 GPU desktop compositor
- DCN 3.0 VSync page flips
- Zero-copy VRAM Vulkan WSI
- High-refresh output up to 100 Hz
- RDNA 3 Phoenix/Hawk Point (780M/760M/740M) support with GPU desktop compositing

**NVIDIA**

- Ampere GA102 (RTX 3080 Ti) signed GSP-RM 535.113.01 bring-up
- 5-level GMMU
- GPFIFO/2D/CE/3D channels
- GPU desktop compositor (`FERMI_TWOD_A` + Copy Engine) with zero-copy VRAM Vulkan WSI and hardware bilinear resolution scaling
- NVDisplay 5.0 EDID & HDMI/DP audio

**APIs**

- Mesa 26.3.1 RADV + ACO (`vulkan_radeon.dll`) and NVK + NAK (`vulkan_nouveau.dll`) in both 64-bit and 32-bit
- Direct3D 8, 9, 10, and 11 via DXVK
- Automatic UEFI GOP CPU compositing fallback

## Desktop & Shell

- Kernel-native compositing window manager with custom window theme
- Rounded corners
- Shadows
- Translucent popups
- Taskbar
- Configurable Applications menu
- `Super+Space` command palette (app launcher, window switcher, file search, calculator, shell commands, AI quick questions)
- Clipboard
- Tear-free PNG screenshots
- OS-wide Unicode font fallback
- Multi-terminal support with Tab completion
- Built-in `cmd.exe`
- `.cmd` / `.bat` / `.sh` script execution

## Storage & Filesystems

- Multi-controller NVMe, SATA (AHCI), and USB 2.0/3.x Mass Storage
- Read/write exFAT (`C:`) with read and write-back caches (only on the partition labeled `PETRAOS`)
- Other exFAT drives mounted read-only as `D:`–`K:`
- Opt-in, strictly read-only NTFS (`W:`, off by default) with Windows WOF (`XPRESS` / `LZX`) decompression
- Unified `C:\Home` user directory layout

## Networking & Wi-Fi

- IPv4, ARP, UDP, TCP, DHCP, DNS, Winsock (`ws2_32`)
- Intel Gigabit Ethernet (`e1000`/`e1000e`/`igb`) and Qualcomm Atheros / Killer E2200–E2500 Gigabit Ethernet (`alc.c`)
- Vendor-neutral 802.11 Wi-Fi stack with WPA2-PSK / AES-CCMP (hardened against KRACK, open-twin downgrade, and FragAttacks)
- Intel Wi-Fi 6 AX201/AX200 and MediaTek MT7922 / AMD RZ616 drivers
- Settings Wi-Fi UI

## Audio

- 48 kHz stereo fixed-point kernel mixer (up to 128 streams)
- WASAPI
- WinMM (`waveOut`) and XAudio 2.7 (PCM/float source voices)
- USB Audio (UAC1/UAC2)
- Intel PCH HD Audio (analog)
- GPU HDMI/DisplayPort HDA audio with monitor ELD detection and hot-plug switching

## Media & Recording

- Built-in HD screen recorder (`recorder.exe` — royalty-free VP9 via `libvpx` + Opus via `libopus` into `.webm`, GPU capture + mixed audio loopback, `Alt+F9` / `Win+Shift+R`) and Media Player (`player.exe`)

## AI & Sandboxing

- Local GGUF inference (PetraLLM on RX 6900 XT or AVX2 CPU)
- System AI Bus (`\\.\pipe\ai`)
- Petra AI Chat
- Kernel UI-tree Computer Use
- Live missing-API shim generator (`shimfix`)
- Kernel Privacy Path Tags
- Copy-on-write transactional sandboxes (`tx`)

## Dev Mode (LAN)

- Opt-in HMAC-SHA256 authenticated TCP control service (`dev on`, off by default) for file transfer, remote execution, window inspection, input injection, live PNG screenshots, and ~20-second `kexec` kernel hot-reloads over LAN

## Included Programs

| Category | Programs |
|---|---|
| **Desktop & Utilities** | File Manager (`files.exe` with multi-select & recursive copy/delete), Text Editor (`edit.exe`), Settings (`settings.exe`, including system updates), Resource Monitor (`monitor.exe` with per-process CPU/RAM/VRAM telemetry), Calculator (`calc.exe`), Clock (`clock.exe`), Paint (`paint.exe`), ZIP utility (`zip.exe`) |
| **Web & Media** | Web Browser (`browser.exe` — litehtml, QuickJS-NG, TLS, PNG/JPEG/WebP/SVG), Image Viewer (`images.exe`), Media Player (`player.exe`), HD Screen Recorder (`recorder.exe`) |
| **Development & AI** | `cmd.exe`, TinyCC C compiler (`tcc.exe`), Petra AI Chat (`chat.exe`), Local LLM engine (`petrallm.exe`), Compatibility Shim Generator (`shimfix.exe`), Computer Use CLI (`cu.exe`), Vulkan & Direct3D demos (`vkdemo.exe`, `d3d11demo.exe`) |
