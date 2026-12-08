#define _GNU_SOURCE
#include <signal.h>
#include <sys/time.h>

#include "libubus.h"
#include "test-ubusd.h"

static volatile sig_atomic_t alarms;

static void alarm_handler(int sig)
{
	/* the first alarm interrupts the read of the hello, the second one lets ubusd send it */
	if (++alarms == 2)
		kill(ubusd_pid, SIGCONT);
}

/*
 * A signal whose handler was installed without SA_RESTART arrives while
 * ubus_connect() waits for the hello of ubusd. The connect must not fail.
 */
static void test_connect_interrupted(void)
{
	struct itimerval timer = {
		.it_interval = { .tv_usec = 100 * 1000 },
		.it_value = { .tv_usec = 100 * 1000 },
	};
	struct itimerval timer_off = { 0 };
	struct sigaction sa = { .sa_handler = alarm_handler };
	struct ubus_context *ctx;

	ubusd_start();

	sigemptyset(&sa.sa_mask);
	sigaction(SIGALRM, &sa, NULL);

	/* the kernel completes the connect, a stopped ubusd sends no hello */
	kill(ubusd_pid, SIGSTOP);
	alarms = 0;
	setitimer(ITIMER_REAL, &timer, NULL);

	ctx = ubus_connect(sock_path);

	setitimer(ITIMER_REAL, &timer_off, NULL);
	signal(SIGALRM, SIG_DFL);
	kill(ubusd_pid, SIGCONT);

	CHECK(alarms >= 2);
	CHECK(ctx);
	if (ctx)
		ubus_free(ctx);

	ubusd_kill();
}

int main(int argc, char **argv)
{
	int ret;

	ret = test_ubusd_init(argc, argv);
	if (ret)
		return ret;

	test_connect_interrupted();

	return test_ubusd_done();
}
