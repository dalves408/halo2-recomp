/* kernel_saveguard.h: a saved game that was cut off while it was written comes back as it was before.
 *
 * A title may write a save over the old one in place, in several writes with its checksum last (Halo 2: 4 MB, four
 * writes). A crash, an ended program or a power cut in between leaves neither the old save nor the new one. So, for
 * files under UDATA:
 *   - before the first change, the old file is copied to <name>.h2bak (whole: written as .h2bak.tmp and renamed);
 *   - once the title closes the file and it is on the disk, the copy goes;
 *   - a copy still there when the file is opened next means the write was cut off: the copy takes the file's place;
 *   - a write that failed (a full disk) puts the copy back when the file is closed.
 * With no room for a copy the save is written as before. RECOMP_SAVE_GUARD=0 turns all of it off. */
#ifndef KERNEL_SAVEGUARD_H
#define KERNEL_SAVEGUARD_H
#include "kernel.h"
#ifdef _WIN32
typedef WCHAR sg_char;
#else
typedef char sg_char;
#endif
int  save_guard_recover(const sg_char *path);                   /* before a file is opened; 1: a save, so let others read it */
void save_guard_open(HANDLE h, const sg_char *path, int writable);  /* opened: writable ones under UDATA are watched */
void save_guard_change(HANDLE h);                               /* before a write or a change of size */
void save_guard_failed(HANDLE h);                               /* a write failed */
void save_guard_forget(HANDLE h);                               /* the title deletes the file */
int  save_guard_closing(HANDLE h);                              /* before the close: a number for save_guard_closed */
void save_guard_closed(int slot);                               /* after it */
/* set by the title's side: a save could not be written (restored: the one before is back) */
extern void (*xbox_save_failed_hook)(int restored);
#endif
