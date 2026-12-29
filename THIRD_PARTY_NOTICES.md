# Third-party components

- MinHook 1.3.4: BSD 2-Clause, with the bundled HDE notice. See `third_party/minhook/LICENSE.txt`.
- Khronos OpenXR SDK headers (release-1.1.49): Apache-2.0 OR MIT. See `third_party/openxr/LICENSES/`.
- NVIDIA NVAPI headers (`70d337d`): MIT. See `third_party/nvapi/License.txt` and each header's SPDX notice.
- AMD FidelityFX CAS (Contrast Adaptive Sharpening, `ffx_cas.h` 1.20190610): MIT, Copyright (c) 2017-2019 Advanced
  Micro Devices, Inc. Its filter is ported, not copied, into the compositor's shader (`src/quad/compose_shader.h`,
  `cas_sample`). See `third_party/fidelityfx-cas/LICENSE.txt`.
- ACEvoPerf (github.com/Williem3/ACEvoPerf): MIT, Copyright (c) 2026 ecstra. Its engine-flag scan's approach is
  followed, written anew, in `src/games/ace/stereo_flag.cpp` (finding Assetto Corsa EVO's single-pass stereo flag by
  name). See `licenses/ACEvoPerf-LICENSE.txt` (`third_party/acevoperf/LICENSE.txt`).
- NVIDIA Optical Flow SDK 5.0.7 headers (`nvOpticalFlowCommon.h`, `nvOpticalFlowD3D12.h`): MIT-style, Copyright (c)
  2018-2023 and 2020-2023 NVIDIA Corporation, each header's own notice. Built into the layer for the D3D12 paced frame
  generator's optical flow; the driver's `nvofapi64.dll` is loaded at run time. See
  `licenses/NVIDIA-Optical-Flow-headers-NOTICE.txt` (`third_party/nvidia-optical-flow/NOTICE.txt`).
- miniz 3.1.2 (github.com/richgel999/miniz): MIT, Copyright 2013-2014 RAD Game Tools and Valve Software, Copyright
  2010-2014 Rich Geldreich and Tenacious Software LLC. Built into the launcher as its zip reader where Windows'
  tar.exe can't start (Wine and Proton). See `licenses/miniz-LICENSE.txt` (`third_party/miniz/LICENSE`).
- Jost (indestructible-type/Jost): SIL Open Font License 1.1, Copyright 2020 The Jost Project Authors. Its Bold,
  Heavy and Black weights are embedded in the launcher. See `licenses/Jost-OFL.txt` (`third_party/fonts/jost/OFL.txt`).
- Inter 4.1 (rsms/inter): SIL Open Font License 1.1, Copyright (c) 2016 The Inter Project Authors. Its Regular,
  Medium, SemiBold and Bold weights are embedded in the launcher. See `licenses/Inter-OFL.txt`
  (`third_party/fonts/inter/LICENSE.txt`).
- NVIDIA DLSS SDK 310.9.1 (github.com/NVIDIA/DLSS): Copyright (c) NVIDIA Corporation. For NVIDIA DLSS in Le Mans
  Ultimate, releases built with DLSS contain its NGX library, statically linked into the layer (`sim-qvfr.dll`),
  and its DLSS runtime, `layer/nvngx_dlss.dll`, as NVIDIA ships it (signed by NVIDIA, unchanged). Neither is in
  this repository. Licensed to Sim-QVFR under the NVIDIA RTX SDKs License, shipped with those releases as
  `licenses/NVIDIA-RTX-SDKs-LICENSE.txt`.

- Microsoft DirectX Shader Compiler (github.com/microsoft/DirectXShaderCompiler): Copyright (c) Microsoft
  Corporation. Releases contain its `layer/dxcompiler.dll` and `layer/dxil.dll` as Microsoft ships them (signed by
  Microsoft, unchanged), for Assetto Corsa EVO's four views, which rewrite the game's shaders at run time. Neither is
  in this repository. Their licences ship with those releases as `licenses/DXC-LICENSE*.txt`.

**Your terms for the NVIDIA components.** They are NVIDIA's, and the project's licence (PolyForm Noncommercial)
does not cover them. You may use them under these terms, which keep NVIDIA's licence above in force for them:
- Use them only as part of Sim-QVFR, on your own PC: not to provide a hosted or cloud service to others.
- Don't distribute them, on their own or with Sim-QVFR. To share Sim-QVFR, share the link to its release.
- Don't modify, reverse engineer, decompile or disassemble them, or remove their copyright or other notices.
- Don't bypass, disable or circumvent their technical limitations, encryption, security or authentication.
- Don't use them where their use or failure could threaten personal injury, death or catastrophic loss (real
  avionics, navigation, medical or life-support systems, for example), or in a way that would make them subject to
  an open-source licence.
- Comply with the U.S. and international export laws that apply to them.
- NVIDIA provides them as is, without warranties of any kind. To the maximum extent the law allows, NVIDIA and its
  affiliates aren't liable for any damages arising from them.

NVIDIA's DLSS neural rendering runtime (`nvngx_dlssnr.dll`) is not part of NVIDIA's DLSS SDK and is in no release of
Sim-QVFR nor in this repository: DLSS-NR in Le Mans Ultimate runs only with a copy the player already has (a game
that ships it), loaded from where it is through NVIDIA's NGX.

NVIDIA, RTX and DLSS are trademarks and/or registered trademarks of NVIDIA Corporation in the U.S. and other
countries. Sim-QVFR is not sponsored or endorsed by NVIDIA.

Versions and upstream commits are in `third_party/README.md`. The repository contains no Assetto
Corsa EVO executable, assets or memory dumps. Original project code is licensed under PolyForm
Noncommercial 1.0.0; see `LICENSE.md`. The third-party licences above remain applicable to their
files and are not replaced by the project's licence.
