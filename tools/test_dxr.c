/* A shadow caster and a wall whose colour changes between frames.
 * The floor must receive the new wall colour through secondary rays. */
#include "../runtime/dxr.c"

int main(void) {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    if (FAILED(D3D11CreateDevice(NULL,D3D_DRIVER_TYPE_HARDWARE,NULL,0,NULL,0,
               D3D11_SDK_VERSION,&dev,NULL,&ctx)) || !dxr_start(dev,ctx)) return 1;
    float m[192*4]={0};
    m[0]=320; m[2]=320; m[5]=-288; m[6]=288; m[10]=1; m[11]=-1; m[14]=1;
    float v[][4]={{-100,-5,2,1},{100,-5,2,1},{100,-5,100,1},{-100,-5,100,1},
                  {-3,-2,10,1},{3,-2,10,1},{3,-2,16,1},{-3,-2,16,1},
                  {8,-5,3,1},{8,12,3,1},{8,12,60,1},{8,-5,60,1}};
    uint32_t ix[]={0,1,2,0,2,3,4,5,6,4,6,7}, wall[]={0,1,2,0,2,3};
    float panel[4][8]={0};
    for (int i=0;i<4;i++) memcpy(panel[i],v[i+8],16);
    GpuDraw d={.depth_enable=1,.depth_write=1,.color_mask=0x10101,.attr_mask=1,.nuniq=8,
        .nverts=12,.vstride=1,.verts=v[0],.indices=ix,.consts=m,.clip_max=1};
    int single=0;
    for (int frame=1;frame<=7;frame++) {
        if (frame<7) dxr_collect(&d,frame,.5f,-.5f,NULL);
        GpuDraw w=d;
        w.nverts=6; w.nuniq=4; w.indices=wall; w.verts=panel[0]; w.vstride=2;
        w.attr_mask=513; w.tex[0].normalized=1;
        uint32_t tile[DXR_TILE*DXR_TILE];
        for (int i=0;i<DXR_TILE*DXR_TILE;i++) tile[i]=frame%2 ? 0xff0000 : 0x0000ff;
        if (frame==7) {
            // Glossy floor with a clear sky. At grazing incidence the
            // reflected contribution must be stronger than straight down.
            m[56]=1; m[132]=0x8512;
            w.attr_mask=5;
            w.psh.stage_program=1;
            if (reflective_panel(&w)) return 9;
            w.psh.stage_program=0x21;
            if (reflective_panel(&w)) return 10;
            w.tex[1].enabled=1;
            if (!reflective_panel(&w)) return 11;
            for (int i=0;i<4;i++) { memcpy(panel[i],v[i],16); panel[i][5]=1; }
            dxr_collect(&w,frame,.5f,-.5f,NULL);
        } else if (frame>1) dxr_collect(&w,frame,.5f,-.5f,tile);
        dxr_path_mode(frame>=4 && frame<=6,0);
        ID3D11ShaderResourceView *view=dxr_trace(frame,.5f,-.5f,frame==5?1:frame==4?2:frame%3);
        if (!view) return 2;
        ID3D11Resource *src;
        ID3D11ShaderResourceView_GetResource(view,&src);
        D3D11_TEXTURE2D_DESC desc={.Width=W,.Height=H*2,.MipLevels=1,.ArraySize=1,.Format=DXGI_FORMAT_R16G16B16A16_UINT,
            .SampleDesc={1,0},.Usage=D3D11_USAGE_STAGING,.CPUAccessFlags=D3D11_CPU_ACCESS_READ};
        ID3D11Texture2D *staging;
        if (FAILED(ID3D11Device_CreateTexture2D(dev,&desc,NULL,&staging))) return 3;
        ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource*)staging,src);
        dxr_consumed();
        D3D11_MAPPED_SUBRESOURCE map;
        if (FAILED(ID3D11DeviceContext_Map(ctx,(ID3D11Resource*)staging,0,D3D11_MAP_READ,0,&map))) return 4;
        int hits=0, shaded=0, indirect=0, reflected=0, grazing=0, steep=0;
        for(int y=0;y<H;y++) for(int x=0;x<W;x++) {
            uint16_t *p=(uint16_t*)((char*)map.pData+y*map.RowPitch)+4*x;
            if(p[0]) hits++;
            if(p[1]&255) shaded++;
            if(y>H*3/4 && x>W/2 && x<W*2/3) {
                int diff=(p[2]&31)-(p[2]>>11);
                indirect+=frame%2 ? diff : -diff;
            }
            if((p[1]>>8) && p[3]) reflected++;
            if(x==W/2 && y==H/2+12) grazing=p[1]>>8;
            if(x==W/2 && y==H-8) steep=p[1]>>8;
        }
        ID3D11DeviceContext_Unmap(ctx,(ID3D11Resource*)staging,0);
        ID3D11Texture2D_Release(staging);
        ID3D11Resource_Release(src);
        printf("frame %d hits %d shaded %d GI colour delta %d reflected %d\n",frame,hits,shaded,indirect,reflected);
        if (frame==7) {
            printf("clear coat grazing %d steep %d\n",grazing,steep);
            if (reflected<W*H/3 || steep==0 || grazing<=steep*2) return 8;
            continue;
        }
        // Same red wall, same two primary samples, no temporal changes.
        // The extra bounce must add light through the wall/floor path.
        if(frame==3) single=indirect;
        if(frame==5 && indirect<=single) return 12;
        if (hits<W*H/3 || shaded<50 || shaded>=hits) return 5;
        if (frame==1 && (shaded>hits/2 || indirect!=0)) return 6;
        if (frame>1 && (indirect<1000 || reflected<100)) return 7;
    }
    return 0;
}
