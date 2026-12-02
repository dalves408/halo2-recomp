/* identity.h: config.exe's XBOX LIVE tab -- the player's own console identity (verified against their BIOS) and Xbox
 * Live (Insignia) account, saved in data\Identity and data\DiskConfig.bin (identity.c; it was Insignia Setup.exe). */
#ifndef H2_IDENTITY_H
#define H2_IDENTITY_H

#include <windows.h>

/* The install folder, as Insignia Setup found it (H2_ROOT, else this program's folder, above build-ninja\). */
void id_find_root(char *root, size_t n);
/* config.exe --eeprom ... (the old Insignia Setup command line): 1 when given; id_cli runs it and gives the exit code. */
int  id_cli_wanted(void);
int  id_cli(void);

/* Reads what is saved. owner: config.exe's window; the hard-drive key's masked edit box is made as its child, with
 * control id key_id (hidden: config.exe places and shows it on the tab, and calls id_key_changed on EN_CHANGE). */
void id_init(HWND owner, const char *root, int key_id);
HWND id_key_edit(void);
void id_key_changed(void);
int  id_key_shown(void);

/* The steps: 1 EEPROM, 2 BIOS + MCPX ROM, 3 hard-drive key, 4 account (a drive, or recovered from Insignia). */
void id_browse_eeprom(void);
void id_choose_bios(void);
void id_key_from_file(void);
void id_toggle_show_key(void);
void id_browse_drive(void);
void id_recover(void);
void id_save(void);
/* Save and Recover are locked until steps 1-3 are verified. */
int  id_verified(void);

enum { ID_T_EEPROM, ID_T_EEPROM_STATUS, ID_T_BIOS_STATUS, ID_T_KEY_STATUS, ID_T_DRIVE, ID_T_DRIVE_STATUS, ID_T_STATUS };
const char *id_text(int which);

#endif
