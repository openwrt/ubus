#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "libubus.h"
#include "test-ubusd.h"

#if defined(__linux__) && !defined(SO_PEERPIDFD)
#define SO_PEERPIDFD	77
#endif

struct call {
	pid_t caller;
	int n_fds;
	bool cloexec;
};

static struct call last_call;
static struct rlimit saved_nofile;

/* Return the pid a pidfd refers to, or 0 */
static pid_t pidfd_pid(int pidfd)
{
	char path[64], line[128];
	pid_t pid = 0;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", pidfd);
	f = fopen(path, "r");
	if (!f)
		return 0;

	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "Pid: %d", &pid) == 1)
			break;
	fclose(f);

	return pid;
}

static int who_handler(struct ubus_context *ctx, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	/* Undo serve_call()'s fd limit, the checks need fds */
	setrlimit(RLIMIT_NOFILE, &saved_nofile);

	last_call.caller = req->caller_pidfd >= 0 ? pidfd_pid(req->caller_pidfd) : 0;
	last_call.n_fds = (req->req_fd >= 0) + (req->caller_pidfd >= 0);
	last_call.cloexec = (req->caller_pidfd < 0 ||
			     (fcntl(req->caller_pidfd, F_GETFD) & FD_CLOEXEC)) &&
			    (req->req_fd < 0 || (fcntl(req->req_fd, F_GETFD) & FD_CLOEXEC));

	return 0;
}

static const struct ubus_method test_methods[] = {
	UBUS_METHOD_NOARG("who", who_handler),
};

static struct ubus_object_type test_type =
	UBUS_OBJECT_TYPE("test_caller_pidfd", test_methods);

static struct ubus_object pidfd_obj = {
	.name = "test.pidfd",
	.type = &test_type,
	.methods = test_methods,
	.n_methods = ARRAY_SIZE(test_methods),
	.flags = UBUS_OBJECT_CALLER_PIDFD,
};

static struct ubus_object plain_obj = {
	.name = "test.plain",
	.type = &test_type,
	.methods = test_methods,
	.n_methods = ARRAY_SIZE(test_methods),
};

/* Call the method from another process, optionally passing it an fd */
static pid_t call_from_child(const char *path, bool pass_fd)
{
	struct ubus_context *ctx;
	uint32_t id;
	pid_t pid;
	int ret;

	pid = fork();
	if (pid)
		return pid;

	ctx = ubus_connect(sock_path);
	if (!ctx || ubus_lookup_id(ctx, path, &id))
		_exit(1);

	ret = ubus_invoke_fd(ctx, id, "who", NULL, NULL, NULL, 2000,
			     pass_fd ? dup(STDERR_FILENO) : -1);
	_exit(ret ? 1 : 0);
}

/* Handle the server's messages until the calling child exits, with one free fd if asked */
static void serve_call(struct ubus_context *ctx, pid_t child, bool one_free_fd)
{
	struct pollfd pfd = { .fd = ctx->sock.fd, .events = POLLIN };
	struct rlimit rl;
	int status;

	memset(&last_call, 0, sizeof(last_call));
	last_call.n_fds = -1;

	getrlimit(RLIMIT_NOFILE, &saved_nofile);
	if (one_free_fd) {
		int free_fd = dup(STDERR_FILENO);

		close(free_fd);
		rl = saved_nofile;
		rl.rlim_cur = free_fd + 1;
		setrlimit(RLIMIT_NOFILE, &rl);
	}

	while (waitpid(child, &status, WNOHANG) == 0)
		if (poll(&pfd, 1, 100) > 0)
			ubus_handle_event(ctx);

	setrlimit(RLIMIT_NOFILE, &saved_nofile);
	CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
}

/* Return whether the kernel hands out a socket peer's pidfd */
static bool have_peer_pidfd(void)
{
	socklen_t len = sizeof(int);
	int sv[2], pidfd = -1;
	bool ret;

	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv))
		return false;

	ret = !getsockopt(sv[0], SOL_SOCKET, SO_PEERPIDFD, &pidfd, &len);
	if (pidfd >= 0)
		close(pidfd);
	close(sv[0]);
	close(sv[1]);

	return ret;
}

static void check_calls(struct ubus_context *ctx)
{
	pid_t child;

	/* the object that asked gets the caller's pidfd */
	child = call_from_child("test.pidfd", false);
	serve_call(ctx, child, false);
	CHECK(last_call.caller == child);
	CHECK(last_call.n_fds == 1);
	CHECK(last_call.cloexec);

	/* and still tells it from an fd the caller passes */
	child = call_from_child("test.pidfd", true);
	serve_call(ctx, child, false);
	CHECK(last_call.caller == child);
	CHECK(last_call.n_fds == 2);
	CHECK(last_call.cloexec);

	/* without room for both, the caller's fd is lost, not taken for the pidfd */
	child = call_from_child("test.pidfd", true);
	serve_call(ctx, child, true);
	CHECK(last_call.caller == child);
	CHECK(last_call.n_fds == 1);

	/* the object that did not ask gets none */
	child = call_from_child("test.plain", true);
	serve_call(ctx, child, false);
	CHECK(!last_call.caller);
	CHECK(last_call.n_fds == 1);
}

int main(int argc, char **argv)
{
	struct ubus_context *ctx;
	int ret;

	if (!have_peer_pidfd()) {
		fprintf(stderr, "no SO_PEERPIDFD, skipped\n");
		return TEST_SKIPPED;
	}

	ret = test_ubusd_init(argc, argv);
	if (ret)
		return ret;

	ubusd_start();
	ctx = ubus_connect(sock_path);
	CHECK(ctx);
	if (!ctx)
		return 1;

	CHECK(!ubus_add_object(ctx, &pidfd_obj));
	CHECK(!ubus_add_object(ctx, &plain_obj));
	check_calls(ctx);

	/* a reconnect adds the objects again with their flags */
	ubusd_kill();
	ubusd_start();
	CHECK(!ubus_reconnect(ctx, sock_path));
	check_calls(ctx);

	ubus_free(ctx);
	ubusd_kill();

	return test_ubusd_done();
}
