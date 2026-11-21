# Test clips

One second of FFmpeg's `testsrc2` pattern at 320x180, 25 fps, made with:

```
ffmpeg -f lavfi -i testsrc2=size=320x180:rate=25:duration=1 -c:v libx264 -profile:v high -g 25 -bf 2 -pix_fmt yuv420p -f mpegts h264_320x180.ts
ffmpeg -f lavfi -i testsrc2=size=320x180:rate=25:duration=1 -c:v mpeg2video -g 12 -b:v 300k -vf setsar=4/3 -f mpegts mpeg2_320x180.ts
ffmpeg -f lavfi -i testsrc2=size=320x180:rate=25:duration=1 -c:v libx265 -x265-params log-level=error -g 25 -pix_fmt yuv420p10le -f mpegts hevc10_320x180.ts
```

Used by `tests/test_video.cpp`.
