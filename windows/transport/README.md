# Frame and depth transport helpers

`windows/transport/` contains the portable packet codecs and helpers used by the runtime
and diagnostic controls.

## PSWF frame metadata

`MSWindowsFrame.*` serializes a fixed 128-byte little-endian packet describing colour and
depth metadata from one producer frame. It never sends pointers, native struct padding,
depth pixels, guessed camera values or raw DXGI format numbers. A complete packet is passed
to `Receiver::accept_packet`; failed decoding or validation invalidates the current lease.
Byte-stream I/O must assemble exactly 128 bytes before decoding and reset the receiver on
disconnect/reconnect.

## PSDP depth packets

`MSDepthPacket.*` and `MSDepthCodec.*` implement the bounded depth-pixel packet format used
by the diagnostic/legacy depth path.

## Other files

- `MSRecording.*` — recording metadata helpers shared with the renderer and overlay.
- The current production colour/depth path is the shared-ring bridge page in
  `windows/bridge/MSBridgeLayout.h`; the PSWF pipe packets remain for
  `PrismShadeRuntime.dll` and legacy/diagnostic routes.

See [../bridge/README.md](../bridge/README.md) for the active bridge contract.
