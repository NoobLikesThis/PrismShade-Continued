# MV — the reverse-engineered delivery, kept for reference

`MV 2.7.1` is the overlay this project learned its client-side delivery from.
The findings are written up in `../mv-route.md`, `../2026-11-20-mv-loader-trace.md`
and `../2026-11-20-mv-shared-depth.md`; this folder holds the tools that produced
them, so a later session can re-run the reads instead of rebuilding them.

| file | what it does |
|---|---|
| `run_mv.py`, `run_mv.ps1`, `run_mv_dump.ps1`, `run-mvmethod.cmd` | launch the traced host and dump its image |
| `dump_mv.py` | region dump of a live pid into `out/re/` |
| `find_mv_sections.py` | locate the loader's RX sections in a dump |
| `mvunpack.py` | rebuild the unpacked image from the dump |
| `mv_payload_*.py` | find and read the payload the host carries |
| `mv_inspect.ps1`, `mv_grab_image.py` | live inspection and screenshot of the host |
| `mv_scan_all.py`, `mv_backing.py`, `mv_find_slot_write.py`, `mv_overwrite_probe.py` | scan and probe helpers |
| `mv_at.py`, `mv_entry.py`, `mv_funcmap.py`, `mv_refscan.py`, `mv_slots.py`, `mv_trace.py` | IDA scripts (run with `idat.exe -S`) |
| `mv271-*.txt`, `mvraw-*.txt`, `mvdxgi-strings.txt` | the string sets the write-ups quote |
| `mvscan*.log`, `mvpay-*.log`, `mvfull*.log`, `mvmethod-*.log`, `mvsection-*.log` | the live runs |
| `mv-h4*.txt`, `mv-handles*.txt` | handle and heap reads |

The IDA databases and the 43 MB images (`refs/dump-mv3b`, `refs/dump-mv4`) stay
in the ReShade-era checkout: they are large, and every conclusion drawn from them
is already in the three write-ups.

## What we took from it

The part that ships is the delivery, not the overlay: a producer DLL loaded into
the client with `LoadLibrary` against the live swapchain, hooking by exchanging
the device and context method tables, publishing depth through a named shared
section. No image is mapped and no client code page is written. In this tree that
is `PrismShadeProducer.dll` + `prismshade-injector.exe external <pid> 0` with
`PRISMSHADE_LOAD_PROXY` pointing at the producer — the route the launcher arms.
