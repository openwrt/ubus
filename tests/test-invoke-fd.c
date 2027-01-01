#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include "libubus.h"
#include "test-ubusd.h"

#define N_PINGS		8
#define PING_LEN	100000
#define N_OTHERS	4

static int reply_count;

static void query_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	reply_count++;
}

/* The ACL object is internal to ubusd. An fd of -1 sends none. */
static bool acl_query(struct ubus_context *ctx, int fd)
{
	reply_count = 0;

	return !ubus_invoke_fd(ctx, UBUS_SYSTEM_OBJECT_ACL, "query", NULL,
			       query_cb, NULL, 1000, fd) &&
	       reply_count == 1;
}

static int null_open(void)
{
	int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);

	CHECK(fd >= 0);

	return fd;
}

/*
 * ubusd echoes the data of a ping. Nobody reads the echoes yet, so they fill
 * the socket, and ubusd queues every later reply to this client.
 */
static void replies_stall(struct ubus_context *ctx)
{
	static char pad[PING_LEN];
	struct ubus_msghdr hdr = { .type = UBUS_MSG_PING };
	struct blob_buf b = {};
	struct iovec iov[2];
	ssize_t len;
	int i;

	blob_buf_init(&b, 0);
	blob_put(&b, UBUS_ATTR_DATA, pad, sizeof(pad));

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = b.head;
	iov[1].iov_len = blob_raw_len(b.head);
	len = iov[0].iov_len + iov[1].iov_len;

	for (i = 0; i < N_PINGS; i++)
		CHECK(writev(ctx->sock.fd, iov, ARRAY_SIZE(iov)) == len);

	blob_buf_free(&b);
}

/* Read all that ubusd sends, and return the number of fds that came along. */
static int replies_drain(struct ubus_context *ctx, bool *eof)
{
	struct pollfd pfd = { .fd = ctx->sock.fd, .events = POLLIN };
	static char buf[65536];
	int count = 0;

	*eof = false;
	while (poll(&pfd, 1, 200) > 0) {
		char fd_buf[CMSG_SPACE(sizeof(int))] = { 0 };
		struct iovec iov = { .iov_base = buf, .iov_len = sizeof(buf) };
		struct msghdr msghdr = {
			.msg_iov = &iov,
			.msg_iovlen = 1,
			.msg_control = fd_buf,
			.msg_controllen = sizeof(fd_buf),
		};
		struct cmsghdr *cmsg;
		ssize_t len;
		int fd;

		len = recvmsg(ctx->sock.fd, &msghdr, 0);
		if (len < 0 && errno == EINTR)
			continue;

		if (len <= 0) {
			*eof = true;
			break;
		}

		cmsg = CMSG_FIRSTHDR(&msghdr);
		if (!cmsg || cmsg->cmsg_type != SCM_RIGHTS)
			continue;

		memcpy(&fd, CMSG_DATA(cmsg), sizeof(fd));
		close(fd);
		count++;
	}

	return count;
}

/*
 * A client sends an fd to an internal object and does not read, so the reply
 * waits in ubusd. Clients that connect then can get the number of that fd in
 * ubusd. The reply must not pass on their sockets, or close them.
 */
static void test_queued_reply_has_no_fd(int n_others)
{
	struct ubus_context *others[N_OTHERS] = {};
	struct ubus_context *ctx;
	struct ubus_request req;
	int flags, i;
	bool eof;

	ubusd_start();
	ctx = ubus_connect(sock_path);
	CHECK(ctx);
	if (!ctx)
		goto out;

	/* ubusd reads all the time, so that a blocking write ends */
	flags = fcntl(ctx->sock.fd, F_GETFL);
	CHECK(!fcntl(ctx->sock.fd, F_SETFL, flags & ~O_NONBLOCK));

	replies_stall(ctx);
	CHECK(!ubus_invoke_async_fd(ctx, UBUS_SYSTEM_OBJECT_ACL, "query", NULL,
				    &req, null_open()));

	for (i = 0; i < n_others; i++) {
		others[i] = ubus_connect(sock_path);
		CHECK(others[i]);
	}

	CHECK(replies_drain(ctx, &eof) == 0);
	CHECK(!eof);

	for (i = 0; i < n_others; i++) {
		if (!others[i])
			continue;

		CHECK(acl_query(others[i], -1));
		ubus_free(others[i]);
	}

	ubus_free(ctx);
out:
	ubusd_kill();
}

/* An fd for an internal object does not change the answer. */
static void test_reply_with_fd_sent(void)
{
	struct ubus_context *ctx;

	ubusd_start();
	ctx = ubus_connect(sock_path);
	CHECK(ctx);
	if (ctx) {
		CHECK(acl_query(ctx, null_open()));
		CHECK(acl_query(ctx, -1));
		ubus_free(ctx);
	}
	ubusd_kill();
}

int main(int argc, char **argv)
{
	int ret;

	ret = test_ubusd_init(argc, argv);
	if (ret)
		return ret;

	test_reply_with_fd_sent();
	test_queued_reply_has_no_fd(0);
	test_queued_reply_has_no_fd(N_OTHERS);

	return test_ubusd_done();
}
