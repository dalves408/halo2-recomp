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

#include <xbox/xboxrecomp.h>
#include <kernel/nv2a_backend.h>
#include <kernel/nv2a_backend_ext.h>
#include <usb/ohci.h>
#include <kernel/nvnet.h>
#include "h2_layout.h"

extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern ptrdiff_t g_xbox_mem_offset;
extern void xbe_entry_point(void);
int recomp_dispatch_init(void);     /* gen/recomp_dispatch.c */
int h2_disc_setup(const char *root, int desktop);    /* disc_setup.c */

typedef struct MCPXAPUState MCPXAPUState;
extern MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);
extern MCPXAPUState *g_apu_state;

/* shared code (src/) */
void h2_diag_start_log(void);
void h2_server_linux_prep(void);
int  h2_server_on(void);
int  h2_server_console_client(int argc, char **argv);
int  h2_tray_start(const char *exe, const char *dir, char *why, int whyn);   /* tray_linux.c */
extern int g_h2_server_tray;    /* h2_server_ui.inc: no terminal console while the tray is up */
void halo2_content_sign(void);
extern int xbox_audio_off;      /* toolkit apu_core.c */
extern int xbox_input_off;      /* toolkit input/xinput_device.c */

/* ---- what main.c defines on Windows ---- */
int g_halo2_single_vblank;      /* 0: a frame per two vblanks (30 fps) */
int g_halo2_unlock_levels;      /* campaign test switch: never on a server */
int xbox_cache_share_read;      /* toolkit kernel_file.c (Windows build only) */
void (*xbox_file_io_hook)(HANDLE h, int op, void *buffer, uint32_t bytes, const LARGE_INTEGER *offset);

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
static int null_xdraw_vsh(const Nv2aSurface *s, const Nv2aXVsBatch *b) { (void)s; (void)b; return 1; }
static int null_raw_ok(void) { return 1; }
static const Nv2aBackend s_null_backend = { null_clear, null_draw, null_flip };
static const Nv2aBackendExt s_null_backend_ext = { null_xdraw, null_xdraw_vsh, NULL, null_raw_ok, NULL,
                                                   NULL, NULL, NULL, NULL, 0 };

/* ---- faults: trapped hardware registers (APU, AC'97, USB, the NIC) are emulated; anything else is a crash ---- */
static void on_fault(int sig, siginfo_t *si, void *ucv)
{
    uintptr_t fault = (uintptr_t)si->si_addr;
    if (xbox_PosixMmioFault(ucv, fault))
        return;
    {
        const ucontext_t *uc = (const ucontext_t *)ucv;
        fprintf(stderr, "[CRASH] %s at RIP=0x%llX, fault addr=0x%llX (Xbox VA 0x%08X)\n",
                sig == SIGBUS ? "bus error" : "access violation",
                (unsigned long long)uc->uc_mcontext.gregs[REG_RIP], (unsigned long long)fault,
                (uint32_t)(fault - (uintptr_t)g_xbox_mem_offset));
        {   /* the offset in h2server, for: addr2line -fe h2server 0x<offset> */
            extern char __executable_start;
            fprintf(stderr, "  in h2server at +0x%llX\n",
                    (unsigned long long)((uintptr_t)uc->uc_mcontext.gregs[REG_RIP] - (uintptr_t)&__executable_start));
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

int main(int argc, char **argv)
{
    char root[4096], *sl;
    int cli = 0, setup_only = 0, i, o;
    void *xbe = NULL;
    size_t xbe_size = 0;
    struct sigaction sa;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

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
    if (argc >= 2 && !strcmp(argv[1], "console"))
        return h2_server_console_client(argc - 2, argv + 2);
    if (argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        printf("h2server                 run the Halo 2 System Link dedicated server in %s,\n"
               "                         with a tray icon on a desktop (Open UI, Console, Quit)\n"
               "h2server -cli            the server in this terminal only (its console), no tray icon\n"
               "h2server console [cmd]   the running server's console (no cmd: interactive)\n"
               "h2server -setup          only set up the game files (and the Map Pack) from the disc images,\n"
               "                         then exit: 0 ready, 1 not (the AppImage's first start runs this)\n"
               "First start: put your Halo 2 disc image (.iso) in the install folder, and the Map Pack's\n"
               "             disc image too (optional): the server sets up game_files/ and the maps from them.\n"
               "Environment: H2_DIR (install folder: game_files/ and data/), H2_SERVER_NAME (first start),\n"
               "             H2_GAME_ISO, H2_MAPPACK_ISO (disc images elsewhere, for the first start),\n"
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
    set_default("RECOMP_USB_PADS", "4");     /* the bots' pads */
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
    set_default("RECOMP_LAUNCH_DIR", h2_data_name());
    setenv("RECOMP_XBLC_MIC", "0", 1);
    unsetenv("RECOMP_FB_WINDOW");
    set_default("SDL_AUDIODRIVER", "dummy");
    set_default("SDL_VIDEODRIVER", "dummy");
    {   /* the console identity, when the install has one (h2_release.c does the same on Windows) */
        struct stat st;
        if (stat("data/Identity/eeprom.bin", &st) == 0) set_default("RECOMP_XBOX_EEPROM", "data/Identity/eeprom.bin");
        if (stat("data/Identity/eepromkey.bin", &st) == 0) set_default("RECOMP_XBOX_EEPROM_KEY_FILE", "data/Identity/eepromkey.bin");
        if (stat("data/Identity/titlekeys.bin", &st) == 0) set_default("RECOMP_XBOX_TITLE_KEYS", "data/Identity/titlekeys.bin");
    }
    xbox_audio_off = 1;
    xbox_input_off = 1;
    g_halo2_single_vblank = 0;      /* 30 fps, the retail rate: the simulation ticks 30 times a second */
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
    nv2a_backend_ext_register(&s_null_backend_ext);
    nv2a_backend_register(&s_null_backend);
    fprintf(stderr, "[GPU] dedicated server: no GPU back end (nothing drawn)\n");
    g_apu_state = mcpx_apu_init_standalone((uint8_t *)xbox_GetMemoryBase());
    fprintf(stderr, "[BOOT] emulated APU %s\n", g_apu_state ? "up (no audio device)" : "FAILED to initialise");

    xbox_kernel_init();
    {
        extern void xbox_path_init(const char *game_dir, const char *save_dir);
        extern void xbox_path_set_ephemeral_cache_maps(int enable);
        extern void xbox_path_set_in_memory_partitions(int enable);
        xbox_path_set_ephemeral_cache_maps(1);
        xbox_path_set_in_memory_partitions(1);
        {   /* the server's own profiles: data/ServerData/UDATA (h2_server.c), out of a normal game's list */
            extern void h2_server_save_root(char *out, size_t n);
            extern void xbox_path_set_udata_dir(const char *dir);
            char sd[MAX_PATH];
            h2_server_save_root(sd, sizeof sd);
            xbox_path_set_udata_dir(sd);
        }
        xbox_path_init(h2_game_name(), h2_data_name());
    }
    xbox_kernel_bridge_init();
    halo2_content_sign();
    xbox_OhciInit();
    xbox_NvnetInit();               /* System Link: UDP port 30740 (RECOMP_NET_PORT) */

    g_esp = XBOX_STACK_TOP;
    if (!recomp_dispatch_init())
        fprintf(stderr, "[BOOT] flat dispatch unavailable; indirect calls use the binary search\n");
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
    xbe_entry_point();
    fprintf(stderr, "[BOOT] the game returned\n");
    return 0;
}
