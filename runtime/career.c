/* Sega GT Online PAL. The launcher sets these options before the first
 * guest thread starts. Never redirect a running game's open save handles. */
#include "win_compat.h"
#include <stdio.h>
#include "rt.h"
#include "paths.h"

enum { BALANCE = 0x4e4328, NEW_GAME = 0x69950, MAX_BALANCE = 999999999 };
static uint32_t minimum;
static int protect;

uint32_t career_balance_read(void) {
    uint32_t value = LD32(BALANCE);
    return value < minimum ? minimum : value;
}

void career_balance_write(uint32_t pc, uint32_t value) {
    if (pc != NEW_GAME && protect) {
        uint32_t old = career_balance_read();
        if (old <= MAX_BALANCE && (value < old || (int32_t)value < 0))
            return;
    }
    ST32(BALANCE, value);
}

const char *career_save_dir(void) {
    return minimum || protect ? "save-cheats" : "save";
}

/* Publish only a complete snapshot. Never follow directory junctions or
 * overwrite an existing profile, even if a second instance is launching. */
static int clone_save(const char *src, const char *dst) {
    char pattern[MAX_PATH];
    if (snprintf(pattern,sizeof pattern,"%s/*",src) >= MAX_PATH) return 0;
    WIN32_FIND_DATAA item;
    HANDLE h = FindFirstFileA(pattern, &item);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    int ok = 1;
    do {
        char from[MAX_PATH], to[MAX_PATH];
        if (!strcmp(item.cFileName,".") || !strcmp(item.cFileName,"..")) continue;
        if ((item.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            snprintf(from,sizeof from,"%s/%s",src,item.cFileName) >= MAX_PATH ||
            snprintf(to,sizeof to,"%s/%s",dst,item.cFileName) >= MAX_PATH) {
            ok = 0;
            break;
        }
        if (item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            ok = CreateDirectoryA(to,NULL) && clone_save(from,to);
        else
            ok = CopyFileA(from,to,TRUE);
        if (!ok) break;
    } while (FindNextFileA(h,&item));
    ok = ok && GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(h);
    return ok;
}

int career_begin(unsigned credits, int free_purchases) {
    if (credits > MAX_BALANCE / 100) return 0;
    if (credits || free_purchases) {
        char src[1200], dst[1200], tmp[1280];
        stw_path(src,sizeof src,"save");
        stw_path(dst,sizeof dst,"save-cheats");
        DWORD attr = GetFileAttributesA(dst);
        if (attr == INVALID_FILE_ATTRIBUTES) {
            if (GetLastError() != ERROR_FILE_NOT_FOUND) return 0;
            snprintf(tmp,sizeof tmp,"%s.tmp-%lu-%lu",dst,GetCurrentProcessId(),GetTickCount());
            if (!CreateDirectoryA(tmp,NULL)) return 0;
            attr = GetFileAttributesA(src);
            if (attr == INVALID_FILE_ATTRIBUTES) {
                if (GetLastError() != ERROR_FILE_NOT_FOUND) return 0;
            } else if (!(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT)
                    || !clone_save(src,tmp)) return 0;
            if (!MoveFileA(tmp,dst)) return 0;
        } else if (!(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
            return 0;
        }
    }
    minimum = credits * 100;
    protect = free_purchases;
    return 1;
}
