# Third-party notices

PassView is MIT-licensed (see `LICENSE`). It includes or links the following components.

| Component | Used for | Licence | Where |
|---|---|---|---|
| [Softcam](https://github.com/tshino/softcam) by tshino | Virtual camera (shared-memory protocol and DirectShow filter), modified for PassView | MIT | `third_party/softcam/LICENSE` |
| DirectShow base classes (Microsoft Windows-classic-samples, as shipped with Softcam) | Base classes of the camera filter | MIT | `third_party/softcam/baseclasses/` |
| [Dear ImGui](https://github.com/ocornut/imgui) | User interface | MIT | via vcpkg |
| [libjpeg-turbo](https://libjpeg-turbo.org/) | MJPEG decoding | IJG / BSD-3-Clause / zlib | via vcpkg |
| [nanosvg](https://github.com/memononen/nanosvg) | Logo rendering | zlib | via vcpkg |
| [nlohmann/json](https://github.com/nlohmann/json) | Settings file | MIT | via vcpkg |
| [RIFE](https://github.com/hzwer/Practical-RIFE) v4.22 lite model by hzwer | The network of the generated frames, embedded in `PassView.exe` | MIT | `third_party/rife/models/LICENSE` |
| [VapourSynth-RIFE-ncnn-Vulkan](https://github.com/styler00dollar/VapourSynth-RIFE-ncnn-Vulkan) by HolyWu and styler00dollar | ncnn version of the RIFE v4.22 lite model (`models/rife-v4.22_lite_ensembleFalse`: `flownet.param` / `flownet.bin`, unchanged) | MIT | `third_party/rife/models/LICENSE-VapourSynth-RIFE-ncnn-Vulkan` |
| [rife-ncnn-vulkan](https://github.com/nihui/rife-ncnn-vulkan) by nihui | The `rife.Warp` layer and its shaders, modified | MIT | `third_party/rife/LICENSE` |
| [ncnn](https://github.com/Tencent/ncnn) by Tencent | Runs RIFE on the GPU through Vulkan (built without OpenMP) | BSD-3-Clause (a few files zlib) | via vcpkg, overlay port `vcpkg-ports/ncnn` |
| [glslang](https://github.com/KhronosGroup/glslang) by Khronos | Compiles ncnn's GPU shaders (linked by ncnn) | BSD-3-Clause, BSD-2-Clause, MIT, Apache-2.0 | via vcpkg |
| [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) by Khronos | Vulkan definitions used by ncnn | Apache-2.0 OR MIT | via vcpkg |
| [FidelityFX CAS](https://github.com/GPUOpen-Effects/FidelityFX-CAS) by AMD | The "Netteté" setting: its sharpen-only filter, ported to HLSL (`src/render/Shaders.hlsl`, `PSBlitSharp`) | MIT | `third_party/amd-cas/LICENSE.txt` |
| [Inter](https://github.com/rsms/inter) | UI font | SIL OFL 1.1 | `assets/fonts/Inter-LICENSE.txt` |
| [Font Awesome 6 Free](https://fontawesome.com) (Solid) | Icons | Font: SIL OFL 1.1 · Icons: CC BY 4.0 | `assets/fonts/FontAwesome-LICENSE.txt` |

## Changes made to Softcam

- Shared-memory and mutex names changed to `PassView/VirtualCamera/*` so PassView never collides with
  another Softcam-based camera.
- The filter is always valid: when no sender runs it streams a "PassView — Pas de signal" picture
  (embedded in `PassViewCamera.dll`) instead of failing, so applications can be started before PassView.
- The shared memory is only held while a stream is active and is released when the streaming thread ends.
- Default format 1920 × 1080 @ 60 fps; filter and pin names changed.
- `softcam.h` (the DLL's C API) is not used: PassView calls `softcam::sender` directly.

## Changes made to rife-ncnn-vulkan

- The model files are not taken from rife-ncnn-vulkan (see VapourSynth-RIFE-ncnn-Vulkan above); the
  frame interpolation program itself is not used.
- `rife_warp.cpp` / `rife_warp.h`: the `rife.Warp` layer, renamed `RifeWarp`, without the 8-wide
  packing path (not in current ncnn) and adapted to the current ncnn API.
- PassView runs the network only up to its motion vectors and mix mask, at about 960 × 540; its own
  Direct3D 11 shader (`src/render/Rife.hlsl`) then does RIFE's last step (warp and blend) at full resolution.
