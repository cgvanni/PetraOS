# Third-Party Notices

PetraOS is original code licensed under the [PolyForm Noncommercial License 1.0.0](LICENSE).
Certain hardware register tables, clear-state tables, and ABI definitions in the kernel drivers are derived from permissively licensed upstream sources, whose copyright and license notices are preserved below.

For third-party libraries downloaded separately by `petra setup` (not committed to this repository), see `tools/packages.json`.

---

## AMD GPU Clear-State & Golden Register Tables (MIT License)

Files: `kernel/gpu/amdgpu_cs10.h`, `kernel/gpu/amdgpu_cs11.h`, golden register tables in `kernel/gpu/amdgpu_compute.c`

Derived from Linux `drivers/gpu/drm/amd/amdgpu/` (`clearstate_gfx10.h`, `clearstate_gfx11.h`, `gfx_v10_0.c`, `gfx_v11_0.c`):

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

---

## NVIDIA Ampere GSP-RM & Nouveau Hardware Definitions (MIT License)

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

---

## Intel Wi-Fi 6 (AX201 / AX200) Firmware ABI Definitions (BSD-3-Clause / ISC)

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

---

## Qualcomm Atheros AR816x/AR817x / Killer E2x00 Ethernet Definitions (BSD-2-Clause)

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
