// Native PC shader replacement for decoded Xbox UI draw packets.
// This is ordinary SM5 HLSL, not Xbox shader microcode.
Texture2D<float4> tex0 : register(t0);
Texture2D<float4> tex1 : register(t1);
Texture2D<float4> tex2 : register(t2);
SamplerState linearClamp : register(s0);
cbuffer Draw : register(b0) {
    uint mode; uint blendMode; uint pad1; uint pad2;
    float4 coeffCr, coeffCb, coeffOffset, coeffY;
    float4 videoScale;
    float4 videoMisc;
};
struct In {
    float4 pos : POSITION; // x/y, reciprocal W, guest-transform flag
    float4 color : COLOR0;
    float4 uvCoverage : TEXCOORD0; // u, v, coverage, opacity
    float4 add : TEXCOORD1;
    float4 mul : TEXCOORD2;
    float4 row0 : TEXCOORD3;
    float4 row1 : TEXCOORD4;
    float4 viewport : TEXCOORD5;
};
struct Vary {
    float4 pos : SV_Position;
    float4 color : COLOR0;
    float4 uvCoverage : TEXCOORD0;
    float4 add : TEXCOORD1;
    float4 mul : TEXCOORD2;
};
Vary vs_main(In v) {
    Vary o;
    float w = 1.0 / max(v.pos.z, 0.000001);
    float2 xy=v.pos.xy;
    if(v.pos.w>0.5) {
        float x=dot(v.pos.xy,v.row0.xy)+v.row0.w;
        float y=dot(v.pos.xy,v.row1.xy)+v.row1.w;
        xy=float2((x+1)*0.5,(1-y)*0.5)*v.viewport.zw+v.viewport.xy;
    }
    o.pos = float4((2*xy.x-1)*w, (1-2*xy.y)*w, 0, w);
    o.color=v.color; o.uvCoverage=v.uvCoverage; o.add=v.add; o.mul=v.mul;
    return o;
}
float4 ps_main(Vary v) : SV_Target0 {
    float4 c=v.color;
    float2 uv=v.uvCoverage.xy;
    float coverage=v.uvCoverage.z;
    // Enum values match ui_debug_frame.h. 11 is the video replacement.
    if (mode == 0 || mode == 9) return saturate(c);
    if (mode == 2) return float4(c.rgb, saturate(c.a*coverage));
    if (mode == 3) { c=saturate(c*v.mul+v.add); c.a*=coverage; return c; }
    if (mode == 11) {
        float y=max(tex0.Sample(linearClamp,uv*videoScale.xy).r, videoMisc.x);
        float cb=tex1.Sample(linearClamp,uv*videoScale.zw).r;
        float cr=tex2.Sample(linearClamp,uv*videoScale.zw).r;
        float3 rgb=(coeffCr.rgb*cr+coeffCb.rgb*cb+coeffOffset.rgb+coeffY.rgb*y)*c.rgb;
        return saturate(float4(rgb,c.a));
    }
    float4 s=tex0.Sample(linearClamp,uv);
    if (mode == 1) {
        float d=s.r;
        float aa=clamp(0.5*fwidth(d),0.005,0.25);
        float white=smoothstep(0.50-aa,0.50+aa,d);
        float alpha=smoothstep(0.36-aa,0.36+aa,d);
        float level=blendMode==1?white*c.a:white/max(alpha,0.00001);
        return float4(level,level,level,alpha*c.a);
    }
    if (mode == 5) {
        // SDF alpha-atlas replacement. White interior, black outline.
        float d=s.a;
        float aa=clamp(0.5*fwidth(d),0.005,0.25);
        float white=smoothstep(0.50-aa,0.50+aa,d);
        float alpha=smoothstep(0.36-aa,0.36+aa,d);
        float level=blendMode==1?white*c.a:white/max(alpha,0.00001);
        return float4(c.rgb*level,alpha*c.a);
    }
    if (mode == 7) return saturate(s*c);
    if (mode == 8) {
        c=saturate(s*c);
        c.rgb=lerp(12.92*c.rgb,1.055*pow(c.rgb,1.0/2.4)-0.055,step(0.0031308,c.rgb));
        return c;
    }
    if (mode == 10) {
        float slope=pow(max(0,v.add.y),v.add.z/max(v.add.w,0.00001))-v.add.x;
        float z=saturate((s.a*slope+v.add.x)*(1-tex1.Sample(linearClamp,uv).a));
        return float4(z,z,z,1);
    }
    // RGBA and dither (dither noise not reconstructed).
    c=saturate(s*v.mul+v.add); c.a*=coverage; return c;
}
