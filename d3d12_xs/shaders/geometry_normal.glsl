#ifndef GEOMETRY_NORMAL_GLSL
#define GEOMETRY_NORMAL_GLSL

// A zero normal is the explicit fallback sentinel, never a position failure.
vec3 previewUnitNormal(vec3 n)
{
    float length2=dot(n,n);
    return length2>1e-20 && !isinf(length2) && !isnan(length2)
        ? n*inversesqrt(length2) : vec3(0.0);
}

// Mesh shader 17a212bf5996844e: 04dc..0584 and 05f8..06ec.
// The two octahedral coordinates are independent of tangent and flags.
vec3 previewDecodeNormal(uint w)
{
    vec2 p;
    if ((w & 0x80000000u)!=0u)
        p=vec2(w&1023u,(w>>10u)&1023u)*(2.0/1023.0)-1.0;
    else
        p=vec2(w&255u,(w>>8u)&255u)*(2.0/255.0)-1.0;
    vec3 n=vec3(p,1.0-abs(p.x)-abs(p.y));
    float t=clamp(-n.z,0.0,1.0);
    n.x+=n.x>=0.0?-t:t;
    n.y+=n.y>=0.0?-t:t;
    return previewUnitNormal(n);
}

// Inverse-transpose direction, computed using cofactors. The determinant
// sign is retained for mirrored instances; its magnitude cancels on
// normalization. Singular transforms request the flat-normal fallback.
vec3 previewModelNormal(vec3 n,vec3 a,vec3 b,vec3 c)
{
    vec3 x=cross(b,c),y=cross(c,a),z=cross(a,b);
    float det=dot(a,x);
    if (!(abs(det)>1e-20) || isinf(det) || isnan(det)) return vec3(0.0);
    return previewUnitNormal((x*n.x+y*n.y+z*n.z)*sign(det));
}
#endif
