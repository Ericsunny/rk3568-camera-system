#pragma once
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* Borrow a regular file without consuming its offset. The verifier reads
 * a fixed-size manifest on stdin and reopens the pinned file via its own
 * fd 3. No command shell, filename parsing or caller-supplied options. */
static inline int file_sha256_matches(int fd, const char *expected)
{
    if (fd<0 || !expected || strlen(expected)!=64 ||
        strspn(expected,"0123456789abcdef")!=64) return 0;
    int input=fcntl(fd,F_DUPFD_CLOEXEC,4);
    if (input<0) return 0;
    int p[2];
    if (pipe2(p,O_CLOEXEC)) { close(input); return 0; }
    static const char name[]="  /proc/self/fd/3\n";
    char line[64+sizeof(name)-1];
    memcpy(line,expected,64);
    memcpy(line+64,name,sizeof(name)-1);
    /* This write is below PIPE_BUF and the read end is still local. */
    int ready=write(p[1],line,sizeof line)==(ssize_t)sizeof line;
    close(p[1]);
    pid_t child;
    posix_spawn_file_actions_t actions;
    int rc=ready ? posix_spawn_file_actions_init(&actions) : EIO;
    if (!rc) {
        char cmd[]="sha256sum", check[]="--check", quiet[]="--status";
        char *args[]={cmd,check,quiet,NULL};
        rc=posix_spawn_file_actions_adddup2(&actions,p[0],STDIN_FILENO);
        if (!rc) rc=posix_spawn_file_actions_adddup2(&actions,input,3);
        if (!rc) rc=posix_spawn(&child,"/usr/bin/sha256sum",&actions,NULL,args,environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    close(p[0]);
    close(input);
    if (rc) return 0;
    int status;
    pid_t got;
    do { got=waitpid(child,&status,0); } while (got<0 && errno==EINTR);
    return got==child && WIFEXITED(status) && WEXITSTATUS(status)==0;
}
