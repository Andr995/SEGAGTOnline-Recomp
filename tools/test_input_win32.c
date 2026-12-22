/* Exercise the default keyboard layout without a window or a physical pad. */
#include "win_compat.h"
#include <assert.h>
#include <stdio.h>
#include "input.h"
#include "paths.h"
#include "nv2a.h"

static int track;
int nv2a_racing(void) { return track; }
int nv2a_scene_3d(void) { return 1; } /* A showroom must still use menu input. */
void display_win32_mouselook(int on) { (void)on; }
void stw_path(char *out, size_t n, const char *rel) { out[0] = 0; }
void stw_pad_defaults(StwPadCfg *c) { *c = (StwPadCfg){0}; }
int stw_pad_read(int port, PadRaw *r) { return 0; }
void stw_pad_map(const PadRaw *raw, const StwPadCfg *c, PadState *out) { assert(0); }

int main(void) {
    PadState p;
    input_key(VK_RETURN, 1);
    input_poll(&p);
    assert(p.analog[0] == 255 && !p.buttons);
    input_key(VK_SHIFT, 1);
    input_poll(&p);
    assert(p.buttons == 0x10 && !p.analog[0]);
    input_release_all();
    input_key(VK_ESCAPE, 1);
    input_key('W', 1);
    input_poll(&p);
    assert(p.analog[1] == 255 && p.buttons == 1 && !p.analog[0]);
    track = 1;
    input_key('D', 1);
    input_poll(&p);
    assert(p.analog[0] == 255 && !p.analog[1] && p.buttons == 0x10);
    assert(p.lx > 0 && p.lx < 32767 && !p.ly);
    input_release_all();
    input_key('A', 1);
    input_key('S', 1);
    input_key(VK_DOWN, 1);
    Sleep(10);
    input_poll(&p);
    assert(p.lx < 0 && p.buttons == 2 && p.analog[2] == 255 && !p.analog[0]);
    input_release_all();
    track = 0;
    input_poll(&p);
    assert(!p.lx && !p.ly && !p.buttons && !p.analog[2]);
    puts("Windows keyboard checks passed");
    return 0;
}
