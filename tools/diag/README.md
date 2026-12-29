# pair-align

Read-only diagnostic for the bridge colour/depth pair published by the stub.

`pair-align.exe` reads `%TEMP%\prismshade-bridge-<pid>.txt`, opens the published
colour slot and paired depth ring slot as shared D3D11 textures on the same adapter,
and copies them to staging while holding the colour keyed mutex for one copy
(3 ms timeout). Nothing is written to the client or overlay.

It reports:

- bridge frame, colour/depth shared handles, pair choice/changes and depth stats;
- `SPATIAL`: cosine similarity of full-resolution depth-edge and colour-edge maps
  over pixel shifts `[-radius, +radius]` (peak should be `(0,0)`);
- `DIFFLAG`: cosine similarity between frame-to-frame depth changes and
  frame-to-frame colour changes at lags `-2..+2`, which works even on tiny idle
  animation motion where whole-edge cosine is dominated by the static scene;
- `VERDICT`: same-frame, depth behind colour, or depth ahead of colour.

Build (VS x64 toolchain):

```powershell
cmd /c 'call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 && cl /nologo /std:c++17 /W4 /permissive- /EHsc /O2 tools\diag\pair-align.cpp /Fe:tools\diag\pair-align.exe d3d11.lib dxgi.lib'
```

Run against a live session:

```powershell
.\tools\diag\pair-align.exe --pid 52708 --frames 120 --full 0
.\tools\diag\pair-align.exe --pid 52708 --frames 4 --full 1 --radius 4
```

Optional `--dump <dir>` writes the first full-resolution frame as raw `luma.f32` /
`depth.f32`, grey BMPs, and an RGB `edges.bmp` (depth edges tinted red over the
colour luminance). `--wait-motion <sec>` waits for larger camera motion before
capturing; `--motion-threshold` sets the threshold.
