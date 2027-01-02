# Changelog

## PetraOS 0.6.2-dev

- Added standard Windows menu bars, cascading drop-down submenus, and
  right-click context menus for both 64-bit and 32-bit Windows programs, with
  menus loaded from program resources or built at run time, mouse hover and
  drag selection, keyboard navigation (`Alt`, `Alt`+letter, `F10`, arrow keys,
  `Enter`, and `Esc`), check marks, radio items, disabled items, and shortcut
  labels. Verified in QEMU and with 64-bit and 32-bit compatibility tests on an
  AMD Radeon 780M PC.
- Added support for Windows icons and bitmaps loaded from program resources or
  memory, blinking text carets, mouse hover and leave tracking, and standard
  window scroll bars across both 64-bit and 32-bit Windows programs. Verified in
  QEMU; not verified on hardware.
- Added support for Windows path, URL, color, network-status (`sensapi.dll`),
  and PE header helpers, ring-3 common-control window subclassing, keyboard
  accelerator tables, deferred multi-window positioning, window scrolling and
  scroll-bar queries, hatched brushes, and ANSI/wide text measurement and
  drawing across both 64-bit and 32-bit Windows programs.
- Added documented failure responses for unimplemented printing, IME, buffered
  theme-animation, file-stream, menu, and image-list APIs so Windows programs
  that import them can start and fall back cleanly instead of failing to load.
- Improved 32-bit Windows application and installer compatibility so the 32-bit
  7-Zip installer runs through setup, 7-Zip command-line archiving and file
  manager launch cleanly, and the Notepad++ installer wizard completes and
  installs Notepad++.
- Fixed 32-bit dialog message dispatch, control subclassing, child dialog
  layout, dialog extra storage, and several 32-bit Windows API structure and
  output-pointer mismatches that previously caused hangs or stack corruption.
- Added combo-box item storage and keyboard/click selection, standard Windows
  common-control class aliases, unique temporary-file creation, integer `.ini`
  reads, real token-membership checks for standard user groups, and file-dialog
  title and filter-index outputs.
- Added HDMI resolution and refresh-rate switching up to 4K at 60 Hz (HDMI 1.4
  and HDMI 2.0) and fixed HDMI audio on AMD Radeon 780M systems, with automatic
  15-second revert if a new mode is not confirmed. 1080p at 60 Hz and 24 Hz,
  720p at 60 Hz, automatic revert, and HDMI audio were verified on an AMD
  Radeon 780M PC connected to a 4K HDMI TV; 4K at 60 Hz was exercised remotely
  on the same PC (screenshot and audio verified) and is pending a visual panel
  check.

## PetraOS 0.6.1

- Hardened kernel memory below 4 GB so kernel code is read-only and kernel data
  cannot be executed, and turned on SMEP on CPUs that support it (including
  across hot reloads). Verified on an AMD Radeon 780M PC and in QEMU.
- Encrypted saved secrets and protected memory buffers using a per-installation
  key that programs cannot read directly, while continuing to read older
  unencrypted profiles from Brave and VS Code.
- Implemented real byte-range file locking so two programs cannot overwrite the
  same locked range in shared files (such as SQLite databases), releasing locks
  automatically when handles close or programs exit.
- Fixed data loss when a program exits without unmapping a modified
  memory-mapped file larger than 16 MB; all dirty views are now written back on
  exit.
- Implemented real `.ini` file reading and writing so program settings stored in
  `.ini` files are saved instead of lost.
- Blocked renaming a parent folder that contains a privacy-protected subfolder
  so folder protection cannot be stripped by moving an ancestor directory.
- Fixed a hang when programs pass complex multi-wildcard patterns to Windows
  filename matching.
- Fixed Windows security identity and validation checks: named-pipe peer process
  IDs now report the real process at the other end, well-known SID lookups
  return the requested group instead of Everyone, privilege and authorization
  checks no longer claim every access is granted, pipe impersonation reports
  unsupported instead of succeeding, and certificate validity dates are now
  checked against the current date.
- Added real Ctrl+C / Ctrl+Break handler support for console programs so apps
  can catch interrupts and clean up before exiting, and wired `cmd.exe` to use
  it instead of a kernel special case.
- Made VS Code's integrated terminal work out of the box by routing
  `C:\Windows\System32\cmd.exe` (and `Sysnative`/`SysWOW64`) to PetraOS
  `cmd.exe` and configuring it in `prep_baremetal.py --vscode`.
- Fixed browser file downloads failing with "Something went wrong" in Brave by
  implementing Windows COM `IFileOperation` (`MoveItem`, `CopyItem`,
  `RenameItem`, `DeleteItem`) used to finalize downloaded files.
- Added real thread suspension/resumption and alertable user-APC delivery.
- Moved Windows security descriptor and access-list handling to real ring-3
  implementations in both 64-bit and 32-bit `ntdll.dll`.
- Enforced DLL search-directory restrictions and stopped reporting unapplied
  process mitigation policies as enabled.
- Added real 32-bit C++ `dynamic_cast`, `typeid`, and exception handling for
  32-bit Windows programs.
- Added logging of Win32 stub API calls (once per program and function in the
  boot log) and a `stubs` shell command to view them.

## PetraOS 0.6.0

- Improved certificate checks in the browser.
- Fixed GPU hangs when loading into 3D games (such as World of Warcraft) on
  AMD Radeon 780M graphics, and aligned RDNA 3 scratch-memory and APU page
  settings in the 64-bit and 32-bit Vulkan drivers. Verified on an AMD Radeon
  780M PC.
- Added an Updates page in Settings (under System) that checks GitHub on click,
  verifies the release signature and checksum before writing anything, installs
  updates into the spare A/B system slot, and lets you roll back if needed.
  Running from USB shows a notice instead of offering updates. Verified on an
  AMD Radeon 780M PC updating over Wi-Fi into Slot B on a 1 TB internal NVMe
  drive (using a local signed test feed); GitHub HTTPS download and
  failure/rollback paths have only been tested in QEMU so far.
- External exFAT drives (USB sticks, external SSDs, and secondary drives) now
  mount read-only as `D:` through `K:` so you can browse and copy files from
  them in Files and the shell. Verified on an AMD Radeon 780M PC with a 1 TB
  USB SSD and a USB flash drive.
- Added a full-screen installer that erases a chosen internal drive, installs
  PetraOS and bundled firmware, checks every copied file, and makes the drive
  bootable. Verified on an AMD Radeon 780M PC installing from USB onto a 1 TB
  internal NVMe drive; SATA and failure-recovery paths have only been tested in
  QEMU so far.
- Added the A/B installed drive layout with automatic rollback if a new system
  fails to start, a separate Installer USB image alongside the Live USB image,
  and bundled AMD GPU and MediaTek Wi-Fi firmware with their vendor licences
  (NVIDIA and Intel firmware are not included). Not yet tested on real hardware
  (QEMU only so far).
- Improved safety for running `C:` on internal NVMe and SATA drives: file data
  is now flushed to the drive before directory entries are updated so a power
  cut cannot leave entries pointing at unwritten data, slow or stuck drives get
  longer timeouts and reset recovery before being disabled, and booting with
  more than one `PETRAOS` drive mounts the one you booted from (refusing if
  unclear). USB boot and hot reload were verified on real hardware; NVMe/SATA
  power-cut, slow-drive, and multi-drive selection have only been tested in QEMU
  so far.
- Enabled HDMI audio output on AMD Radeon 780M and RX 6900 XT graphics cards
  (verified on Radeon 780M; not yet tested over HDMI on RX 6900 XT).
- Completed AMD Radeon 780M graphics support, including the GPU desktop
  compositor, Vulkan, and Direct3D games.
- Added Wi-Fi support for MediaTek MT7922 / AMD RZ616 wireless cards (2.4 GHz
  and 5 GHz). Firmware is downloaded by `prep_baremetal.py --wifi`.
- Fixed Vulkan games slowing down and showing torn or leftover images when
  maximized on AMD graphics cards. This affected PCs without Resizable BAR.
- Fixed kernel panic on program start on AMD CPUs.

## PetraOS 0.5.3

- The screen recorder now saves `.webm` files (VP9 video, Opus audio), and
  Media Player plays them. MP4 files no longer play.
- OpenH264 and FDK-AAC are no longer included.
- Hot reload (`push-os`) now makes sure GPU work has stopped before switching
  kernels, and restarts the PC if it can't.
- Intel I217/I218 Ethernet and HDMI/DisplayPort audio now follow the FreeBSD
  drivers. The I217/I218 change has not been tested on real hardware yet.
- The release image no longer includes test programs.
- Third-party notices are complete, and the licence texts are included in the
  image and the download.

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
