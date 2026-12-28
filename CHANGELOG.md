# Changelog

## PetraOS 0.5.3

- Remove OpenH264 and FDK-AAC from `tools/packages.json`, `tools/targets.py`, and release builds; switch `recorder.exe` and `player.exe` to royalty-free **VP9 (`libvpx` v1.17.0, BSD-3-Clause) + Opus (`libopus` v1.5.2, BSD-3-Clause)** in WebM (`.webm`, `webm_io.h`) with BT.601 color space, tuned realtime CBR screen-content encoding, row multi-threading, area-box/bilinear playback scaling, and Opus audio resync
- Rewrite Intel PCH (`I217`/`I218`) sequences in `e1000.c` from FreeBSD `em(4)` (`e1000_ich8lan.c`, BSD-3-Clause), rewrite HDA HDMI/DP InfoFrame and NVIDIA PCIe coherency setup in `hda_codec.c`/`hda.c` from FreeBSD `hda(4)` and OpenBSD/NetBSD `azalia(4)` (BSD-2-Clause), and update `xhci.c` comments to cite the Intel PCH datasheet / FreeBSD `xhci_pci.c`
- Complete `THIRD_PARTY_NOTICES.md` with verbatim notices for all bundled libraries, drivers, fonts (including Inter and JetBrains Mono), certificates, and hardware definitions, add full texts in `licenses/` (`Apache-2.0`, `LGPL-2.1`, `MPL-2.0`, `OFL-1.1`) plus the TinyCC LGPL-2.1 source notice, and ship `LICENSE`, `THIRD_PARTY_NOTICES.md`, and `licenses/` in `build/esp`, the USB image partitions, and the release `.zip`
- Exclude test-only binaries from release USB images (`test_only=True` in `tools/targets.py`), build a separate release kernel (`BOOTX64-release.EFI`) without `TRUST_CAP_VMID0` for `gpu3dprobe.exe`/`ggufbench.exe`, remap Rust toolchain paths in Mesa NVK builds (`tools/build_mesa.py`), and fail `tools/mkusb_img.py` if any packaged file contains a host user path
- Harden `kexec` hot-reload and GPU quiesce: refuse reload while any AMD VMID/pin or NVIDIA context is quarantined or draining, halt GFX10 MEC via `CP_MEC_CNTL` and confirm idle, point failed-drain VMIDs at an empty page directory instead of disabling translation, bound lock waits with an `acpi_reboot()` fallback, log each commit step to screen and COM1, and warn in `petra push-os` on stale `C:\PetraOS\kexec` overlays
- Only mention `W:` in `ai_defaults.h` when NTFS is mounted, document Brave `--no-sandbox` and lack of ASLR/SMAP under Known Limits in `README.md`, and add headless VP9 + Opus WebM round-trip tests (`recorder --selftest` and `player --info`) in the QEMU suite

## PetraOS 0.5.2

- Disable NTFS (`W:`) mounting by default; add hardware-input-only user opt-in (`Just this time` / `Always` / `Cancel`) in Files and **Settings > Security**, backed by kernel-only `C:\PetraOS\config\ntfs.cfg`, while preserving the `W:` outbound-network block
- Fix AMD non-native resolution distortion by rendering to an off-screen logical surface and scaling via an RDNA 2 MEC0 bilinear compute shader while preserving native scanout timing
- Switch `petrallm` from exclusive VMID 0 compute to isolated VMID `1..7` GPUVM contexts so local AI runs concurrently with Vulkan, D3D11, and desktop workloads
- Harden VS Code and Win32/WoW64 paths (higher pipe/handle limits, clean overlapped pipe cancellation, `H_DDE0` handle separation, pinned heap backing for `GetClipboardData`/`GlobalSize`, `mscoree.dll!CLRCreateInstance`, 32-bit `NtReadFile`/`NtWriteFile`, and rate-limited ring-3 kernel warnings)
- Fix Qualcomm Atheros / Killer Ethernet (`alc.c`) recovery across `kexec` hot-reloads by quiescing DMA before reboot and forcing `MASTER_RESET` on init
- Add regression tests in `compattest`, `petrallm --selftest`, RDNA 2 shader simulation, and the QEMU console/dev test suites

## PetraOS 0.5.1

- Add Qualcomm Atheros / Killer Ethernet driver (`alc.c`, AR816x/AR817x and Killer E2200–E2500)
- Fix AMD MEC0 VMID isolation so user Vulkan/compute work no longer triggers compositor GPU faults
- Fix Brave video scrubbing (implement `WSARecvMsg`/`WSASendMsg` and reset audio `frames_played` on stream reset)
- Fix multi-process Chromium/Electron deadlocks and blank windows (async overlapped pipe write queue, 64 KB pipe buffers, `ShmObj` ownership transfer, cross-process child HWND drawing, higher IOCP cap)
- Switch bundled Brave launchers to multi-process mode (fixes hanging Google/X OAuth popups)
- Add regression tests in `compattest`, `audiotest`, and `gputest`

## PetraOS 0.5 — Initial Public Release

First public release of PetraOS, an experimental bare-metal 64-bit x86-64 UEFI operating system that runs unmodified Windows programs natively without Windows, Linux, or Wine.

### Kernel, Boot & Core Runtime
- Bare-metal x86-64 UEFI bootloader (`BOOTX64.EFI`) with a graphical boot progress screen (`Esc` toggles live file-load log).
- Multiprocessor support (ACPI MADT, up to 64 logical CPUs) with AVX, AVX2, and AVX-512 state saving (`XSAVEOPT`), 4-level paging, and a 1000 Hz preemptive scheduler with fair FIFO mutexes and priority inheritance.
- Native PE32+ (64-bit) and PE32 (32-bit WoW64) executable/DLL loader with W^X protections, relocations, TLS, and ring-3 exception delivery.
- Independently written user-mode system DLLs: `ntdll.dll` (x64 stack unwinding, SEH/VEH, heap), `ucrtbase.dll`, `vcruntime140.dll`, `msvcrt.dll` (SSE2/AVX2 memory ops, table-driven math, C++ EH & RTTI), `dwrite.dll` (DirectWrite + Unicode font fallback), `vulkan-1.dll`, `glu32.dll` (OpenGL Utility polygon tessellator), plus 32-bit `SysWOW64` counterparts.
- Broad Win32 API implementation covering files, coherent memory-mapped sections, IOCP, overlapped named pipes, fibers, registry, ConPTY (`CreatePseudoConsole`), `ReadDirectoryChangesW`, custom title bars (`WM_NCCALCSIZE`/`WM_NCHITTEST`), raw mouse/keyboard input, DirectInput 8 (`dinput8` keyboard & mouse state), and native Open/Save/Pick-Folder dialogs (`comdlg32` & COM `IFileDialog`).
- Live compatibility diagnostics and user-mode shim generator (`shimfix.exe` + **Settings > Compatibility**).
- Kernel ChaCha20 CSPRNG (`RDSEED`/`RDRAND` seeded with fast key erasure and RFC 8439 self-test) backing `ProcessPrng`, `BCryptGenRandom`, `CryptGenRandom`, `RtlGenRandom`, TCP ISNs, Dev Mode nonces, and WPA2-PSK SNonces.
- In-RAM `kexec` kernel hot-reload and opt-in HMAC-authenticated LAN Dev Mode (`dev on`, `petra push-os`, `petra screen`, `petra exec`, etc.).

### Graphics, Display & Direct3D / Vulkan
- **AMD GPU driver (`amdgpu`):** Full bare-metal Navi 21 (RX 6900 XT) bring-up via PSP 11.0.7 + SMU 11.0.7, multi-VMID GPUVM (`1..7` for Vulkan, `0` for compute), MEC0 Wave32 GPU desktop compositor, double-buffered DCN 3.0 VSync flips, and zero-copy VRAM Vulkan WSI; plus RDNA 3 Phoenix / Hawk Point (Radeon 780M/760M/740M, GFX11) support.
- **NVIDIA GPU driver (`nvgpu`):** Bare-metal Ampere GA102 (RTX 3080 Ti) bring-up with signed `r535.113.01` GSP-RM firmware, 5-level 49-bit GMMU, GPFIFO/2D/CE/3D channels, hardware-accelerated GPU desktop compositor (`FERMI_TWOD_A` + `AMPERE_DMA_COPY_B`), zero-copy VRAM Vulkan WSI for windowed and fullscreen apps, GPU bilinear resolution scaling, and NVDisplay 5.0 EDID & HDMI/DP audio.
- **Vulkan & Direct3D:** Mesa 26.3.1 RADV + ACO (`vulkan_radeon.dll`) and Mesa 26.3.1 NVK + NAK (`vulkan_nouveau.dll`), built for both 64-bit and 32-bit (`SysWOW64`), paired with DXVK for Direct3D 8, 9, 10, and 11 support.
- High-refresh display support (up to 100 Hz) and automatic CPU compositing fallback on UEFI GOP when no supported GPU is active.

### Desktop & Built-In Programs
- Kernel-native compositing desktop with custom window theme, taskbar, configurable Applications menu, `Super+Space` command palette (launcher, window switcher, file search, calculator, commands, AI quick questions), clipboard, and tear-free PNG screenshots.
- Built-in terminal and `cmd.exe` supporting Tab completion and `.cmd`, `.bat`, and `.sh` scripts.
- Included apps: File Manager (`files.exe` with multi-select and recursive copy/delete), Text Editor (`edit.exe`), Web Browser (`browser.exe` powered by litehtml, QuickJS-NG, TLS, WebP/SVG/PNG/JPEG), Image Viewer (`images.exe`), Media Player (`player.exe`), HD Screen Recorder (`recorder.exe` with OpenH264 + FDK-AAC + audio loopback), Paint (`paint.exe`), Calculator (`calc.exe`), Clock (`clock.exe`), Resource Monitor (`monitor.exe` with per-process CPU/RAM/VRAM telemetry), Settings (`settings.exe`), ZIP utility (`zip.exe`), and TinyCC C compiler (`tcc.exe`).

### AI-Native OS Features
- System AI Bus (`\\.\pipe\ai`) backed by local GGUF models (`petrallm` on AMD RX 6900 XT RDNA 2 shaders or AVX2 CPU, tested with Qwen 2.5 and Qwen4-35B-A3B) or optional cloud providers (OpenAI, Anthropic, Google Gemini, custom HTTP).
- Petra AI Chat (`chat.exe`) with conversation history, token/context stats, and `Super+Space` quick answers.
- Kernel-native Computer Use (`PetraUiTreeQuery` / `PetraUiSendInput` / `cu.exe`) that reads live window text and controls directly without screenshots, guarded by per-action user permissions and UIPI.
- Copy-on-write transactional sandboxes (`tx run/diff/commit/discard`) with configurable network isolation and taskbar commit/discard controls.
- Privacy Path Tags protecting `W:\`, `C:\private`, and user-configured folders by blocking outbound network access for any process that reads them and forcing related AI queries to stay local.
- Global AI off switch and full prompt/permission controls in Settings.

### Hardware, Storage, Networking & Audio
- **Storage & Filesystems:** Multi-controller NVMe, SATA AHCI, and USB 2.0/3.x Mass Storage; read/write exFAT (strictly restricted to partitions labeled `PETRAOS`) and strictly read-only NTFS (`W:`) with WOF decompression.
- **USB:** Multi-controller xHCI (USB 3.x/2.x), hubs, HID keyboards & mice, runtime hotplug, and USB Audio.
- **Networking:** IPv4, ARP, UDP, TCP, DHCP, DNS; Intel `e1000`/`e1000e`/`igb` Ethernet driver; vendor-neutral 802.11 Wi-Fi stack with WPA2-PSK / AES-CCMP and Intel Wi-Fi 6 AX201/AX200 driver + Settings Wi-Fi UI.
- **Audio:** 48 kHz integer kernel mixer (WASAPI, WinMM & XAudio 2.7 PCM voices), USB Audio (UAC1/UAC2), Intel HD Audio analog codecs, and GPU HDMI/DisplayPort audio with monitor ELD detection.
