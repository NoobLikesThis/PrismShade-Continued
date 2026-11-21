// The D3D11 answer to the macOS engine's depth resolve.
//
// Metal resolves a multisampled depth attachment with
// MTLStoreActionMultisampleResolve and MTLMultisampleDepthResolveFilterSample0,
// which D3D11 has no equivalent for: ID3D11DeviceContext::ResolveSubresource is a
// colour-path call and silently does nothing for a depth resource (measured - the
// surface stayed constant and never validated).  So the resolve is done here:
// read sample zero of the multisampled depth and write it into a single-sample
// R32_FLOAT target, which is what the shared surface then receives.
//
// Compiled by hand into MSMsaaResolveBytes.h so the stub needs no d3dcompiler
// import inside the client (a missing import there is a jump to nothing - that
// killed the 20:08 client).

Texture2DMS<float> gDepth : register(t0);

struct ResolveOutput {
   float4 position : SV_Position;
};

// A single oversized triangle covers the target with no vertex or index buffer.
ResolveOutput vs_main(uint id : SV_VertexID)
{
   ResolveOutput output;
   const float2 corner = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);
   output.position = float4(corner, 0.0, 1.0);
   return output;
}

float ps_main(ResolveOutput input) : SV_Target
{
   return gDepth.Load(int2(input.position.xy), 0);
}
