/* Receiver App 0.16: the app's side of the install helper (src/playgo_fill.c, ph_*), for
 * tests/test_install_helper.py. Arguments: report folder, helper port, loader port, helper ELF path
 * [, a folder for the link test (0.19)]. */
#define PLAYGO_TEST 1
#define PLAYGO_HARNESS 1
#include "../src/playgo_fill.c"

int main(int argc, char **argv) {
    if (argc < 5) return 2;
    snprintf(pg_root, sizeof(pg_root), "%s", argv[1]);
    ph_port = atoi(argv[2]);
    ph_loader_port = atoi(argv[3]);
    snprintf(ph_elf, sizeof(ph_elf), "%s", argv[4]);
    int rc = -1;
    int error = playgo_helper_install("/user/data/prospero-sender/install/game.pkg", "game", &rc);
    printf("install %d %d\n", error, rc);
    printf("pause %d\n", ph_pause(38));
    printf("resume %d\n", ph_resume(38));
    char reply[300];
    printf("hello %d %s\n", ph_hello(reply, sizeof(reply)), reply);
    if (argc > 5) {                                   /* 0.19: links made and read by the helper */
        char link[600], target[600];
        snprintf(link, sizeof(link), "%s/the-link", argv[5]);
        printf("symlink %d\n", playgo_helper_symlink("/mnt/ext1/prospero-sender/install/game.pkg", link));
        long n = playgo_helper_readlink(link, target, sizeof(target) - 1);
        if (n >= 0) target[n] = '\0';
        printf("readlink %ld %s\n", n, n >= 0 ? target : "");
        n = playgo_helper_readlink("/etc/passwd", target, sizeof(target) - 1);
        printf("readlink_outside %ld\n", n);
        printf("symlink_outside %d\n", playgo_helper_symlink("x", "/etc/not-here"));
    }
    return 0;
}
