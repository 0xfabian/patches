#version 450
#extension GL_GOOGLE_include_directive : require
#include "replacement_common.glsl"
#include "geometry_normal.glsl"

layout(location = 0) out vec4 color;
layout(location = 1) out vec4 uvCoverage;
layout(location = 2) out vec4 addColor;
layout(location = 3) out vec4 mulColor;
layout(location = 4) out vec2 maskUV;
layout(location = 5) out vec3 geometryNormal;

struct Vary {
    vec4 pos;
    vec4 color;
    vec4 uvCoverage;
    vec4 add;
    vec4 mul;
    vec2 mask;
};

// Packed vertex SSBO ABI: bias.xyz + permutation, scale.xyz + magic,
// followed by the original 8-byte Xbox 0x42 records.
vec3 decode_packed_position(uint id)
{
    uint address = 32u + id * 8u;
    uint lo = vl(address);
    uint hi = vl(address + 4u);
    // Exactly the same bit ranges as the working uint64_t CPU decoder.
    uint qx = bitfieldExtract(lo, 8, 24);
    uint qy = bitfieldExtract(lo, 0, 8) | (bitfieldExtract(hi, 0, 16) << 8u);
    uint qz = bitfieldExtract(hi, 16, 16);
    precise vec3 scaled = vl3(16u) * vec3(float(qx), float(qy), float(qz));
    precise vec3 decoded = vl3(0u) + scaled;
    uint p = vl(12u);
    return vec3(decoded[p & 3u], decoded[(p >> 2u) & 3u],
                decoded[(p >> 4u) & 3u]);
}

Vary rawVertex(uint id)
{
    Vary outputVertex = Vary(vec4(0, 0, 0, 1), vec4(1), vec4(0, 0, 1, 1),
                             vec4(0), vec4(1), vec2(0));
    uint address = id * params.stride;
    uint mode = params.mode;

    // Geometry: preserve the original model0 and VP offsets (0 and 64).
    // Packed 0x42 positions are decoded on the GPU. Float3 stays unchanged.
    if (mode >= 20u && mode <= 27u) {
        vec3 localPosition;
        if (params.stride == 8u) {
            if (uint(vertexData.v.length()) < 8u) {
                outputVertex.pos = vec4(2, 2, 2, 1);
                return outputVertex;
            }
            uint p = vl(12u);
            if (vl(28u) != 0x52414745u ||
                (p & 3u) > 2u || ((p >> 2u) & 3u) > 2u ||
                ((p >> 4u) & 3u) > 2u ||
                id >= (uint(vertexData.v.length()) - 8u) / 2u) {
                outputVertex.pos = vec4(2, 2, 2, 1);
                return outputVertex;
            }
            localPosition = decode_packed_position(id);
        } else {
            localPosition = vl3(id * 12u);
        }
        if (any(isnan(localPosition)) || any(isinf(localPosition)) ||
            any(greaterThan(abs(localPosition), vec3(1.0e7)))) {
            outputVertex.pos = vec4(2, 2, 2, 1);
            return outputVertex;
        }
        uint instance = uint(gl_InstanceIndex);
        // Instance zero follows the same transform path as the working shader.
        uint modelOffset = instance == 0u ? 0u : 160u + (instance - 1u) * 64u;
        vec4 world = transform(vec4(localPosition, 1.0), modelOffset);
        outputVertex.pos = transform(world, 64u);
        outputVertex.uvCoverage = world;
        uint normalStride=params.posStride;
        uint normalBase=params.colorOffset/4u;
        uint words=uint(vertexData.v.length());
        if ((normalStride==4u || normalStride==12u) && normalBase<=words &&
            id<(words-normalBase)/(normalStride/4u)) {
            uint normalAddress=params.colorOffset+id*normalStride;
            vec3 localNormal=normalStride==4u ? previewDecodeNormal(vl(normalAddress))
                : vl3(normalAddress);
            geometryNormal=previewModelNormal(localNormal,cb(modelOffset).xyz,
                cb(modelOffset+16u).xyz,cb(modelOffset+32u).xyz);
        }
        return outputVertex;
    }

    if (mode == 12) {
        vec2 uv = vec2((id << 1) & 2u, id & 2u);
        outputVertex.pos = vec4(uv * vec2(2, -2) + vec2(-1, 1), 0, 1);
        outputVertex.uvCoverage.xy = uv;
        return outputVertex;
    }

    if (mode == 10) {
        outputVertex.pos = vec4(vl3(params.posOffset + id * params.posStride), 1);
        outputVertex.color = vl4(params.colorOffset);
        return outputVertex;
    }

    if (mode == 14 || mode == 17) {
        uint attributes = vl(address + 4);
        uint offset = mode == 14 ? ((attributes >> 16) & 255u) * 96u : 0u;
        if (offset + 96u > params.cbBytes) {
            outputVertex.pos = vec4(2, 2, 0, 1);
            return outputVertex;
        }

        vec2 position = vl2(address + 8);
        outputVertex.color = rgba(vl(address));
        outputVertex.uvCoverage.z = float(attributes >> 24) / 255.0;
        outputVertex.add = cb(offset);
        outputVertex.mul = cb(offset + 16);
        vec4 maskX = cb(offset + 32);
        vec4 maskY = cb(offset + 48);
        vec4 rowX = cb(offset + 64);
        vec4 rowY = cb(offset + 80);
        vec2 clip = vec2(dot(position, rowX.xy) + rowX.w,
                         dot(position, rowY.xy) + rowY.w);
        outputVertex.pos = vec4(clip, 0, 1);
        outputVertex.mask = vec2(dot(clip, maskX.xy) + maskX.w,
                                 dot(clip, maskY.xy) + maskY.w);
        return outputVertex;
    }

    if (mode == 15 || mode == 16) {
        uint attributes = vl(address);
        uint offset = mode == 16 ? ((attributes >> 16) & 255u) * 128u : 0u;
        if (offset + 128u > params.cbBytes) {
            outputVertex.pos = vec4(2, 2, 0, 1);
            return outputVertex;
        }

        vec2 position = vl2(address + 4);
        outputVertex.uvCoverage.z = float(attributes >> 24) / 255.0;
        outputVertex.add = cb(offset);
        outputVertex.mul = cb(offset + 16);
        vec4 maskX = cb(offset + 32);
        vec4 maskY = cb(offset + 48);
        vec4 rowX = cb(offset + 64);
        vec4 rowY = cb(offset + 80);
        vec4 rowU = cb(offset + 96);
        vec4 rowV = cb(offset + 112);
        vec2 clip = vec2(dot(position, rowX.xy) + rowX.w,
                         dot(position, rowY.xy) + rowY.w);
        outputVertex.pos = vec4(clip, 0, 1);
        outputVertex.mask = vec2(dot(clip, maskX.xy) + maskX.w,
                                 dot(clip, maskY.xy) + maskY.w);
        outputVertex.uvCoverage.xy = vec2(dot(position, rowU.xy) + rowU.w,
                                          dot(position, rowV.xy) + rowV.w);
        return outputVertex;
    }

    if (mode == 18 || mode == 19) {
        uint recordSize = mode == 18 ? 96u : 64u;
        uint offset = (vl(address + 20) & 255u) * recordSize;
        if (offset + recordSize > params.cbBytes) {
            outputVertex.pos = vec4(2, 2, 0, 1);
            return outputVertex;
        }

        vec2 position = vl2(address + 12);
        uint positionOffset = offset + (mode == 18 ? 64u : 32u);
        vec4 rowX = cb(positionOffset);
        vec4 rowY = cb(positionOffset + 16u);
        vec2 clip = vec2(dot(position, rowX.xy) + rowX.w,
                         dot(position, rowY.xy) + rowY.w);
        outputVertex.pos = vec4(clip, 0, 1);
        outputVertex.color = rgba(vl(address)) * cb(offset + 16u) + cb(offset);
        outputVertex.uvCoverage.xy = vl2(address + 4);
        if (mode == 18) {
            vec4 maskX = cb(offset + 32u);
            vec4 maskY = cb(offset + 48u);
            outputVertex.mask = vec2(dot(clip, maskX.xy) + maskX.w,
                                     dot(clip, maskY.xy) + maskY.w);
        }
        return outputVertex;
    }

    if (mode == 13) {
        if (params.cbBytes < 96u) {
            outputVertex.pos = vec4(2, 2, 0, 1);
            return outputVertex;
        }

        vec2 position = vl2(address + 12);
        vec4 maskX = cb(32);
        vec4 maskY = cb(48);
        vec4 rowX = cb(64);
        vec4 rowY = cb(80);
        vec2 clip = vec2(dot(position, rowX.xy) + rowX.w,
                         dot(position, rowY.xy) + rowY.w);
        outputVertex.pos = vec4(clip, 0, 1);
        outputVertex.color = rgba(vl(address)) * cb(16) + cb(0);
        outputVertex.uvCoverage.xy = vl2(address + 4);
        outputVertex.mask = vec2(dot(clip, maskX.xy) + maskX.w,
                                 dot(clip, maskY.xy) + maskY.w);
        return outputVertex;
    }

    if (mode == 2 || mode == 3) {
        uint attributes = vl(address + 4);
        uint offset = mode == 2 ? ((attributes >> 16) & 255u) * 64u : 0u;
        if (offset + 64 > params.cbBytes) {
            outputVertex.pos = vec4(2, 2, 0, 1);
            return outputVertex;
        }

        vec2 position = vl2(address + 8);
        outputVertex.color = rgba(vl(address));
        outputVertex.uvCoverage.z = float(attributes >> 24) / 255.0;
        outputVertex.add = cb(offset);
        outputVertex.mul = cb(offset + 16);
        vec4 rowX = cb(offset + 32);
        vec4 rowY = cb(offset + 48);
        outputVertex.pos = vec4(dot(position, rowX.xy) + rowX.w,
                                dot(position, rowY.xy) + rowY.w, 0, 1);
        return outputVertex;
    }

    if (mode == 4 || mode == 5 || mode == 6) {
        vec2 position = vl2(address + (mode == 5 ? 12u : 4u));
        vec4 rowX = cb(32);
        vec4 rowY = cb(48);
        outputVertex.pos = vec4(dot(position, rowX.xy) + rowX.w,
                                dot(position, rowY.xy) + rowY.w, 0, 1);
        outputVertex.add = cb(0);
        outputVertex.mul = cb(16);
        if (mode == 5) {
            outputVertex.color = sat(rgba(vl(address)) * outputVertex.mul + outputVertex.add);
            outputVertex.uvCoverage.xy = vl2(address + 4);
        } else {
            outputVertex.uvCoverage.z = float(vl(address) >> 24) / 255.0;
            vec4 rowU = cb(64);
            vec4 rowV = cb(80);
            outputVertex.uvCoverage.xy = vec2(dot(position, rowU.xy) + rowU.w,
                                              dot(position, rowV.xy) + rowV.w);
        }
        return outputVertex;
    }

    vec3 position = vl3(address);
    outputVertex.color = rgba(vl(address + 12));
    outputVertex.uvCoverage.xy = vl2(address + 16);
    if (mode == 7 || mode == 8 || mode == 9)
        outputVertex.pos = transform(transform(vec4(position, 1), 0), 64);
    else
        outputVertex.pos = vec4(position, 1);
    if (mode == 1)
        outputVertex.color = sat(outputVertex.color * cb(0));
    if (mode == 11)
        outputVertex.add = cb(0);
    return outputVertex;
}

void main()
{
    uint id = uint(gl_VertexIndex);
    geometryNormal = vec3(0.0);
    Vary outputVertex;
    if (params.rectangle != 0) {
        // Xbox RECTLIST supplies three corners; reconstruct the fourth on GPU.
        uint first = params.firstVertex;
        if (id == 0)
            outputVertex = rawVertex(first + 1);
        else if (id == 1)
            outputVertex = rawVertex(first);
        else if (id == 2)
            outputVertex = rawVertex(first + 2);
        else {
            Vary a = rawVertex(first);
            Vary b = rawVertex(first + 1);
            Vary c = rawVertex(first + 2);
            a.pos = a.pos + c.pos - b.pos;
            a.color = a.color + c.color - b.color;
            a.uvCoverage = a.uvCoverage + c.uvCoverage - b.uvCoverage;
            a.mask = a.mask + c.mask - b.mask;
            outputVertex = a;
        }
    } else {
        outputVertex = rawVertex(id);
    }
    gl_Position = outputVertex.pos;
    gl_PointSize = 1;
    color = outputVertex.color;
    uvCoverage = outputVertex.uvCoverage;
    addColor = outputVertex.add;
    mulColor = outputVertex.mul;
    maskUV = outputVertex.mask;
}
