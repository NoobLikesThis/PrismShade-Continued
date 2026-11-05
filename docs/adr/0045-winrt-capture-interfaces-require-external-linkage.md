# ADR 0045: WinRT capture interfaces require external linkage

Status: implemented; optimized cross-build verified, live Windows validation pending

Date: 2026-11-05

The reported overlay access violation was an execute fault immediately after focus
setup, before the `CAPTURE mode=... supported=...` line. Disassembly of the shipped
MinGW release object showed that `WindowCapture::supported` called
`__cxa_pure_virtual` after successful WinRT activation, instead of dispatching
`IGraphicsCaptureSessionStatics::IsSupported` through the returned vtable.
`start`, `stop`, frame acquisition and closing objects had the same defect.

The hand-declared Windows interfaces lived in an anonymous namespace. GCC could
treat their type hierarchy as closed to implementations outside the translation
unit. Windows supplies those implementations at runtime, so that linkage was
incorrect. Capture ABI declarations, including optional SDK extensions, now live
in the named `capture_detail` namespace. Optimization remains enabled.

`tools/test_capture_dispatch.py` compiles the actual capture source at `-O3` and
rejects any reference to `__cxa_pure_virtual`. The control fails on the original
source and passes with the linkage correction. CTest runs it for MinGW builds;
the distribution build requires it before packaging.

The ZIP build rebuilds all kit binaries, discards stale staging files, requires
every dependency, writes a build ID and SHA-256 manifest, and checks the archive
against the staged bytes before replacing the previous ZIP. Process logs carry
that build ID rather than the fixed `2026-10-14-ghost-fix` string.

ReShade load-attempt log messages precede successful initialization. The launcher
requires the menu's initialization marker before reporting success. Missing
initialization evidence alone is not reported as proof of a native crash.

The compiler-level fault is reproduced and corrected. Windows capture, ReShade
initialization, presentation and input still require a live run of the rebuilt
kit on the affected Windows installation. Cross-compilation does not prove those
runtime results.

References:

- [ReShade 6.8 add-on loading](https://github.com/crosire/reshade/blob/v6.8.0/source/addon_manager.cpp)
- [GCC whole-program devirtualization and class linkage](https://gcc.gnu.org/pipermail/gcc/2021-August/237132.html)
