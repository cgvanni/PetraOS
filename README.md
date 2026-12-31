<div align="center">

# PetraOS

**An operating system that runs Windows programs**

![Version 0.6.1](https://img.shields.io/badge/version-0.6.1-blue)
![Status: Experimental](https://img.shields.io/badge/status-experimental-orange)
[![License: PolyForm Noncommercial 1.0.0](https://img.shields.io/badge/license-PolyForm%20Noncommercial%201.0.0-green)](LICENSE)
[![Ko-fi](https://img.shields.io/badge/Ko--fi-cgvanni-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/cgvanni)

[Run from USB](#run-from-usb) · [Try It in QEMU](#try-it-in-qemu) · [Install (Optional)](#optional-install-on-an-internal-drive) · [How It Works](#how-it-works) · [Windows Programs](#windows-program-compatibility) · [Hardware](#hardware-support) · [AI](#petra-ai) · [Build](#build-from-source) · [Built with AI](#built-with-ai) · [All Features](docs/FEATURES.md)

</div>

PetraOS is an x86-64 UEFI operating system written in C, C++, and assembly. It runs unmodified Windows programs using its own kernel and its own implementation of the Windows API, without Windows, Linux, Wine, or a virtual machine. 3D graphics use Mesa and DXVK.

> [!WARNING]
> **Experimental software.** Many Windows programs still do not work, and only some hardware is supported. Do not use PetraOS for important or confidential data.

## Overview

- **Windows programs:** runs 64-bit and 32-bit (WoW64) `.exe` and `.dll` files. The Win32 API, the C/C++ runtime, and core DLLs such as `ntdll` were written for PetraOS.
- **GPU drivers:** PetraOS has its own kernel drivers for AMD and NVIDIA cards. Vulkan comes from Mesa (RADV and NVK), and Direct3D 8–11 from DXVK.
- **Desktop:** a GPU-composited window manager, a `Super+Space` command palette, and more than 15 built-in apps, including a file manager, web browser, media player, and screen recorder.
- **AI:** run GGUF models locally with PetraLLM, or use an API you choose. With your permission, the AI can also operate your programs.
- **Networking and audio:** a TCP/IP stack with Gigabit Ethernet and Wi-Fi 6 (WPA2), plus USB, HD Audio, and HDMI/DisplayPort sound.
- **Storage:** NVMe, SATA, and USB drives. PetraOS runs on exFAT, mounts other exFAT drives read-only, and can read NTFS drives if you turn that on.
- **Run from USB or install:** run it from a USB drive without installing it, or install it on a spare PC. Installed systems get signed updates, and can return to the previous version if a new one fails to start.

See the [full feature list](docs/FEATURES.md) for more.

## How It Works

The kernel loads a Windows program with its own PE loader and links it to PetraOS's versions of the Windows DLLs. Most Win32 calls, such as windows, files, sound, and networking, are handled in the kernel. The C/C++ runtime and exception handling run in user mode.

For 3D, DXVK translates Direct3D to Vulkan, and the Mesa drivers talk to PetraOS's GPU drivers through a backend written for this OS. [Architecture](docs/ARCHITECTURE.md) explains each part.

## Run from USB

This is the recommended way to try PetraOS. It runs from the USB drive, and nothing is installed on your PC.

1. Download `PetraOS-0.6.1-live.img.zip` from [Releases](https://github.com/cgvanni/PetraOS/releases) and extract the `.img` file.
2. Write it to a USB drive (4 GB or larger) with [Rufus](https://rufus.ie/) or [balenaEtcher](https://etcher.balena.io/). This erases the USB drive.
3. **NVIDIA GPU or Intel Wi-Fi only:** add the missing firmware, as shown below. AMD GPU and MediaTek Wi-Fi firmware is already included.
4. In your PC's UEFI settings, turn off **Secure Boot** and **IOMMU** (Intel VT-d or AMD-Vi).
5. Start the PC from the USB drive.

To update, write a newer live image to the USB drive. This also erases any files you saved on it, so copy them off first.

### Add Firmware, Brave, or VS Code

These commands need [Python](https://www.python.org/) 3.12 or newer and a copy of this repository. Windows shows the USB drive's `PETRAOS` partition as a drive letter, here `E:`. Run only the lines you need:

```bat
:: NVIDIA RTX 3080 / 3080 Ti / 3090
python tools\prep_baremetal.py --data-drive E: --gpu ga102

:: Intel Wi-Fi
python tools\prep_baremetal.py --data-drive E: --wifi

:: Brave and VS Code
python tools\prep_baremetal.py --data-drive E: --brave --vscode
```

To start Brave or VS Code, open Terminal in PetraOS and type `brave` or `vscode`.

## Try It in QEMU

You can also run the live image in [QEMU](https://www.qemu.org/).

Since QEMU is an emulator, it will run much slower than on hardware, and there is no GPU acceleration, so games and Vulkan programs will not run properly. It is enough to look around the desktop and try the built-in apps.

1. Install QEMU for Windows: `winget install SoftwareFreedomConservancy.QEMU`
2. Download and extract the live image, as in step 1 of [Run from USB](#run-from-usb).
3. Open Command Prompt in the folder with the `.img` file and run:

```bat
set "QEMU=C:\Program Files\qemu"
copy "%QEMU%\share\edk2-i386-vars.fd" petra-vars.fd

"%QEMU%\qemu-system-x86_64.exe" -machine q35 -cpu max -smp 4 -m 4G -vga none -device VGA,vgamem_mb=16 ^
  -drive if=pflash,format=raw,readonly=on,file="%QEMU%\share\edk2-x86_64-code.fd" ^
  -drive if=pflash,format=raw,file=petra-vars.fd ^
  -drive file=PetraOS-0.6.1-live.img,format=raw,if=none,id=live -device nvme,drive=live,serial=petra ^
  -netdev user,id=n0 -device e1000e,netdev=n0
```

Files you save in PetraOS are kept in the `.img` file.

## Optional: Install on an Internal Drive

You do not need to install PetraOS to use it. The USB drive runs the full system.

> [!CAUTION]
> **Only install PetraOS on a spare PC, not one you rely on.** It is new, experimental software, and you could lose data.
>
> The installer erases everything on the drive you choose, including Windows if it is there. PetraOS cannot share a drive with another operating system. Back up anything you want to keep, and unplug any other drives with important files before you start.

Run PetraOS from USB first to check that it works on that PC. Then:

1. Write `PetraOS-0.6.1-installer.img.zip` to a USB drive, following the same steps as above, including any firmware your PC needs.
2. Start the PC from it and choose an NVMe or SATA drive of at least 2 GB. Nothing is erased until you type `ERASE` to confirm.

The installer does not copy Brave or VS Code. Extract their portable Windows x64 zips to `C:\Brave\` and `C:\VSCode\` on the installed system instead.

To update an installed system, open **Settings > Updates**. PetraOS checks GitHub for a new release and verifies its signature and checksum before writing anything. You can also go back to the previous version from the same page.

## Build from Source

PetraOS builds on Windows with Visual Studio Build Tools, and you can run it in QEMU without a spare PC. See [Building PetraOS](docs/BUILDING.md) for the requirements, commands, GPU drivers, and making your own USB images.

## Windows Program Compatibility

These unmodified Windows programs have been run on PetraOS, though some of their features may still fail:

| Category | Programs |
|---|---|
| **Browsers** | Brave (GPU-accelerated through Vulkan), Pale Moon |
| **Development** | Visual Studio Code with its integrated terminal; 64-bit installers for Rust, Go, and Qt 6 |
| **Graphics and games** | Aseprite, World of Warcraft (32-bit, DXVK), Cube World (32-bit, DXVK), games made with Rust and Bevy |
| **Databases** | SQLite, DB Browser for SQLite |

| Type of program | Status |
|---|---|
| 64-bit and 32-bit Windows programs | Supported, depending on the Windows functions they use |
| Vulkan 1.4 | Supported on the GPUs listed below |
| Direct3D 8–11 | Experimental, through DXVK |
| Direct3D 12 | Not supported |
| Windows kernel drivers | Not supported |

If a program fails because of a missing Windows function, **Settings > Compatibility** shows which one and can generate a shim DLL for it.

## Hardware Support

You need an x86-64 PC with UEFI firmware, with Secure Boot and IOMMU turned off.

| | Tested on real hardware | Not supported |
|---|---|---|
| **Graphics** | AMD RX 6900 XT (Navi 21), AMD Radeon 780M (RDNA 3), NVIDIA RTX 3080 Ti (GA102) | Intel GPUs and most other AMD and NVIDIA cards. The desktop still works, drawn by the CPU. |
| **Wi-Fi** | Intel AX201, MediaTek MT7922 / AMD RZ616 | Realtek, Qualcomm, Broadcom, Intel AX210 and newer, WPA3 |
| **Ethernet** | Killer E2200 | Realtek, Broadcom, Intel I219 and newer |
| **Storage** | NVMe, SATA (AHCI), USB 2.0/3.x | Hardware RAID, Intel RST |
| **Audio** | USB Audio, Intel HD Audio, HDMI/DisplayPort | Microphones |

Bluetooth is not supported. Other models with the same chips, such as the RX 6800 and RTX 3090, are implemented but untested. See the [full hardware list](docs/HARDWARE.md) before you start.

## Petra AI

The AI features are optional, and you can turn them all off in **Settings**.

- **Local models:** PetraLLM is PetraOS's own inference engine. It runs GGUF files on an RX 6900 XT through custom shaders, or on the CPU with AVX2, and has been tested with Qwen models.
- **Cloud models:** OpenAI, Anthropic, Google Gemini, or any custom HTTP endpoint.
- **Computer use:** the AI reads windows, controls, and text from the kernel's UI tree instead of screenshots. It can click, type, edit files, and run commands.
- **Permissions:** each kind of action is set to *Ask* by default. You can change it to *Allow* or *Off*.
- **Protected folders:** the kernel cuts off network access for any program that reads a folder you marked as private, until that program exits.
- **Sandboxes:** `tx run` starts a program in a copy-on-write sandbox, with network access blocked by default. You then review its file changes and keep or discard them.

More in [Petra AI](docs/AI.md).

## Known Limits

- **Security:** The built-in browser does not enforce the same-origin policy, Chromium-based programs (VS Code, Brave) currently run without their sandbox (`--no-sandbox`), the kernel does not yet implement ASLR or SMAP, and the OS is early experimental software. Do not enter passwords or sensitive data.
- **Networking:** IPv4 only (no IPv6); Wi-Fi supports WPA2-PSK only (no WPA3).
- **Audio:** Playback only (no microphone recording).
- **Memory:** No swap/page file.
- **Filesystem:** exFAT has no journal; unexpected power loss can corrupt recent writes.

## Built with AI

PetraOS started as a private, personal project. I wanted to see if I could make a Windows-compatible OS that runs local AI models while using as few resources as possible.

I direct the development of PetraOS and set the standards for its code. Gemini wrote most of that code, and Claude checks changes against those standards.

- **Direction:** I decide what gets built, set the architecture, and debug problems.
- **Process:** I outlined the steps that changes go through: implement, test on hardware, review, fix, and run the test suite.
- **Coding style:** I set the style guidelines. How closely the code follows them still varies across the project.
- **Code review:** Claude checks changes for bugs, security, performance, architecture, and missing behavior, often over several rounds. I have the final say on what it finds. I also review as much of the code as I can myself, but not every line.
- **Testing:** I test on my own PCs, which are the ones listed as tested under [Hardware Support](#hardware-support). An automated test suite also runs PetraOS in QEMU before every commit.

There has been no independent audit. If you find a bug or code that looks wrong, please [open an issue](https://github.com/cgvanni/PetraOS/issues).

## Documentation

- [Features](docs/FEATURES.md): everything that is implemented
- [Hardware](docs/HARDWARE.md): tested, untested, and unsupported devices
- [Petra AI](docs/AI.md): models, permissions, and privacy
- [Building](docs/BUILDING.md): building from source and making USB drives
- [Architecture](docs/ARCHITECTURE.md): how the system works inside
- [Changelog](CHANGELOG.md): what changed in each release

## License

PetraOS is licensed under the [PolyForm Noncommercial License 1.0.0](LICENSE) (`Copyright 2026 cgvanni`). You may use, modify, and share it for noncommercial purposes, including personal use, research, and education. For commercial use, contact [licensing@petraos.org](mailto:licensing@petraos.org) about a separate license. Third-party licenses and notices are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and `licenses/`, and are included in every release.
