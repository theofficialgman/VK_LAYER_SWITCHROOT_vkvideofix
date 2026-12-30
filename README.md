# VK_LAYER_SWITCHROOT_vkvideofix

A Vulkan layer that makes hardware video decoding through Vulkan Video work on the Nintendo Switch (Tegra X1) with NVIDIA's L4T 36.5.2 driver.

The driver (540.5.0) offers H.264 and HEVC decoding on this chip, but crashes or decodes wrongly when a program uses it. This layer works around
the driver bugs behind that, and adds VP9, which the chip can decode and the driver doesn't offer.

| Codec | Extension | Formats | Size |
|---|---|---|---|
| H.264 | `VK_KHR_video_decode_h264` | 8-bit | up to 4K |
| HEVC | `VK_KHR_video_decode_h265` | 8 and 10-bit | up to 4096x2304 |
| VP9 | `VK_KHR_video_decode_vp9`, added by this layer | profile 0 (8-bit 4:2:0) | 144x144 to 4096x2304 |

There is no VP8 and no encoding.

The layer only changes the driver's code in memory, never its files. It does so when a program opens a device with `VK_KHR_video_queue`, and only
if it finds the code it expects. Other programs, driver versions and GPUs are left alone.

## Install

Switchroot's L4T 36.5.2 packages include the layer, in `switch-r36-fixes`; `switch-flatpak-36-5` makes it available to Flatpak programs. It is an
implicit layer: programs load it by themselves.

To build it, you need Vulkan headers 1.4.317 or newer. Ubuntu 24.04's are older, so get them separately:

    git clone --depth 1 https://github.com/KhronosGroup/Vulkan-Headers
    make VULKAN_HEADERS=Vulkan-Headers/include
    sudo make install VULKAN_HEADERS=Vulkan-Headers/include

Add `CROSS_COMPILE=aarch64-linux-gnu-` to build on another computer, and `DESTDIR=` to install into a folder. The library goes to
`/usr/lib/aarch64-linux-gnu`, the manifest to `/etc/vulkan/implicit_layer.d`. These are the files of the `switch-r36-fixes` package, which
`make install` overwrites.

`aliasfix`, another layer in `switch-r36-fixes`, corrects `VK_EXT_external_memory_host`: the driver promises coherent memory there that this chip
can't provide. Without it, pictures that FFmpeg copies to the CPU can contain old pixels. FFmpeg before 9.1 gets that wrong even with it.
Programs that show pictures without copying them to the CPU are not affected.

## Use

| Variable | Effect |
|---|---|
| `DISABLE_VKVIDEOFIX=1` | switches the layer off for a program |
| `VKVIDEOFIX_DEBUG=1` | prints what the layer does |
| `__GL_YIELD=USLEEP` | a setting of NVIDIA's driver: sleep while waiting for a picture, instead of keeping a CPU core busy. Decoding is as fast |

VP9 needs FFmpeg 8 or newer. In mpv:

    __GL_YIELD=USLEEP mpv --vo=gpu-next --gpu-api=vulkan --hwdec=vulkan video.mkv

mpv 0.42 with FFmpeg 9.1 and libplacebo 7.387 works best. mpv 0.37, the version in Ubuntu 24.04, needs `--profile=fast` too, or it drops frames at
4K60, and has no VP9. Switchroot's FFmpeg uses nvv4l2 for these formats even if Vulkan is asked for; for Vulkan, build one with
`--disable-nvv4l2 --enable-vulkan`.

Firefox 162 can use the layer only with its media sandbox off, which is not suitable for daily use.

## Driver bugs

| Driver bug | Effect without the layer |
|---|---|
| Buffer memory is used before it is set | Crash when a query pool or a video session's memory is set up |
| Memory of tiled pictures is not recorded | The decoder is given buffer handle 0 |
| Slice memory is unmapped after each decode, even if the program mapped it | Crash, or slices written into another buffer: wrong pictures |
| Buffers are registered again for every reference | Addresses are not filled in, the decoder faults |
| Maximum HEVC size reported as 4096x4096, but refused above 4096x2304 | HEVC falls back to software |
| `vkGetImageSubresourceLayout` gives memory plane 1 the layout of plane 0 | Wrong colours in Firefox |
| Graphics and video queue share a fence that a video submit frees 1-2 ms before it forgets it | mpv 0.41 with FFmpeg 8 crashed at 7 of 10 starts |
| To reuse one of its 8 command buffers, the driver waits for the newest picture, not for the one that used the buffer | One picture at a time from the ninth on: late frames in H.264 4K60 |
| The memory of decode status queries is cached by the CPU, which can't see what the decoder writes there | A program that waits for the status of a picture hangs |
| The memory of decode status queries is unmapped after each use, even if another thread is using it | Crash in programs that read the status of a picture in one thread and submit the next in another |

The top of [vkvideofix.c](vkvideofix.c) explains each fix.

## VP9

The layer passes VP9 sessions and pictures to the driver as HEVC ones, and replaces the function that writes the decoder's commands for them
([vp9_vulkan.c](vp9_vulkan.c)). It also does what a VP9 driver has to do on the CPU: read both frame headers, and adapt the probabilities between
frames ([vp9.c](vp9.c)).

Known limits:

- Videos smaller than 144x144 are refused.
- If the size changes without a key frame, FFmpeg opens a new session and what VP9 needs from the earlier frames is lost
  (`vp90-2-05-resize` of the libvpx test vectors).
- Segments that always use the third reference picture come out wrong (`vp90-2-segmentation-sf-akiyo`). Encoders rarely use this. nvv4l2 fails on
  this file too.
- Only one frame that adapts probabilities per submitted batch works. That is what FFmpeg does.

## Results

Compared with software decoding, frame by frame:

- H.264, HEVC and 10-bit HEVC at 1080p and 4K, 300 frames each, and after seeking: all exact.
- VP9 at 1080p (300 frames) and 4K (90 frames), after seeking, and several clips at the same time: all exact. Of the libvpx test vectors that the
  chip can take, 21 of 23 are exact; the other two are listed above.
- Vulkan conformance suite 1.4.7.2: all 79 decoding tests that the driver has the extensions for pass (H.264 22, HEVC 20, VP9 37). One line of the
  suite was changed: its bitstream buffer asks for memory that is coherent and cached (`MemoryRequirement::Cached` in
  `vktBitstreamBufferImpl.cpp`), which this chip doesn't have.

One run of about 150 gave wrong pictures during development, before the layer had its final form. The cause is not known.

Decoding speed in frames per second, 1500 frames, output discarded. Vulkan with FFmpeg 9.1, nvv4l2 with Switchroot's FFmpeg 6.1, which also copies
the pictures to the CPU:

| Clip | Vulkan | nvv4l2 |
|---|---|---|
| H.264 1080p | 273 | 220 |
| HEVC 1080p | 396 | 222 |
| HEVC 10-bit 1080p | 389 | 208 |
| VP9 1080p | 412 | 212 |
| H.264 4K | 74 | 69 |
| HEVC 4K | 106 | 78 |
| HEVC 10-bit 4K | 105 | 68 |
| VP9 4K | 122 | 78 |

## Tests

`test.sh CLIP CODEC [THREADS] [RUNS]`, on the Switch with `DISPLAY` set, decodes a clip through Vulkan and compares every frame with the software
decoder. It tests the build next to it, not the installed one. `FF=` names an FFmpeg with Vulkan and without nvv4l2, `FMT=p010` is for 10-bit clips:

    FF=~/ffmpeg/ffmpeg ./test.sh clip.mkv hevc 4 10

`make vp9-test` builds a check of `vp9.c` that runs on any computer, against a record of FFmpeg's software decoder (94 clips, no difference).
[vp9-test](vp9-test) describes how to make the records.

## Sources

- `nvdec_drv.h`: NVIDIA, MIT, from [open-gpu-doc](https://github.com/NVIDIA/open-gpu-doc), `classes/video/`
- `vp9_defaults.h`: VP9's default probabilities, printed from FFmpeg's tables in the chip's layout
- [averne's FFmpeg](https://github.com/averne/FFmpeg), branch `nvtegra`: the reference for the chip's VP9 setup.
  `vp9-test/extract.h` and `ffmpeg.patch` are based on it (LGPL 2.1 or later)

## License

GNU General Public License, version 2 or (at your option) any later version, see [LICENSE](LICENSE). Except `nvdec_drv.h` (MIT), and
`vp9-test/extract.h` and `vp9-test/ffmpeg.patch` (LGPL 2.1 or later).
