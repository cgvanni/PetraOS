# Hardware Support

**Minimum requirement:** An x86-64 PC with UEFI firmware (Secure Boot and IOMMU disabled). Regular QEMU testing runs down to 1 GB RAM.

> [!NOTE]
> With any unsupported GPU, PetraOS still boots to the desktop using the UEFI GOP framebuffer and CPU compositing.

## Proven Supported Hardware (Verified on Real Bare-Metal PCs)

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

## Theoretically Supported Hardware (Drivers & PCI IDs Implemented, Untested on Real Silicon)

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

## Unsupported Hardware

| Component | Unsupported Hardware | Notes |
|---|---|---|
| **GPUs** | Intel GPUs (integrated & Arc), non-GA102 NVIDIA GPUs (RTX 3060/3070 GA104/GA106, Turing, Ada, Blackwell, older), other AMD GPUs (Navi 22/23/24, discrete RX 7000, Polaris, Vega) | Falls back to UEFI GOP display with CPU compositing |
| **Ethernet** | Intel I219 and newer (I225/I226), Realtek, Broadcom, Aquantia/Marvell | No driver currently included |
| **Wireless** | Realtek, Qualcomm, Broadcom, and other MediaTek Wi-Fi, Intel AX210/AX211/BE200 (Gen3+), WPA3, Bluetooth | Only Intel 22000-series Gen2 and MediaTek MT792x Wi-Fi (WPA2-PSK) is supported |
| **Audio** | Microphone / audio input capture, non-HDA PCI sound cards | Playback only |
| **Platform / Boot** | Legacy BIOS (non-UEFI), ARM64, hardware RAID / Intel RST, Secure Boot or IOMMU (VT-d / AMD-Vi) enabled | Requires x86-64 UEFI with Secure Boot & IOMMU off |

## Firmware Folders

The USB images already include AMD GPU and MediaTek MT7922 firmware, and `tools\prep_baremetal.py` can download the rest. To copy firmware by hand, put it in these folders on the `PETRAOS` partition (`C:`):

- **AMD GPUs** (`navi21`, `phoenix`, `phoenix2`): `C:\PetraOS\firmware\amdgpu\`
- **NVIDIA Ampere GA102 GPUs** (`ga102`): `C:\PetraOS\firmware\nvidia\ga102\gsp\`
- **Intel Wi-Fi 6 (AX201 / AX200):** `C:\PetraOS\firmware\iwlwifi\iwlwifi-*-77.ucode`
- **MediaTek Wi-Fi (MT7922):** `C:\PetraOS\firmware\mediatek\`
