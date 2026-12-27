/* First-run game preparation on Windows (port of runtime/prepare.m):
 *   1. Verifies Python (>=3.9) with capstone, OOVPA signature database, C compiler (gcc/clang), and libstw.dll.a
 *   2. Runs discover.py, oovpa_match.py, lift.py, gen_libstubs.py, gen_kernel.py
 *   3. Compiles lifted.c + ktable.c + libstubs.c + gametables.c into <data dir>/lifted/<key>/lifted.dll
 */
#include "win_compat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "prepare.h"
#include "paths.h"
#include "xiso.h"

int stw_lifted_ready(void) {
#ifdef STW_STATIC
    return 1;
#else
    char p[1300];
    stw_lifted_path(p, sizeof p);
    return access(p, R_OK) == 0;
#endif
}

static void mkdirs(const char *path) {
    char p[1300];
    snprintf(p, sizeof p, "%s", path);
    char *start = p + 1;
    if (p[0] && p[1] == ':') start = p + 3;
    for (char *q = start; *q; q++) {
        if (*q == '/' || *q == '\\') {
            char c = *q; *q = 0;
            stw_mkdir(p);
            *q = c;
        }
    }
    stw_mkdir(p);
}

static void rmdirs_win(const char *dir) {
    char pat[1400];
    snprintf(pat, sizeof pat, "%s\\*", dir);
    for (char *q = pat; *q; q++) if (*q == '/') *q = '\\';
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char sub[1400];
            snprintf(sub, sizeof sub, "%s/%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) rmdirs_win(sub);
            else {
                SetFileAttributesA(sub, FILE_ATTRIBUTE_NORMAL);
                DeleteFileA(sub);
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(dir);
}

static int copy_tree_win(const char *src, const char *dst) {
    mkdirs(dst);
    char pat[1400];
    snprintf(pat, sizeof pat, "%s\\*", src);
    for (char *q = pat; *q; q++) if (*q == '/') *q = '\\';
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..") || !strcmp(fd.cFileName, "__pycache__")) continue;
        char sp[1400], dp[1400];
        snprintf(sp, sizeof sp, "%s/%s", src, fd.cFileName);
        snprintf(dp, sizeof dp, "%s/%s", dst, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (copy_tree_win(sp, dp)) { FindClose(h); return -1; }
        } else {
            if (!CopyFileA(sp, dp, FALSE)) { FindClose(h); return -1; }
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return 0;
}

/* Quote one command-line argument for Windows CreateProcessA */
static void append_arg(char *cmd, size_t cap, const char *arg) {
    size_t len = strlen(cmd);
    if (len && len + 1 < cap) cmd[len++] = ' ';
    int need_q = (arg[0] == 0) || strpbrk(arg, " \t\"") != NULL;
    if (need_q && len + 1 < cap) cmd[len++] = '"';
    for (const char *p = arg; *p && len + 3 < cap; p++) {
        if (*p == '"') cmd[len++] = '\\';
        cmd[len++] = *p;
    }
    if (need_q && len + 1 < cap) cmd[len++] = '"';
    cmd[len] = 0;
}

static int run_cmd_win(const char *cwd, const char * const *argv, StwPrepLog log, volatile int *cancel, void *ctx) {
    char cmdline[8192] = "";
    for (int i = 0; argv[i]; i++) append_arg(cmdline, sizeof cmdline, argv[i]);

    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -2;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr;
    si.hStdError  = wr;
    si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);

    char cwd_win[1300] = "";
    if (cwd && cwd[0]) {
        snprintf(cwd_win, sizeof cwd_win, "%s", cwd);
        for (char *q = cwd_win; *q; q++) if (*q == '/') *q = '\\';
    }

    SetEnvironmentVariableA("PYTHONDONTWRITEBYTECODE", "1");
    SetEnvironmentVariableA("PIP_DISABLE_PIP_VERSION_CHECK", "1");

    HANDLE job = CreateJobObjectA(NULL, NULL);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        memset(&jeli, 0, sizeof jeli);
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof jeli)) {
            CloseHandle(job);
            job = NULL;
        }
    }

    BOOL started = CreateProcessA(NULL, cmdline, NULL, NULL, TRUE, CREATE_NO_WINDOW | (job ? CREATE_SUSPENDED : 0),
                                  NULL, cwd_win[0] ? cwd_win : NULL, &si, &pi);
    CloseHandle(wr);
    if (!started) {
        if (job) CloseHandle(job);
        if (log) {
            char msg[512];
            snprintf(msg, sizeof msg, "Failed to start: %s (error %lu)", argv[0], (unsigned long)GetLastError());
            log(msg, ctx);
        }
        CloseHandle(rd);
        return -2;
    }
    if (job) {
        if (!AssignProcessToJobObject(job, pi.hProcess)) {
            CloseHandle(job);
            job = NULL;
        }
        ResumeThread(pi.hThread);
    }

    char linebuf[2048];
    size_t linelen = 0;
    for (;;) {
        if (cancel && *cancel) {
            if (job) CloseHandle(job);
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            CloseHandle(rd); CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
            return -1;
        }
        DWORD avail = 0;
        while (PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail > 0) {
            char chunk[512];
            DWORD got = 0;
            if (!ReadFile(rd, chunk, avail < sizeof chunk ? avail : sizeof chunk, &got, NULL) || !got) break;
            for (DWORD i = 0; i < got; i++) {
                char ch = chunk[i];
                if (ch == '\r') continue;
                if (ch == '\n') {
                    linebuf[linelen] = 0;
                    if (log) log(linebuf, ctx);
                    linelen = 0;
                } else if (linelen + 1 < sizeof linebuf) {
                    linebuf[linelen++] = ch;
                }
            }
            avail = 0;
        }
        if (WaitForSingleObject(pi.hProcess, 30) == WAIT_OBJECT_0) break;
    }
    /* Drain remaining pipe output */
    for (;;) {
        char chunk[512];
        DWORD got = 0;
        if (!ReadFile(rd, chunk, sizeof chunk, &got, NULL) || !got) break;
        for (DWORD i = 0; i < got; i++) {
            char ch = chunk[i];
            if (ch == '\r') continue;
            if (ch == '\n') {
                linebuf[linelen] = 0;
                if (log) log(linebuf, ctx);
                linelen = 0;
            } else if (linelen + 1 < sizeof linebuf) {
                linebuf[linelen++] = ch;
            }
        }
    }
    if (linelen > 0 && log) { linebuf[linelen] = 0; log(linebuf, ctx); }

    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    if (job) CloseHandle(job);
    CloseHandle(rd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)exit_code;
}

static void check_target(const char *line, void *ctx) {
    if (!strcmp(line, "x86_64-w64-mingw32")) *(int *)ctx = 1;
}

static int find_compiler(char *out, size_t n, volatile int *cancel, void *ctx) {
    const char *cands[] = { getenv("CC"), "gcc", "clang", "C:/Program Files (x86)/Simply Fortran 3/mingw-w64/bin/gcc.exe", NULL };
    for (int i = 0; i < 4; i++) {
        if (!cands[i] || !cands[i][0]) continue;
        const char *av[] = { cands[i], "--version", NULL };
        if (run_cmd_win(NULL, av, NULL, cancel, ctx) == 0) {
            snprintf(out, n, "%s", cands[i]);
            return 1;
        }
    }
    return 0;
}

static int find_implib(const char *res_abs, char *out, size_t n) {
    char exe[1100] = "";
    DWORD el = GetModuleFileNameA(NULL, exe, sizeof exe);
    if (el > 0 && el < sizeof exe) {
        for (char *q = exe; *q; q++) if (*q == '\\') *q = '/';
        char *sl = strrchr(exe, '/');
        if (sl) {
            *sl = 0;
            snprintf(out, n, "%s/libstw.dll.a", exe);
            if (!access(out, R_OK)) return 1;
        }
    }
    snprintf(out, n, "%s/build/libstw.dll.a", res_abs);
    if (!access(out, R_OK)) return 1;
    snprintf(out, n, "%s/libstw.dll.a", res_abs);
    if (!access(out, R_OK)) return 1;
    return 0;
}

#define NSTEPS 8
static int prepare_game(const char *game_root, StwPrepLog log, StwPrepStep step, volatile int *cancel, void *ctx, char *err, size_t errlen, int portable) {
    char res_abs[1200];
    if (!_fullpath(res_abs, stw_resources_dir(), sizeof res_abs))
        snprintf(res_abs, sizeof res_abs, "%s", stw_resources_dir());
    for (char *q = res_abs; *q; q++) if (*q == '\\') *q = '/';

    char xbe[1300];
    if (!_fullpath(xbe, game_root, sizeof xbe)) snprintf(xbe, sizeof xbe, "%s", game_root);
    for (char *q = xbe; *q; q++) if (*q == '\\') *q = '/';
    size_t xl = strlen(xbe);
    if (xl && xbe[xl - 1] == '/') xbe[xl - 1] = 0;
    strncat(xbe, "/default.xbe", sizeof xbe - strlen(xbe) - 1);

    char key[200], wsp[1300], lib[1300];
    snprintf(key, sizeof key, "%.8s-%.12s", stw_supported_xbe_hash(), stw_build_id());
    snprintf(wsp, sizeof wsp, "%s/%s/%s", stw_data_dir(), portable ? "cache/work1" : "work", key);
    if (_fullpath(lib, wsp, sizeof lib)) {
        for (char *q = lib; *q; q++) if (*q == '\\') *q = '/';
        snprintf(wsp, sizeof wsp, "%s", lib);
    }
    stw_lifted_path(lib, sizeof lib);
    char lib_abs[1300];
    if (!_fullpath(lib_abs, lib, sizeof lib_abs)) snprintf(lib_abs, sizeof lib_abs, "%s", lib);
    for (char *q = lib_abs; *q; q++) if (*q == '\\') *q = '/';

    char libdir[1300];
    snprintf(libdir, sizeof libdir, "%s", lib_abs);
    char *last_sl = strrchr(libdir, '/');
    if (last_sl) *last_sl = 0;

#define FAIL(...) do { snprintf(err, errlen, __VA_ARGS__); return -1; } while (0)
#define STEP(i, title) do { if (step) step((i), NSTEPS, (title), ctx); if (cancel && *cancel) FAIL("cancelled"); } while (0)

    STEP(0, "Checking compiler and tools");
    char cc_bin[512] = "", implib[1300] = "";
    if (!portable && !find_compiler(cc_bin, sizeof cc_bin, cancel, ctx))
        FAIL("No C compiler (gcc or clang) found in PATH. Install MinGW-w64 or LLVM/Clang and try again.");
    if (!find_implib(res_abs, implib, sizeof implib))
        FAIL("Runtime import library libstw.dll.a is missing next to SegaGTOnlineRecomp.exe or in build/.");

    char lift_probe[1300];
    snprintf(lift_probe, sizeof lift_probe, "%s/tools/lift.py", res_abs);
    if (access(lift_probe, R_OK) != 0)
        FAIL("Translator scripts missing (%s/tools/lift.py).", res_abs);

    /* Ensure OOVPA database is present */
    char oovpa_probe[1400], cache[1200];
    if (portable) {
        stw_path(cache, sizeof cache, "cache/sdk1");
        mkdirs(cache);
        /* Use an existing MinGW x64 GCC only if it targets the right ABI.
         * Otherwise use the private compiler without changing the system PATH. */
        int has_gcc = 0;
        const char *path = getenv("PATH");
        DWORD found = path && *path ? SearchPathA(path, "gcc.exe", NULL, sizeof cc_bin, cc_bin, NULL) : 0;
        if (found && found < sizeof cc_bin) {
            const char *check[] = { cc_bin, "-dumpmachine", NULL };
            if (run_cmd_win(NULL, check, check_target, cancel, &has_gcc)) has_gcc = 0;
        }
        char helper[1400], shell[1200];
        snprintf(helper, sizeof helper, "%s/scripts/launcher-tools.ps1", res_abs);
        UINT size = GetSystemDirectoryA(shell, MAX_PATH);
        if (!size || size >= MAX_PATH) FAIL("Cannot locate Windows PowerShell.");
        strcat(shell, "\\WindowsPowerShell\\v1.0\\powershell.exe");
        const char *av[] = { shell, "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            "-File", helper, "-Cache", cache, has_gcc ? NULL : "-NeedCompiler", NULL };
        int rc = run_cmd_win(res_abs, av, log, cancel, ctx);
        if (rc) FAIL(rc == -1 ? "cancelled" : "Could not prepare portable tools. Check the connection and setup.log.");
        if (!has_gcc) {
            if (strlen(cache) + sizeof "/cc/bin/clang.exe" > sizeof cc_bin) FAIL("Installation path too long.");
            snprintf(cc_bin, sizeof cc_bin, "%s/cc/bin/clang.exe", cache);
        }
    } else snprintf(cache,sizeof cache,"%s",res_abs);
    snprintf(oovpa_probe, sizeof oovpa_probe, "%s/tools/oovpa/OOVPA.h", cache);
    if (access(oovpa_probe, R_OK) != 0) {
        if (portable) FAIL("Missing Xbox symbol database in the tool cache.");
        char fetch_ps1[1300];
        snprintf(fetch_ps1, sizeof fetch_ps1, "%s/scripts/fetch_oovpa.ps1", res_abs);
        if (access(fetch_ps1, R_OK) == 0) {
            const char *fav[] = { "powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", fetch_ps1, "-Root", cache, NULL };
            if (run_cmd_win(res_abs, fav, log, cancel, ctx) != 0 || access(oovpa_probe, R_OK) != 0)
                FAIL("Could not download OOVPA symbol database (scripts/fetch_oovpa.ps1 failed).");
        } else {
            FAIL("OOVPA database missing (%s/tools/oovpa).", res_abs);
        }
    }

    mkdirs(wsp);
    mkdirs(libdir);
    char ws_tools[1350], ws_rt[1350], res_tools[1350], res_rt[1350], ws_analysis[1350], ws_build[1350];
    snprintf(ws_tools, sizeof ws_tools, "%s/tools", wsp);
    snprintf(ws_rt, sizeof ws_rt, "%s/runtime", wsp);
    snprintf(res_tools, sizeof res_tools, "%s/tools", res_abs);
    snprintf(res_rt, sizeof res_rt, "%s/runtime", res_abs);
    snprintf(ws_analysis, sizeof ws_analysis, "%s/analysis", wsp);
    snprintf(ws_build, sizeof ws_build, "%s/build", wsp);
    if (copy_tree_win(res_tools, ws_tools) || copy_tree_win(res_rt, ws_rt))
        FAIL("Cannot copy translation tools into the build directory.");
    if (portable) {
        snprintf(res_tools,sizeof res_tools,"%s/tools",cache);
        if (copy_tree_win(res_tools,ws_tools)) FAIL("Cannot copy the OOVPA database.");
    }
    mkdirs(ws_analysis);
    mkdirs(ws_build);

    STEP(1, "Setting up Python and capstone");
    char py[1300] = "";
    char cand1[1300], cand2[1300];
    snprintf(cand1, sizeof cand1, "%s/.venv/Scripts/python.exe", res_abs);
    snprintf(cand2, sizeof cand2, "%s/venv/Scripts/python.exe", stw_data_dir());
    const char *py_cands[] = { cand1, cand2, "python", "py", NULL };
    if (portable) {
        snprintf(py, sizeof py, "%s/py/python.exe", cache);
        const char *probe[] = { py, "-I", "-c", "import capstone", NULL };
        if (run_cmd_win(wsp, probe, log, cancel, ctx))
            FAIL("Cannot run portable Python with Capstone. Check setup.log.");
    }
    for (int i = 0; !portable && py_cands[i]; i++) {
        const char *av[] = { py_cands[i], "-c", "import capstone", NULL };
        if (run_cmd_win(wsp, av, NULL, cancel, ctx) == 0) {
            snprintf(py, sizeof py, "%s", py_cands[i]);
            break;
        }
    }
    if (!py[0]) {
        /* Create venv in data_dir and install capstone */
        char venv_dir[1300];
        snprintf(venv_dir, sizeof venv_dir, "%s/venv", stw_data_dir());
        rmdirs_win(venv_dir);
        const char *mk[] = { "python", "-m", "venv", venv_dir, NULL };
        int rc = run_cmd_win(wsp, mk, log, cancel, ctx);
        if (rc != 0) FAIL(rc == -1 ? "cancelled" : "Python 3 not found or 'python -m venv' failed.");
        snprintf(py, sizeof py, "%s/Scripts/python.exe", venv_dir);
        char vendor[1300];
        snprintf(vendor, sizeof vendor, "%s/vendor", res_abs);
        if (access(vendor, R_OK) == 0) {
            const char *pipv[] = { py, "-m", "pip", "install", "--no-index", "--find-links", vendor, "capstone", NULL };
            rc = run_cmd_win(wsp, pipv, log, cancel, ctx);
        } else rc = 1;
        if (rc != 0) {
            const char *pipi[] = { py, "-m", "pip", "install", "capstone>=5.0", NULL };
            rc = run_cmd_win(wsp, pipi, log, cancel, ctx);
            if (rc != 0) FAIL(rc == -1 ? "cancelled" : "Could not install Python 'capstone' package.");
        }
    }

    struct {
        const char *title;
        const char *rel_out;
        const char *args[7];
    } pipeline[5] = {
        { "Finding functions in default.xbe",    "analysis/functions.json", { py, "-I", "tools/discover.py", xbe, "analysis", NULL } },
        { "Naming Xbox library functions",       "analysis/libsyms.json",   { py, "tools/oovpa_match.py", xbe, "analysis/libsyms.json", NULL } },
        { "Translating x86 code to C",           "build/lifted.c",          { py, "-I", "tools/lift.py", xbe, "analysis/functions.json", "build/lifted.c", NULL } },
        { "Generating XDK library stub tables",  "build/libstubs.c",        { py, "tools/gen_libstubs.py", xbe, "build/lifted.c.json", "build/libstubs.c", NULL } },
        { "Generating Xbox kernel import table", "build/ktable.c",          { py, "tools/gen_kernel.py", xbe, "build/ktable.c", NULL } },
    };

    for (int i = 0; i < 5; i++) {
        STEP(2 + i, pipeline[i].title);
        char outp[1400], marker[1420];
        snprintf(outp, sizeof outp, "%s/%s", wsp, pipeline[i].rel_out);
        snprintf(marker, sizeof marker, "%s.done", outp);
        if (access(marker, R_OK) != 0) {
            int rc = run_cmd_win(wsp, pipeline[i].args, log, cancel, ctx);
            if (rc != 0) FAIL(rc == -1 ? "cancelled" : "Step failed: %s", pipeline[i].title);
            if (access(outp, R_OK) != 0) FAIL("Step produced no output: %s", pipeline[i].title);
            FILE *mf = fopen(marker, "w");
            if (mf) fclose(mf);
        } else if (log) {
            char msg[256];
            snprintf(msg, sizeof msg, "(already done: %s)", pipeline[i].title);
            log(msg, ctx);
        }
    }

    STEP(7, "Compiling translated C code into native Windows DLL (longest step)");
    char tmp_dll[1350], c_lifted[1350], c_ktab[1350], c_lstub[1350], c_gtab[1350], ws_chunks[1350];
    snprintf(tmp_dll, sizeof tmp_dll, "%s.tmp.dll", lib_abs);
    snprintf(c_lifted, sizeof c_lifted, "%s/build/lifted.c", wsp);
    snprintf(c_ktab, sizeof c_ktab, "%s/build/ktable.c", wsp);
    snprintf(c_lstub, sizeof c_lstub, "%s/build/libstubs.c", wsp);
    snprintf(c_gtab, sizeof c_gtab, "%s/runtime/gametables.c", res_abs);
    snprintf(ws_chunks, sizeof ws_chunks, "%s/build/lifted_chunks", wsp);
    mkdirs(ws_chunks);
    const char *cc_argv[] = {
        py, "-u", "tools/compile_lifted.py",
        "--cc", cc_bin,
        "--lifted", c_lifted,
        "--out-dir", ws_chunks,
        "--include", res_rt,
        "--include", ws_build,
        "--extra-src", c_ktab,
        "--extra-src", c_lstub,
        "--extra-src", c_gtab,
        "--implib", implib,
        "--out-dll", tmp_dll,
        NULL
    };
    int rc = run_cmd_win(wsp, cc_argv, log, cancel, ctx);
    if (rc != 0) {
        DeleteFileA(tmp_dll);
        FAIL(rc == -1 ? "cancelled" : "C compiler failed building lifted.dll (see log).");
    }
    DeleteFileA(lib_abs);
    if (!MoveFileExA(tmp_dll, lib_abs, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED))
        FAIL("Could not move compiled lifted.dll into place.");

    rmdirs_win(wsp);
    if (step) step(NSTEPS, NSTEPS, "Done", ctx);
    return 0;
#undef FAIL
#undef STEP
}

int stw_prepare_game(const char *game_root, StwPrepLog log, StwPrepStep step, volatile int *cancel, void *ctx, char *err, size_t errlen) {
    return prepare_game(game_root, log, step, cancel, ctx, err, errlen, 0);
}

/* RecompLauncher runs prepare without a window and reads progress on stdout. */
static void rl_log(const char *line, void *ctx) {
    fprintf(stderr, "%s\n", line);
    if (ctx) {
        fprintf((FILE *)ctx, "%s\n", line);
        fflush((FILE *)ctx);
    }
    int current, total;
    if (!strncmp(line, "Fetching ", 9)) {
        printf("progress 0.250 %s\n", line);
        fflush(stdout);
    } else if (sscanf(line, "[%d/%d]", &current, &total) == 2 && total > 0 && current >= 0 && current <= total) {
        printf("progress %.3f Compiling (%d/%d)\n", 0.90 + 0.09 * current / total, current, total);
        fflush(stdout);
    }
}
static void rl_step(int index, int total, const char *title, void *ctx) {
    if (ctx) rl_log(title, ctx);
    printf("progress %.3f %s\n", 0.2 + 0.8 * index / total, title);
    fflush(stdout);
}
static int rl_extract_progress(uint64_t done, uint64_t total, const char *name, void *ctx) {
    (void)name;
    int pct = total ? (int)(100 * done / total) : 0;
    int *last = ctx;
    if (*last != pct) {
        *last = pct;
        printf("progress %.3f Extracting disc (%d%%)\n", pct * 0.002, pct);
        fflush(stdout);
    }
    return 0;
}

static int rl_valid(const char *root, char *err, size_t n) {
    if (!stw_game_valid(root, err, n)) return 0;
    char media[1200];
    snprintf(media, sizeof media, "%s/Media", root);
    DWORD attr = GetFileAttributesA(media);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) return 1;
    snprintf(err, n, "Missing Media directory. Select the complete PAL game folder.");
    return 0;
}

static int rl_extract(const char *game, const char *root, char *err, size_t len) {
    XIso *iso = xiso_open(game);
    uint32_t size = 0;
    uint8_t *xbe = iso ? xiso_read_file(iso, "default.xbe", &size) : NULL;
    int valid = xbe && stw_bytes_match_build(xbe, size);
    int ok = 0;
    if (!iso) {
        snprintf(err, len, "Cannot read Xbox XDVDFS. Select an uncompressed ISO/XISO or the extracted PAL folder.");
    } else if (!xbe || !size) {
        snprintf(err, len, "Cannot read default.xbe from the Xbox disc. Try the complete extracted folder.");
    } else if (!valid) {
        unsigned char digest[32];
        char actual[65];
        stw_sha256(xbe, size, digest);
        for (int i = 0; i < 32; ++i) snprintf(actual + 2*i, 3, "%02x", digest[i]);
        snprintf(err, len, "Unsupported default.xbe. Use the original unmodified European disc. Expected SHA-256: %s. Found: %s",
                 stw_supported_xbe_hash(), actual);
    } else if (GetFileAttributesA(root) != INVALID_FILE_ATTRIBUTES) {
        ok = rl_valid(root, err, len);
    } else {
        char tmp[1100];
        snprintf(tmp, sizeof tmp, "%s.partial-%lu-%lu", root, GetCurrentProcessId(), GetTickCount());
        int last = -1;
        if (!CreateDirectoryA(tmp, NULL)) {
            snprintf(err, len, "Cannot create a temporary disc folder.");
        } else {
            if (!xiso_extract(iso, tmp, rl_extract_progress, &last, err, (int)len)
                && rl_valid(tmp, err, len)) {
                ok = MoveFileA(tmp, root);
                if (!ok) snprintf(err, len, "Cannot move the extracted disc into place.");
            }
            if (!ok) rmdirs_win(tmp);
        }
    }
    free(xbe);
    if (iso) xiso_close(iso);
    return ok;
}

int stw_launcher_setup(const char *game, int prepare, int downloads) {
    char root[1024], err[1024] = "Cannot find the selected game.";
    char logpath[1200];
    stw_path(logpath, sizeof logpath, prepare ? "setup.log" : "launch.log");
    FILE *log = fopen(logpath, "w");
    DWORD attr = GetFileAttributesA(game);
    if (attr == INVALID_FILE_ATTRIBUTES || !_fullpath(root, game, sizeof root)) goto failed;
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        if (strlen(stw_data_dir()) + sizeof "/game_disc" > sizeof root) goto failed;
        stw_path(root, sizeof root, "game_disc");
        if (prepare) {
            rl_log("Checking Xbox disc and PAL executable", log);
            if (!rl_extract(game, root, err, sizeof err)) goto failed;
        }
    }
    if (!rl_valid(root, err, sizeof err)) goto failed;
    stw_set_game_root(root);
    if (stw_lifted_ready()) {
        if (prepare) rl_step(1, 1, "Already prepared", log);
        goto success;
    }
    if (!prepare || !downloads) {
        snprintf(err, sizeof err, "Run setup with permission to download translation dependencies.");
        goto failed;
    }
    SetEnvironmentVariableA("GIT_TERMINAL_PROMPT", "0");
    volatile int cancel = 0;
    if (prepare_game(stw_game_root(), rl_log, rl_step, &cancel, log, err, sizeof err, 1)) goto failed;
success:
    if (log) fclose(log);
    return 0;
failed:
    rl_log(err, log);
    if (log) fclose(log);
    return 2;
}
