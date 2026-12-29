# Optional upscaling / frame-generation runtimes

The NVIDIA Streamline/DLSS and AMD FidelityFX runtime DLLs are vendor binaries and are
not redistributed in this repository or in release archives. PrismShade still runs without
them; DLSS and FSR 3.1 upscaling/frame generation are enabled when the libraries are
present.

Place the DLLs in the `prismshade-framegen` folder inside the extracted kit, or under
`%LOCALAPPDATA%\PrismShade\prismshade-framegen\`:

- **NVIDIA Streamline v2.14.16 + DLSS 4:** `sl.interposer.dll`, `sl.common.dll`,
  `sl.dlss.dll`, `sl.dlss_g.dll`, `sl.reflex.dll`, `sl.pcl.dll`, `nvngx_dlss.dll`,
  `nvngx_dlssg.dll`
- **AMD FidelityFX SDK 2.4.0:** `amd_fidelityfx_loader_dx12.dll`,
  `amd_fidelityfx_framegeneration_dx12.dll`, `amd_fidelityfx_upscaler_dx12.dll`

Obtain them from NVIDIA's Streamline/DLSS distribution and AMD's FidelityFX SDK. Each
vendor's own license applies.
