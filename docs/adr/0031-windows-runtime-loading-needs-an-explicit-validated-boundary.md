# ADR 0031: Windows runtime loading needs an explicit validated boundary

Status: proposed

Date: 2026-10-07

## Context

The devs suggested
[Module-Stomping-Injector](https://github.com/Demos427/Module-Stomping-Injector) as a temporary
loader. Revision `97754db6fe0b307338d2da5908c1fcabee365c12` uses module stomping and
integrity-specific mapping machinery. It is not adopted: this conflicts with the project
rules excluding concealment and integrity evasion. No injector source or binaries are
imported, built or run.

The Windows runtime must preserve the current loader separation: the loading mechanism
delivers a runtime and explicitly starts it; graphics code does not know or select that
mechanism. An ordinary Roblox launch stays vanilla.

## Proposed decision

1. Prove the module in a synthetic D3D11 test host through normal platform DLL loading and
   an explicit idempotent start/stop ABI. Avoid graphics initialization or worker waits
   inside `DllMain` under the loader lock.
2. Select a real-client loading method only after Windows tester evidence shows it can be
   used without concealment or integrity-specific changes. Do not assume an ordinary
   attach works, and do not substitute a hidden fallback when it fails.
3. Keep delivery code under `windows/loaders/`, with describe/status/prepare/launch
   responsibilities equivalent to the existing loader contract. Startup, hook and frame
   controls must name the same target PID and build identity.
4. Expose unsupported delivery as an observed failure in launcher diagnostics. A loader
   failure must neither change rendering code nor trigger a different delivery method.

## Acceptance gates

- Windows tester verifies normal DLL load, repeated start, explicit stop and unload in the
  synthetic host with no leaked workers, pipes or GPU resources.
- An explicit real-client method is documented with its prerequisites and target-PID
  controls, and passes the no-concealment boundary.
- Failures, wrong architecture and unsupported client versions stop with specific reasons;
  no automatic loading occurs on a normal Roblox launch.

## Consequences

No Windows injector is provided by the foundation. This is an unverified engineering
dependency, not a claim that graphics modification is impossible. Metadata and synthetic
rendering work can progress independently of real-client delivery. This proposal does not
supersede the macOS loader decision or establish a supported Windows loading mechanism.
