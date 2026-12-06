#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "state_manager.h"

static void path(char *out, const char *base, const char *name)
{
    size_t n = strlen(base), tail = strlen(name);
    assert(n + tail + 2 < 4096);
    memcpy(out, base, n); out[n] = '/'; memcpy(out + n + 1, name, tail + 1);
}

static void test_replaced_parent(void)
{
    char runtime[] = "/tmp/arg-parent-binding-XXXXXX"; assert(mkdtemp(runtime));
    char arg[4096], launch[4096], profile[4096], saved[4096], moved_profile[4096];
    char original[4096], moved_original[4096], replacement[4096];
    path(arg, runtime, "arg");
    path(launch, arg, "launch-00000000000000150000000000000002");
    path(profile, launch, "profile"); path(original, profile, "preserve");
    path(saved, arg, "moved-launch"); path(moved_profile, saved, "profile");
    path(moved_original, moved_profile, "preserve"); path(replacement, profile, "replacement");
    assert(mkdir(arg, 0700) == 0 && mkdir(launch, 0700) == 0 && mkdir(profile, 0700) == 0);
    int fd = open(original, O_CREAT | O_EXCL | O_WRONLY, 0600); assert(fd >= 0); close(fd);
    ArgStateProfile *p;
    assert(arg_state_profile_pin((ArgInstanceId){{21, 2}}, profile, &p) == ARG_OK);
    assert(rename(launch, saved) == 0 && mkdir(launch, 0700) == 0 && mkdir(profile, 0700) == 0);
    fd = open(replacement, O_CREAT | O_EXCL | O_WRONLY, 0600); assert(fd >= 0); close(fd);
    assert(arg_state_profile_unused(p) == ARG_FAILED && errno == ESTALE);
    assert(arg_state_profile_cleanup(p) == ARG_FAILED && errno == ESTALE);
    assert(access(moved_original, F_OK) == 0 && access(replacement, F_OK) == 0);
    assert(unlink(replacement) == 0 && rmdir(profile) == 0 && rmdir(launch) == 0);
    assert(rename(saved, launch) == 0);
    assert(arg_state_profile_cleanup(p) == ARG_OK); /* Retry only after binding is restored. */
    arg_state_profile_release(p);
    assert(rmdir(launch) == 0 && rmdir(arg) == 0 && rmdir(runtime) == 0);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--hold-profile")) {
        for (;;) pause();
    }
    assert(geteuid() != 0);
    ArgInstanceId id = {{21, 1}};
    char runtime[] = "/tmp/arg-profile-cleanup-XXXXXX"; assert(mkdtemp(runtime));
    char arg[4096], launch[4096], profile[4096], file[4096], nested[4096], link[4096];
    path(arg, runtime, "arg");
    path(launch, arg, "launch-00000000000000150000000000000001");
    path(profile, launch, "profile");
    assert(mkdir(arg, 0700) == 0 && mkdir(launch, 0700) == 0 && mkdir(profile, 0700) == 0);
    path(nested, profile, "cache"); assert(mkdir(nested, 0700) == 0);
    path(file, runtime, "user-document");
    int fd = open(file, O_CREAT | O_EXCL | O_WRONLY, 0600); assert(fd >= 0 && close(fd) == 0);
    path(link, nested, "external"); assert(symlink(file, link) == 0);
    ArgStateProfile *p = NULL;
    assert(arg_state_profile_pin((ArgInstanceId){{21, 2}}, profile, &p) == ARG_INVALID && !p);
    assert(arg_state_profile_pin(id, runtime, &p) == ARG_INVALID && !p);
    assert(arg_state_profile_pin(id, profile, &p) == ARG_OK && p);

    int gate[2]; assert(pipe2(gate, O_CLOEXEC) == 0);
    pid_t child = fork(); assert(child >= 0);
    if (!child) {
        close(gate[0]);
        execl("/proc/self/exe", "test_state_manager", "--hold-profile", profile, (char *)NULL);
        _exit(127);
    }
    close(gate[1]); char byte;
    assert(read(gate[0], &byte, 1) == 0); close(gate[0]); /* Exec closed the gate. */
    assert(arg_state_profile_cleanup(p) == ARG_BUSY);
    assert(access(link, F_OK) == 0 && access(file, F_OK) == 0);
    assert(kill(child, SIGTERM) == 0);
    int status; assert(waitpid(child, &status, 0) == child);
    assert(arg_state_profile_cleanup(p) == ARG_OK && arg_state_profile_cleanup(p) == ARG_OK);
    assert(access(profile, F_OK) < 0 && access(file, F_OK) == 0);
    arg_state_profile_release(p);

    /* A replaced path must not authorize deletion through a pinned old FD. */
    assert(mkdir(profile, 0700) == 0);
    assert(arg_state_profile_pin(id, profile, &p) == ARG_OK);
    char saved[4096]; path(saved, launch, "saved");
    assert(rename(profile, saved) == 0 && mkdir(profile, 0700) == 0);
    assert(arg_state_profile_cleanup(p) == ARG_FAILED);
    assert(access(profile, F_OK) == 0 && access(saved, F_OK) == 0);
    arg_state_profile_release(p);
    assert(rmdir(profile) == 0 && rmdir(saved) == 0 && rmdir(launch) == 0 && rmdir(arg) == 0);
    assert(unlink(file) == 0 && rmdir(runtime) == 0);
    test_replaced_parent();
    puts("Private profile cleanup, live-use and replacement protection tests passed");
    return 0;
}
