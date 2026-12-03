#define _GNU_SOURCE
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "libubus.h"
#include "test-ubusd.h"

struct call {
	pid_t caller;
	int n_fds;
};

static struct call last_call;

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
	last_call.caller = req->caller_pidfd >= 0 ? pidfd_pid(req->caller_pidfd) : 0;
	last_call.n_fds = (req->req_fd >= 0) + (req->caller_pidfd >= 0);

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

/* Handle the server's messages until the calling child exits */
static void serve_call(struct ubus_context *ctx, pid_t child)
{
	struct pollfd pfd = { .fd = ctx->sock.fd, .events = POLLIN };
	int status;

	memset(&last_call, 0, sizeof(last_call));
	last_call.n_fds = -1;

	while (waitpid(child, &status, WNOHANG) == 0)
		if (poll(&pfd, 1, 100) > 0)
			ubus_handle_event(ctx);

	CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
}

static void check_calls(struct ubus_context *ctx)
{
	pid_t child;

	/* the object that asked gets the caller's pidfd */
	child = call_from_child("test.pidfd", false);
	serve_call(ctx, child);
	CHECK(last_call.caller == child);
	CHECK(last_call.n_fds == 1);

	/* and still tells it from an fd the caller passes */
	child = call_from_child("test.pidfd", true);
	serve_call(ctx, child);
	CHECK(last_call.caller == child);
	CHECK(last_call.n_fds == 2);

	/* the object that did not ask gets none */
	child = call_from_child("test.plain", true);
	serve_call(ctx, child);
	CHECK(!last_call.caller);
	CHECK(last_call.n_fds == 1);
}

int main(int argc, char **argv)
{
	struct ubus_context *ctx;
	int ret;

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
