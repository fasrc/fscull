#define _GNU_SOURCE
#define _XOPEN_SOURCE 700

#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int test_openat(int dirfd, const char *path, int flags);
static int test_fstat(int fd, struct stat *st);
static int test_mkdirat(int dirfd, const char *path, mode_t mode);
#if defined(__linux__) && defined(SYS_renameat2)
static long test_renameat2(long number, int srcfd, const char *src,
                         int dstfd, const char *dst, unsigned int flags);
#define syscall test_renameat2
#endif
static int test_linkat(int srcfd, const char *src, int dstfd, const char *dst, int flags);
static int test_unlinkat(int dirfd, const char *path, int flags);
static int test_close(int fd);
static void test_perror(const char *path);

#define openat test_openat
#define fstat test_fstat
#define mkdirat test_mkdirat
#define linkat test_linkat
#define unlinkat test_unlinkat
#define close test_close
#define perror test_perror
#define main fscull_program_main
#include FSCULL_SOURCE
#undef main
#undef perror
#undef close
#undef unlinkat
#undef linkat
#undef syscall
#undef mkdirat
#undef fstat
#undef openat

enum operation {
	NONE, SOURCE_OPEN, TRASH_OPEN, SOURCE_STAT, TRASH_STAT,
	TRASH_MKDIR, MOVE_LINK, MOVE_UNLINK, MOVE_RENAME
};

static enum operation failure;
static int failure_errno;
static int noise_errno;
static int open_calls;
static int stat_calls;
static int fallback;

static int inject(enum operation op) {
	if (failure != op) {
		return 0;
	}
	errno = failure_errno;
	return 1;
}

static int test_openat(int dirfd, const char *path, int flags) {
	if (inject(++open_calls == 1 ? SOURCE_OPEN : TRASH_OPEN)) {
		return -1;
	}
	return openat(dirfd, path, flags);
}

static int test_fstat(int fd, struct stat *st) {
	if (inject(++stat_calls == 1 ? SOURCE_STAT : TRASH_STAT)) {
		return -1;
	}
	return fstat(fd, st);
}

static int test_mkdirat(int dirfd, const char *path, mode_t mode) {
	if (inject(TRASH_MKDIR)) {
		return -1;
	}
	return mkdirat(dirfd, path, mode);
}

#if defined(__linux__) && defined(SYS_renameat2)
static long test_renameat2(long number, int srcfd, const char *src,
                         int dstfd, const char *dst, unsigned int flags) {
	if (fallback) {
		errno = ENOSYS;
		return -1;
	}
	if (inject(MOVE_RENAME)) {
		return -1;
	}
	return syscall(number, srcfd, src, dstfd, dst, flags);
}
#endif

static int test_linkat(int srcfd, const char *src, int dstfd, const char *dst, int flags) {
	if (inject(MOVE_LINK)) {
		return -1;
	}
	return linkat(srcfd, src, dstfd, dst, flags);
}

static int test_unlinkat(int dirfd, const char *path, int flags) {
	if (inject(MOVE_UNLINK)) {
		return -1;
	}
	return unlinkat(dirfd, path, flags);
}

static int test_close(int fd) {
	int rc = close(fd);
	errno = noise_errno;
	return rc;
}

static void test_perror(const char *path) {
	perror(path);
	errno = noise_errno;
}

int fsmr(const char *dirpath, map_cb_t map_cb_arg, reduce_cb_t reduce_cb_arg) {
	(void)dirpath;
	(void)map_cb_arg;
	(void)reduce_cb_arg;
	abort();
}

static void run_map(const char *path) {
	struct stat st;
	assert(lstat(path, &st) == 0);
	st.st_mtime = t_now - retention_window - 1;
	open_calls = 0;
	stat_calls = 0;
	assert(map(path, &st, FTW_F, NULL) == DFTW_CONTINUE);
}

static void create_file(const char *path) {
	FILE *fp = fopen(path, "w");
	assert(fp != NULL);
	assert(fputs("source\n", fp) >= 0);
	assert(fclose(fp) == 0);
}

static void check_case(enum operation op, int error, int prior_failure) {
	char root[] = "estale-test-XXXXXX";
	char source[PATH_MAX], trash[PATH_MAX], path[PATH_MAX], moved[PATH_MAX];
	char next[PATH_MAX], next_moved[PATH_MAX];
	char output[8192];
	FILE *out = tmpfile();
	FILE *err = tmpfile();
	int stdout_fd, stderr_fd;
	size_t n;

	assert(out != NULL && err != NULL);
	assert(mkdtemp(root) != NULL);
	assert(snprintf(source, sizeof(source), "%s/data", root) > 0);
	assert(snprintf(trash, sizeof(trash), "%s/trash", root) > 0);
	assert(mkdir(source, 0700) == 0);
	assert(mkdir(trash, 0700) == 0);
	data_root = source;
	data_root_l = strlen(source);
	trash_root = trash;
	data_root_fd = open(source, O_RDONLY | O_DIRECTORY);
	trash_root_fd = open(trash, O_RDONLY | O_DIRECTORY);
	assert(data_root_fd >= 0 && trash_root_fd >= 0);
	assert(snprintf(path, sizeof(path), "%s/sub", source) > 0);
	assert(mkdir(path, 0700) == 0);
	assert(snprintf(path, sizeof(path), "%s/sub/affected", source) > 0);
	assert(snprintf(moved, sizeof(moved), "%s/sub/affected", trash) > 0);
	assert(snprintf(next, sizeof(next), "%s/sub/next", source) > 0);
	assert(snprintf(next_moved, sizeof(next_moved), "%s/sub/next", trash) > 0);
	create_file(path);
	create_file(next);

	assert(fflush(stdout) == 0);
	assert(fflush(stderr) == 0);
	stdout_fd = dup(STDOUT_FILENO);
	stderr_fd = dup(STDERR_FILENO);
	assert(stdout_fd >= 0 && stderr_fd >= 0);
	assert(dup2(fileno(out), STDOUT_FILENO) >= 0);
	assert(dup2(fileno(err), STDERR_FILENO) >= 0);

	t_now = 100;
	retention_window = 1;
	verbosity = 1;
	exit_status = EXIT_SUCCESS;
	fallback = op != MOVE_RENAME;
	if (prior_failure) {
		failure = op;
		failure_errno = EACCES;
		noise_errno = ESTALE;
		run_map(path);
		assert(exit_status == EXIT_FAILURE);
	}
	failure = op;
	failure_errno = error;
	noise_errno = error == ESTALE ? EBADF : ESTALE;
	run_map(path);
	assert(exit_status == (prior_failure || error != ESTALE ? EXIT_FAILURE : EXIT_SUCCESS));
	assert(access(path, F_OK) == 0);
	assert((access(moved, F_OK) == 0) == (op == MOVE_UNLINK));

	assert(fflush(stdout) == 0);
	rewind(out);
	assert(fgetc(out) == EOF);
	assert(fflush(stderr) == 0);
	rewind(err);
	n = fread(output, 1, sizeof(output) - 1, err);
	output[n] = '\0';
	assert(n > 0 && !ferror(err));
	if (error == ESTALE) {
		assert(strstr(output, "*** WARNING ***") != NULL);
		assert(strstr(output, "nonfatal") != NULL);
		assert(strstr(output, path) != NULL);
	} else {
		assert(strstr(output, "*** WARNING ***") == NULL);
	}

	failure = NONE;
	run_map(next);
	assert(access(next, F_OK) != 0 && errno == ENOENT);
	assert(access(next_moved, F_OK) == 0);
	assert(exit_status == (prior_failure || error != ESTALE ? EXIT_FAILURE : EXIT_SUCCESS));
	assert(fflush(stdout) == 0);
	rewind(out);
	n = fread(output, 1, sizeof(output) - 1, out);
	output[n] = '\0';
	assert(strstr(output, "culled file: ") != NULL);
	assert(strstr(output, next) != NULL);
	assert(fflush(stderr) == 0);
	assert(dup2(stdout_fd, STDOUT_FILENO) >= 0);
	assert(dup2(stderr_fd, STDERR_FILENO) >= 0);
	assert(close(stdout_fd) == 0);
	assert(close(stderr_fd) == 0);
	assert(fclose(out) == 0);
	assert(fclose(err) == 0);

	assert(unlink(path) == 0);
	if (op == MOVE_UNLINK) {
		assert(unlink(moved) == 0);
	}
	assert(unlink(next_moved) == 0);
	assert(snprintf(path, sizeof(path), "%s/sub", source) > 0);
	assert(rmdir(path) == 0);
	assert(snprintf(path, sizeof(path), "%s/sub", trash) > 0);
	assert(rmdir(path) == 0);
	assert(close(data_root_fd) == 0);
	assert(close(trash_root_fd) == 0);
	assert(rmdir(source) == 0);
	assert(rmdir(trash) == 0);
	assert(rmdir(root) == 0);
}

int main(void) {
	enum operation op;
	for (op = SOURCE_OPEN; op <= MOVE_UNLINK; op++) {
		check_case(op, ESTALE, 0);
	}
	check_case(TRASH_OPEN, ENOENT, 0);
	check_case(TRASH_MKDIR, ENOSPC, 0);
	check_case(MOVE_LINK, ESTALE, 1);
#if defined(__linux__) && defined(SYS_renameat2)
	check_case(MOVE_RENAME, ESTALE, 0);
	check_case(MOVE_RENAME, EACCES, 0);
	check_case(MOVE_RENAME, EEXIST, 0);
	check_case(MOVE_RENAME, ESTALE, 1);
#endif
	puts("ESTALE cull tests passed");
	return 0;
}
