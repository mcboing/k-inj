/* Host test: file switches -> what kl_kit_source() mounts. */
#include <dirent.h>
#include <stdio.h>
#include <sys/stat.h>
#include "kl.h"
void kl_web_start(void) {}
static void show(const char *tid) {
    char src[4096];
    kl_kit_source(tid, src, sizeof(src));
    printf("mount from %s:", src);
    DIR *d = opendir(src); struct dirent *e;
    while (d && (e = readdir(d))) if (e->d_name[0] != '.') {
        char p[4200]; struct stat st; snprintf(p, sizeof(p), "%s/%s", src, e->d_name); stat(p, &st);
        printf(" %s(links=%lu)", e->d_name, (unsigned long)st.st_nlink);
    }
    if (d) closedir(d);
    printf("   managed=%d\n", kl_managed(tid));
}
int main(void) {
    const char *t = "PPSA03831";
    show(t);
    printf("off Ampr: %d\n", kl_set_file(t, "libSceAmpr.sprx", false)); show(t);
    printf("off PlayGo: %d\n", kl_set_file(t, "libScePlayGo.sprx", false)); show(t);
    printf("bad name: %d  traversal: %d\n", kl_set_file(t, "nope.sprx", false), kl_set_file(t, "../../x", false));
    printf("off Agc: %d\n", kl_set_file(t, "libSceAgc.sprx", false)); show(t);
    printf("all on again\n"); kl_set_file(t, "libSceAmpr.sprx", true); kl_set_file(t, "libScePlayGo.sprx", true); kl_set_file(t, "libSceAgc.sprx", true); show(t);
    struct stat st; printf("active dir after all on: %s\n", stat(KL_ACTIVE "/PPSA03831", &st) == 0 ? "still there" : "removed");
    return 0;
}
