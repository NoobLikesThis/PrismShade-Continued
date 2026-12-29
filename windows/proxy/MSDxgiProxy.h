#pragma once

// The dxgi.dll proxy that carries the producer into the client.
//
// A file named dxgi.dll beside RobloxPlayerBeta.exe is what the loader resolves
// when the client imports DXGI, so this module runs inside the client with no
// injector, no mapped image and no remote thread.  It forwards the DXGI entry
// points to the real system library and, once the client has created its
// swapchain, hooks the device context's PSSetShader to sample the depth-surface
// binding at the sky pass.
//
// What it does not do: patch code pages, suspend threads, allocate in the
// client's heap, or create any window.  Both hooks are method-table swaps on COM
// objects, so no module's code is written to and no render thread can observe a
// half-installed patch.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace prismshade::windows {

// Attaches to a swapchain the caller already found.  A proxy loaded at startup
// sees the client create it; a module loaded into a running client does not, so
// the host hands the object over and the same table flip runs from here.
bool proxy_attach_swapchain(void *swapchain);

// Resolves the real dxgi and prepares the forwarding side.  Called from
// DllMain(PROCESS_ATTACH), where only the loader's own libraries are touched.
bool proxy_start(HMODULE self);

// Drops the tables we own and closes the shared section.  Not called from
// DllMain(DETACH) on purpose: releasing COM objects under the loader lock can
// deadlock, and the process is going away anyway.
void proxy_stop();

}
