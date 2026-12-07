layout(push_constant) uniform Params {
    uint mode;
    uint stride;
    uint cbBytes;
    uint rectangle;
    uint firstVertex;
    uint posOffset;
    uint posStride;
    uint colorOffset;
    uint blendMode;
    uint colorFlags;
    uint videoGammaBits;
    uint unused2;
} params;

layout(set = 0, binding = 3, std430) readonly buffer VertexData {
    uint v[];
} vertexData;

layout(set = 0, binding = 4, std430) readonly buffer ConstantData {
    uint v[];
} constantData;

vec4 sat(vec4 value)
{
    return clamp(value, 0.0, 1.0);
}

vec4 rgba(uint value)
{
    return vec4(value & 255u, (value >> 8) & 255u,
                (value >> 16) & 255u, value >> 24) / 255.0;
}

uint vl(uint address)
{
    return vertexData.v[address / 4];
}

vec2 vl2(uint address)
{
    return uintBitsToFloat(uvec2(vl(address), vl(address + 4)));
}

vec3 vl3(uint address)
{
    return uintBitsToFloat(uvec3(vl(address), vl(address + 4), vl(address + 8)));
}

vec4 vl4(uint address)
{
    return uintBitsToFloat(uvec4(vl(address), vl(address + 4),
                                 vl(address + 8), vl(address + 12)));
}

vec4 cb(uint address)
{
    uint index = address / 4;
    return uintBitsToFloat(uvec4(constantData.v[index], constantData.v[index + 1],
                                 constantData.v[index + 2], constantData.v[index + 3]));
}

vec4 transform(vec4 position, uint offset)
{
    return position.x * cb(offset) + position.y * cb(offset + 16) +
           position.z * cb(offset + 32) + position.w * cb(offset + 48);
}
