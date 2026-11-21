// The D3D11 answer to the macOS engine's depth resolve.
//
// Metal does not run a resolve pass: it adds a resolve attachment to the client's
// own render pass (descriptor.depthAttachment.resolveTexture) and the GPU does the
// work inside that pass, with MTLMultisampleDepthResolveFilterMax.  D3D11 has no
// depth resolve at all, so the pass is recorded on a deferred context here and
// executed as a command list - the D3D11 equivalent of a separate encoder - and
// the filter is reproduced exactly: the largest subsample wins, which is the
// nearest surface in a reversed-Z depth buffer.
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
   uint width = 0;
   uint height = 0;
   uint samples = 0;
   gDepth.GetDimensions(width, height, samples);

   const int2 coord = int2(input.position.xy);
   float value = gDepth.Load(coord, 0);
   [loop] for (uint index = 1; index < samples; ++index) {
      value = max(value, gDepth.Load(coord, index));
   }
   return value;
}
