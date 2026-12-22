#include <metal_stdlib>
using namespace metal;

struct VertexOut {
    float4 position [[position]];
    float2 texCoord;
};

struct FrameUniforms {
    float2 scale;
    int isFullRange;
};

vertex VertexOut aetherVertex(uint vertexID [[vertex_id]], constant FrameUniforms &u [[buffer(0)]]) {
    const float2 positions[4] = {
        float2(-1.0, -1.0),
        float2( 1.0, -1.0),
        float2(-1.0,  1.0),
        float2( 1.0,  1.0)
    };
    const float2 uvs[4] = {
        float2(0.0, 1.0),
        float2(1.0, 1.0),
        float2(0.0, 0.0),
        float2(1.0, 0.0)
    };

    VertexOut out;
    out.position = float4(positions[vertexID] * u.scale, 0.0, 1.0);
    out.texCoord = uvs[vertexID];
    return out;
}

fragment float4 aetherFragmentNV12(
    VertexOut in [[stage_in]],
    texture2d<float, access::sample> yTex [[texture(0)]],
    texture2d<float, access::sample> cbcrTex [[texture(1)]],
    constant FrameUniforms &u [[buffer(0)]]
) {
    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);
    float y = yTex.sample(s, in.texCoord).r;
    float2 uv = cbcrTex.sample(s, in.texCoord).rg - float2(0.5, 0.5);

    float3 rgb;
    if (u.isFullRange != 0) {
        // BT.709 Full Range
        rgb.r = y + 1.5748 * uv.y;
        rgb.g = y - 0.1873 * uv.x - 0.4681 * uv.y;
        rgb.b = y + 1.8556 * uv.x;
    } else {
        // BT.709 Video Range (16..235 / 16..240)
        float ys = (y - (16.0 / 255.0)) * 1.16438356;
        rgb.r = ys + 1.792741 * uv.y;
        rgb.g = ys - 0.213249 * uv.x - 0.532909 * uv.y;
        rgb.b = ys + 2.112402 * uv.x;
    }
    return float4(clamp(rgb, 0.0, 1.0), 1.0);
}
