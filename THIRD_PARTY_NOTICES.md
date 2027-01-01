# Third-Party Notices

PetraOS is original code licensed under the [PolyForm Noncommercial License 1.0.0](LICENSE) (`Required Notice: Copyright 2026 cgvanni`).

This file lists every third-party hardware definition, statically linked library, prebuilt driver/runtime, certificate bundle, font, and hardware firmware blob included in the repository or in PetraOS release images (`build/esp`, `PetraOS-*-live.img.zip`, and `PetraOS-*-installer.img.zip`). Full texts of longer licenses (`Apache-2.0`, `ISC`, `LGPL-2.1`, `MPL-2.0`, `OFL-1.1`, `LICENSE.amdgpu`, and `LICENCE.mediatek`) are included in the `licenses/` directory distributed alongside this file.

Bundled AMD and MediaTek hardware firmware files are distributed unmodified under their own vendor licenses (`licenses/LICENSE.amdgpu` and `licenses/LICENCE.mediatek`) and are **not** covered by the PetraOS PolyForm Noncommercial License 1.0.0.

---

## 1. Kernel Hardware Definitions (Source Repository)

### AMD GPU Hardware Definitions, Clear-State & Golden Register Tables (MIT License)

Files: `kernel/gpu/amdgpu_cs10.h`, `kernel/gpu/amdgpu_cs11.h`, golden register tables and Phoenix/GFX11 hardware register definitions in `kernel/gpu/amdgpu.{h,c}`, `kernel/gpu/amdgpu_int.h`, `kernel/gpu/amdgpu_psp.c`, `kernel/gpu/amdgpu_smu.c`, `kernel/gpu/amdgpu_compute.c`, `kernel/gpu/amdgpu_display.c`, `kernel/gpu/amdgpu_hdmi.c`, and GFX11 ISA opcodes in `tools/rdna2/{asm,sim}.py`

Derived from or cross-checked against MIT-licensed Linux `drivers/gpu/drm/amd/` (`clearstate_gfx10.h`, `clearstate_gfx11.h`, `gfx_v10_0.c`, `gfx_v11_0.c`, `gmc_v11_0.c`, `gfxhub_v3_0.c`, `mmhub_v3_0_1.c`, `amdgpu_ucode.c`, `amdgpu_psp.c`, `amdgpu_vm.h`, `amdgpu_vm_pt.c`, `v11_structs.h`, `atomfirmware.h`, `ObjectID.h`, `gc_11_0_0_{offset,sh_mask,default}.h`, `mmhub_3_0_1_{offset,sh_mask}.h`, `nbio_7_7_0_{offset,sh_mask}.h`, `mp_13_0_4_offset.h`, `smu_v13_0_4_ppsmc.h`, `smu13_driver_if_v13_0_4.h`, `dcn_3_0_0_offset.h`, `dcn_3_1_4_{offset,sh_mask}.h`, `display/dc/dce/dce_audio.c`, `display/dc/dce/dce_i2c_hw.c`, `dcn30_afmt.c`, `dcn31_afmt.c`, `dcn30_vpg.c`, `dcn10_stream_encoder.c`, `dcn10_link_encoder.c`, `dcn30_dio_stream_encoder.c`, `dcn31_dio_link_encoder.c`, `dcn314_dio_stream_encoder.c`, `dcn314_dccg.c`, `display/dc/link/link_dpms.c`, `display/dc/link/hwss/link_hwss_dio.c`, `display/dc/link/protocols/link_ddc.c`, `display/dc/clk_mgr/dcn314/dcn314_smu.{c,h}`, `display/dc/clk_mgr/dcn314/dcn314_clk_mgr.c`, `display/dc/dml/dcn314/display_rq_dlg_calc_314.c`, `display/dc/bios/command_table2.c`, `display/dc/bios/command_table_helper2.c`, `display/dmub/inc/dmub_cmd.h`, `display/dmub/src/dmub_dcn31.c`, `display/dmub/src/dmub_dcn314.c`, `display/dmub/src/dmub_srv.c`) and Mesa 26.3.1 ACO (`src/amd/compiler/aco_opcodes.py`, `aco_assembler.cpp`):

```text
Copyright 2019 Advanced Micro Devices, Inc.
Copyright 2021 Advanced Micro Devices, Inc.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
OTHER DEALINGS IN THE SOFTWARE.
```

### NVIDIA Ampere GSP-RM & Nouveau Hardware Definitions (MIT License)

Files: `kernel/gpu/nvgpu.h`, `kernel/gpu/nvgpu_int.h`, `kernel/gpu/nvgpu_gsp.c`, `kernel/gpu/nvgpu_display.c`, `kernel/gpu/nvgpu_vm.c`, `kernel/gpu/nvgpu_gr.c`, `kernel/gpu/nvgpu_fifo.c`, `kernel/gpu/nvgpu_comp.c`

Hardware class IDs, register offsets, and GSP-RM r535.113.01 ABI structures cross-checked against Linux Nouveau (`drivers/gpu/drm/nouveau/`) and NVIDIA `open-gpu-kernel-modules`:

```text
Copyright 2018-2023 Red Hat Inc.
Copyright (c) 2022-2023 NVIDIA Corporation

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
OTHER DEALINGS IN THE SOFTWARE.
```

### Intel Wi-Fi 6 (AX201 / AX200) Firmware ABI Definitions (BSD-3-Clause / ISC)

Files: `kernel/wifi/iwl_ax201_reg.h`

Hardware register offsets and MVM API-77 firmware command structures cross-checked against Intel's dual-licensed `iwlwifi` firmware API headers (`GPL-2.0 OR BSD-3-Clause`, used here under BSD-3-Clause) and OpenBSD `iwx(4)` (ISC):

```text
Copyright (C) 2012-2024 Intel Corporation
Copyright (c) 2014-2024 Stefan Sperling <stsp@openbsd.org>

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.
3. Neither the name of the copyright holder nor the names of its contributors
   may be used to endorse or promote products derived from this software
   without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
```

### FreeBSD Intel Gigabit Ethernet PCH (I217 / I218) Sequences (BSD-3-Clause)

Files: `kernel/drivers/e1000.c`

PCH LANPHYPC toggle, PHY initialization, and MAC reset sequences rewritten from FreeBSD's Intel `em(4)` driver (`sys/dev/e1000/e1000_ich8lan.c`):

```text
Copyright (c) 2001-2020, Intel Corporation
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

 1. Redistributions of source code must retain the above copyright notice,
    this list of conditions and the following disclaimer.

 2. Redistributions in binary form must reproduce the above copyright
    notice, this list of conditions and the following disclaimer in the
    documentation and/or other materials provided with the distribution.

 3. Neither the name of the Intel Corporation nor the names of its
    contributors may be used to endorse or promote products derived from
    this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
```

### FreeBSD HD Audio HDMI/DP InfoFrame & PCIe Snoop Sequences (BSD-2-Clause)

Files: `kernel/drivers/hda.c`, `kernel/drivers/hda_codec.c`

HDMI/DisplayPort Audio InfoFrame DIP verb sequence and NVIDIA PCIe snooping setup derived from FreeBSD `hda(4)` (`sys/dev/sound/pci/hda/hdaa.c`, `sys/dev/sound/pci/hda/hdac.c`):

```text
Copyright (c) 2006 Stephane E. Potvin <sepotvin@videotron.ca>
Copyright (c) 2006 Ariff Abdullah <ariff@FreeBSD.org>
Copyright (c) 2008-2012 Alexander Motin <mav@FreeBSD.org>
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:
1. Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
SUCH DAMAGE.
```

### OpenBSD / NetBSD Azalia HD Audio Coherency Definitions (BSD-2-Clause)

Files: `kernel/drivers/hda.c`

NVIDIA HDA stream coherency PCI configuration register definitions (`0x4C`/`0x4D`) cross-checked against OpenBSD/NetBSD `azalia(4)` (`sys/dev/pci/azalia.c`):

```text
Copyright (c) 2005 The NetBSD Foundation, Inc.
All rights reserved.

This code is derived from software contributed to The NetBSD Foundation
by TAMURA Kent.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:
1. Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
```

### FreeBSD Intel xHCI PCH Port-Routing Sequence (BSD-2-Clause)

Files: `kernel/drivers/xhci.c`

Intel PCH USB 2.0/3.0 EHCI-to-xHCI port routing (`XUSB2PR` / `USB3_PSSEN`) cross-checked against Intel PCH datasheets and FreeBSD `sys/dev/usb/controller/xhci_pci.c`:

```text
Copyright (c) 2010-2022 Hans Petter Selasky

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:
1. Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
SUCH DAMAGE.
```

### Qualcomm Atheros AR816x/AR817x / Killer E2x00 Ethernet Definitions (BSD-2-Clause)

Files: `kernel/drivers/alc.c`

Hardware register offsets, PHY initialization sequences, and silicon errata workarounds derived from FreeBSD `alc(4)` (`sys/dev/alc/if_alc.c`, `sys/dev/alc/if_alcreg.h`):

```text
Copyright (c) 2009, Pyun YongHyeon <yongari@FreeBSD.org>
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:
1. Redistributions of source code must retain the above copyright
   notice unmodified, this list of conditions, and the following
   disclaimer.
2. Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
SUCH DAMAGE.
```

### MediaTek MT7922 / MT7921 (Connac2) Wi-Fi Definitions & Sequences (ISC License)

Files: `kernel/wifi/mt7922_reg.h`, `kernel/wifi/mt7922_mcu.inl`, `kernel/wifi/mt7922.c`

Hardware register definitions, WFDMA0 ring initialization, Connac2 TXD/RXD descriptor formats, firmware patch/RAM headers, and MCU command/TLV structures cross-checked against the ISC-licensed `mt76` driver from Linux `v6.12` (`drivers/net/wireless/mediatek/mt76/`: `mt76.h`, `dma.h`, `dma.c`, `mcu.c`, `mac80211.c`, `mt76_connac.h`, `mt76_connac_mcu.h`, `mt76_connac_mcu.c`, `mt76_connac_mac.c`, `mt76_connac2_mac.h`, `mt792x.h`, `mt792x_regs.h`, `mt792x_core.c`, `mt792x_dma.c`, `mt792x_mac.c`, `mt7921/mt7921.h`, `mt7921/regs.h`, `mt7921/mcu.h`, `mt7921/pci.c`, `mt7921/pci_mac.c`, `mt7921/pci_mcu.c`, `mt7921/mcu.c`, `mt7921/mac.c`, `mt7921/init.c`, `mt7921/main.c`). The full text of the ISC license is also included in `licenses/ISC.txt`.

```text
Copyright (C) 2016 Felix Fietkau <nbd@nbd.name>
Copyright (C) 2019 Lorenzo Bianconi <lorenzo.bianconi83@gmail.com>
Copyright (C) 2020-2023 MediaTek Inc.

Permission to use, copy, modify, and/or distribute this software for any
purpose with or without fee is hereby granted, provided that the above
copyright notice and this permission notice appear in all copies.

THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH
REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT,
INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR
OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
PERFORMANCE OF THIS SOFTWARE.
```

---

## 2. Statically Linked Third-Party Libraries (Built-In Programs & DLLs)

Fetched by `petra setup` according to `tools/packages.json` and compiled into built-in executables/DLLs in release images.

### litehtml v0.10 (BSD-3-Clause) and gumbo-parser (Apache-2.0)

Used in: `browser.exe`
Upstream: `https://github.com/litehtml/litehtml` (patched via `tools/litehtml.patch`)

```text
Copyright (c) 2013, Yuri Kobets (tordex)
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
    * Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
    * Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in the
      documentation and/or other materials provided with the distribution.
    * Neither the name of the copyright holder nor the
      names of its contributors may be used to endorse or promote products
      derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER BE LIABLE FOR ANY
DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

The bundled `gumbo-parser` component inside `litehtml` is Copyright Google Inc. and licensed under the **Apache License 2.0**; the full text is included in `licenses/Apache-2.0.txt`.

### QuickJS-NG v0.10.1 (MIT License)

Used in: `browser.exe`
Upstream: `https://github.com/quickjs-ng/quickjs`

```text
The MIT License (MIT)

Copyright (c) 2017-2024 Fabrice Bellard
Copyright (c) 2017-2024 Charlie Gordon
Copyright (c) 2023-2025 Ben Noordhuis
Copyright (c) 2023-2025 Saúl Ibarra Corretgé

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

### PlutoVG v1.3.3 & LunaSVG v3.5.0 (MIT License)

Used in: `browser.exe`, `images.exe`
Upstream: `https://github.com/sammycage/plutovg`, `https://github.com/sammycage/lunasvg`

```text
MIT License

Copyright (c) 2020-2026 Samuel Ugochukwu <sammycageagle@gmail.com>

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

### libwebp v1.6.0 (BSD-3-Clause)

Used in: `browser.exe`, `images.exe`
Upstream: `https://chromium.googlesource.com/webm/libwebp`

```text
Copyright (c) 2010, Google Inc. All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are
met:

  * Redistributions of source code must retain the above copyright
    notice, this list of conditions and the following disclaimer.

  * Redistributions in binary form must reproduce the above copyright
    notice, this list of conditions and the following disclaimer in
    the documentation and/or other materials provided with the
    distribution.

  * Neither the name of Google nor the names of its contributors may
    be used to endorse or promote products derived from this software
    without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

### libvpx v1.17.0 — VP9 Video Codec (BSD-3-Clause + WebM Patent Grant)

Used in: `recorder.exe`, `player.exe`
Upstream: `https://github.com/webmproject/libvpx`

```text
Copyright (c) 2010, The WebM Project authors. All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are
met:

  * Redistributions of source code must retain the above copyright
    notice, this list of conditions and the following disclaimer.

  * Redistributions in binary form must reproduce the above copyright
    notice, this list of conditions and the following disclaimer in
    the documentation and/or other materials provided with the
    distribution.

  * Neither the name of Google, nor the WebM Project, nor the names
    of its contributors may be used to endorse or promote products
    derived from this software without specific prior written
    permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

Additional IP Rights Grant (Patents)
------------------------------------

"These implementations" means the copyrightable works that implement the WebM
codecs distributed by Google as part of the WebM Project.

Google hereby grants to you a perpetual, worldwide, non-exclusive, no-charge,
royalty-free, irrevocable (except as stated in this section) patent license to
make, have made, use, offer to sell, sell, import, transfer, and otherwise
run, modify and propagate the contents of these implementations of WebM, where
such license applies only to those patent claims, both currently owned by
Google and acquired in the future, licensable by Google that are necessarily
infringed by these implementations of WebM. This grant does not include claims
that would be infringed only as a consequence of further modification of these
implementations. If you or your agent or exclusive licensee institute or order
or agree to the institution of patent litigation or any other patent
enforcement activity against any entity (including a cross-claim or
counterclaim in a lawsuit) alleging that any of these implementations of WebM
or any code incorporated within any of these implementations of WebM
constitute direct or contributory patent infringement, or inducement of
patent infringement, then any patent rights granted to you under this License
for these implementations of WebM shall terminate as of the date such
litigation is filed.
```

### libopus v1.5.2 — Opus Audio Codec (BSD-3-Clause)

Used in: `recorder.exe`, `player.exe`
Upstream: `https://github.com/xiph/opus`

```text
Copyright 2001-2023 Xiph.Org, Skype Limited, Octasic,
                    Jean-Marc Valin, Timothy B. Terriberry,
                    CSIRO, Gregory Maxwell, Mark Borgerding,
                    Erik de Castro Lopo, Mozilla, Amazon

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

- Redistributions of source code must retain the above copyright
notice, this list of conditions and the following disclaimer.

- Redistributions in binary form must reproduce the above copyright
notice, this list of conditions and the following disclaimer in the
documentation and/or other materials provided with the distribution.

- Neither the name of Internet Society, IETF or IETF Trust, nor the
names of specific contributors, may be used to endorse or promote
products derived from this software without specific prior written
permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER
OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

Opus is subject to the royalty-free patent licenses which are
specified at:

Xiph.Org Foundation:
https://datatracker.ietf.org/ipr/1524/

Microsoft Corporation:
https://datatracker.ietf.org/ipr/1914/

Broadcom Corporation:
https://datatracker.ietf.org/ipr/1526/
```

### stb_truetype.h (MIT License / Public Domain)

Used in: `dwrite.dll`, `browser.exe`
Upstream: `https://github.com/nothings/stb`

```text
Copyright (c) 2017 Sean Barrett

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
of the Software, and to permit persons to whom the Software is furnished to do
so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

---

## 3. Bundled Drivers, Compiler Runtime, Certificates, and Fonts (Release Images)

### Mesa 26.3.1 — RADV & NVK Vulkan Drivers (MIT License & Component Licenses)

Files: `vulkan_radeon.dll`, `vulkan_nouveau.dll`, `SysWOW64/vulkan_radeon.dll`, `SysWOW64/vulkan_nouveau.dll`
Upstream source: `https://archive.mesa3d.org/mesa-26.3.1.tar.xz` (built with `tools/mesa.patch` and `user/radv_petra/` via `tools/build_mesa.py`)

Core Mesa, RADV, ACO, NVK, and NAK are licensed primarily under the MIT License (with supporting components and Rust crates under MIT, Apache-2.0, BSD-3-Clause, and zlib; full Apache-2.0 text in `licenses/Apache-2.0.txt`):

```text
Copyright (C) 1999-2026 Mesa3D Contributors (including Red Hat, Valve, AMD,
Collabora, Intel, NVIDIA, and others)

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included
in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
OTHER DEALINGS IN THE SOFTWARE.
```

### DXVK v3.2.1 — Direct3D 8/9/10/11 over Vulkan (zlib/libpng License)

Files: `dxgi.dll`, `d3d11.dll`, `d3d10core.dll`, `d3d9.dll`, `d3d8.dll`, and `SysWOW64/` 32-bit counterparts
Upstream source: `https://github.com/doitsujin/dxvk`

```text
Copyright (c) 2017 Philip Rebohle
Copyright (c) 2019 Joshua Ashton
Copyright (c) 2019 Robin Kertels
Copyright (c) 2023 Jeffrey Ellison

zlib/libpng license

This software is provided 'as-is', without any express or implied
warranty. In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

- The origin of this software must not be misrepresented; you must not
  claim that you wrote the original software. If you use this software
  in a product, an acknowledgment in the product documentation would be
  appreciated but is not required.

- Altered source versions must be plainly marked as such, and must not
  be misrepresented as being the original software.

- This notice may not be removed or altered from any source distribution.
```

### TinyCC (TCC) 0.9.27 (GNU Lesser General Public License v2.1)

Files: `tcc/libtcc.dll`, `tcc/include/*`, `tcc/lib/*`, `tcc/libtcc/*`, `tcc/examples/*`
Copyright (c) 2001-2017 Fabrice Bellard and TinyCC contributors.

TinyCC (`libtcc.dll` and its runtime headers/libraries) is unmodified upstream TinyCC 0.9.27 distributed under the **GNU Lesser General Public License, Version 2.1 (LGPL-2.1)**. The full license text is included in `licenses/LGPL-2.1.txt`.

PetraOS's `tcc.exe` dynamically loads `libtcc.dll` at runtime (`LoadLibraryA`), allowing users to modify or replace `libtcc.dll` with a compatible build.

**Corresponding Source Code Notice (LGPL-2.1 Sections 4 and 6):**
- Upstream source archive: `https://download.savannah.gnu.org/releases/tinycc/tcc-0.9.27.tar.bz2`
- Binary package used: `https://download.savannah.gnu.org/releases/tinycc/tcc-0.9.27-win64-bin.zip`
- Corresponding source code for TinyCC 0.9.27 is also offered alongside PetraOS binary releases and will be provided on request for at least three (3) years from the date of distribution via the PetraOS repository issue tracker (`https://github.com/cgvanni/PetraOS`).

### Mozilla CA Certificate Bundle (`certs.pem`) (Mozilla Public License 2.0)

Files: `certs.pem`
Upstream source: `https://curl.se/ca/cacert.pem` (extracted from Mozilla NSS `certdata.txt`, `https://raw.githubusercontent.com/mozilla-firefox/firefox/refs/heads/release/security/nss/lib/ckfw/builtins/certdata.txt`)

Distributed under the **Mozilla Public License 2.0 (MPL-2.0)**; the full license text is included in `licenses/MPL-2.0.txt`.

### Fonts

#### Inter & JetBrains Mono — Pre-rendered System UI & Terminal Fonts (SIL Open Font License 1.1)

Files: `kernel/gui/fontdata.h` (pre-rendered bitmap glyph tables generated by `tools/mkfont.py`)

```text
Inter (v4.001):
Copyright 2016 The Inter Project Authors
  with Reserved Font Name Inter.

JetBrains Mono (v2.305):
Copyright 2020 The JetBrains Mono Project Authors (https://github.com/JetBrains/JetBrainsMono)
  with Reserved Font Name JetBrains Mono.
```

Both fonts are licensed under the **SIL Open Font License, Version 1.1** (`licenses/OFL-1.1.txt`).

#### Liberation Fonts 2.1.5 (SIL Open Font License 1.1)

Files: `fonts/LiberationSans-*.ttf`, `fonts/LiberationSerif-*.ttf`, `fonts/LiberationMono-*.ttf`

```text
Digitized data copyright (c) 2010 Google Corporation
  with Reserved Font Names Arimo, Tinos and Cousine.
Copyright (c) 2012 Red Hat, Inc.
  with Reserved Font Name Liberation.
```

Licensed under the **SIL Open Font License, Version 1.1** (`licenses/OFL-1.1.txt`).

#### Noto Sans Symbols 2 & Noto Emoji (SIL Open Font License 1.1)

Files: `fonts/NotoSansSymbols2-Regular.ttf`, `fonts/NotoEmoji-Regular.ttf`
Copyright (c) Google LLC. Licensed under the **SIL Open Font License, Version 1.1** (`licenses/OFL-1.1.txt`).

#### GNU Unifont 16.0.02 (SIL Open Font License 1.1)

Files: `fonts/Unifont.otf`
Copyright (c) 1998-2024 Roman Czyborra, Paul Hardy, Qianqian Fang, Andrew Miller, Johnnie Weaver, David Corbett, et al.
Dual-licensed under SIL OFL 1.1 or GPL-2.0-or-later with the GNU Font Exception; redistributed in PetraOS under the **SIL Open Font License, Version 1.1** (`licenses/OFL-1.1.txt`).

#### DejaVu Fonts 2.37 (Bitstream Vera / Arev / TeX Gyre / AMSFonts)

Files: `fonts/DejaVuSans.ttf`, `fonts/DejaVuSansMono.ttf`

```text
Fonts are (c) Bitstream (see below). DejaVu changes are in public domain.
Glyphs imported from Arev fonts are (c) Tavmjong Bah (see below).

Bitstream Vera Fonts Copyright
Copyright (c) 2003 by Bitstream, Inc. All Rights Reserved. Bitstream Vera is
a trademark of Bitstream, Inc.

Permission is hereby granted, free of charge, to any person obtaining a copy
of the fonts accompanying this license ("Fonts") and associated
documentation files (the "Font Software"), to reproduce and distribute the
Font Software, including without limitation the rights to use, copy, merge,
publish, distribute, and/or sell copies of the Font Software, and to permit
persons to whom the Font Software is furnished to do so, subject to the
following conditions:

The above copyright and trademark notices and this permission notice shall
be included in all copies of one or more of the Font Software typefaces.

The Font Software may be modified, altered, or added to, and in particular
the designs of glyphs or characters in the Fonts may be modified and
additional glyphs or characters may be added to the Fonts, only if the fonts
are renamed to names not containing either the words "Bitstream" or the word
"Vera".

This License becomes null and void to the extent applicable to Fonts or Font
Software that has been modified and is distributed under the "Bitstream
Vera" names.

The Font Software may be sold as part of a larger software package but no
copy of one or more of the Font Software typefaces may be sold by itself.

THE FONT SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT OF COPYRIGHT, PATENT,
TRADEMARK, OR OTHER RIGHT. IN NO EVENT SHALL BITSTREAM OR THE GNOME
FOUNDATION BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, INCLUDING
ANY GENERAL, SPECIAL, INDIRECT, INCIDENTAL, OR CONSEQUENTIAL DAMAGES,
WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
THE USE OR INABILITY TO USE THE FONT SOFTWARE OR FROM OTHER DEALINGS IN THE
FONT SOFTWARE.

Except as contained in this notice, the names of Gnome, the Gnome
Foundation, and Bitstream Inc., shall not be used in advertising or
otherwise to promote the sale, use or other dealings in this Font Software
without prior written authorization from the Gnome Foundation or Bitstream
Inc., respectively. For further information, contact: fonts at gnome dot org.

Arev Fonts Copyright
Copyright (c) 2006 by Tavmjong Bah. All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of the fonts accompanying this license ("Fonts") and associated
documentation files (the "Font Software"), to reproduce and distribute the
modifications to the Bitstream Vera Font Software, including without
limitation the rights to use, copy, merge, publish, distribute, and/or sell
copies of the Font Software, and to permit persons to whom the Font Software
is furnished to do so, subject to the following conditions:

The above copyright and trademark notices and this permission notice shall
be included in all copies of one or more of the Font Software typefaces.

The Font Software may be modified, altered, or added to, and in particular
the designs of glyphs or characters in the Fonts may be modified and
additional glyphs or characters may be added to the Fonts, only if the fonts
are renamed to names not containing either the words "Tavmjong Bah" or the
word "Arev".

This License becomes null and void to the extent applicable to Fonts or Font
Software that has been modified and is distributed under the "Tavmjong Bah
Arev" names.

The Font Software may be sold as part of a larger software package but no
copy of one or more of the Font Software typefaces may be sold by itself.

THE FONT SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT OF COPYRIGHT, PATENT,
TRADEMARK, OR OTHER RIGHT. IN NO EVENT SHALL TAVMJONG BAH BE LIABLE FOR ANY
CLAIM, DAMAGES OR OTHER LIABILITY, INCLUDING ANY GENERAL, SPECIAL, INDIRECT,
INCIDENTAL, OR CONSEQUENTIAL DAMAGES, WHETHER IN AN ACTION OF CONTRACT, TORT
OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE FONT SOFTWARE.

Except as contained in this notice, the name of Tavmjong Bah shall not be
used in advertising or otherwise to promote the sale, use or other dealings
in this Font Software without prior written authorization from Tavmjong Bah.
For further information, contact: tavmjong @ free . fr.

TeX Gyre DJV Math / AMSFonts (v. 2.2) Copyright
Math extensions done by B. Jackowski, P. Strzelczyk and P. Pianowski (on
behalf of TeX users groups) are in public domain. Letters imported from
Euler Fraktur from AMSFonts are Copyright American Mathematical Society
(Blue Sky Research / Y&Y, Inc.); permission is granted for free general use,
provided the AMS copyright notice is removed from any altered derivative
versions and metrics changes use a different font name.

---

## 5. Bundled Hardware Firmware (Live and Installer Images)

The hardware firmware binaries listed below are fetched unmodified from the upstream `linux-firmware` repository (<https://gitlab.com/kernel-firmware/linux-firmware>) and packaged into PetraOS Live and Installer images under `\PetraOS\firmware\`. They are **not** committed to the PetraOS source repository and are **not** covered by the PetraOS PolyForm Noncommercial License 1.0.0; each file remains governed solely by its vendor license included in `licenses/`.

NVIDIA GPU and Intel Wi-Fi firmware binaries are **not** included in PetraOS images.

### AMD GPU Firmware (`licenses/LICENSE.amdgpu`)

Files (unmodified from `linux-firmware/amdgpu/`, packaged in `\PetraOS\firmware\amdgpu\`):

- Radeon RX 6900 XT (Navi 21 / Sienna Cichlid): `sienna_cichlid_sos.bin`, `sienna_cichlid_ta.bin`, `sienna_cichlid_smc.bin`, `sienna_cichlid_rlc.bin`, `sienna_cichlid_sdma.bin`, `sienna_cichlid_mec.bin`, `sienna_cichlid_mec2.bin`, `sienna_cichlid_pfp.bin`, `sienna_cichlid_me.bin`, `sienna_cichlid_ce.bin`
- Radeon 780M / 760M (Phoenix / GC 11.0.1): `psp_13_0_4_toc.bin`, `psp_13_0_4_ta.bin`, `gc_11_0_1_imu.bin`, `gc_11_0_1_rlc.bin`, `gc_11_0_1_pfp.bin`, `gc_11_0_1_me.bin`, `gc_11_0_1_mec.bin`, `sdma_6_0_1.bin`, `dcn_3_1_4_dmcub.bin`
- Radeon 740M (Phoenix 2 / GC 11.0.4): `psp_13_0_11_toc.bin`, `psp_13_0_11_ta.bin`, `gc_11_0_4_imu.bin`, `gc_11_0_4_rlc.bin`, `gc_11_0_4_pfp.bin`, `gc_11_0_4_me.bin`, `gc_11_0_4_mec.bin` (shares `sdma_6_0_1.bin` and `dcn_3_1_4_dmcub.bin`)

Copyright (C) 2024 Advanced Micro Devices, Inc. All rights reserved. Redistributed unmodified in binary form only under the AMD microcode license; see the full verbatim text in `licenses/LICENSE.amdgpu`.

### MediaTek Wi-Fi 6E Firmware (`licenses/LICENCE.mediatek`)

Files (unmodified from `linux-firmware/mediatek/`, packaged in `\PetraOS\firmware\mediatek\`):

- MediaTek MT7922 / AMD RZ616: `WIFI_MT7922_patch_mcu_1_1_hdr.bin`, `WIFI_RAM_CODE_MT7922_1.bin`

Copyright MediaTek Inc. Redistributed unmodified for use with devices containing MediaTek chipsets under the MediaTek firmware license; see the full verbatim text in `licenses/LICENCE.mediatek`.
```
