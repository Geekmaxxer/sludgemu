// Presentation: draws one plane of a console present, scaled into its place in the window.

#define ROOT_SIGNATURE                                                                                 \
    "RootConstants(num32BitConstants = 9, b0),"                                                        \
    "DescriptorTable(SRV(t0)),"                                                                        \
    "StaticSampler(s0, filter = FILTER_MIN_MAG_MIP_LINEAR, addressU = TEXTURE_ADDRESS_CLAMP,"           \
    "              addressV = TEXTURE_ADDRESS_CLAMP, addressW = TEXTURE_ADDRESS_CLAMP)"

cbuffer Placement : register(b0) {
    float4 dest;   // left, top, right, bottom in clip space
    float4 source; // left, top, right, bottom in texture coordinates
    float sdr_white_nits; // converts an SDR plane to HDR10, with its white there; 0 shows it as it is
};

Texture2D<float4> plane : register(t0);
SamplerState linear_clamp : register(s0);

struct VertexOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

// Four vertices, drawn as a triangle strip: the corners of the destination rectangle.
[RootSignature(ROOT_SIGNATURE)]
VertexOut vs_main(uint id : SV_VertexID) {
    float2 corner = float2(id & 1, id >> 1);
    VertexOut o;
    o.position = float4(lerp(dest.xy, dest.zw, corner), 0.0, 1.0);
    o.uv = lerp(source.xy, source.zw, corner);
    return o;
}

float3 sdr_to_hdr10(float3 c) {
    c = select(c <= 0.04045, c / 12.92, pow((c + 0.055) / 1.055, 2.4));
    const float3x3 bt709_to_bt2020 = {
        0.6274040, 0.3292820, 0.0433136, 0.0690970, 0.9195400, 0.0113612, 0.0163916, 0.0880132, 0.8955950,
    };
    c = pow(mul(bt709_to_bt2020, c) * sdr_white_nits / 10000.0, 0.1593017578);
    return pow((0.8359375 + 18.8515625 * c) / (1.0 + 18.6875 * c), 78.84375);
}

[RootSignature(ROOT_SIGNATURE)]
float4 ps_main(VertexOut i) : SV_Target {
    float4 c = plane.Sample(linear_clamp, i.uv);
    if (sdr_white_nits > 0.0)
        c.rgb = sdr_to_hdr10(saturate(c.rgb));
    return c;
}
