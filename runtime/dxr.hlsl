// Camera-space scene, distances measured in near-plane units. Secondary
// hits use the actual submitted triangles even when hidden from the camera.
struct Vertex { float3 pos; float2 uv; uint tint; uint material; float3 normal; };
RaytracingAccelerationStructure world : register(t0);
StructuredBuffer<Vertex> vertices : register(t1);
ByteAddressBuffer indices : register(t2);
ByteAddressBuffer tiles : register(t3);
RWByteAddressBuffer outputMap : register(u0);
cbuffer Camera : register(b0) { float2 focal; uint width; uint height; uint samples; uint bounces; float phase; }

float3 rgb(uint c) { return float3((c>>16)&255,(c>>8)&255,c&255)/255.; }
float3 normalOf(uint3 f,float3 d) {
    float3 a=vertices[f.x].pos;
    float3 n=normalize(cross(vertices[f.y].pos-a,vertices[f.z].pos-a));
    return dot(n,d)>0 ? -n : n;
}
float visibility(float3 origin, float3 direction, float radius) {
    RayDesc r = { origin, 0.015, normalize(direction), radius };
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(world, RAY_FLAG_NONE, 255, r);
    while (q.Proceed()) {}
    return q.CommittedStatus()==COMMITTED_TRIANGLE_HIT
        ? 1 - smoothstep(0.0, radius, q.CommittedRayT()) : 0;
}

// Outgoing radiance at a secondary hit. The legacy scene has no radiance
// cache or physical lights. Estimate diffuse reflectance from texture stage
// zero and vertex colours, then integrate a sky dome with a visibility ray.
float3 bounce(inout float3 p,float3 d,float range,out float found,out float3 n,out float3 rho,out float distanceHit) {
    RayDesc ray={p,.025,d,range};
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(world,RAY_FLAG_NONE,255,ray);
    while (q.Proceed()) {}
    found=0; n=0; rho=0; distanceHit=0;
    if (q.CommittedStatus()!=COMMITTED_TRIANGLE_HIT) return 0;
    float dist=q.CommittedRayT(); distanceHit=dist;
    uint3 f=indices.Load3(12*q.CommittedPrimitiveIndex());
    n=normalOf(f,d);
    float2 bc=q.CommittedTriangleBarycentrics();
    float3 w=float3(1-bc.x-bc.y,bc);
    Vertex a=vertices[f.x], b=vertices[f.y], c=vertices[f.z];
    float3 albedo=rgb(a.tint)*w.x+rgb(b.tint)*w.y+rgb(c.tint)*w.z;
    uint tile=a.material&65535;
    if (tile && !(a.material&65536)) {
        // Interpolate the coarse diffuse mip. A car's first texture can
        // contain a bump map or a mask, which should never colour a bounce.
        float2 uv=frac(a.uv*w.x+b.uv*w.y+c.uv*w.z)*8-.5;
        uint2 lo=uint2(int2(floor(uv))+8)&7, hi=(lo+1)&7;
        float2 t=frac(uv);
        uint start=(tile-1)*256;
        float3 x0=lerp(rgb(tiles.Load(start+4*(8*lo.y+lo.x))),rgb(tiles.Load(start+4*(8*lo.y+hi.x))),t.x);
        float3 x1=lerp(rgb(tiles.Load(start+4*(8*hi.y+lo.x))),rgb(tiles.Load(start+4*(8*hi.y+hi.x))),t.x);
        albedo*=lerp(x0,x1,t.y);
    }
    float3 hit=p+d*dist;
    float3 light=normalize(float3(0,1,0)+n*.65);
    float ndl=saturate(dot(n,light));
    float lit=0;
    if (ndl>0) lit=ndl*(1-visibility(hit+n*max(.035,abs(hit.z)*.00018),light,380));
    found=1-smoothstep(range*.64,range,dist);
    p=hit+n*max(.035,abs(hit.z)*.00018);
    rho=albedo*albedo*found;
    return rho*(.14+.86*lit);
}

// Trace a path starting with a diffuse or mirror event. Each subsequent
// diffuse event samples cos(theta)/pi, cancelling the Lambert BRDF and
// cosine term in the throughput. The direct sky estimate is evaluated
// separately at each hit. Misses add no duplicate sky term.
float3 incoming(float3 p,float3 d,float range,float seed,out float found,out float distanceHit) {
    float3 n,rho;
    float3 energy=bounce(p,d,range,found,n,rho,distanceHit);
    float3 throughput=min(rho,.86);
    [loop] for(uint j=1;j<bounces;j++) {
        if(max(throughput.x,max(throughput.y,throughput.z))<.012) break;
        float3 u=normalize(cross(abs(n.y)>.95 ? float3(0,0,1) : float3(0,1,0),n));
        float2 xi=frac(float2(seed,seed*17.73)+j*float2(.75487767,.56984029));
        float a=6.2831853*xi.y;
        d=sqrt(1-xi.x)*n+sqrt(xi.x)*(cos(a)*u+sin(a)*cross(n,u));
        float weight,dist;
        float3 direct=bounce(p,d,520,weight,n,rho,dist);
        energy+=throughput*direct;
        throughput*=min(rho,.86);
    }
    return energy;
}

uint encode(float3 energy,float weight) {
    uint3 c=uint3(sqrt(saturate(energy))*255+.5);
    return c.x|(c.y<<8)|(c.z<<16)|(uint(saturate(weight)*255+.5)<<24);
}

[RootSignature("RootConstants(num32BitConstants=7,b0), SRV(t0), SRV(t1), SRV(t2), UAV(u0), SRV(t3)")]
[numthreads(8,8,1)]
void trace(uint3 id : SV_DispatchThreadID) {
    float2 uv=(id.xy+.5)/float2(width,height);
    float3 dir=float3((uv-.5)/focal,1);
    RayDesc camera={float3(0,0,0),1.0,dir,1800.0};
    RayQuery<RAY_FLAG_FORCE_OPAQUE> hit;
    hit.TraceRayInline(world,RAY_FLAG_NONE,255,camera);
    while (hit.Proceed()) {}
    uint2 packed=0;
    float specularDistance=0;
    if (hit.CommittedStatus()==COMMITTED_TRIANGLE_HIT) {
        float z=hit.CommittedRayT();
        uint3 face=indices.Load3(12*hit.CommittedPrimitiveIndex());
        float3 n=normalOf(face,dir);
        float3 p=z*dir+n*max(.035,z*.00018);
        float fade=1-smoothstep(950,1800,z);
        float shadow=0;
        if (n.y>-.2) {
            float s=visibility(p,float3(-.93,1,.46)+n*.38,58);
            float t=visibility(p,float3(.48,1,-.63)+n*.38,32);
            shadow=(.55*s+.45*t)*smoothstep(-.2,.36,n.y)*fade;
        }
        // Cosine-weighted hemisphere, stratified across neighbouring pixels.
        // No sky contribution on misses: the game already supplies direct light.
        float3 tangent=normalize(cross(abs(n.y)>.95 ? float3(0,0,1) : float3(0,1,0),n));
        float3 bitangent=cross(n,tangent);
        float shift=frac(phase+52.982*frac(dot(float2(id.xy),float2(.06711056,.00583715))));
        float3 gi=0;
        [loop] for (uint i=0;i<samples;i++) {
            float r2=(i+frac(shift*7+.5))/samples;
            float theta=6.2831853*frac(i*.618034+shift);
            float3 d=n*sqrt(1-r2)+sqrt(r2)*(cos(theta)*tangent+sin(theta)*bitangent);
            float found,dist;
            gi+=incoming(p,d,520,shift+i*.41421356,found,dist);
        }
        gi*=fade/samples;
        // A separate specular ray for reflective car passes and flat ground.
        bool paint=(vertices[face.x].material&65536)!=0;
        float3 view=normalize(dir);
        float3 refl=0;
        float gloss=0;
        if (paint || (n.y>.84 && uv.y>.43)) {
            float found;
            float3 coat=n;
            if (paint) {
                float2 bc=hit.CommittedTriangleBarycentrics();
                float3 smoothN=vertices[face.x].normal*(1-bc.x-bc.y)+
                    vertices[face.y].normal*bc.x+vertices[face.z].normal*bc.y;
                if (dot(smoothN,smoothN)>1e-12) {
                    smoothN=normalize(smoothN);
                    if (dot(smoothN,n)<0) smoothN=-smoothN;
                    if (dot(smoothN,n)>.45 && dot(smoothN,view)<0) coat=smoothN;
                }
            }
            float3 d=reflect(view,coat);
            if (dot(d,n)<=0) d=reflect(view,n);
            refl=incoming(p,d,1100,shift+.531,found,specularDistance);
            float fresnel=pow(saturate(1+dot(view,coat)),2.5);
            if (paint) {
                // Open directions see a sky gradient. Keep the horizon bright
                // along curved panels even without an opposing triangle.
                float3 sky=lerp(float3(.98,.82,.62),float3(.46,.51,.59),smoothstep(.02,.62,d.y));
                float open=(1-found)*smoothstep(-.2,.12,d.y);
                refl+=open*sky;
                gloss=fade*(found+open)*(.08+.52*fresnel);
            } else gloss=fade*found*(.055+.21*fresnel);
        }
        // Positive half depth with paint in its sign bit, occlusion, gloss,
        // RGB565 per lobe in perceptual space.
        uint diffuse=encode(gi,shadow), spec=encode(refl,gloss);
        packed.x=f32tof16(z)|(paint ? 0x8000 : 0)|((diffuse>>24)<<16)|(spec&0xff000000);
        packed.y=((diffuse>>3)&31)|((diffuse>>5)&2016)|((diffuse>>8)&63488)
               |(((spec>>3)&31)|((spec>>5)&2016)|((spec>>8)&63488))<<16;
    }
    outputMap.Store2(8*(id.x+width*id.y),packed);
    outputMap.Store2(8*(id.x+width*(id.y+height)),uint2(f32tof16(specularDistance),0));
}
