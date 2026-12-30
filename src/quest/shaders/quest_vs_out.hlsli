// QVSOut (QUEST_SHADERS_DESIGN v2.1 6.2): what E_quest writes and every Quest PS wrapper reads. The PS wrapper declares
// the whole struct, so the PS input signature equals the VS output signature.
struct QVSOut
{
    float4 clip : SV_Position;
    float3 worldpos : WORLDPOS;
    float3 objectpos : OBJECTPOS;
    float4 color : COLOR;
    float4 blend : BLEND;
    float2 uv0 : UV0;
    float2 uv1 : UV1;
    float2 uv2 : UV2;
    float2 uv3 : UV3;
    float3 normal : NORMAL;
    float4 tangent : TANGENT;
    float3 lightuv : LIGHTUV;
    nointerpolation uint eyeidx : EYEIDX;
    nointerpolation uint arraytexidx : ARRAYTEXIDX;
    nointerpolation uint lpidx : LPIDX;
    float fogamt : FOGAMT;
    nointerpolation uint irrbufferoffset : IRRBUFFEROFFSET;
    float3 normalws : NORMALWS;
    float3 positionws : POSITIONWS;
    float3 prevposition : PREVPOSITION;
};
