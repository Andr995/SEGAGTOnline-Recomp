/* Build with build.ps1 -TestCareer. Run the test EXE with STW_LIFTED set
 * to a locally generated PAL DLL for the two guest integration checks. */
#include "win_compat.h"
#include "rt.h"
#include "kernel.h"
#include "paths.h"
#include "gametables.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"Failed: %s\n",#x); return 1; } } while (0)
enum { CASH = 0x4e4328, STACK = 0x1100000 };

extern uint32_t k_ExAllocatePoolWithTag(CPU *, const uint32_t *);
extern uint32_t k_ExFreePool(CPU *, const uint32_t *);
extern uint32_t k_KeSetTimer(CPU *, const uint32_t *);
extern uint32_t k_KeSetTimerEx(CPU *, const uint32_t *);
extern uint32_t k_KeCancelTimer(CPU *, const uint32_t *);
extern uint32_t lib_DS_CreateSoundBuffer(CPU *, const uint32_t *);
extern uint32_t lib_DS_SetBufferData(CPU *, const uint32_t *);
extern uint32_t lib_DS_AddRef(CPU *, const uint32_t *);
extern uint32_t lib_DS_Release(CPU *, const uint32_t *);

/* Exercise repeated race-sized allocations before using the guest stack. */
static int test_heap_reuse(void) {
    uint32_t full[] = {48u << 20, 0}, block[] = {1u << 20, 0};
    uint32_t base = k_ExAllocatePoolWithTag(NULL, full);
    CHECK(base == (16u << 20));
    for (int i = 0; i < 256; ++i) {
        uint32_t p = k_ExAllocatePoolWithTag(NULL, block);
        CHECK(p == (64u << 20) && G[p] == 0 && G[p + block[0] - 1] == 0);
        G[p] = G[p + block[0] - 1] = 0xaa;
        k_ExFreePool(NULL, &p);
    }
    k_ExFreePool(NULL, &base);
    uint32_t low = k_ExAllocatePoolWithTag(NULL, block);
    CHECK(low == base);
    k_ExFreePool(NULL, &low);
    uint32_t timer[] = {0x900000, (uint32_t)-10000, UINT32_MAX, 0, 0};
    CHECK(k_KeSetTimer(NULL, timer) == 0);
    for (int i = 0; i < 4096; ++i) CHECK(k_KeSetTimerEx(NULL, timer) == 1);
    CHECK(k_KeCancelTimer(NULL, timer) == 1);
    /* A timer rearm must not consume any of the now-free guest RAM. */
    for (int i = 0; i < 128; ++i) {
        uint32_t stack = guest_alloc_temp(0x10000, 0x1000);
        CHECK(stack == base && !G[stack]);
        G[stack] = 1;
        guest_free_temp(stack);
    }
    /* A buffer can switch to guest-owned audio. Release only the driver's
     * storage, and only when the last reference is gone. */
    uint32_t data = guest_alloc_temp(4096, 16);
    uint32_t create[] = {0, 0x900100, 0x900200, 0};
    ST32RAW(create[1] + 8, 4096);
    for (int i = 0; i < 256; ++i) {
        CHECK(lib_DS_CreateSoundBuffer(NULL, create) == 0);
        uint32_t sound[] = {LD32(create[2]), data, 4096};
        CHECK(sound[0] == data + 8192);
        CHECK(lib_DS_SetBufferData(NULL, sound) == 0);
        CHECK(lib_DS_AddRef(NULL, sound) == 2);
        CHECK(lib_DS_Release(NULL, sound) == 1);
        CHECK(lib_DS_Release(NULL, sound) == 0);
    }
    guest_free_temp(data);
    puts("Guest heap, stacks, timers and DirectSound reuse passed.");
    return 0;
}

static int test_dispatch(void) {
    CPU cpu = {0};
    /* Dispatch the same indirect call as the event manager at 0x99744.
     * Use the idle/default state so no race assets are needed. */
    unsigned list=0x1000000, entry=list+0x100, event=list+0x200;
    cpu.ecx=list; cpu.esp=STACK; cpu.fs=STACK+0x100;
    ST32RAW(list+0x34,entry);
    ST32RAW(entry,0xc0fc0);
    ST32RAW(entry+4,event);
    ST32RAW(event+0x10,25);
    ST32RAW(event+0x30,1);
    ST32RAW(0x4e4320,60);
    ST32RAW(cpu.fs,0xdeadbeef);
    call_ind(&cpu,0x99710);
    CHECK(LD32(event+0x24)==1 && LD32(event+0x2c)==1);
    CHECK(cpu.esp==STACK+4 && LD32(cpu.fs)==0xdeadbeef);
    return 0;
}

static int adjust(int credits) {
    CPU cpu={0};
    cpu.esp=STACK;
    ST32RAW(STACK+4,(uint32_t)(credits*100));
    call_ind(&cpu,0x6ff40);
    CHECK(cpu.esp==STACK+4);
    return 0;
}

int test_career(void) {
    char home[MAX_PATH],test[MAX_PATH],err[400];
    CHECK(GetTempPathA(MAX_PATH,home));
    CHECK(snprintf(test,sizeof test,"%sSGT-test-%lu-%lu",home,GetCurrentProcessId(),GetTickCount())<MAX_PATH);
    CHECK(CreateDirectoryA(test,NULL));
    CHECK(_putenv_s("RECOMPLAUNCHER_DATA","")==0);
    CHECK(_putenv_s("STW_HOME",test)==0);
    CHECK(SetCurrentDirectoryA(test));
    CHECK(CreateDirectoryA("save",NULL));
    CHECK(CreateDirectoryA("save/P1",NULL));
    FILE *f=fopen("save/P1/marker","wb");
    CHECK(f && fputc('a',f)=='a' && !fclose(f));
    G=calloc(1,65u<<20);
    CHECK(G && !test_heap_reuse());
    CHECK(!strcmp(career_save_dir(),"save"));
    career_balance_write(0x69950,1300000);
    CHECK(career_balance_read()==1300000);
    CHECK(career_begin(1000000,1));
    CHECK(!strcmp(career_save_dir(),"save-cheats"));
    CHECK(career_balance_read()==100000000);
    CHECK(LD32(CASH)==1300000);
    f=fopen("save-cheats/P1/marker","rb");
    CHECK(f && fgetc(f)=='a' && !fclose(f));
    f=fopen("save-cheats/P1/marker","wb");
    CHECK(f && fputc('b',f)=='b' && !fclose(f));
    CHECK(career_begin(0,0) && !strcmp(career_save_dir(),"save"));
    CHECK(career_begin(0,1));
    f=fopen("save-cheats/P1/marker","rb");
    CHECK(f && fgetc(f)=='b' && !fclose(f));
    f=fopen("save/P1/marker","rb");
    CHECK(f && fgetc(f)=='a' && !fclose(f));
    career_balance_write(0x6ff86,425000);
    CHECK(career_balance_read()==1300000);
    career_balance_write(0x6ff86,1400000);
    CHECK(career_balance_read()==1400000);
    CHECK(!career_begin(10000000,0));
    CHECK(career_begin(0,0));
    puts("Career balance and isolated saves passed.");
    const char *dll=getenv("STW_LIFTED");
    if (dll) {
        if (stw_load_game_lib(dll,err,sizeof err)) { fprintf(stderr,"%s\n",err); return 1; }
        CHECK(test_dispatch()==0);
        ST32RAW(CASH,1300000);
        CHECK(adjust(-8750)==0 && LD32(CASH)==425000);
        CHECK(career_begin(0,1));
        CHECK(adjust(-1000)==0 && LD32(CASH)==425000);
        CHECK(adjust(1500)==0 && LD32(CASH)==575000);
        CHECK(career_begin(1000000,1));
        CHECK(adjust(-1000)==0 && LD32(CASH)==575000);
        CHECK(career_begin(1000000,0));
        CHECK(adjust(-1000)==0 && career_balance_read()==100000000);
        puts("PAL callback 0x99744 -> 0xc0fc0 and debit/credit tests passed.");
    }
    free(G);
    return 0;
}
