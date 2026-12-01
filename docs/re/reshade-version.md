# The ReShade client set — the known-good delivery

This tree's `client\` folder is the client side of the ReShade build, copied over
because it is the arrangement that works on a live client. The port's own engine
(`PrismShadeRuntime`, the dxgi proxy host, the runtime-host tests) is still in
`windows\` and builds, but it is not what ships in `client\` until it can draw a
frame in a live client.

| file | what it is |
| --- | --- |
| `prismshade-reshade.dll` | ReShade, under a neutral name so the loader gives us ours |
| `dxgi.dll` | the same image under the proxy name the overlay resolves at start |
| `PrismShade.addon` | the menu; ReShade hosts it, the overlay draws the swapchain |
| `ReShade.ini` | effect search paths and the overlay key |
| `PrismClientPreset.ini` | the preset the kit starts on |

The kit's other half lives one level up: `overlay.exe` (shipped renamed
`eurotrucks2.exe`), `prismshade-injector.exe`, `PrismShadeProducer.dll`,
`graphics_cache.dll` and the loaders. `PrismShadeProducer.dll` is the producer the
host loads into the client; see `mv/README.md` for that route.

Depth in this arrangement comes from the producer inside the client, through the
named shared section the overlay opens — not from a reconstruction and not from a
mapped image.

## Rebuilding this set

The binaries are built from the ReShade-era checkout, not from this one:

```powershell
cd "C:\Users\Kai\Windows-prism-shade"
cmake --build windows\build-msvc --config Release --target overlay injector
cmake --build windows\build-msvc --config Release --target PrismShadeAddon PrismShadeProducer
# then copy the client files over this tree's client\
```

The engine work in this checkout rebuilds independently and is unaffected.
