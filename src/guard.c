/* k-inj: start-up guard. k-inj refuses to start beside anything else that mounts game libraries:
 * another copy of itself (full or lite), Kraken Mount, ShadowMount(Plus) or BackPork.
 * Two checks, since a payload's process name is whatever its loader was given (elfldr sets it from
 * argv[0]): process names, matched loosely, and the mount table, where another tool's library
 * mount on a game sandbox's common/lib shows whatever it was called.
 * GPL-3.0-or-later, see LICENSE. */
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "kl.h"

typedef struct {
    const char *needle;   /* lower case, matched anywhere in the process name */
    const char *tool;     /* how the notification names it */
} other_t;

static const other_t OTHERS[] = {
    {"k-inj", NULL},   /* another copy or the other variant: named from the process below */
    {"kraken", "Kraken Mount"},
    {"shadowmount", "ShadowMount"},
    {"backpork", "BackPork"},
};

static bool other_tool(pid_t pid, const char *td, char *why, size_t len) {
    char low[64];
    size_t n = 0;
    for (; td[n] && n < sizeof(low) - 1; n++) {
        low[n] = (char)tolower((unsigned char)td[n]);
    }
    low[n] = '\0';
    for (size_t i = 0; i < sizeof(OTHERS) / sizeof(OTHERS[0]); i++) {
        if (!strstr(low, OTHERS[i].needle)) {
            continue;
        }
        if (OTHERS[i].tool) {
            snprintf(why, len, "%s is running (%s, pid %d); stop it first", OTHERS[i].tool, td, pid);
        } else if (strstr(low, "lite") && !strstr(KL_PROC_NAME, "lite")) {
            snprintf(why, len, "k-inj lite is running (pid %d); stop it in the Payload Manager first", pid);
        } else if (!strstr(low, "lite") && strstr(KL_PROC_NAME, "lite")) {
            snprintf(why, len, "k-inj is running (pid %d); stop it in the Payload Manager first", pid);
        } else {
            snprintf(why, len, "%s is already running (pid %d)", KL_NAME, pid);
        }
        return true;
    }
    return false;
}

/* on = <SANDBOX_ROOT>/<name>/.../common/lib: name (the sandbox) and whether it gives a title ID. */
static bool sandbox_lib(const char *on, char name[NAME_MAX + 1], char tid[TID_LEN + 1], bool *has_tid) {
    size_t root = strlen(SANDBOX_ROOT), l = strlen(on);
    if (strncmp(on, SANDBOX_ROOT "/", root + 1) != 0 || l < 11 || strcmp(on + l - 11, "/common/lib") != 0) {
        return false;
    }
    const char *s = on + root + 1, *e = strchr(s, '/');
    size_t nl = e ? (size_t)(e - s) : strlen(s);
    snprintf(name, NAME_MAX + 1, "%.*s", (int)(nl < NAME_MAX ? nl : NAME_MAX), s);
    *has_tid = kl_sandbox_tid(name, tid);
    return true;
}

/* A mount on a game sandbox's common/lib that is neither one of our kits nor the console's own.
 * The console mounts its system libraries there for its own apps (NPXS40087_000, the home screen:
 * nullfs from /system/common/lib, seen on 13.20); other tools mount from their own folders. */
static bool foreign_lib_mount(char *why, size_t len) {
    kl_mount_t *all = NULL;
    int n = kl_all_mounts(&all);
    if (n < 0) {
        kl_log(NULL, "guard: mount table unreadable errno=%d; process check only", errno);
        return false;
    }
    bool found = false;
    for (int i = 0; i < n && !found; i++) {
        char name[NAME_MAX + 1], tid[TID_LEN + 1];
        bool has_tid;
        if (!sandbox_lib(all[i].on, name, tid, &has_tid)) {
            continue;
        }
        if (has_tid && kl_is_kit_overlay(&all[i], tid)) {
            continue;   /* ours, left by an earlier k-inj: adopted later */
        }
        if (!strncmp(all[i].from, "/system", 7) || !strncmp(name, "NPXS", 4)) {
            continue;   /* the console's own: its libraries, or one of its apps */
        }
        kl_log(NULL, "guard: %s mount on %s from %s is not a k-inj kit", all[i].fstype, all[i].on, all[i].from);
        snprintf(why, len, "another tool's libraries are mounted on %s. Close the game or reboot, then start "
                 KL_NAME " again", has_tid ? tid : name);
        found = true;
    }
    free(all);
    return found;
}

bool kl_guard(char *why, size_t len) {
    pid_t pid = kl_find_pid_matching(other_tool, getpid(), why, len);
    if (pid > 0) {
        return true;
    }
    return foreign_lib_mount(why, len);
}

/* Our kits mounted right now, from the mount table: count, and their title IDs in list. */
int kl_mounted_kits(char *list, size_t len) {
    if (len) {
        list[0] = '\0';
    }
    kl_mount_t *all = NULL;
    int n = kl_all_mounts(&all);
    if (n < 0) {
        return -1;
    }
    int count = 0;
    for (int i = 0; i < n; i++) {
        char name[NAME_MAX + 1], tid[TID_LEN + 1];
        bool has_tid;
        if (sandbox_lib(all[i].on, name, tid, &has_tid) && has_tid && kl_is_kit_overlay(&all[i], tid)) {
            size_t used = strlen(list);
            if (!strstr(list, tid)) {
                snprintf(list + used, len - used, "%s%s", used ? ", " : "", tid);
                count++;
            }
        }
    }
    free(all);
    return count;
}

/* Stopping with a game running: takes our drive views (/mnt/usbN, /mnt/extN) out of the game
 * sandboxes. If the game is then closed while no k-inj runs, the console's teardown can't take our
 * overlay off cleanly, gives up on common/lib and then walks the sandbox removing empty folders, down
 * through any drive still mounted there (seen on 13.20: rmdir on every folder of the USB drive and
 * of /mnt/ext1). The game keeps its kit and /data. Returns how many were taken out. */
int kl_release_drives(char *list, size_t len) {
    if (len) {
        list[0] = '\0';
    }
    kl_mount_t *all = NULL;
    int n = kl_all_mounts(&all);
    if (n < 0) {
        return -1;
    }
    int done = 0;
    size_t root = strlen(SANDBOX_ROOT);
    for (int i = 0; i < n; i++) {
        const kl_mount_t *m = &all[i];
        if (strcmp(m->fstype, "nullfs") || strncmp(m->on, SANDBOX_ROOT "/", root + 1)) {
            continue;
        }
        bool usb = !strncmp(m->from, "/mnt/usb", 8) && m->from[8] >= '0' && m->from[8] <= '7' && !m->from[9];
        bool ext = !strncmp(m->from, "/mnt/ext", 8) && (m->from[8] == '0' || m->from[8] == '1') && !m->from[9];
        const char *s = m->on + root + 1, *e = strchr(s, '/');
        char name[NAME_MAX + 1], tid[TID_LEN + 1];
        if (!(usb || ext) || !e || strcmp(e, m->from) != 0) {
            continue;   /* ours only: <sandbox>/mnt/usbN from /mnt/usbN */
        }
        snprintf(name, sizeof(name), "%.*s", (int)(e - s), s);
        if (!kl_sandbox_tid(name, tid) || !kl_kit_exists(tid)) {
            continue;
        }
        if (kl_unmount_fsid(&m->fsid, 0) == 0) {
            kl_log(tid, "stop: drive view %s taken out of %s", m->from, name);
            size_t u = strlen(list);
            snprintf(list + u, len - u, "%s%s", u ? ", " : "", m->from);
            done++;
        } else {
            kl_log(tid, "stop: drive view %s in %s stays (errno=%d %s)", m->from, name, errno, strerror(errno));
        }
    }
    free(all);
    return done;
}
