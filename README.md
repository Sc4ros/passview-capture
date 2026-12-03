<p align="center"><img src="assets/brand/horizontal/passview-horizontal-sur-clair.svg" alt="PassView" width="360"></p>

# PassView – zero-latency capture card viewer & virtual camera

> Not related to NirSoft's password-recovery tools of a similar name.

PassView opens a USB (UVC) HDMI capture card **once** and shows it in a window you can play in,
with the lowest latency possible. It will also expose the same feed as a virtual camera for OBS.

**Status: work in progress (step 1 of 5: capture + low-latency display + measurement overlay).**
The full README (FR/EN, OBS guide, troubleshooting) comes with step 5.

## Build (Windows 10/11 x64)

Requirements: Visual Studio 2022 (or Build Tools) with the C++ workload, CMake ≥ 3.25, and
[vcpkg](https://github.com/microsoft/vcpkg) with `VCPKG_ROOT` set.

```powershell
cmake --preset win64
cmake --build --preset release
.\build\Release\PassView.exe --help
```

## License

MIT, see [LICENSE](LICENSE).
