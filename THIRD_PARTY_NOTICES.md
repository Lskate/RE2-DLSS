# Third-party notices

The MIT License in `LICENSE` covers the source code in this repository (the installer, the scripts, the DLSS
backend in `plugin/` and this project's own changes in `patches/`). It does not cover third-party components:

* REFramework, including the code that `patches/REFramework-re2-dlss.patch` carries over from it, is
  Copyright (c) 2019 praydog and licensed under the MIT License (below).
* `PDPerfPlugin.dll` contains object code of the NVIDIA NGX SDK (`nvsdk_ngx_s.lib`), and `nvngx_dlss.dll` is
  NVIDIA's DLSS runtime. Both are governed by the NVIDIA RTX SDKs license, not by the MIT License. The
  NVIDIA SDK is not included in this repository.

## REFramework

`dinput8.dll` is a build of REFramework (https://github.com/praydog/REFramework, commit
`898a2848404dd38e103099e07f9bd23300672d5d`, with its `pd-upscaler` branch merged and this project's changes in
`patches/REFramework-re2-dlss.patch`). The DLSS backend uses the plugin interface header from REFramework's
`dependencies/pd-perfmod`.

```
MIT License

Copyright (c) 2019 praydog

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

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

REFramework itself is built with these libraries, each under its own license (see each project):
Dear ImGui (MIT), ImGuizmo (MIT), imnodes (MIT), Lua (MIT), sol2 (MIT), spdlog (MIT), nlohmann/json (MIT),
GLM (MIT), MinHook (BSD 2-Clause), OpenVR (BSD 3-Clause), OpenXR SDK (Apache 2.0), DirectXTK and DirectXTK12
(MIT), asmjit (zlib), bddisasm (Apache 2.0), Zydis (MIT), safetyhook (BSL 1.0), kananlib (MIT) and FreeType.
Portions of this software are copyright © The FreeType Project (https://freetype.org). All rights reserved.

## NVIDIA DLSS

`PDPerfPlugin.dll` links the NVIDIA NGX SDK library (`nvsdk_ngx_s.lib`) of the NVIDIA DLSS SDK 310.9.16
(https://github.com/NVIDIA/DLSS) and loads NVIDIA's DLSS runtime `nvngx_dlss.dll`. The SDK and the runtime are
licensed by NVIDIA Corporation under the NVIDIA RTX SDKs license (`LICENSE.txt` of the DLSS SDK), not under the
MIT License of this project. You may not reverse engineer, decompile or disassemble them. Neither the SDK nor
`nvngx_dlss.dll` is included in this repository or in the release archives; the installer downloads
`nvngx_dlss.dll` from NVIDIA's repository on GitHub and checks its SHA-256.

NVIDIA, GeForce RTX and DLSS are trademarks of NVIDIA Corporation. This project is not affiliated with or
endorsed by NVIDIA Corporation.

## Resident Evil 2

Resident Evil and Resident Evil 2 are trademarks of Capcom Co., Ltd. This project is not affiliated with or
endorsed by Capcom. No game files are included.
