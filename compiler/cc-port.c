#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/mount.h>

/* The embedded frontend has a private virtual filesystem and invokes no subprocesses. */
pid_t brps64_compiler_fork(void) { errno = ENOSYS; return -1; }
pid_t brps64_compiler_setsid(void) { errno = ENOSYS; return -1; }
pid_t brps64_compiler_wait4(pid_t p, int *st, int opts, struct rusage *ru) {
    (void)p; (void)st; (void)opts; (void)ru; errno = ECHILD; return -1;
}
int brps64_compiler_statfs(const char *p, struct statfs *s) {
    (void)p; (void)s; errno = ENOTSUP; return -1;
}
int brps64_compiler_isatty(int fd) { (void)fd; errno = ENOTTY; return 0; }
char *brps64_compiler_getcwd(char *buffer, size_t len) {
    const char dir[] = "/br";
    if (!buffer) {
        if (len && len < sizeof dir) { errno = ERANGE; return NULL; }
        buffer = malloc(len ? len : sizeof dir);
        if (!buffer) return NULL;
    } else if (len < sizeof dir) { errno = ERANGE; return NULL; }
    memcpy(buffer, dir, sizeof dir);
    return buffer;
}

/* The target libc++ asks for _PC_PATH_MAX before allocating its getcwd buffer. */
__attribute__((visibility("hidden")))
long __wrap_pathconf(const char *path, int name) {
    struct stat info;
    if (stat(path, &info) < 0) return -1;
    if (name == _PC_PATH_MAX) return PATH_MAX;
    if (name == _PC_NAME_MAX) return NAME_MAX;
    errno = EINVAL;
    return -1;
}
