#pragma once

// POSIX process spawn for MCP stdio. Implemented in C because Apple's spawn.h
// uses a C99 array qualifier that Clang rejects in C++.

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

// Child stdin reads a pipe; *to_child_fd is the parent's write end.
// Child stdout writes a pipe; *from_child_fd is the parent's read end.
// Child stderr is /dev/null. Returns 0, or a positive errno. On failure no child is left running.
int rvbbit_spawn_pipes(const char *path, char *const argv[], char *const envp[], pid_t *pid, int *to_child_fd,
                       int *from_child_fd);

#ifdef __cplusplus
}
#endif
