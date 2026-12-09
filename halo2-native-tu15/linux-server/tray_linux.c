/* tray_linux.c - the Linux server's tray icon (2026-12-08).
 *
 * "h2server" on a desktop puts an icon in the panel's tray, as the Windows server does:
 *   Open UI (the web page in the browser, signed in with a one-time code), Console (a terminal running
 *   "h2server console"), Quit; the first line shows the server's state, as the Windows tooltip does.
 *   With no web password yet, "Open UI (Create Password to Enable)" asks for one (kdialog or zenity), saves it in
 *   data/server.ini and turns the page on at once (2026-12-09, the user).
 * "h2server -cli" skips it: the server in its terminal only (Docker always runs it so).
 *
 * The icon is an AppIndicator (StatusNotifierItem: KDE, GNOME with the AppIndicator extension, Ubuntu, Cinnamon,
 * XFCE, MATE...), loaded when the server starts: libayatana-appindicator3 (or libappindicator3) and GTK 3 are
 * dlopen'ed, so the program needs neither to build or to run. Without them, or without a desktop (no DISPLAY or
 * WAYLAND_DISPLAY: a container, ssh), h2server says why and runs in its terminal, as with -cli.
 *
 * GTK runs in its own thread: every GTK call is made there, from its main loop. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
int h2_server_cmd(const char *line, char *out, int n);    /* h2_server_ui.inc */
int h2_server_web_url(char *out, int n);
int h2_server_web_set_password(const char *pw);          /* h2_server_web.inc */

/* the few GTK / GLib / AppIndicator calls used, with their C types reduced to what crosses the call */
typedef void *Obj;
static int  (*p_gtk_init_check)(int *, char ***);
static Obj  (*p_gtk_menu_new)(void);
static Obj  (*p_gtk_menu_item_new_with_label)(const char *);
static Obj  (*p_gtk_separator_menu_item_new)(void);
static void (*p_gtk_menu_shell_append)(Obj, Obj);
static void (*p_gtk_widget_show_all)(Obj);
static void (*p_gtk_widget_set_sensitive)(Obj, int);
static void (*p_gtk_menu_item_set_label)(Obj, const char *);
static void (*p_gtk_main)(void);
static unsigned long (*p_g_signal_connect_data)(Obj, const char *, void (*)(void), void *, void *, int);
static unsigned (*p_g_timeout_add)(unsigned, int (*)(void *), void *);
static Obj  (*p_app_indicator_new)(const char *, const char *, int);
static void (*p_app_indicator_set_status)(Obj, int);
static void (*p_app_indicator_set_menu)(Obj, Obj);
static void (*p_app_indicator_set_title)(Obj, const char *);
static void (*p_app_indicator_set_icon_theme_path)(Obj, const char *);

static Obj s_ind, s_state_item, s_open_item;
static char s_exe[4096], s_dir[4096];
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cv = PTHREAD_COND_INITIALIZER;
static int s_ready;                     /* 1 up, -1 failed */
static char s_why[200];

#define SYM(lib, name) (*(void **)&p_##name = dlsym(lib, #name))

static void spawn(char *const argv[])
{
    pid_t pid;
    if (posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ) != 0)
        fprintf(stderr, "[TRAY] could not start %s\n", argv[0]);
}
static int on_path(const char *prog)
{
    const char *path = getenv("PATH");
    char buf[4096];
    if (!prog || !*prog) return 0;
    if (strchr(prog, '/')) return access(prog, X_OK) == 0;
    while (path && *path) {
        const char *c = strchr(path, ':');
        size_t n = c ? (size_t)(c - path) : strlen(path);
        snprintf(buf, sizeof buf, "%.*s/%s", (int)n, path, prog);
        if (n && access(buf, X_OK) == 0) return 1;
        path = c ? c + 1 : NULL;
    }
    return 0;
}

/* "Open UI (Create Password to Enable)": a password popup, in its own thread (the dialog waits for the player; the
 * tray's menu keeps working). kdialog --newpassword asks twice and checks they match; zenity gets a form with
 * two password fields. The password comes back on the dialog's standard output, never on a command line. */
static int s_pw_busy;
static void open_url(void)
{
    char url[160];
    if (h2_server_web_url(url, sizeof url)) { char *argv[] = { "xdg-open", url, NULL }; spawn(argv); }
}
static int run_capture(const char *cmd, char *out, int n)
{
    FILE *f = popen(cmd, "r");
    size_t got = 0;
    int st;
    out[0] = 0;
    if (!f) return -1;
    got = fread(out, 1, (size_t)n - 1, f);
    out[got] = 0;
    st = pclose(f);
    out[strcspn(out, "\r\n")] = 0;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
/* a warning box; `text` goes inside single quotes: no apostrophes in it */
static void say_box(const char *kd, const char *text)
{
    char cmd[1024];
    if (kd) snprintf(cmd, sizeof cmd, "kdialog --title 'Halo 2 Server' --sorry '%s' 2>/dev/null", text);
    else snprintf(cmd, sizeof cmd, "zenity --warning --title='Halo 2 Server' --width=380 --text='%s' 2>/dev/null", text);
    { char tmp[8]; run_capture(cmd, tmp, sizeof tmp); }
}
static void *pw_thread(void *arg)
{
    static const char *const ask =
        "Create a password for the web page of the Halo 2 Server. You will use it to sign in from a browser "
        "(on this PC or another one on your network).";
    const char *de = getenv("XDG_CURRENT_DESKTOP");
    int kde = on_path("kdialog") && ((de && strstr(de, "KDE")) || !on_path("zenity"));
    char pw[256], cmd[1024];
    (void)arg;
    for (;;) {
        int rc;
        if (kde) {
            snprintf(cmd, sizeof cmd, "kdialog --title 'Halo 2 Server: web page password' --newpassword '%s' 2>/dev/null", ask);
            rc = run_capture(cmd, pw, sizeof pw);
        } else if (on_path("zenity")) {
            char both[520], *bar;
            snprintf(cmd, sizeof cmd, "zenity --forms --title='Halo 2 Server: web page password' --text='%s' "
                     "--add-password='Password' --add-password='Password again' --separator='\x1f' --width=420 2>/dev/null", ask);
            rc = run_capture(cmd, both, sizeof both);
            pw[0] = 0;
            if (rc == 0) {
                if ((bar = strchr(both, '\x1f')) != NULL) *bar = 0;      /* "first<US>second" */
                if (!bar || strcmp(both, bar + 1)) {
                    say_box(NULL, "The two passwords are not the same. Try again.");
                    continue;
                }
                snprintf(pw, sizeof pw, "%s", both);
            }
        } else {
            fprintf(stderr, "[TRAY] no kdialog or zenity to ask for a password: set one in data/server.ini ([web] password=...)\n");
            break;
        }
        if (rc != 0) break;                     /* cancelled */
        if (!pw[0] || h2_server_web_set_password(pw) != 0) {
            say_box(kde ? "k" : NULL, "That password cannot be used (empty, or over 127 characters). Try another one.");
            continue;
        }
        fprintf(stderr, "[TRAY] web page password set: the web page is on\n");
        sleep(1);                               /* the listener starts */
        open_url();
        break;
    }
    memset(pw, 0, sizeof pw);
    __atomic_store_n(&s_pw_busy, 0, __ATOMIC_SEQ_CST);
    return NULL;
}
static void on_open(void *item, void *data)
{
    char url[160];
    pthread_t th;
    (void)item; (void)data;
    if (h2_server_web_url(url, sizeof url)) { char *argv[] = { "xdg-open", url, NULL }; spawn(argv); return; }
    if (__atomic_exchange_n(&s_pw_busy, 1, __ATOMIC_SEQ_CST)) return;     /* the popup is already up */
    if (pthread_create(&th, NULL, pw_thread, NULL) != 0) { s_pw_busy = 0; return; }
    pthread_detach(th);
}
/* the console: "h2server console" in the desktop's terminal */
static void on_console(void *item, void *data)
{
    static const char *const terms[][2] = {
        { "x-terminal-emulator", "-e" }, { "gnome-terminal", "--" }, { "konsole", "-e" }, { "xfce4-terminal", "-x" },
        { "mate-terminal", "-x" }, { "kgx", "--" }, { "tilix", "-e" }, { "kitty", NULL }, { "alacritty", "-e" },
        { "foot", NULL }, { "wezterm", "start" }, { "xterm", "-e" },
    };
    const char *t = getenv("TERMINAL");
    size_t i;
    (void)item; (void)data;
    setenv("H2_DIR", s_dir, 1);
    if (t && *t && on_path(t)) {
        char *argv[] = { (char *)t, "-e", s_exe, "console", NULL };
        spawn(argv);
        return;
    }
    for (i = 0; i < sizeof terms / sizeof terms[0]; i++) {
        if (!on_path(terms[i][0])) continue;
        if (terms[i][1]) { char *argv[] = { (char *)terms[i][0], (char *)terms[i][1], s_exe, "console", NULL }; spawn(argv); }
        else { char *argv[] = { (char *)terms[i][0], s_exe, "console", NULL }; spawn(argv); }
        return;
    }
    fprintf(stderr, "[TRAY] no terminal program found (set TERMINAL); run: %s console\n", s_exe);
}
static void on_quit(void *item, void *data)
{
    (void)item; (void)data;
    kill(getpid(), SIGTERM);            /* server_main.c on_stop: the same clean stop as Ctrl+C */
}
/* every 3 s: the state line (the Windows tooltip) */
static int on_tick(void *data)
{
    char tip[200], line[240];
    (void)data;
    h2_server_cmd("tip", tip, sizeof tip);
    tip[strcspn(tip, "\r\n")] = 0;
    snprintf(line, sizeof line, "Halo 2 server: %s", tip[0] ? tip : "starting");
    p_gtk_menu_item_set_label(s_state_item, line);
    p_app_indicator_set_title(s_ind, line);
    {
        char url[160];
        int web = h2_server_web_url(url, sizeof url) || 0;
        p_gtk_menu_item_set_label(s_open_item, web ? "Open UI" : "Open UI (Create Password to Enable)");
    }
    return 1;                           /* keep the timer */
}

static Obj add_item(Obj menu, const char *label, void (*cb)(void *, void *))
{
    Obj it = p_gtk_menu_item_new_with_label(label);
    if (cb) p_g_signal_connect_data(it, "activate", (void (*)(void))cb, NULL, NULL, 0);
    p_gtk_menu_shell_append(menu, it);
    return it;
}
static void *tray_thread(void *arg)
{
    Obj menu;
    char icon_png[4200];
    (void)arg;
    if (!p_gtk_init_check(NULL, NULL)) {
        pthread_mutex_lock(&s_mx);
        snprintf(s_why, sizeof s_why, "GTK could not open the display");
        s_ready = -1;
        pthread_cond_signal(&s_cv);
        pthread_mutex_unlock(&s_mx);
        return NULL;
    }
    /* the icon: h2server.png in the install folder or beside the program (the AppImage keeps it beside
     * the program, inside the image), else the desktop theme's server icon */
    {
        static char icon_dir[4096];
        char *sl;
        snprintf(icon_dir, sizeof icon_dir, "%s", s_dir);
        snprintf(icon_png, sizeof icon_png, "%s/h2server.png", icon_dir);
        if (access(icon_png, R_OK) != 0) {
            snprintf(icon_dir, sizeof icon_dir, "%s", s_exe);
            if ((sl = strrchr(icon_dir, '/')) != NULL) *sl = 0;
            snprintf(icon_png, sizeof icon_png, "%s/h2server.png", icon_dir);
        }
        if (access(icon_png, R_OK) == 0) {
            s_ind = p_app_indicator_new("h2server", "h2server", 0 /* APPLICATION_STATUS */);
            p_app_indicator_set_icon_theme_path(s_ind, icon_dir);
        } else s_ind = p_app_indicator_new("h2server", "network-server", 0);
    }
    menu = p_gtk_menu_new();
    s_state_item = add_item(menu, "Halo 2 server: starting", NULL);
    p_gtk_widget_set_sensitive(s_state_item, 0);
    p_gtk_menu_shell_append(menu, p_gtk_separator_menu_item_new());
    s_open_item = add_item(menu, "Open UI", on_open);
    add_item(menu, "Console", on_console);
    p_gtk_menu_shell_append(menu, p_gtk_separator_menu_item_new());
    add_item(menu, "Quit", on_quit);
    p_gtk_widget_show_all(menu);
    p_app_indicator_set_menu(s_ind, menu);
    p_app_indicator_set_title(s_ind, "Halo 2 server");
    p_app_indicator_set_status(s_ind, 1 /* ACTIVE */);
    p_g_timeout_add(3000, on_tick, NULL);
    pthread_mutex_lock(&s_mx);
    s_ready = 1;
    pthread_cond_signal(&s_cv);
    pthread_mutex_unlock(&s_mx);
    p_gtk_main();
    return NULL;
}

/* server_main.c: 1 = the icon is up; 0 = why not in *why (then the terminal is the console) */
int h2_tray_start(const char *exe, const char *dir, char *why, int whyn)
{
    static const char *const ind_libs[] = { "libayatana-appindicator3.so.1", "libappindicator3.so.1" };
    void *gtk, *ind = NULL;
    pthread_t th;
    size_t i;
    const char *x = getenv("DISPLAY"), *w = getenv("WAYLAND_DISPLAY");
    if (!(x && *x) && !(w && *w)) { snprintf(why, whyn, "no desktop: DISPLAY and WAYLAND_DISPLAY are not set"); return 0; }
    if (!(gtk = dlopen("libgtk-3.so.0", RTLD_NOW | RTLD_GLOBAL))) {
        snprintf(why, whyn, "GTK 3 is not installed (libgtk-3.so.0)");
        return 0;
    }
    for (i = 0; i < sizeof ind_libs / sizeof ind_libs[0] && !ind; i++) ind = dlopen(ind_libs[i], RTLD_NOW | RTLD_GLOBAL);
    if (!ind) {
        snprintf(why, whyn, "no AppIndicator library: install libayatana-appindicator3-1");
        return 0;
    }
    SYM(gtk, gtk_init_check); SYM(gtk, gtk_menu_new); SYM(gtk, gtk_menu_item_new_with_label);
    SYM(gtk, gtk_separator_menu_item_new); SYM(gtk, gtk_menu_shell_append); SYM(gtk, gtk_widget_show_all);
    SYM(gtk, gtk_widget_set_sensitive); SYM(gtk, gtk_menu_item_set_label); SYM(gtk, gtk_main);
    SYM(RTLD_DEFAULT, g_signal_connect_data); SYM(RTLD_DEFAULT, g_timeout_add);
    SYM(ind, app_indicator_new); SYM(ind, app_indicator_set_status); SYM(ind, app_indicator_set_menu);
    SYM(ind, app_indicator_set_title); SYM(ind, app_indicator_set_icon_theme_path);
    if (!p_gtk_init_check || !p_gtk_menu_new || !p_gtk_menu_item_new_with_label || !p_gtk_separator_menu_item_new ||
        !p_gtk_menu_shell_append || !p_gtk_widget_show_all || !p_gtk_widget_set_sensitive || !p_gtk_menu_item_set_label ||
        !p_gtk_main || !p_g_signal_connect_data || !p_g_timeout_add || !p_app_indicator_new ||
        !p_app_indicator_set_status || !p_app_indicator_set_menu || !p_app_indicator_set_title ||
        !p_app_indicator_set_icon_theme_path) {
        snprintf(why, whyn, "the GTK or AppIndicator library lacks a function this program uses");
        return 0;
    }
    snprintf(s_exe, sizeof s_exe, "%s", exe);
    snprintf(s_dir, sizeof s_dir, "%s", dir);
    if (pthread_create(&th, NULL, tray_thread, NULL) != 0) { snprintf(why, whyn, "no thread for the tray"); return 0; }
    pthread_detach(th);
    pthread_mutex_lock(&s_mx);
    while (!s_ready) pthread_cond_wait(&s_cv, &s_mx);
    pthread_mutex_unlock(&s_mx);
    if (s_ready < 0) { snprintf(why, whyn, "%s", s_why); return 0; }
    return 1;
}
