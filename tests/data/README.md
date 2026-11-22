# Test clips

One second of FFmpeg's `testsrc2` pattern at 320x180, 25 fps, made with:

```
ffmpeg -f lavfi -i testsrc2=size=320x180:rate=25:duration=1 -c:v libx264 -profile:v high -g 25 -bf 2 -pix_fmt yuv420p -f mpegts h264_320x180.ts
ffmpeg -f lavfi -i testsrc2=size=320x180:rate=25:duration=1 -c:v mpeg2video -g 12 -b:v 300k -vf setsar=4/3 -f mpegts mpeg2_320x180.ts
ffmpeg -f lavfi -i testsrc2=size=320x180:rate=25:duration=1 -c:v libx265 -x265-params log-level=error -g 25 -pix_fmt yuv420p10le -f mpegts hevc10_320x180.ts
```

One second of a stereo sine tone (440 Hz left, 1 kHz right, 48 kHz) as MPEG-1 Layer II,
AAC (ADTS), and AC-3 and E-AC-3 as DVB carries them (PES private data with an AC-3 /
E-AC-3 descriptor, `system_b`); and a 440 Hz tone as AAC in LATM:

```
ffmpeg -f lavfi -i sine=frequency=440:duration=1:sample_rate=48000 -f lavfi -i sine=frequency=1000:duration=1:sample_rate=48000 -filter_complex "[0][1]amerge=inputs=2,asplit=4[a][b][c][d]" -map "[a]" -map "[b]" -map "[c]" -map "[d]" -c:a:0 mp2 -b:a:0 128k -c:a:1 aac -b:a:1 96k -c:a:2 ac3 -b:a:2 128k -c:a:3 eac3 -b:a:3 96k -mpegts_flags system_b -f mpegts audio_4codecs.ts
ffmpeg -f lavfi -i sine=frequency=440:duration=1:sample_rate=48000 -ac 2 -c:a aac -b:a 96k -mpegts_flags latm -f mpegts audio_aac_latm.ts
```

Used by `tests/test_video.cpp` and `tests/test_audio.cpp`.
