# Building the native codec library

Builds `soundflow-ffmpeg` with FFmpeg 8.0.4, LAME 3.100, libogg 1.3.6, libvorbis 1.3.7 and libopus 1.6.1, all linked in statically.

MusicWaffle needs win-x64 and linux-x64. 
The workflow also builds win-arm64, linux-arm, linux-arm64, osx-x64 and osx-arm64. 
So far only win-x64 and linux-x64 have been tested with audio; the others are built but not run. 
Windows x86 is switched off in the workflow (MSYS2 no longer has 32-bit packages), 
`CMakeLists.txt` still has it, untested. 
Each platform has to be built on that platform (or with its cross toolchain, see the workflow).

The easiest way is the GitHub workflow `Build FFmpeg Codec Integration` (Actions tab, "Run workflow"). 
It offers one download, `soundflow-ffmpeg-runtimes`, whose `runtimes/` folder goes into `Codecs/SoundFlow.Codecs.FFMpeg/`.

## Linux (x64)

```bash
sudo apt install build-essential cmake nasm pkg-config git
cd Native/ffmpeg-codec
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release -DCMAKE_SYSTEM_PROCESSOR=x86_64
cmake --build . --parallel
```

Result: `build/runtimes/linux-x64/native/libsoundflow-ffmpeg.so`

## Windows (x64)

1. Install [MSYS2](https://www.msys2.org/) and open the **MSYS2 MINGW64** shell (not the plain MSYS one).
2. Install the tools:

```bash
pacman -S --needed mingw-w64-x86_64-gcc mingw-w64-x86_64-cmake mingw-w64-x86_64-make \
    mingw-w64-x86_64-pkg-config base-devel git nasm yasm
```

3. Build (the repository path is the Windows path with `C:` written as `/c`):

```bash
cd /c/path/to/SoundFlow/Native/ffmpeg-codec
mkdir build && cd build
cmake .. -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release -DCMAKE_SYSTEM_PROCESSOR=x64
cmake --build . --parallel
```

Result: `build/runtimes/win-x64/native/soundflow-ffmpeg.dll`

## Notes

- The first run downloads the sources (FFmpeg and LAME as archives from ffmpeg.org and SourceForge, libogg, libvorbis and libopus as GitHub tags). The versions are set near the top of `CMakeLists.txt`.
- Building takes roughly 5 to 10 minutes. Add `-DCMAKE_BUILD_PARALLEL_LEVEL=4` to the first cmake command to use more cores for the dependencies.
- The library should depend on nothing but the system C runtime. On Linux check with `ldd`: only `libm` and `libc`. On Windows check with `objdump -p soundflow-ffmpeg.dll | grep "DLL Name"`: only Windows system DLLs.
