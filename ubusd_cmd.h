#ifndef __UBUSD_CMD_H
#define __UBUSD_CMD_H

#include <libubox/list.h>

struct ubus_msg_buf;

struct ubus_client_cmd {
	struct list_head list;
	struct ubus_msg_buf *msg;
	char *lookup_path;
};

#endif
