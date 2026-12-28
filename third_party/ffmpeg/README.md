# Bundled preview transcoder (Offline FFmpeg)

`ffmpeg.exe` here is a small static FFmpeg build used by the Clips preview: AV1 and HEVC clips are
transcoded to a cached H.264 preview (audio copied), so they play without the Windows Store codec
extensions. The build copies it beside the engine as `decoder\ffmpeg.exe`; the installer ships it.

- Version: FFmpeg 9.1 (Copyright (c) 2000-2026 the FFmpeg developers)
- Licence: GPL-2.0-or-later, because it includes libx264 and libdav1d (both GPL-2.0-or-later)
- Size: 7,968,768 bytes
- SHA-256: `DE3F3A063FDBE579EF07B27A493D22B5258FECF213A1A2DB0286AD3D2F11B3D0`
- Imports only system DLLs: `bcrypt.dll`, `KERNEL32.dll`, `msvcrt.dll`, `SHELL32.dll`

Built from the official FFmpeg 9.1 tarball with MSYS2 mingw-w64 gcc 16.2.0, nasm,
`mingw-w64-x86_64-libx264` and `mingw-w64-x86_64-dav1d`:

```
./configure --prefix=... --target-os=mingw32 --arch=x86_64 \
  --disable-everything --disable-doc --disable-debug --disable-network --disable-autodetect \
  --disable-avdevice --enable-small --enable-gpl --enable-libx264 --enable-libdav1d --enable-lto \
  --enable-protocol=file --enable-demuxer=mov --enable-muxer=mp4 \
  --enable-decoder=av1,libdav1d,hevc,h264,aac --enable-encoder=libx264 \
  --enable-parser=av1,hevc,h264,aac \
  --enable-bsf=aac_adtstoasc,av1_frame_merge,av1_frame_split,av1_metadata,extract_extradata,h264_mp4toannexb,hevc_mp4toannexb \
  --enable-swscale --enable-avfilter --enable-filter=scale,format,null,anull,buffer,buffersink \
  --pkg-config-flags=--static \
  --extra-cflags="-Os -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-unwind-tables" \
  --extra-ldflags="-static -Wl,--gc-sections"
make -j ffmpeg.exe
strip --strip-all ffmpeg.exe
```

It is called only as `decoder\ffmpeg.exe` by `src/ombra-ui/clip_player.cpp`:
`-hide_banner -loglevel error -nostdin -y -i SRC -map 0:v:0 -map 0:a? -c:v libx264 -preset ultrafast -crf 18 -pix_fmt yuv420p -c:a copy -movflags +faststart OUT`.
