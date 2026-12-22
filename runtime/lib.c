/* Library call dispatch. Entry points with a handler (`lib_<Name>`) run it; everything else is a
 * logging stand-in that returns 0 and pops the callee's argument bytes, which records which library
 * functions the game uses, in order. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib.h"
#include "gametables.h"
#include "kernel.h"

int lib_dispatch(CPU *c, uint32_t t) {
    static int trace = -1;
    if (trace < 0) trace = getenv("STW_TRACE") != NULL || getenv("STW_LIBTRACE") != NULL;
    for (const LibStub *s = stw_tables->libstubs; s->addr; s++) {
        if (s->addr != t) continue;
        uint32_t args[8];
        for (int i = 0; i < 8; i++) args[i] = LD32(c->esp + 4 + 4 * i);
        if (trace)
            fprintf(stderr, "[lib] %s %s@%x(%#x, %#x, %#x, %#x) ecx=%#x from %#x%s\n", s->section, s->name, t,
                    args[0], args[1], args[2], args[3], c->ecx, LD32(c->esp), s->fn ? "" : "  [stub]");
        if (!s->fn) {                                  /* never let an unimplemented library call pass silently */
            static uint32_t seen[256]; static int nseen;
            int dup = 0;
            for (int i = 0; i < nseen; i++) dup |= seen[i] == t;
            if (!dup && nseen < 256) {
                seen[nseen++] = t;
                fprintf(stderr, "stw: UNIMPLEMENTED library call %s %s (%#x) from %#x, returning 0\n", s->section, s->name, t, LD32(c->esp));
            }
        }
        /* Cached lifted DLLs still label these methods DS_Silent. */
        LibHandler voice = t >= 0x224000 && t < 0x226000 ? ds_voice_handler(t) : NULL;
        c->eax = voice ? voice(c, args) : s->fn ? s->fn(c, args) : 0;
        c->esp += 4 + s->pop;
        return 1;
    }
    return 0;
}

uint32_t lib_crt_memmove(CPU *c, const uint32_t *a) {
    (void)c;
    if (a[2]) memmove(G + a[0], G + a[1], a[2]);
    return a[0];
}

static __thread RtJmpSlot sj_pool[256];
static __thread uint32_t sj_next;

RtJmpSlot *rt_setjmp_alloc(CPU *c, uint32_t jb_guest, uint32_t ebp, uint32_t ebx, uint32_t edi, uint32_t esi, uint32_t esp, uint32_t flags) {
    (void)c;
    uint32_t idx = sj_next++ & 255u;
    RtJmpSlot *s = &sj_pool[idx];
    s->ebp = ebp; s->ebx = ebx; s->edi = edi; s->esi = esi; s->esp = esp; s->flags = flags;
    ST32(jb_guest + 0x00u, ebp);
    ST32(jb_guest + 0x04u, ebx);
    ST32(jb_guest + 0x08u, edi);
    ST32(jb_guest + 0x0Cu, esi);
    ST32(jb_guest + 0x10u, esp);
    ST32(jb_guest + 0x38u, 0x534A4D50u);   /* 'SJMP' host token preserved when scheduler rep movsds the 64-byte jmp_buf */
    ST32(jb_guest + 0x3Cu, idx);
    return s;
}

uint32_t lib_crt_longjmp(CPU *c, const uint32_t *a) {
    uint32_t jb = a[0];
    int val = (int)a[1];
    if (!val) val = 1;
    if (LD32(jb + 0x38u) != 0x534A4D50u) {
        fprintf(stderr, "stw: crt_longjmp with invalid/unset jmp_buf %#x (magic=%#x)\n", jb, LD32(jb + 0x38u));
        guest_backtrace(c);
        exit(1);
    }
    uint32_t idx = LD32(jb + 0x3Cu) & 255u;
    longjmp(sj_pool[idx].hjb, val);
}

uint32_t lib_xnet_xsum(CPU *c, const uint32_t *a) {    /* stdcall(init_xsum, buf, len) -> 16-bit ones-complement sum */
    (void)c;
    uint32_t sum = a[0] & 0xFFFFu;
    const uint8_t *p = G + a[1];
    uint32_t n = a[2];
    while (n >= 2u) {
        sum += (uint32_t)p[0] | ((uint32_t)p[1] << 8);
        p += 2;
        n -= 2;
    }
    if (n) sum += p[0];
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return sum;
}
