#pragma once
#include <d3d11.h>
enum { NGX_COLOR, NGX_MOTION, NGX_DEPTH, NGX_NORMAL, NGX_DIFFUSE, NGX_SPECULAR, NGX_DISTANCE, NGX_OUTPUT, NGX_COUNT };
typedef struct {
    ID3D11Resource *res[NGX_COUNT];
    float fx,fy,far_z,jx,jy,ms;
    int reset;
} NgxFrame;
typedef int (*NgxBegin)(ID3D11Device*,ID3D11DeviceContext*,const wchar_t*,unsigned,unsigned,unsigned,unsigned,int,IUnknown*);
typedef int (*NgxEval)(const NgxFrame*);
