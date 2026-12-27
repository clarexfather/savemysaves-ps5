#ifndef SAVEMYSAVE_UPDATER_H
#define SAVEMYSAVE_UPDATER_H

#include "saves.h"

#include <stdbool.h>
#include <stddef.h>

#define SMS_UPDATE_REPO_OWNER "clarexfather"
#define SMS_UPDATE_REPO_NAME  "savemysaves-ps5"
#define SMS_ELF_INSTALL_DIR   "/data/pldmgr/payloads/local/save-my-saves"
#define SMS_ELF_INSTALL_PATH  "/data/pldmgr/payloads/local/save-my-saves/Save-My-Saves.elf"

typedef struct {
    bool available;
    char latest_version[32];
    char download_url[512];
    char sha256[65];
} UpdateInfo;

bool updater_check(UpdateInfo *out, char *err_buf, size_t err_sz);
bool updater_apply(const UpdateInfo *info, bool *out_restarted,
                   ProgressCb cb, void *ud,
                   char *err_buf, size_t err_sz);

#endif
