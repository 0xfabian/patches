#version 450
#extension GL_GOOGLE_include_directive : require
#include "replacement_common.glsl"
#include "geometry_normal.glsl"

layout(set = 0, binding = 0) uniform sampler2D tex0;
layout(set = 0, binding = 1) uniform sampler2D tex1;
layout(set = 0, binding = 2) uniform sampler2D tex2;
layout(location = 0) in vec4 color;
layout(location = 1) in vec4 uvCoverage;
layout(location = 2) in vec4 addColor;
layout(location = 3) in vec4 mulColor;
layout(location = 4) in vec2 maskUV;
layout(location = 5) in vec3 geometryNormal;
layout(location = 0) out vec4 fragColor;

const uint VIDEO_LINEARIZE = 1u;
const uint TARGET_SRGB = 2u;
const uint SOURCE_SRGB = 4u;
const uint TARGET_A8 = 8u;
const uint DEBUG_GAME_UI = 16u;
const uint UI_SOURCE_SRGB = 32u;

vec3 srgbDecode(vec3 encoded)
{
    encoded = clamp(encoded, 0.0, 1.0);
    return mix(encoded / 12.92,
               pow((encoded + 0.055) / 1.055, vec3(2.4)),
               step(vec3(0.04045), encoded));
}

vec3 srgbEncode(vec3 linear)
{
    linear = clamp(linear, 0.0, 1.0);
    return mix(12.92 * linear,
               1.055 * pow(linear, vec3(1.0 / 2.4)) - 0.055,
               step(vec3(0.0031308), linear));
}

vec4 shadeVideo(vec2 uv)
{
    vec4 scale = cb(224);
    float luma = max(texture(tex0, uv * scale.xy).r, cb(240).x);
    float cbValue = texture(tex1, uv * scale.zw).r;
    float crValue = texture(tex2, uv * scale.zw).r;

    // Preserve the guest's Y'CbCr coefficients and chroma plane order.
    vec3 encoded = clamp(cb(128).rgb * crValue + cb(144).rgb * cbValue +
                         cb(160).rgb + cb(176).rgb * luma, 0.0, 1.0);

    // The original video transfer/LUT is not yet fully recovered. This
    // correction is confined to Bink's nonlinear RGB, before linearization.
    float gammaExponent = uintBitsToFloat(params.videoGammaBits);
    encoded = pow(encoded, vec3(max(gammaExponent, 0.01)));

    vec3 rgb = encoded;
    if ((params.colorFlags & VIDEO_LINEARIZE) != 0u)
        rgb = srgbDecode(encoded);

    return sat(vec4(rgb * color.rgb, color.a));
}

vec4 shade()
{
    uint mode = params.mode;
    vec4 vertexColor = color;
    vec2 uv = uvCoverage.xy;
    float coverage = uvCoverage.z;

    if (mode >= 20u && mode <= 27u) {
        if (mode == 21u)
            return vec4(0.35, 0.9, 0.8, 1.0);
        if (mode == 22u) {
            // Approximate view distance from the recovered perspective clip w.
            float distance = 1.0 / max(gl_FragCoord.w, 1e-8);
            float intensity = 1.0 - clamp(log2(1.0 + distance) / log2(10001.0), 0.0, 1.0);
            return vec4(vec3(intensity), 1.0);
        }
        // The varying is perspective-correctly interpolated by Vulkan.
        // Evaluate derivatives before choosing a fallback (uniform control
        // flow for quad derivatives), and normalize after interpolation.
        vec3 flatN=cross(dFdx(uvCoverage.xyz),dFdy(uvCoverage.xyz));
        float flatLen=length(flatN);
        flatN=flatLen>1e-12 && !isinf(flatLen) && !isnan(flatLen) ? flatN/flatLen : vec3(0,0,1);
        vec3 n=previewUnitNormal(geometryNormal);
        if(dot(n,n)==0.0) n=flatN;
        if (mode == 23u)
            return vec4(n * 0.5 + 0.5, 1.0);
        float light = 0.28 + 0.72 * abs(dot(n, normalize(vec3(0.3, -0.5, 0.8))));
        // Mode 5: color by packed position axis; use the same depth and lighting.
        if (mode >= 24u) {
            vec3 tint = mode == 24u ? vec3(1.0, 0.18, 0.16) :
                        mode == 25u ? vec3(0.2, 1.0, 0.22) :
                        mode == 26u ? vec3(0.22, 0.45, 1.0) : vec3(0.65);
            return vec4(tint * light, 1.0);
        }
        return vec4(vec3(0.55, 0.64, 0.72) * light, 1.0);
    }

    if (mode == 1 || mode == 10)
        return sat(vertexColor);

    if (mode == 13 || mode == 18) {
        // The guest samples both alpha channels directly; this is not SDF.
        vertexColor.a *= texture(tex0, uv).a;
        vertexColor.a *= texture(tex1, maskUV).a;
        return vertexColor;
    }

    if (mode == 14 || mode == 17) {
        vertexColor = sat(vertexColor * mulColor + addColor);
        vertexColor.a *= coverage;
        vertexColor.a *= texture(tex0, maskUV).a;
        return vertexColor;
    }

    if (mode == 15 || mode == 16) {
        vertexColor = sat(texture(tex0, uv) * mulColor + addColor);
        vertexColor.a *= coverage * texture(tex1, maskUV).a;
        return vertexColor;
    }

    if (mode == 19) {
        vertexColor.a *= texture(tex0, uv).a;
        return vertexColor;
    }

    if (mode == 2 || mode == 3) {
        vertexColor = sat(vertexColor * mulColor + addColor);
        vertexColor.a *= coverage;
        return vertexColor;
    }

    if (mode == 9)
        return shadeVideo(uv);

    vec4 sampled = texture(tex0, uv);

    if (mode == 5) {
        float distance = sampled.a;
        float aa = clamp(0.5 * fwidth(distance), 0.005, 0.25);
        float white = smoothstep(0.50 - aa, 0.50 + aa, distance);
        float alpha = smoothstep(0.36 - aa, 0.36 + aa, distance);
        float intensity = params.blendMode == 1 ? white * vertexColor.a
                                                : white / max(alpha, 0.00001);
        return vec4(vertexColor.rgb * intensity, alpha * vertexColor.a);
    }

    if (mode == 7)
        return sat(sampled * vertexColor);

    if (mode == 8) {
        vertexColor = sat(sampled * vertexColor);
        if ((params.colorFlags & TARGET_SRGB) == 0u)
            vertexColor.rgb = srgbEncode(vertexColor.rgb);
        return vertexColor;
    }

    if (mode == 11) {
        float slope = pow(max(0.0, addColor.y), addColor.z / max(addColor.w, 0.00001)) -
                      addColor.x;
        float intensity = clamp((sampled.a * slope + addColor.x) *
                                (1.0 - texture(tex1, uv).a), 0.0, 1.0);
        return vec4(intensity, intensity, intensity, 1.0);
    }

    if (mode == 12) {
        // PresentX contains display-referred colors. Compensate only for
        // the Vulkan image view's automatic sRGB decode/encode operations.
        bool targetSrgb = (params.colorFlags & TARGET_SRGB) != 0u;
        bool sourceSrgb = (params.colorFlags & SOURCE_SRGB) != 0u;
        if ((params.colorFlags & DEBUG_GAME_UI) != 0u) {
            // Both inputs represent display-referred colors. Undo automatic
            // sRGB sampling before keying out the native framebuffer's black
            // background. Alpha is not reliable after guest compositing.
            vec3 scene = sourceSrgb ? srgbEncode(sampled.rgb) : sampled.rgb;
            vec3 ui = texture(tex1, uv).rgb;
            if ((params.colorFlags & UI_SOURCE_SRGB) != 0u)
                ui = srgbEncode(ui);
            ui = clamp(ui, 0.0, 1.0);
            float peak = max(ui.r, max(ui.g, ui.b));
            // Soft black key: preserve bright subtitles, icons and messages.
            // Dark UI and black outlines cannot be recovered exactly here.
            float coverage = smoothstep(2.0 / 255.0, 0.15, peak);
            vec3 composited = mix(scene, ui, coverage);
            return vec4(targetSrgb ? srgbDecode(composited) : composited, 1.0);
        }
        if (targetSrgb && !sourceSrgb)
            sampled.rgb = srgbDecode(sampled.rgb);
        else if (!targetSrgb && sourceSrgb)
            sampled.rgb = srgbEncode(sampled.rgb);
        return vec4(sampled.rgb, 1.0);
    }

    vertexColor = sat(sampled * mulColor + addColor);
    vertexColor.a *= coverage;
    return vertexColor;
}

void main()
{
    fragColor = shade();
    // A8_UNORM attachments are stored as R8_UNORM on the host. Preserve
    // alpha for blend factors while routing the guest alpha into host red.
    if ((params.colorFlags & TARGET_A8) != 0u)
        fragColor.r = fragColor.a;
}
