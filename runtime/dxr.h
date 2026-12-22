#pragma once
#include "gpu.h"

/* Texture coordinate generation persists across draws. A previous vehicle's
 * reflection setting can still be present on a disabled stage. */
static inline int reflective_panel(const GpuDraw *d) {
    if (!(d->attr_mask&4) || !d->consts[56]) return 0;
    for (unsigned i=0;i<4;i++) {
        unsigned mode=(d->psh.stage_program>>(5*i))&31;
        if (mode && mode!=4 && d->tex[i].enabled && d->consts[128+4*i]==0x8512) return 1;
    }
    return 0;
}

int dxr_start(ID3D11Device *device, ID3D11DeviceContext *context);
void dxr_path_mode(int enabled,int accumulate);
enum { DXR_TILE=8 };
void dxr_collect(const GpuDraw *draw, uint32_t frame, float fx, float fy, const uint32_t *tile);
ID3D11ShaderResourceView *dxr_trace(uint32_t frame, float fx, float fy, unsigned quality);
void dxr_consumed(void);
