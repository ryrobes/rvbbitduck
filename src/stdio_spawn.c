#include "stdio_spawn.h"

#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <unistd.h>

int rvbbit_spawn_pipes(const char *path, char *const argv[], char *const envp[], pid_t *pid, int *to_child_fd,
                       int *from_child_fd) {
	int to_child[2] = {-1, -1};
	int from_child[2] = {-1, -1};
	posix_spawn_file_actions_t actions;
	int actions_ready = 0;
	int rc = 0;

	if (pipe(to_child) != 0 || pipe(from_child) != 0) {
		rc = errno != 0 ? errno : EIO;
		goto fail;
	}
	rc = posix_spawn_file_actions_init(&actions);
	if (rc != 0) {
		goto fail;
	}
	actions_ready = 1;
	rc = posix_spawn_file_actions_adddup2(&actions, to_child[0], STDIN_FILENO);
	if (rc != 0) {
		goto fail;
	}
	rc = posix_spawn_file_actions_adddup2(&actions, from_child[1], STDOUT_FILENO);
	if (rc != 0) {
		goto fail;
	}
	rc = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
	if (rc != 0) {
		goto fail;
	}
	rc = posix_spawn_file_actions_addclose(&actions, to_child[1]);
	if (rc != 0) {
		goto fail;
	}
	rc = posix_spawn_file_actions_addclose(&actions, from_child[0]);
	if (rc != 0) {
		goto fail;
	}
	rc = posix_spawn(pid, path, &actions, 0, argv, envp);
	if (rc != 0) {
		goto fail;
	}
	posix_spawn_file_actions_destroy(&actions);
	close(to_child[0]);
	close(from_child[1]);
	*to_child_fd = to_child[1];
	*from_child_fd = from_child[0];
	return 0;

fail:
	if (actions_ready) {
		posix_spawn_file_actions_destroy(&actions);
	}
	if (to_child[0] >= 0) {
		close(to_child[0]);
	}
	if (to_child[1] >= 0) {
		close(to_child[1]);
	}
	if (from_child[0] >= 0) {
		close(from_child[0]);
	}
	if (from_child[1] >= 0) {
		close(from_child[1]);
	}
	return rc != 0 ? rc : EIO;
}
