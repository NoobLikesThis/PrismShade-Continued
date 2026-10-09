# Windows PrismBridge depth diagnostic

`MSDepthCapture.cpp` observes immediate-context Draw, DrawIndexed and instanced draw calls,
plus swapchain Present, using vendored MinHook. It records active color/depth attachments
in a fixed candidate pool, rejects array and non-base-mip views, compares attachment and
backbuffer aspect/scale, and ranks surviving candidates by observed draw vertices.
These are heuristics awaiting scene ownership validation by the devs.

For supported single-sample depth, three descriptor-cached typeless staging textures
receive full subresource copies at most every 100 ms. Later Present callbacks try Map
with DO_NOT_WAIT, decode row-pitched depth to floats, and leave unavailable readbacks pending.
There is no GPU completion wait or pipe I/O in the draw/Present hooks. Descriptor changes
can allocate resources; CPU conversion is diagnostic overhead that still needs measurement.
MSAA is explicitly unavailable until a Windows resolve control verifies its behavior.

`MSDepthPublisher.cpp` owns a latest-frame mailbox and a local, single-client named pipe.
A worker performs bounded overlapped writes; rendering uses a try-lock mailbox handoff.
Stop disables observation, joins the worker and releases capture resources. The runtime
stays pinned until process exit to preserve in-flight callback code and trampolines.

This path exports raw candidate pixels through `MSDepthPacket`, not validated geometry
or GPU handles. Camera, depth direction, viewport and scene topology remain unknown.
No depth-dependent effects are enabled. See [the tester controls](../TESTING.md).

## Presented color export

`MSColorPublisher` exports the game's single-sample RGBA8/BGRA8 presented color with a
shared keyed-mutex texture. Compatible sRGB sources copy into the corresponding UNORM
family without changing encoded pixel bytes. HDR and multisample color are not exported.
A local worker publishes frame/resource metadata and capture time. Producer key 0 and
consumer key 1 hand off ownership; producer acquisition and mailbox access are nonblocking.
The consumer copies into its own texture and releases key 0 before rendering effects.

Each pipe connection has a new session; descriptor/device/connection changes rebuild the
resource and advance generation. The worker monitors client process exit so an unconsumed
key cannot keep a dead viewer's connection alive indefinitely. Actual Windows resource
lifetime, resize and reconnect behavior still require GPU controls. Color is after UI;
this does not move any macOS effect stage or establish depth/color frame pairing.
