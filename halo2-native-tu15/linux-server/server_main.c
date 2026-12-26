/* server_main.c - the Linux dedicated server's entry point (2026-12-08).
 *
 * The Windows game's main.c boot order, without what a server never needs: no window, no GPU back end (the
 * Windows server's null GPU, main.c s_null_backend), no audio device, no host controllers, 30 fps. The server's
 * own code (h2_server.c: the lobby walk, playlist, bots, web page, console) is shared with Windows.
 *
 *   h2server                  run the server in the install folder (H2_DIR, else the folder this program is in),
 *                             with a tray icon on a desktop (tray_linux.c); without one, in this terminal
 *   h2server -cli             the server in this terminal only, no tray icon (Docker runs it so)
 *   h2server console [cmd]    talk to a running server (its console, data/server.sock)
 *
 * The install folder is a Windows install's layout: game_files/ (the disc's files, default.xbe) and data/
 * (server.ini, profiles in UDATA, logs). With no game_files/ yet, the server makes it from the Halo 2 disc image
 * put in the install folder, and installs the Map Pack's maps from its disc image there too (disc_setup.c). */
#define _GNU_SOURCE                 /* REG_RIP */
#include <windows.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <sched.h>
#include <time.h>
#include <dirent.h>
#include <pthread.h>

#include <xbox/xboxrecomp.h>
#include <kernel/nv2a_backend.h>
#include <kernel/nv2a_backend_ext.h>
#include <usb/ohci.h>
#include <kernel/nvnet.h>
#include "h2_layout.h"

#ifndef RECOMP_REGS_STRUCT
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
#endif
extern ptrdiff_t g_xbox_mem_offset;
extern void xbe_entry_point(void);
int recomp_dispatch_init(void);     /* gen/recomp_dispatch.c */
int h2_disc_setup(const char *root, int desktop);    /* disc_setup.c */
void h2_disc_args(int *argc, char **argv);          /* disc_setup.c: --iso / --mappack-iso / --vista-iso */

typedef struct MCPXAPUState MCPXAPUState;
extern MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);
extern MCPXAPUState *g_apu_state;

/* shared code (src/) */
void h2_diag_start_log(void);
void h2_server_linux_prep(void);
int  h2_server_on(void);
int  h2_server_console_client(int argc, char **argv);
int  h2_tray_start(const char *exe, const char *dir, char *why, int whyn);   /* tray_linux.c */
int  h2_dialog_main(int argc, char **argv);                                 /* tray_linux.c: -dialog */
extern int g_h2_server_tray;    /* h2_server_ui.inc: no terminal console while the tray is up */
void halo2_content_sign(void);
extern int xbox_audio_off;      /* toolkit apu_core.c */
extern int xbox_input_off;      /* toolkit input/xinput_device.c */

/* ---- what main.c defines on Windows ---- */
int g_halo2_single_vblank;      /* 0: a frame per two vblanks (30 fps) */
int g_halo2_unlock_levels;      /* campaign test switch: never on a server */
int xbox_cache_share_read;      /* toolkit kernel_file.c (Windows build only) */

/* The frame's vblank wait (gen patch 17; main.c h2_vblank_wait): an event the vblank callback signals */
void xbox_IrqSafePoint(void);
static HANDLE s_vbl_event;
void h2_vblank_signal(void)
{
    if (s_vbl_event) SetEvent(s_vbl_event);
}
static uint64_t vblank_count(void)
{
    volatile uint32_t *c = (volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + 0x4922D0u);
    uint32_t hi, lo;
    do { hi = c[1]; lo = c[0]; } while (hi != c[1]);
    return ((uint64_t)hi << 32) | lo;
}
void h2_vblank_wait(uint32_t target_lo, uint32_t target_hi)
{
    int64_t target = (int64_t)(((uint64_t)target_hi << 32) | target_lo);
    if (!s_vbl_event) s_vbl_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    while ((int64_t)vblank_count() < target) {
        WaitForSingleObject(s_vbl_event, 2);
        xbox_IrqSafePoint();
    }
}

/* ---- the null GPU (main.c, the Windows server's) ---- */
#define HALO2_D3D_DEVICE_PTR    0x00411568u
#define HALO2_D3D_FENCE_GET_PTR 0x30u
#define HALO2_D3D_FENCE_EVENT   0x1DCCu
#define HALO2_D3D_FENCE_NOTIFY  5u
static int gpu_semaphore(uint32_t value)
{
    uint32_t device = *(const volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + HALO2_D3D_DEVICE_PTR);
    uint32_t address;
    if (!device) return 0;
    address = *(const volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + device + HALO2_D3D_FENCE_GET_PTR);
    if (address < 0x80000000u || address > 0x83FFFFFCu || (address & 3u)) return 0;
    InterlockedExchange((volatile LONG *)((uintptr_t)g_xbox_mem_offset + address), (LONG)value);
    { extern void nv2a_fence_published(void); nv2a_fence_published(); }    /* the game's thread may sleep until it */
    return 1;
}
static int gpu_software_method(uint32_t value)
{
    uint32_t device;
    if (value != HALO2_D3D_FENCE_NOTIFY) return 0;
    device = *(const volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + HALO2_D3D_DEVICE_PTR);
    return device && xbox_KeSignalGuestEvent(device + HALO2_D3D_FENCE_EVENT);
}
static void null_clear(const Nv2aSurface *s, const Nv2aRenderState *rs, uint32_t flags, uint32_t argb,
                       uint32_t zs) { (void)s; (void)rs; (void)flags; (void)argb; (void)zs; }
static void null_draw(const Nv2aSurface *s, const Nv2aBatch *b) { (void)s; (void)b; }
static void null_flip(void) {}
static void null_xdraw(const Nv2aSurface *s, const Nv2aXBatch *b) { (void)s; (void)b; }
/* H2_VSH_DUMP=<dir>: write each distinct vertex program as the HLSL the PC renderer would compile
 * (gpu_vsh_hlsl), for testing the shaders on other GPU APIs (the Android experiment). */
#include "gpu/vsh_hlsl.h"
static void vsh_dump(const Nv2aXVsBatch *b)
{
    static const char *dir;
    static int checked, n;
    static uint64_t seen[4096];
    static char src[256 * 1024];
    uint8_t conv[16] = {0};
    uint64_t h = 1469598103934665603ull;
    uint32_t i, k;
    if (!checked) { checked = 1; dir = getenv("H2_VSH_DUMP"); if (dir && !*dir) dir = NULL; }
    if (!dir || !b->program || n >= 4096) return;
    if (b->nstreams)
        for (k = 0; k < b->ninputs && k < 16; k++) {
            uint8_t c = b->in[k].conv;
            switch (c >> 4) {
            case NV2A_XVS_COLOR: case NV2A_XVS_UBYTE: case NV2A_XVS_SHORT: case NV2A_XVS_CMP:
            case NV2A_XVS_SHORT_NORM: conv[k] = c; break;
            default: break;
            }
        }
    for (i = 0; i < b->ninstr; i++)
        for (k = 0; k < 4; k++) h = (h ^ b->program[i][k]) * 1099511628211ull;
    h = (h ^ b->input_mask) * 1099511628211ull;
    for (k = 0; k < 16; k++) h = (h ^ conv[k]) * 1099511628211ull;
    for (i = 0; i < (uint32_t)n; i++)
        if (seen[i] == h) return;
    seen[n++] = h;
    {
        size_t len = gpu_vsh_hlsl(b->program, b->ninstr, b->input_mask, conv, 0, src, sizeof src);
        char path[512];
        FILE *f;
        snprintf(path, sizeof path, "%s/vsh_%016llX.hlsl", dir, (unsigned long long)h);
        if (len && (f = fopen(path, "wb")) != NULL) { fwrite(src, 1, len, f); fclose(f); }
    }
}
static int null_xdraw_vsh(const Nv2aSurface *s, const Nv2aXVsBatch *b) { (void)s; vsh_dump(b); return 1; }
static int null_raw_ok(void) { return 1; }
static const Nv2aBackend s_null_backend = { null_clear, null_draw, null_flip };
static const Nv2aBackendExt s_null_backend_ext = { null_xdraw, null_xdraw_vsh, NULL, null_raw_ok, NULL,
                                                   NULL, NULL, NULL, NULL, 0 };

/* ---- faults: trapped hardware registers (APU, AC'97, USB, the NIC) are emulated; anything else is a crash ---- */
#if defined(__aarch64__)
#define H2_CTX_PC(uc) ((uc)->uc_mcontext.pc)    /* the Android (ARM64) experiment */
#else
#define H2_CTX_PC(uc) ((uc)->uc_mcontext.gregs[REG_RIP])
#endif
#if defined(__aarch64__)
#define H2_CTX_FP(uc) ((uc)->uc_mcontext.regs[29])
#define H2_CTX_LR(uc) ((uc)->uc_mcontext.regs[30])
#else
#define H2_CTX_FP(uc) ((uc)->uc_mcontext.gregs[REG_RBP])
#define H2_CTX_LR(uc) 0
#endif

/* One code address as "library +offset" (what addr2line and ndk-stack take), from /proc/self/maps. */
static void crash_addr(const char *what, unsigned long long pc)
{
    FILE *m = fopen("/proc/self/maps", "r");
    char line[512], base_name[256] = "";
    unsigned long long lo, hi, off, start = 0;
    int found = 0;
    while (m && !found && fgets(line, sizeof line, m)) {
        char *name = strchr(line, '/');
        if (sscanf(line, "%llx-%llx %*s %llx", &lo, &hi, &off) != 3) continue;
        line[strcspn(line, "\n")] = 0;
        if (name && strcmp(name, base_name)) {          /* a library's first mapping */
            snprintf(base_name, sizeof base_name, "%s", name);
            start = lo - off;
        }
        if (pc >= lo && pc < hi) {
            found = 1;
            if (name) fprintf(stderr, "  %s 0x%llX = %s +0x%llX\n", what, pc, name, pc - start);
            else fprintf(stderr, "  %s 0x%llX = no file (%s)\n", what, pc, line);
        }
    }
    if (m) fclose(m);
    if (!found) fprintf(stderr, "  %s 0x%llX = not mapped\n", what, pc);
}

/* Which thread, in which library, called from where: a crash inside a phone's graphics driver looked like one of
 * ours without it (issue #62). The stack is walked by the frame pointers, read through /proc/self/mem, so a broken
 * chain ends the list and not the report; x86 code built without them gives a short one. */
static void crash_where(const ucontext_t *uc)
{
    char name[32] = "?";
    unsigned long long fp = (unsigned long long)H2_CTX_FP(uc), lr = (unsigned long long)H2_CTX_LR(uc), fr[2];
    int fd, i;
    pthread_getname_np(pthread_self(), name, sizeof name);
    fprintf(stderr, "  thread \"%s\"\n", name);
    crash_addr("at", (unsigned long long)H2_CTX_PC(uc));
    if (lr) crash_addr("from", lr);
    if ((fd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC)) < 0) return;
    for (i = 0; i < 24 && fp && !(fp & 7); i++) {
        if (pread(fd, fr, sizeof fr, (off_t)fp) != (ssize_t)sizeof fr || !fr[1]) break;
        crash_addr("called from", fr[1] & 0xFFFFFFFFFFFFull);    /* without a pointer signature */
        if (fr[0] <= fp) break;
        fp = fr[0];
    }
    close(fd);
}

static void on_fault(int sig, siginfo_t *si, void *ucv)
{
    static volatile int reporting;      /* the thread that writes the report */
    uintptr_t fault = (uintptr_t)si->si_addr;
    if (xbox_PosixMmioFault(ucv, fault))
        return;
    if (!__sync_bool_compare_and_swap(&reporting, 0, (int)gettid())) {
        if (reporting != (int)gettid()) sleep(5);   /* another thread crashed first: its report ends the process */
        signal(sig, SIG_DFL);                       /* a crash in the report itself */
        return;
    }
    {
        const ucontext_t *uc = (const ucontext_t *)ucv;
        fprintf(stderr, "[CRASH] %s at RIP=0x%llX, fault addr=0x%llX (Xbox VA 0x%08X)\n",
                sig == SIGBUS ? "bus error" : "access violation",
                (unsigned long long)H2_CTX_PC(uc), (unsigned long long)fault,
                (uint32_t)(fault - (uintptr_t)g_xbox_mem_offset));
        {   /* the offset in h2server, for: addr2line -fe h2server 0x<offset> */
            extern char __executable_start;
            fprintf(stderr, "  in h2server at +0x%llX\n",
                    (unsigned long long)((uintptr_t)H2_CTX_PC(uc) - (uintptr_t)&__executable_start));
        }
        {   /* the host mapping around the fault: its protection says who closed it */
            FILE *m = fopen("/proc/self/maps", "r");
            char line[256];
            unsigned long long lo, hi;
            while (m && fgets(line, sizeof line, m))
                if (sscanf(line, "%llx-%llx", &lo, &hi) == 2 &&
                    hi + 0x10000 > fault && lo <= fault + 0x10000)
                    fprintf(stderr, "  map %s", line);
            if (m) fclose(m);
        }
        fprintf(stderr, "  Xbox regs: eax=0x%08X ecx=0x%08X edx=0x%08X esp=0x%08X ebx=0x%08X esi=0x%08X edi=0x%08X\n",
                g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi);
        fflush(stderr);
        crash_where(uc);
        fflush(stderr);
    }
    signal(sig, SIG_DFL);           /* returning re-runs the access: the default action ends the process */
}

/* SIGTERM (docker stop, systemctl stop) and SIGINT (Ctrl+C): a clean exit with the logs written out. The
 * Windows server's "quit" ends the process the same way: settings, profiles and bot memory are already on
 * disk by then (they are written as they change). Status 0, so a container restart policy of on-failure
 * leaves a stopped server stopped. */
static void on_stop(int sig)
{
    static const char msg[] = "[SERVER] stop signal: the server is shutting down\n";
    ssize_t w = write(2, msg, sizeof msg - 1);
    (void)w; (void)sig;
    fflush(NULL);
    _exit(0);
}

/* the web page's Restart Server (h2_server_web.inc): this program again in the same process, with the command
 * line it started with. Every open file and socket closes on the exec (the ports are free again); an AppImage
 * stays mounted because its runtime's child keeps running. */
static char **s_start_argv;
/* the files this program was started with (3 and up): an AppImage's runtime passes a pipe that keeps its file
 * system mounted; closing it on a restart unmounted the program under itself (2026-12-09 E6440: a bus error
 * 17 s after the restart). Those stay open; only the server's own files and ports close. */
static unsigned char s_inherited_fd[1024 / 8];
static void note_inherited_fds(void)
{
    int fd;
    for (fd = 3; fd < 1024; fd++)
        if (fcntl(fd, F_GETFD) != -1) s_inherited_fd[fd / 8] |= (unsigned char)(1u << (fd % 8));
}
void h2_server_restart(void)
{
    static const char msg[] = "[SERVER] restart: the server starts again\n";
    long mx = sysconf(_SC_OPEN_MAX);
    int fd;
    ssize_t w = write(2, msg, sizeof msg - 1);
    (void)w;
    fflush(NULL);
    if (mx < 0 || mx > 65536) mx = 65536;
    for (fd = 3; fd < mx; fd++)
        if (fd >= 1024 || !(s_inherited_fd[fd / 8] & (1u << (fd % 8)))) fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (s_start_argv) {
        /* the real path, not /proc/self/exe: that would name the process "exe" (pkill h2server would miss it) */
        char self[4096];
        ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
        if (n > 0) { self[n] = 0; execv(self, s_start_argv); }
        execv("/proc/self/exe", s_start_argv);
    }
    fprintf(stderr, "[SERVER] restart failed (%s): the server stops instead\n", strerror(errno));
    _exit(1);
}

static int load_file(const char *path, void **out, size_t *size)
{
    FILE *f = fopen(path, "rb");
    long n;
    void *d;
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || !(d = malloc((size_t)n))) { fclose(f); return 0; }
    if (fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); fclose(f); return 0; }
    fclose(f);
    *out = d;
    *size = (size_t)n;
    return 1;
}

/* ---- cores (2026-12-21, an 8-core big.LITTLE board): the game runs on one thread (the Xbox had one CPU), so a
 * server copy can keep that thread on one fast core and send every other thread -- sound, the GPU's command
 * walker, the bots, the network, the web page -- to the small cores, leaving the other fast core for a second
 * copy. data/server.ini [server] cpu_game=7 cpu_side=0-5 (H2_CPU_GAME / H2_CPU_SIDE come first): lists like
 * "0-3,5". Either alone works; neither leaves the scheduler alone. Threads made later are caught every 2 s. */
static int cpu_list(const char *s, cpu_set_t *set)
{
    int n = 0;
    CPU_ZERO(set);
    while (s && *s) {
        char *e;
        long a = strtol(s, &e, 10), b;
        if (e == s) break;
        b = a;
        if (*e == '-') { s = e + 1; b = strtol(s, &e, 10); if (e == s) break; }
        for (; a <= b && a >= 0 && a < CPU_SETSIZE; a++) { CPU_SET((int)a, set); n++; }
        s = *e == ',' ? e + 1 : e;
        if (*e != ',') break;
    }
    return n;
}
static cpu_set_t s_cpu_game, s_cpu_side;
static int s_cpu_have_game, s_cpu_have_side;
static void *cpu_pin_thread(void *arg)
{
    pid_t done[256];
    int ndone = 0;
    (void)arg;
    for (;;) {
        DIR *dir = opendir("/proc/self/task");
        struct dirent *de;
        while (dir && (de = readdir(dir)) != NULL) {
            pid_t t = (pid_t)atoi(de->d_name);
            int i, game = t == getpid();
            if (t <= 0) continue;
            for (i = 0; i < ndone && done[i] != t; i++) ;
            if (i < ndone) continue;
            if (game ? s_cpu_have_game : s_cpu_have_side)
                sched_setaffinity(t, sizeof(cpu_set_t), game ? &s_cpu_game : &s_cpu_side);
            if (ndone < 256) done[ndone++] = t;
        }
        if (dir) closedir(dir);
        sleep(2);
    }
    return NULL;
}
static void cpu_pin_start(const char *root)
{
    char ini[4096], g[64] = "", s[64] = "";
    pthread_t th;
    snprintf(ini, sizeof ini, "%s\\data\\server.ini", root);
    if (getenv("H2_CPU_GAME") && *getenv("H2_CPU_GAME")) snprintf(g, sizeof g, "%s", getenv("H2_CPU_GAME"));
    else GetPrivateProfileStringA("server", "cpu_game", "", g, sizeof g, ini);
    if (getenv("H2_CPU_SIDE") && *getenv("H2_CPU_SIDE")) snprintf(s, sizeof s, "%s", getenv("H2_CPU_SIDE"));
    else GetPrivateProfileStringA("server", "cpu_side", "", s, sizeof s, ini);
    s_cpu_have_game = g[0] && cpu_list(g, &s_cpu_game) > 0;
    s_cpu_have_side = s[0] && cpu_list(s, &s_cpu_side) > 0;
    if (!s_cpu_have_game && !s_cpu_have_side) return;
    fprintf(stderr, "[SERVER] cores: the game thread on %s, the other threads on %s\n",
            s_cpu_have_game ? g : "any", s_cpu_have_side ? s : "any");
    if (pthread_create(&th, NULL, cpu_pin_thread, NULL) == 0) pthread_detach(th);
}

static void set_default(const char *name, const char *value)
{
    if (!getenv(name) || !*getenv(name)) setenv(name, value, 1);
}

/* data/server.ini [server] enabled=1: this program is only a server */
static void server_ini_ensure(const char *root)
{
    char p[4096];
    snprintf(p, sizeof p, "%s/data", root);
    mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/data/logs", root);
    mkdir(p, 0755);
    snprintf(p, sizeof p, "%s\\data\\server.ini", root);
    if (GetPrivateProfileIntA("server", "enabled", 0, p) != 1)
        WritePrivateProfileStringA("server", "enabled", "1", p);
}

#ifdef H2_LINUX_GAME
/* ---- the player's console identity for Xbox Live (Insignia), saved by the Halo 2 Settings app
 * (linux-game/appimage/h2_identity.py; Windows: config.exe's XBOX LIVE tab, h2_release.c) ----
 * The Linux game only, never the dedicated server or the Android app. Used when all of it is there and the
 * console's EEPROM opens with the key from the player's own BIOS (toolkit console_id.c); else the game runs as it
 * does with no identity. The hard-drive key comes out of the EEPROM itself: it is never put in the environment.
 *
 * With an identity the game signs its saves with the title's own signature key instead of the 16 zero bytes a
 * player without one has, and every save signed with the other one reads as damaged. Each of the game's own save
 * files ends in HMAC-SHA1(signature key, all before it), so the saves made before the identity was added are
 * signed again for it at the start (h2_content.c does the same for the map packs), and back when the identity no
 * longer verifies. Only a file whose signature is right for the other key is touched, and only its last 20 bytes.
 * Before the first one is, the whole save folder is copied to data/backup (the user, 2026-12-22); without that copy
 * nothing is signed and the identity is not used this time. */
int xbox_ConsoleIdentityVerified(void);         /* toolkit console_id.c */
void halo2_shader_build_background(void);       /* gpu/vk */
void __stdcall xbox_XcHMAC(const UCHAR *key, ULONG kn, const UCHAR *d, ULONG n, const UCHAR *d2, ULONG n2, UCHAR *out);

/* write 0: only asks whether the file is signed with `from` */
static int save_resign(const char *path, const uint8_t from[16], const uint8_t to[16], int write)
{
    struct stat st;
    uint8_t *b, was[20], now[20];
    int fd = open(path, (write ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW), r = 0;
    size_t n = 0;
    if (fd < 0) return 0;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 20 && st.st_size <= 16 * 1024 * 1024 &&
        (b = malloc((size_t)st.st_size)) != NULL) {
        while (n < (size_t)st.st_size) {
            ssize_t k = read(fd, b + n, (size_t)st.st_size - n);
            if (k <= 0) break;
            n += (size_t)k;
        }
        if (n == (size_t)st.st_size) {
            xbox_XcHMAC(from, 16, b, (ULONG)(n - 20), NULL, 0, was);
            if (!memcmp(was, b + n - 20, 20) && !write) r = 1;
            else if (!memcmp(was, b + n - 20, 20)) {
                xbox_XcHMAC(to, 16, b, (ULONG)(n - 20), NULL, 0, now);
                r = pwrite(fd, now, 20, (off_t)(n - 20)) == 20 ? 1 : -1;
            }
        }
        free(b);
    }
    close(fd);
    return r;
}

static int copy_file(const char *from, const char *to)
{
    char buf[65536];
    ssize_t k = 0;
    int in = open(from, O_RDONLY | O_CLOEXEC | O_NOFOLLOW), out, ok = 1;
    if (in < 0) return 0;
    if ((out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) { close(in); return 0; }
    while (ok && (k = read(in, buf, sizeof buf)) > 0) ok = write(out, buf, (size_t)k) == k;
    if (k < 0 || fsync(out) != 0) ok = 0;
    if (close(out) != 0) ok = 0;
    close(in);
    return ok;
}

#define SAVES_DIR "data/UDATA/4d530064"
/* Every file of data/UDATA/4d530064/<save>/. backup NULL: signs those signed with `from` again (all but XAPI's own
 * *.xbx), or with write 0 counts them; else copies every one there. Returns the count, -1 when one failed. */
static int saves_each(const uint8_t from[16], const uint8_t to[16], int write, const char *backup)
{
    char dir[600], path[900], out[900];
    struct dirent *e, *f;
    int done = 0, bad = 0;
    DIR *d = opendir(SAVES_DIR), *s;
    if (!d) return 0;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        snprintf(dir, sizeof dir, SAVES_DIR "/%s", e->d_name);
        if (!(s = opendir(dir))) {                      /* a file of the folder itself */
            snprintf(out, sizeof out, "%s/%s", backup ? backup : "", e->d_name);
            if (backup && !copy_file(dir, out)) bad++;
            continue;
        }
        if (backup) {
            snprintf(out, sizeof out, "%s/%s", backup, e->d_name);
            if (mkdir(out, 0700) != 0) bad++;
        }
        while ((f = readdir(s)) != NULL) {
            const char *dot = strrchr(f->d_name, '.');
            struct stat st;
            int r;
            snprintf(path, sizeof path, "%s/%s", dir, f->d_name);
            if (f->d_name[0] == '.' || lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            if (backup) {
                snprintf(out, sizeof out, "%s/%s/%s", backup, e->d_name, f->d_name);
                r = copy_file(path, out) ? 1 : -1;
            } else if (dot && !strcasecmp(dot, ".xbx")) continue;
            else r = save_resign(path, from, to, write);
            if (r > 0) done++;
            else if (r < 0) bad++;
        }
        closedir(s);
    }
    closedir(d);
    return bad ? -1 : done;
}

/* 1 when the saves fit the key `to` now; 0 when they were left as they are */
static int saves_resign(const uint8_t from[16], const uint8_t to[16], const char *what)
{
    char backup[200], day[40];
    time_t now = time(NULL);
    struct tm tm;
    int n = saves_each(from, to, 0, NULL);
    if (n == 0) return 1;
    localtime_r(&now, &tm);
    strftime(day, sizeof day, "%Y%m%d-%H%M%S", &tm);
    mkdir("data/backup", 0755);
    snprintf(backup, sizeof backup, "data/backup/saves-%s", day);
    if (n < 0 || mkdir(backup, 0700) != 0 || saves_each(from, to, 0, backup) < 0) {
        fprintf(stderr, "[IDENTITY] the saves could not be copied to %s: they are left as they are\n", backup);
        return 0;
    }
    n = saves_each(from, to, 1, NULL);
    fprintf(stderr, "[IDENTITY] saves copied to %s; %s %s\n", backup,
            n < 0 ? "some could not be signed again" : "signed again", what);
    return 1;
}

static void linux_identity_load(void)
{
    static const uint8_t zero[16];
    uint8_t k[288];
    int have_keys = 0;
    FILE *f = fopen("data/Identity/titlekeys.bin", "rb");
    if (f) {
        have_keys = fread(k, 1, sizeof k, f) == sizeof k && fgetc(f) == EOF;
        fclose(f);
    }
    if (!have_keys || !memcmp(k + 16, zero, 16)) {      /* no (complete) identity: as before */
        SecureZeroMemory(k, sizeof k);
        return;
    }
    if (access("data/Identity/eeprom.bin", R_OK) == 0 && access("data/Identity/eepromkey.bin", R_OK) == 0) {
        set_default("RECOMP_XBOX_EEPROM", "data/Identity/eeprom.bin");
        set_default("RECOMP_XBOX_EEPROM_KEY_FILE", "data/Identity/eepromkey.bin");
    }
    if (xbox_ConsoleIdentityVerified()) {
        if (!saves_resign(zero, k + 16, "for this console identity")) {
            SecureZeroMemory(k, sizeof k);
            return;
        }
        set_default("RECOMP_XBOX_TITLE_KEYS", "data/Identity/titlekeys.bin");   /* Insignia checks the title by them */
        set_default("RECOMP_NET_NAT", "1");             /* the way out to Insignia (toolkit nvnet_nat.c) */
    } else
        saves_resign(k + 16, zero, "for no console identity");
    SecureZeroMemory(k, sizeof k);
}

static void linux_identity(void)
{
    const char *acct = getenv("H2_ACCT");
    linux_identity_load();
    if (!acct || !*acct) return;
    /* an account recovery run (h2_account.c, started by h2_identity.py): only for a verified identity, and with
     * nobody at the pad the first start's shader build must not hold the game */
    if (!xbox_ConsoleIdentityVerified()) {
        fprintf(stderr, "[ACCT] no verified console identity in data/Identity: nothing is sent\n");
        fflush(NULL);
        _exit(11);                  /* H2_ACCT_ERR_LOGON */
    }
    halo2_shader_build_background();
}
#endif

#ifdef H2_APP
/* The Android app (android/app_android.c): the game itself, not the server -- menus, campaign, split screen,
 * System Link as a player -- with the window, controllers and sound. app_android.c runs this on the game thread. */
int h2_game_main(int argc, char **argv);
#define main h2_game_main
#else
int lcd_hub_main(int argc, char **argv);            /* lcd_hub_main.c: the LCD HAT's server list */
#endif
int main(int argc, char **argv)
{
    char root[4096], *sl;
    int cli = 0, setup_only = 0, i, o;
    void *xbe = NULL;
    size_t xbe_size = 0;
    struct sigaction sa;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
#ifndef H2_APP
    {   /* the Pi's LCD hub (lcd_hub_main.c) rides in this binary: installed as /usr/local/bin/lcd-hub, or --lcd-hub */
        const char *b = strrchr(argv[0], '/');
        b = b ? b + 1 : argv[0];
        if (!strcmp(b, "lcd-hub")) return lcd_hub_main(argc, argv);
        if (argc >= 2 && !strcmp(argv[1], "--lcd-hub")) { argv[1] = argv[0]; return lcd_hub_main(argc - 1, argv + 1); }
    }
#endif
    h2_disc_args(&argc, argv);      /* before the folder changes: a relative --iso path is the caller's */
    if (argc >= 2 && !strcmp(argv[1], "-dialog")) return h2_dialog_main(argc - 2, argv + 2);   /* AppRun's dialogs */

    /* the install folder: H2_DIR, else this program's folder (GetModuleFileNameA follows H2_DIR, win_shim.c) */
    GetModuleFileNameA(NULL, root, sizeof root);
    for (sl = root; *sl; sl++) if (*sl == '\\') *sl = '/';
    if ((sl = strrchr(root, '/')) != NULL) *sl = 0;
    if (chdir(root) != 0) {
        fprintf(stderr, "h2server: cannot open the install folder %s\n", root);
        return 1;
    }
    note_inherited_fds();
    if ((s_start_argv = calloc((size_t)argc + 1, sizeof *s_start_argv)) != NULL)   /* for a restart */
        for (i = 0; i < argc; i++) s_start_argv[i] = argv[i];
    for (i = o = 1; i < argc; i++) {        /* -cli: the terminal only (anywhere on the line) */
        if (!strcmp(argv[i], "-cli") || !strcmp(argv[i], "--cli")) cli = 1;
        else if (!strcmp(argv[i], "-setup") || !strcmp(argv[i], "--setup")) setup_only = 1;
        else argv[o++] = argv[i];
    }
    argc = o;
    argv[argc] = NULL;
#ifndef H2_APP
    if (argc >= 2 && !strcmp(argv[1], "console"))
        return h2_server_console_client(argc - 2, argv + 2);
    if (argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        printf("h2server                 run the Halo 2 System Link dedicated server in %s,\n"
               "                         with a tray icon on a desktop (Open UI, Console, Quit)\n"
               "h2server -cli            the server in this terminal only (its console), no tray icon\n"
               "h2server console [cmd]   the running server's console (no cmd: interactive)\n"
               "h2server -setup          only set up the game files (and the Map Pack) from the disc images,\n"
               "                         then exit: 0 ready, 1 not (the AppImage's first start runs this)\n"
               "h2server --iso <image> [--mappack-iso <image>] [--vista-iso <image>]\n"
               "                         the disc images for the first start, wherever they are\n"
               "First start: the server sets up game_files/ (and, optional, the Map Pack's maps and Uplift and\n"
               "             District from a Halo 2 for Windows Vista disc) from your disc\n"
               "             images: the ones named, else any .iso beside this program (or its AppImage), in\n"
               "             the folder it was started from, or in the install folder.\n"
               "Environment: H2_DIR (install folder: game_files/ and data/), H2_SERVER_NAME (first start),\n"
               "             H2_GAME_ISO, H2_MAPPACK_ISO, H2_VISTA_ISO (disc images elsewhere, for the first start),\n"
               "             H2_WEB_PORT, H2_WEB_PASSWORD (the web page; override data/server.ini [web])\n", root);
        return 0;
    }
    /* no game files yet: set them up from the Halo 2 disc image in the install folder (and the Map Pack's maps
     * from its disc image, when one is there): disc_setup.c */
    if (h2_disc_setup(root, !cli && !setup_only && (getenv("DISPLAY") || getenv("WAYLAND_DISPLAY"))))
        return 1;
    if (setup_only) {   /* the AppImage shows its own progress window, then starts the server */
        fprintf(stderr, "[SETUP] done: the game files are ready\n");
        return 0;
    }

    server_ini_ensure(root);
    h2_diag_start_log();            /* data/logs/halo2-<date>-<time>.log (h2_diag.c) */
    if (!h2_server_on()) {
        fprintf(stderr, "[SERVER] data/server.ini could not be set to enabled=1\n");
        return 1;
    }
    h2_server_linux_prep();         /* server.log, the server's name, its profiles (h2_server_ui.inc) */
    {   /* a Raspberry Pi's LCD HAT ([lcd] enabled=1 or H2_LCD=1; lcd_hat.c) */
        extern void h2_lcd_start(void);
        h2_lcd_start();
    }
    {   /* a desktop firewall that drops System Link answers: players would not see this server (firewall_linux.c) */
        extern int h2_fw_blocked(void);
        extern const char *h2_fw_tool(void), *h2_fw_command(void);
        if (h2_fw_blocked())
            fprintf(stderr, "[SERVER] firewall: %s is on; if players do not see this server, open UDP 30740 (and TCP "
                            "8080 for the web page): %s\n", h2_fw_tool(), h2_fw_command());
    }
#else
    if (h2_disc_setup(root, 0)) return 1;
    if (setup_only) {   /* the Linux game's AppImage: its own progress window, then the game */
        fprintf(stderr, "[SETUP] done: the game files are ready\n");
        return 0;
    }
    h2_diag_start_log();
#endif

    /* main.c's defaults, plus the server's: the NIC on, nothing on screen, no sound, no host controllers */
    set_default("RECOMP_VBLANK", "paced");
    set_default("RECOMP_PB_EXEC", "1");
    set_default("RECOMP_PB_WALK", "dma");
    set_default("RECOMP_PFB_FLUSH_WAIT", "1");
    set_default("RECOMP_NV2A_IDLE_WAIT", "1");
    set_default("RECOMP_PROGRAM_NEAR_ZERO", "1");
    set_default("RECOMP_AC97_READY", "1");
    set_default("RECOMP_TITLE_KEVENTS", "1");
    set_default("RECOMP_DISPATCH_GATE", "1");
    set_default("RECOMP_USB", "1");
    set_default("RECOMP_USB_PADS", "4");     /* the bots' pads; the app: four controller ports */
    set_default("RECOMP_HEAP_RECLAIM", "1");
    set_default("RECOMP_CONTIG_AVOID_IMAGE", "1");
    set_default("RECOMP_NET", "1");
    {   /* data/server.ini [server] peers=: players' addresses over a VPN without broadcast (nvnet_link.c); the
         * environment's RECOMP_NET_PEERS (the Unraid template's "Peers") comes first */
        char ini[4096], peers[1024] = "";
        snprintf(ini, sizeof ini, "%s\\data\\server.ini", root);
        GetPrivateProfileStringA("server", "peers", "", peers, sizeof peers, ini);
        if (peers[0]) set_default("RECOMP_NET_PEERS", peers);
    }
    {   /* data/server.ini [server] consoles= (issue #47): real Xbox consoles on the LAN (nvnet_link.c raw frames) and
         * the retail System Link key they need: the identity's title keys, or data/Identity/lankey.bin (16 bytes).
         * H2_CONSOLES / RECOMP_NET_CONSOLES in the environment come first. */
        char ini[4096], con[64] = "";
        const char *e = getenv("H2_CONSOLES");
        snprintf(ini, sizeof ini, "%s\\data\\server.ini", root);
        if (e && *e) snprintf(con, sizeof con, "%s", e);
        else GetPrivateProfileStringA("server", "consoles", "0", con, sizeof con, ini);
        if (con[0] && strcmp(con, "0") != 0) {
            struct stat st;
            set_default("RECOMP_NET_CONSOLES", con);
            set_default("RECOMP_XBOX_TITLE_LAN_KEY", "1");
            if (stat("data/Identity/lankey.bin", &st) == 0 && st.st_size == 16)
                set_default("RECOMP_XBOX_LAN_KEY", "data/Identity/lankey.bin");
            else if (stat("data/Identity/titlekeys.bin", &st) == 0 && st.st_size == 288)
                set_default("RECOMP_XBOX_LAN_KEY", "data/Identity/titlekeys.bin");   /* its first 16 bytes */
        }
    }
    set_default("RECOMP_LAUNCH_DIR", h2_data_name());
    setenv("RECOMP_XBLC_MIC", "0", 1);
    unsetenv("RECOMP_FB_WINDOW");
#ifdef H2_APP
    set_default("RECOMP_AUDIO_BUF_COUNT", "8");  /* main.c's: the device ran dry with 4 */
#else
    set_default("SDL_AUDIODRIVER", "dummy");
    set_default("SDL_VIDEODRIVER", "dummy");
#endif
    {   /* the console identity, when the install has one (h2_release.c does the same on Windows) */
        struct stat st;
        if (stat("data/Identity/eeprom.bin", &st) == 0) set_default("RECOMP_XBOX_EEPROM", "data/Identity/eeprom.bin");
#ifdef H2_LINUX_GAME
        linux_identity();           /* verified: Xbox Live, as on Windows */
#endif
        /* The server and the Android app take only the EEPROM (its network address). Not its key (eepromkey.bin):
         * the toolkit can verify an identity on Linux since 2026-12-22, and a verified one gives the game the
         * console's hard-drive key, which nothing here was ever made with.
         * Not the identity's title keys either (data/Identity/titlekeys.bin): the signature key in them also signs saves,
         * so the server's own profiles, made without it, would read as damaged and it never got past the profile
         * list (2026-12-21). System Link needs only the LAN key (consoles=, above), and the server never goes on
         * Xbox Live. */
    }
#ifndef H2_APP
    xbox_audio_off = 1;
    xbox_input_off = 1;
#endif
#ifndef H2_APP
    g_halo2_single_vblank = 0;      /* 30 fps, the retail rate: the simulation ticks 30 times a second */
#endif
    /* the app: its Frame rate setting (app_menu.c, applied before this) chooses 30 or 60 */
    xbox_cache_share_read = 1;      /* dev parity with main.c (the co-op resync reads its own checkpoint) */

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);       /* a web client that hangs up mid-reply */
    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);
#ifndef H2_APP
    /* nobody hears a dedicated server: sound positions move on, but no filters, 3D sound or mixing (apu_vp.c) */
    setenv("RECOMP_APU_SILENT", "1", 0);
    /* nor sees it: GPU commands run, but draws skip their vertex work (nv2a_pb_exec.c) */
    setenv("RECOMP_GPU_NODRAW", "1", 0);
    /* and the game skips drawing the local players' 3D views (apply-gen-patches.py 55) */
    setenv("H2_SERVER_NOVIEWS", "1", 0);
#endif
#ifndef H2_APP
    {   /* H2_PROF=<seconds>: where the CPU time goes (prof_linux.c: the server build only, not the apps) */
        extern void h2_prof_start(void);
        h2_prof_start();
    }
    cpu_pin_start(root);            /* [server] cpu_game / cpu_side: which cores the threads run on */
#endif

    fprintf(stderr, "[BOOT] Halo 2 dedicated server (Linux) in %s\n", root);
    if (!load_file("game_files/default.xbe", &xbe, &xbe_size)) {
        fprintf(stderr, "[BOOT] cannot read game_files/default.xbe\n");
        return 1;
    }
    if (!xbox_MemoryLayoutInit(xbe, xbe_size)) {
        fprintf(stderr, "[BOOT] cannot map the Xbox memory layout\n");
        return 1;
    }
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    nv2a_pb_set_semaphore_handler(gpu_semaphore);
    nv2a_pb_set_software_method_handler(gpu_software_method);
    {
        extern void nv2a_pb_set_inline_packed_layout(int enable);
        nv2a_pb_set_inline_packed_layout(1);
    }
#ifdef H2_VULKAN
    /* H2_GPU=1: draw with the PC renderer on Vulkan (gpu/vk; the Android experiment); the app always draws */
#ifdef H2_APP
    if (1) {
#else
    if (getenv("H2_GPU") && !strcmp(getenv("H2_GPU"), "1")) {
#endif
        extern int bruteforce_d3d11_install(void);
        if (bruteforce_d3d11_install())
            fprintf(stderr, "[GPU] Vulkan renderer installed\n");
        else {
            fprintf(stderr, "[GPU] Vulkan renderer failed; no GPU back end\n");
            nv2a_backend_ext_register(&s_null_backend_ext);
            nv2a_backend_register(&s_null_backend);
        }
    } else
#endif
    {
        nv2a_backend_ext_register(&s_null_backend_ext);
        nv2a_backend_register(&s_null_backend);
        fprintf(stderr, "[GPU] dedicated server: no GPU back end (nothing drawn)\n");
    }
    g_apu_state = mcpx_apu_init_standalone((uint8_t *)xbox_GetMemoryBase());
    fprintf(stderr, "[BOOT] emulated APU %s\n", g_apu_state ? "up" : "FAILED to initialise");

    xbox_kernel_init();
    {
        extern void xbox_path_init(const char *game_dir, const char *save_dir);
        extern void xbox_path_set_ephemeral_cache_maps(int enable);
        extern void xbox_path_set_in_memory_partitions(int enable);
        xbox_path_set_ephemeral_cache_maps(1);
        xbox_path_set_in_memory_partitions(1);
#ifndef H2_APP
        {   /* the server's own profiles: data/ServerData/UDATA (h2_server.c), out of a normal game's list */
            extern void h2_server_save_root(char *out, size_t n);
            extern void xbox_path_set_udata_dir(const char *dir);
            char sd[MAX_PATH];
            h2_server_save_root(sd, sizeof sd);
            xbox_path_set_udata_dir(sd);
        }
#endif
        xbox_path_init(h2_game_name(), h2_data_name());
    }
    xbox_kernel_bridge_init();
    halo2_content_sign();
    xbox_OhciInit();
    xbox_NvnetInit();               /* System Link: UDP port 30740 (RECOMP_NET_PORT) */

    g_esp = XBOX_STACK_TOP;
    if (!recomp_dispatch_init())
        fprintf(stderr, "[BOOT] flat dispatch unavailable; indirect calls use the binary search\n");
#ifdef H2_APP
    cli = 1;                        /* no tray: the app's window is the game */
#endif
    if (!cli) {                     /* the tray icon, as on Windows; else this terminal is the console. After the
                                     * memory layout: GTK's libraries map memory, and before it some landed in the
                                     * Xbox window (a crash at Xbox VA 0x80596000, 2026-12-08) */
        char why[200], exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        exe[n > 0 ? n : 0] = 0;
        if (h2_tray_start(exe, root, why, sizeof why)) {
            g_h2_server_tray = 1;
            fprintf(stderr, "[SERVER] tray icon up: Open UI, Console, Quit (h2server -cli runs in a terminal instead)\n");
        } else
            fprintf(stderr, "[SERVER] no tray icon (%s): the server runs in this terminal\n", why);
    }
    xbox_WatchdogStart();
    fprintf(stderr, "[BOOT] starting the game\n");
#if defined(__ANDROID__)
    {   /* RECOMP_PERF_CSV=<csv>: per-frame timings (recomp_perf.c), the game thread's CPU time among them */
        extern void rpz_init_main_thread(void);
        rpz_init_main_thread();
    }
#endif
    xbe_entry_point();
    fprintf(stderr, "[BOOT] the game returned\n");
    return 0;
}
