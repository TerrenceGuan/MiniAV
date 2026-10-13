# Third party notices

MiniAV itself is distributed under the MIT License in `LICENSE`. The Windows
portable package also contains the following third party components.

## FFmpeg 9.0.1

- Project: https://ffmpeg.org/
- Source: https://ffmpeg.org/releases/ffmpeg-9.0.1.tar.xz
- Source SHA-256: `CF38E0E28C7E5605942C4A77755349B0145804A397AF37EB1FB4C77CB237F635`
- License for the packaged build: GNU Lesser General Public License 2.1 or later
- Linking: shared DLLs

The packaged FFmpeg libraries are built from the unmodified official source
with GPL, nonfree code, version 3 licensing, external library autodetection,
encoders, muxers, network protocols, programs, libavdevice and libavfilter
disabled. The exact configure command and license flags are included in the
portable package as `licenses/FFMPEG_BUILD_INFO.txt`.

The LGPL text is in `licenses/FFmpeg-LGPL-2.1.txt`. FFmpeg source can be
obtained from the URL above and rebuilt with `tools/Build-LgplFfmpeg.ps1`.

## Dear ImGui v1.92.9b

- Project: https://github.com/ocornut/imgui
- License: MIT
- License text: `licenses/Dear-ImGui-MIT.txt`

## SDL 2.32.10

- Project: https://libsdl.org/
- License: zlib License
- License text: `licenses/SDL2-zlib.txt`

## GCC runtime libraries

The Windows package contains `libgcc_s_seh-1.dll` and `libstdc++-6.dll` from
the MSYS2 UCRT64 GCC runtime. Their GPLv3, GCC Runtime Library Exception and
supporting notices are in `licenses/GCC-Runtime/`.

## winpthreads

The Windows package contains `libwinpthread-1.dll` from mingw-w64. Its license
text is in `licenses/winpthreads-COPYING.txt`.
