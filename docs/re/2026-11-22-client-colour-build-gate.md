# Client colour: the runtime is bound to a client build

Measured 2026-11-22 on `version-2c6fd5e09aaf4cfa`.

## What happens

With *Colour from the client* on, the controller takes the manual-map route
(`hookCapture` true → `run_manual_entry`) and maps `PrismShadeRuntime.dll` into
the client. The injector log ends at:

```
MANUALMAP present-derived 0x7ffde76af910 build-match=0
MANUALMAP vtable-run pointers=136
```

No status line follows, the colour pipe never starts, and the launcher shows the
session as failed. Refreshing the offsets cache does not change it: `build-match`
is a check inside the runtime image, not a lookup in the dump.

## Why depth is unaffected

The depth route does not use that check. It maps a small stub and writes one
context slot with offsets taken from the dump cache, which is regenerated against
the live client on demand. One route measures; the other carries a baked
expectation of the build it was compiled for.

The docs record the client at `version-4ea8e85481e34f46`; this machine now has
`2c6fd5e0`. The runtime was built against the former.

## What that means

- The colour line from the client is unavailable on this client build until the
  runtime is rebuilt against it. That is work in the client's binaries — locating
  the present entry and the context slots for this build — not a setting.
- Everything that depends on the dump cache is fine, and should be re-dumped for
  this build regardless: depth offsets are the obvious one.
- The setting stays in the launcher, off by default, with its description naming
  the requirement. Turning it on and seeing a failed session is expected until a
  runtime for `2c6fd5e0` exists.

## The two ways forward

1. **Rebuild the runtime for this build.** Same shape as the existing one, new
   entry and slot locations found from the updated dump. Gives colour and the
   in-client depth observer on one image.
2. **Extend the patchom stub to publish colour.** The stub already survives and
   already owns a shared surface; publishing the back buffer as well would keep
   one delivery mechanism and one build dependency — but it needs a slot that
   carries the back buffer on this build, and §12h.16 is the record of how easily
   a slot can report `ok=1` and never be called.
