/*
 * pgo_record.c -- the recording build only (android/CMakeLists.txt, H2_PGO=record): writes the profile counters
 * every 20 s, one file per start, because Android ends the app without running its exit handlers.
 */
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define PGO_DIR "/data/data/org.halo2recomp.game/files/data"

extern int __llvm_profile_write_file(void);
extern void __llvm_profile_set_filename(const char *name);

static void *pgo_writer(void *arg)
{
    static char out[160];
    (void)arg;
    snprintf(out, sizeof out, PGO_DIR "/pgo-%lld.profraw", (long long)time(NULL));
    __llvm_profile_set_filename(PGO_DIR "/pgo.tmp");
    for (;;) {
        sleep(20);
        if (!__llvm_profile_write_file())
            rename(PGO_DIR "/pgo.tmp", out);        /* never a half-written file under the final name */
    }
    return NULL;
}

__attribute__((constructor)) static void pgo_start(void)
{
    pthread_t t;
    pthread_create(&t, NULL, pgo_writer, NULL);
}
