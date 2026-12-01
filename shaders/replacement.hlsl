// Native replacement shaders. Original guest byte streams, never expanded vertices.
ByteAddressBuffer vertexData : register(t3);
ByteAddressBuffer constantData : register(t4);
Texture2D<float4> tex0 : register(t0);
Texture2D<float4> tex1 : register(t1);
Texture2D<float4> tex2 : register(t2);
SamplerState linearClamp : register(s0);
cbuffer Params : register(b0) {
 uint mode; uint stride; uint cbBytes; uint rectangle;
 uint firstVertex; uint posOffset; uint posStride; uint colorOffset;
 uint blendMode; uint unused0; uint unused1; uint unused2;
};
struct Vary { float4 pos:SV_Position; float4 color:COLOR0; float4 uvCoverage:TEXCOORD0; float4 add:TEXCOORD1; float4 mul:TEXCOORD2; };
float4 rgba(uint v) { return float4(v&255,(v>>8)&255,(v>>16)&255,v>>24)/255.0; }
float4 cb(uint a) { return asfloat(constantData.Load4(a)); }
float4 transform(float4 p,uint offset) { return p.x*cb(offset)+p.y*cb(offset+16)+p.z*cb(offset+32)+p.w*cb(offset+48); }
Vary rawVertex(uint id) {
 Vary o; o.pos=float4(0,0,0,1);o.color=1;o.uvCoverage=float4(0,0,1,1);o.add=0;o.mul=1;
 uint a=id*stride;
 if(mode==12) { // presentation: fullscreen triangle, no vertex buffer.
   float2 uv=float2((id<<1)&2,id&2);o.pos=float4(uv*float2(2,-2)+float2(-1,1),0,1);o.uvCoverage.xy=uv;return o;
 }
 if(mode==10) {
   o.pos=float4(asfloat(vertexData.Load3(posOffset+id*posStride)),1);o.color=asfloat(vertexData.Load4(colorOffset));return o;
 }
 if(mode==2||mode==3) {
   uint attr=vertexData.Load(a+4);uint off=mode==2?((attr>>16)&255)*64:0;
   if(off+64>cbBytes) {o.pos=float4(2,2,0,1);return o;}
   float2 p=asfloat(vertexData.Load2(a+8));o.color=rgba(vertexData.Load(a));o.uvCoverage.z=(attr>>24)/255.0;
   o.add=cb(off);o.mul=cb(off+16);float4 x=cb(off+32),y=cb(off+48);
   o.pos=float4(dot(p,x.xy)+x.w,dot(p,y.xy)+y.w,0,1);return o;
 }
 if(mode==4||mode==5||mode==6) {
   float2 p=asfloat(vertexData.Load2(a+(mode==5?12:4)));float4 x=cb(32),y=cb(48);
   o.pos=float4(dot(p,x.xy)+x.w,dot(p,y.xy)+y.w,0,1);o.add=cb(0);o.mul=cb(16);
   if(mode==5){o.color=saturate(rgba(vertexData.Load(a))*o.mul+o.add);o.uvCoverage.xy=asfloat(vertexData.Load2(a+4));}
   else{o.uvCoverage.z=(vertexData.Load(a)>>24)/255.0;float4 u=cb(64),v=cb(80);o.uvCoverage.xy=float2(dot(p,u.xy)+u.w,dot(p,v.xy)+v.w);}return o;
 }
 float3 p=asfloat(vertexData.Load3(a));o.color=rgba(vertexData.Load(a+12));o.uvCoverage.xy=asfloat(vertexData.Load2(a+16));
 if(mode==7||mode==8||mode==9) o.pos=transform(transform(float4(p,1),0),64);
 else o.pos=float4(p,1);
 if(mode==1)o.color=saturate(o.color*cb(0));
 if(mode==11)o.add=cb(0);
 return o;
}
Vary vs_main(uint id:SV_VertexID) {
 if(rectangle!=0){
   if(id==0)return rawVertex(firstVertex+1);
   if(id==1)return rawVertex(firstVertex);
   if(id==2)return rawVertex(firstVertex+2);
   Vary a=rawVertex(firstVertex),b=rawVertex(firstVertex+1),c=rawVertex(firstVertex+2);
   a.pos=a.pos+c.pos-b.pos;a.color=a.color+c.color-b.color;a.uvCoverage=a.uvCoverage+c.uvCoverage-b.uvCoverage;return a;
 }
 return rawVertex(id);
}
float4 ps_main(Vary v):SV_Target0 {
 float4 c=v.color;float2 uv=v.uvCoverage.xy;float coverage=v.uvCoverage.z;
 if(mode==1||mode==10)return saturate(c);
 if(mode==2||mode==3){c=saturate(c*v.mul+v.add);c.a*=coverage;return c;}
 if(mode==9){float4 s=cb(224);float y=max(tex0.Sample(linearClamp,uv*s.xy).r,cb(240).x);float b=tex1.Sample(linearClamp,uv*s.zw).r;float r=tex2.Sample(linearClamp,uv*s.zw).r;return saturate(float4((cb(128).rgb*r+cb(144).rgb*b+cb(160).rgb+cb(176).rgb*y)*c.rgb,c.a));}
 float4 s=tex0.Sample(linearClamp,uv);
 if(mode==5){float d=s.a;float aa=clamp(.5*fwidth(d),.005,.25);float white=smoothstep(.50-aa,.50+aa,d),alpha=smoothstep(.36-aa,.36+aa,d);float l=blendMode==1?white*c.a:white/max(alpha,.00001);return float4(c.rgb*l,alpha*c.a);}
 if(mode==7)return saturate(s*c);
 if(mode==8){c=saturate(s*c);c.rgb=lerp(12.92*c.rgb,1.055*pow(c.rgb,1.0/2.4)-.055,step(.0031308,c.rgb));return c;}
 if(mode==11){float slope=pow(max(0,v.add.y),v.add.z/max(v.add.w,.00001))-v.add.x;float z=saturate((s.a*slope+v.add.x)*(1-tex1.Sample(linearClamp,uv).a));return float4(z,z,z,1);}
 if(mode==12)return float4(s.rgb,1);
 c=saturate(s*v.mul+v.add);c.a*=coverage;return c;
}
