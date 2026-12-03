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
