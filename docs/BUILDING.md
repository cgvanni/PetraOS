# Building PetraOS

## Requirements (Windows Host)

- **Visual Studio Build Tools** with the *"Desktop development with C++"* workload (MSVC + Windows SDK + Ninja)
- **Python 3.12+**
- **QEMU for Windows**
- *(Optional)* **NASM** (for x86-64 SIMD assembly acceleration in `libvpx`), **Meson** + `glslang` + `winflexbison` (for building Mesa RADV), plus **Rust (`rustc` / `cbindgen` / `bindgen-cli`) + LLVM/libclang** (for building Mesa NVK)

## Build & Run

From Command Prompt in the repository root:

```bat
petra setup
petra build
petra run
```

- `petra setup` checks your toolchain and downloads third-party packages into `third_party/`.
- `petra build` (or `build.cmd`) runs static source checks (`tools\check_rules.py`) and builds the kernel, system DLLs, and built-in apps into `build\esp\`.
- `petra check` runs the static source checks standalone (`--all`, `--self-test`, `--update-baseline` to tighten resolved entries, or `--accept-baseline` to record explicitly approved new exceptions). It checks for new raw Windows status/error numbers outside shared headers (`/* not-status: <reason> */` opt-out for non-status hex literals or hardware register defines) and warns on hand-written files over 2,000 lines. Reviewed Win32 stubs in `kernel/win32/win32_table.c` use `STUB(dll, name, handler, reason)` (reason required at compile time), while unreviewed legacy stubs use `STUB_UNREVIEWED(dll, name, handler)`.
- `petra run` (or `run.cmd`) boots PetraOS in QEMU with an 8 GB sparse exFAT disk image (`local\disk.img`).
- `petra test` runs the headless QEMU regression suite and RDNA 2 Wave32 shader simulator.
- `petra help` lists all commands and environment options (`PETRA_CPUS`, `PETRA_MEM`, `QEMU_DIR`, etc.).

## Building Mesa Vulkan Drivers (RADV / NVK)

Hardware Vulkan drivers for bare-metal GPUs are built separately with `tools\build_mesa.py`:

```bat
:: AMD RADV (64-bit and 32-bit SysWOW64)
python tools\build_mesa.py --driver radv --arch both

:: NVIDIA NVK (64-bit and 32-bit SysWOW64; requires Rust + cbindgen + bindgen + libclang)
python tools\build_mesa.py --driver nvk --arch both

:: Build both drivers for both architectures
python tools\build_mesa.py --driver all --arch both
```

## Make a USB Drive from Your Build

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

## LAN Dev Mode (Optional)

To push updated kernels and apps over your local network instead of moving a USB stick back and forth, run `dev on` at the PetraOS console (off by default). From your dev PC, set `PETRA_DEV_HOST` and `PETRA_DEV_KEY` (or store them in `local\settings.txt`) and run `petra push-os` to upload and hot-reload the kernel in RAM via `kexec`.
