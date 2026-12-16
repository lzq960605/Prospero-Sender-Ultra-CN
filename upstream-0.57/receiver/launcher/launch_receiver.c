/*
 * launch_receiver.c — Tiny PS5 ELF payload that launches the Prospero Receiver App.
 *
 * Sent via elfldr (port 9021) when the sender's "Auto-launch app" is enabled and
 * the receiver doesn't answer. Resolves sceSystemServiceLoadExec from libSceSystemService.sprx
 * and starts /data/homebrew/PPSA99999 (the receiver app's title ID).
 *
 * Compile:
 *   $PS5_PAYLOAD_SDK/bin/prospero-clang -O2 -Wall -o launch-receiver-0.39.elf launch_receiver.c
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>

/* PS5 syscall: sceKernelLoadStartModule(path, argc, argv, flags, opt, result) */
typedef int (*load_fn)(const char *, size_t, const void *, unsigned int, const void *, int *);

/* sceSystemServiceLoadExec(titleId, argv) — launches an installed app by title ID.
   argv can be NULL for a plain launch. */
typedef int (*loadexec_fn)(const char *, const char **);

/* sceKernelDlsym(handle, symbol, &addr) */
typedef int (*dlsym_fn)(int, const char *, void **);

/* Notification: sceKernelSendNotificationRequest(0, &buf, sizeof(buf), 0) */
typedef int (*notify_fn)(int, const void *, size_t, int);

static void ps5_notify(const char *msg)
{
    notify_fn fn = (notify_fn)dlsym(RTLD_DEFAULT, "sceKernelSendNotificationRequest");
    if (!fn) return;
    char buf[0xc30];
    memset(buf, 0, sizeof(buf));
    /* type = 0 (simple text notification) */
    *(int *)buf = 0;
    strncpy(buf + 0x2c, msg, 0x3ff);
    fn(0, buf, sizeof(buf), 0);
}

int main()
{
    /* 1. Try to resolve sceSystemServiceLoadExec from the already-loaded system service module */
    loadexec_fn loadExec = NULL;

    /* Method A: sceKernelDlsym(0x2001, ...) — works from elfldr payloads */
    dlsym_fn kDlsym = (dlsym_fn)dlsym(RTLD_DEFAULT, "sceKernelDlsym");
    if (kDlsym) {
        kDlsym(0x2001, "sceSystemServiceLoadExec", (void **)&loadExec);
    }

    /* Method B: dlsym on RTLD_DEFAULT */
    if (!loadExec) {
        loadExec = (loadexec_fn)dlsym(RTLD_DEFAULT, "sceSystemServiceLoadExec");
    }

    /* Method C: load libSceSystemService.sprx explicitly */
    if (!loadExec) {
        load_fn loadModule = (load_fn)dlsym(RTLD_DEFAULT, "sceKernelLoadStartModule");
        if (loadModule) {
            int result = 0;
            int handle = loadModule("/system/common/lib/libSceSystemService.sprx", 0, NULL, 0, NULL, &result);
            if (handle >= 0) {
                void *lib = dlopen("libSceSystemService.sprx", RTLD_LAZY | RTLD_NOLOAD);
                if (lib) {
                    loadExec = (loadexec_fn)dlsym(lib, "sceSystemServiceLoadExec");
                    dlclose(lib);
                }
                /* Also try sceKernelDlsym with the module handle */
                if (!loadExec && kDlsym) {
                    kDlsym(handle, "sceSystemServiceLoadExec", (void **)&loadExec);
                }
            }
        }
    }

    if (!loadExec) {
        ps5_notify("Launcher: could not find sceSystemServiceLoadExec");
        return 1;
    }

    /* 2. Launch PPSA99999 (the receiver app) */
    int err = loadExec("PPSA99999", NULL);

    if (err == 0) {
        ps5_notify("Launching Prospero Receiver App...");
    } else {
        char msg[256];
        snprintf(msg, sizeof(msg), "Launcher: sceSystemServiceLoadExec returned 0x%08x", (unsigned)err);
        ps5_notify(msg);
    }

    return err;
}
