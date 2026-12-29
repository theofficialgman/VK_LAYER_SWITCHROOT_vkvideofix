# VP9 test

Checks the header and probability code in `../vp9.c` against a record of FFmpeg's software decoder. It runs on any computer.

1. Get [averne's FFmpeg](https://github.com/averne/FFmpeg), branch `nvtegra`, commit `caeec83`. Apply `ffmpeg.patch` to it, copy `extract.h` to
   `libavcodec/vp9poc.h`, and build it.
2. Make a record: `VP9RAW=clip.raw VP9DUMP=/dev/null ffmpeg -threads 1 -i clip.webm -f null -`
3. In the main folder: `make vp9-test && vp9-test/vp9-test clip.raw`

`extract.h` is made from that branch's `libavcodec/nvtegra_vp9.c`. It and `ffmpeg.patch` are LGPL 2.1 or later.
