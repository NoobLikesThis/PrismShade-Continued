// Copy-back pass for the cross-process under-UI scene service: reads the
// single-sample graded scene colour the overlay engine wrote into the shared
// texture and writes it into the client's scene render target (including the
// multisampled one). Compiled by hand into MSUnderUiCopyBytes.h.

Texture2D<float4> gScene : register(t0);

struct CopyOutput
{
   float4 position : SV_Position;
};

CopyOutput vs_main(uint id : SV_VertexID)
{
   CopyOutput output;
   const float2 corner = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);
   output.position = float4(corner, 0.0, 1.0);
   return output;
}

float4 ps_main(CopyOutput input) : SV_Target
{
   const int2 coord = int2(input.position.xy);
   return gScene.Load(int3(coord, 0));
}
