#version 450
#extension GL_GOOGLE_include_directive : require
#include "replacement_common.glsl"

layout(location = 0) out vec4 color;
layout(location = 1) out vec4 uvCoverage;
layout(location = 2) out vec4 addColor;
layout(location = 3) out vec4 mulColor;
layout(location = 4) out vec2 maskUV;

struct Vary {
    vec4 pos;
    vec4 color;
    vec4 uvCoverage;
    vec4 add;
    vec4 mul;
    vec2 mask;
};

Vary rawVertex(uint id)
{
    Vary outputVertex = Vary(vec4(0, 0, 0, 1), vec4(1), vec4(0, 0, 1, 1),
                             vec4(0), vec4(1), vec2(0));
    uint address = id * params.stride;
    uint mode = params.mode;

    // Geometry debug: CPU-decoded local float3 positions, original row-vector
    // model and camera-relative view-projection matrices. No extra Y flip:
    // the existing Vulkan backend already sets a negative viewport height.
    if (mode >= 20u && mode <= 23u) {
        vec4 world = transform(vec4(vl3(id * 12u), 1.0), 0u);
        outputVertex.pos = transform(world, 64u);
        outputVertex.uvCoverage = world;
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
