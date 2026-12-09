/* disc_setup.c - the Linux server sets itself up from the player's disc images (2026-12-08).
 *
 * Before the game starts (server_main.c), with the importers beside this program (halo2_import, halo2_mappack and
 * patches/, built from ../installer with installer/posix):
 *   - no game_files/default.xbe: each disc image is tried with "halo2_import --prepare <image> game_files" until one
 *     is the Halo 2 disc (the others answer "not this disc", exit 3 or 4). Every file is checked against its pinned
 *     SHA-256, title update 1.5 is made from the disc with the included patch, and a run cut short leaves nothing
 *     half-written (Setup's own import, see halo2_import.c).
 *   - no data/mappack.txt: each image is tried with "halo2_mappack <image> data" until one is the Halo 2
 *     Multiplayer Map Pack disc; its maps go where the game looks for downloaded content. Optional: no Map Pack
 *     disc, no Map Pack maps, and the server starts anyway.
 * The disc images: $H2_GAME_ISO and $H2_MAPPACK_ISO when they name a file (the Docker image's /setup/halo2.iso and
 * /setup/mappack.iso, the Unraid template's two picks), and every *.iso / *.xiso in the install folder.
 * Progress goes to the terminal (and the log); on a desktop, a notification says that the setup runs. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_DISCS 16

static char s_tools[PATH_MAX];      /* the folder this program is in (not H2_DIR): the importers are there */
static int s_desktop;

static int is_file(const char *p) { struct stat st; return p && *p && stat(p, &st) == 0 && S_ISREG(st.st_mode); }

static void notify(const char *text)
{
    pid_t pid;
    char icon[PATH_MAX];
    if (!s_desktop) return;
    snprintf(icon, sizeof icon, "%s/h2server.png", s_tools);
    pid = fork();
    if (pid == 0) {
        int nul = open("/dev/null", O_WRONLY);
        if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
        execlp("notify-send", "notify-send", "-a", "Halo 2 server", "-i", is_file(icon) ? icon : "network-server",
               "Halo 2 server", text, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
}

static int add_disc(char list[][PATH_MAX], int n, const char *path)
{
    char real[PATH_MAX];
    int i;
    if (n >= MAX_DISCS || !is_file(path) || !realpath(path, real)) return n;
    for (i = 0; i < n; i++)
        if (!strcmp(list[i], real)) return n;
    snprintf(list[n], PATH_MAX, "%s", real);
    return n + 1;
}

static int is_image_name(const char *name)
{
    size_t n = strlen(name);
    return (n > 4 && !strcasecmp(name + n - 4, ".iso")) || (n > 5 && !strcasecmp(name + n - 5, ".xiso"));
}

/* first: the named image (env), then the install folder's images in name order, then the other named one */
static int gather(char list[][PATH_MAX], const char *root, const char *first, const char *last)
{
    struct dirent **ents = NULL;
    int n = 0, k, i;
    n = add_disc(list, n, first);
    k = scandir(root, &ents, NULL, alphasort);
    for (i = 0; i < k; i++) {
        if (is_image_name(ents[i]->d_name)) {
            char p[PATH_MAX];
            snprintf(p, sizeof p, "%s/%s", root, ents[i]->d_name);
            n = add_disc(list, n, p);
        }
        free(ents[i]);
    }
    free(ents);
    return add_disc(list, n, last);
}

static const char *base_name(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }

/* Runs an importer, its progress turned into "[SETUP] NN% <text>" lines every 5%. The exit status, or -1 when it
 * cannot run; *err gets its "ERROR ..." line. */
static int run_tool(char *const argv[], char *err, size_t errn)
{
    int fd[2], st, last = -1;
    pid_t pid;
    FILE *f;
    char line[1024];
    err[0] = 0;
    if (pipe(fd)) return -1;
    pid = fork();
    if (pid < 0) { close(fd[0]); close(fd[1]); return -1; }
    if (pid == 0) {
        dup2(fd[1], 1);
        dup2(fd[1], 2);
        close(fd[0]);
        close(fd[1]);
        execv(argv[0], argv);
        printf("ERROR %s could not be started: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(fd[1]);
    f = fdopen(fd[0], "r");
    while (f && fgets(line, sizeof line, f)) {
        double frac = -1;
        const char *text = "";
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "progress ", 9)) {         /* halo2_import --prepare: "progress <0..1> <text>" */
            char *end;
            frac = strtod(line + 9, &end);
            while (*end == ' ') end++;
            text = end;
        } else if (!strncmp(line, "PROGRESS ", 9)) {  /* halo2_mappack: "PROGRESS <done> <total>" */
            unsigned long long done = 0, total = 0;
            if (sscanf(line + 9, "%llu %llu", &done, &total) == 2 && total) frac = (double)done / (double)total;
            text = "Map Pack maps";
        } else if (!strncmp(line, "ERROR ", 6)) {
            snprintf(err, errn, "%s", line + 6);
        }
        if (frac >= 0) {
            int pct = (int)(frac * 100.0 + 0.5);
            if (pct / 5 != last / 5 || last < 0) {
                fprintf(stderr, "[SETUP] %3d%% %s\n", pct, text);
                last = pct;
            }
        }
    }
    if (f) fclose(f); else close(fd[0]);
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* 0: the game's files are there (or are now); 1: they are not, and the server cannot start. */
int h2_disc_setup(const char *root, int desktop)
{
    char discs[MAX_DISCS][PATH_MAX], tool[PATH_MAX], dest[PATH_MAX], err[512], used[PATH_MAX] = "";
    const char *game_env = getenv("H2_GAME_ISO"), *pack_env = getenv("H2_MAPPACK_ISO");
    struct stat st;
    ssize_t r;
    int n, i, code;

    s_desktop = desktop;
    r = readlink("/proc/self/exe", s_tools, sizeof s_tools - 1);
    s_tools[r > 0 ? r : 0] = 0;
    if (strrchr(s_tools, '/')) *strrchr(s_tools, '/') = 0;

    /* ---- the game's files ---- */
    if (stat("game_files/default.xbe", &st) != 0) {
        n = gather(discs, root, game_env, pack_env);
        snprintf(tool, sizeof tool, "%s/halo2_import", s_tools);
        if (n && !is_file(tool)) {
            fprintf(stderr, "[SETUP] %s is missing: unpack the whole Linux server archive again.\n", tool);
            return 1;
        }
        snprintf(dest, sizeof dest, "%s/game_files", root);
        for (i = 0; i < n; i++) {
            char *argv[] = { tool, "--prepare", discs[i], dest, NULL };
            char msg[PATH_MAX + 128];
            fprintf(stderr, "[SETUP] no game files yet: trying %s\n", discs[i]);
            snprintf(msg, sizeof msg, "Setting up the game files from %s (a few minutes).", base_name(discs[i]));
            notify(msg);
            code = run_tool(argv, err, sizeof err);
            if (code == 0) {
                fprintf(stderr, "[SETUP] game files ready (every file checked)\n");
                snprintf(used, sizeof used, "%s", discs[i]);
                break;
            }
            if (code == 3 || code == 4) {            /* another disc: try the next image */
                fprintf(stderr, "[SETUP] %s is not the Halo 2 disc\n", base_name(discs[i]));
                continue;
            }
            fprintf(stderr, "[SETUP] the game files could not be set up from %s: %s\n", base_name(discs[i]),
                    err[0] ? err : "the importer failed");
            notify("The game files could not be set up. See the server's log.");
            return 1;
        }
        if (stat("game_files/default.xbe", &st) != 0) {
            fprintf(stderr,
                    "[SETUP] %s/game_files/default.xbe not found, and no Halo 2 disc image to set it up from.\n"
                    "[SETUP] Put your Halo 2 disc image (.iso or .xiso; Halo 2 USA/Europe) in %s and start again,\n"
                    "[SETUP] or copy game_files/ from a Halo 2 Recomp install there. The Halo 2 Multiplayer Map Pack\n"
                    "[SETUP] disc image can go beside it (optional).\n", root, root);
            notify("No Halo 2 disc image found. Put your Halo 2 disc image (.iso) in the server's folder.");
            return 1;
        }
    }

    /* ---- the Map Pack (optional) ---- */
    if (stat("data/mappack.txt", &st) != 0) {
        n = gather(discs, root, pack_env, game_env);
        snprintf(tool, sizeof tool, "%s/halo2_mappack", s_tools);
        if (n && !is_file(tool)) return 0;
        snprintf(dest, sizeof dest, "%s/data", root);
        for (i = 0; i < n; i++) {
            char *argv[] = { tool, discs[i], dest, NULL };
            if (!strcmp(discs[i], used)) continue;
            code = run_tool(argv, err, sizeof err);
            if (code == 0) {
                fprintf(stderr, "[SETUP] Map Pack maps installed from %s\n", base_name(discs[i]));
                break;
            }
            if (code == 3 || code == 4) continue;    /* not the Map Pack disc: quietly the next one */
            fprintf(stderr, "[SETUP] the Map Pack maps could not be installed from %s: %s (the server starts "
                            "without them)\n", base_name(discs[i]), err[0] ? err : "the importer failed");
            break;
        }
    }
    return 0;
}
