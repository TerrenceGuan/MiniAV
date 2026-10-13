# Test media

`Test96.mp4` is a deterministic synthetic fixture. It contains a generated
640×360 MPEG-4 Part 2 test pattern and a generated 440 Hz AAC audio track; it
contains no recorded screen, voice, account, path or other personal data.

It was generated with:

```powershell
ffmpeg -f lavfi -i "testsrc2=size=640x360:rate=30:duration=10.1" `
  -f lavfi -i "sine=frequency=440:sample_rate=48000:duration=10.1" `
  -map 0:v:0 -map 1:a:0 -c:v mpeg4 -q:v 8 -pix_fmt yuv420p `
  -c:a aac -b:a 96k -shortest -movflags +faststart Test96.mp4
```

SHA-256: `27A18509FE2F55588262CD396A4D2E9AAF1E6046C0483E326F90B52127FC9431`
