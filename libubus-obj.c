/*
 * Copyright (C) 2011-2012 Felix Fietkau <nbd@openwrt.org>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License version 2.1
 * as published by the Free Software Foundation
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <unistd.h>
#include "libubus.h"
#include "libubus-internal.h"

static void
ubus_process_unsubscribe(struct ubus_context *ctx, struct ubus_msghdr *hdr,
			 struct ubus_object *obj, struct blob_attr **attrbuf, int fd,
			 int pidfd)
{
	struct ubus_subscriber *s;

	if (fd >= 0)
		close(fd);
	if (pidfd >= 0)
		close(pidfd);

	if (!obj || !attrbuf[UBUS_ATTR_TARGET])
		return;

	if (obj->methods != &watch_method)
		return;

	s = container_of(obj, struct ubus_subscriber, obj);
	if (s->remove_cb)
		s->remove_cb(ctx, s, blob_get_u32(attrbuf[UBUS_ATTR_TARGET]));
}

static void
ubus_process_notify(struct ubus_context *ctx, struct ubus_msghdr *hdr,
		    struct ubus_object *obj, struct blob_attr **attrbuf, int fd,
		    int pidfd)
{
	if (fd >= 0)
		close(fd);
	if (pidfd >= 0)
		close(pidfd);

	if (!obj || !attrbuf[UBUS_ATTR_ACTIVE])
		return;

	obj->has_subscribers = blob_get_u8(attrbuf[UBUS_ATTR_ACTIVE]);
	if (obj->subscribe_cb)
		obj->subscribe_cb(ctx, obj);
}

const struct ubus_method *
ubus_object_find_method(const struct ubus_object *obj, const char *name)
{
	int i;

	for (i = 0; i < obj->n_methods; i++)
		if (!obj->methods[i].name || !strcmp(obj->methods[i].name, name))
			return &obj->methods[i];

	return NULL;
}

static void
ubus_process_invoke(struct ubus_context *ctx, struct ubus_msghdr *hdr,
		    struct ubus_object *obj, struct blob_attr **attrbuf, int fd,
		    int pidfd)
{
	struct ubus_request_data req = {
		.fd = -1,
		.req_fd = fd,
		.caller_pidfd = pidfd,
	};
	const struct ubus_method *method = NULL;
	int ret;
	bool no_reply = false;

	if ((!obj && !ubus_context_is_channel(ctx)) ||
	    (!ctx->request_handler && ubus_context_is_channel(ctx))) {
		ret = UBUS_STATUS_NOT_FOUND;
		goto send;
	}

	if (!attrbuf[UBUS_ATTR_METHOD]) {
		ret = UBUS_STATUS_INVALID_ARGUMENT;
		goto send;
	}

	if (attrbuf[UBUS_ATTR_NO_REPLY])
		no_reply = blob_get_int8(attrbuf[UBUS_ATTR_NO_REPLY]);

	req.peer = hdr->peer;
	req.seq = hdr->seq;

	if (ubus_context_is_channel(ctx))
		goto found;

	req.object = obj->id;
	if (attrbuf[UBUS_ATTR_USER] && attrbuf[UBUS_ATTR_GROUP]) {
		req.acl.user = blobmsg_get_string(attrbuf[UBUS_ATTR_USER]);
		req.acl.group = blobmsg_get_string(attrbuf[UBUS_ATTR_GROUP]);
		req.acl.object = obj->name;
	}
	method = ubus_object_find_method(obj, blob_data(attrbuf[UBUS_ATTR_METHOD]));
	if (!method) {
		ret = UBUS_STATUS_METHOD_NOT_FOUND;
		goto send;
	}

found:
	if (!attrbuf[UBUS_ATTR_DATA]) {
		ret = UBUS_STATUS_INVALID_ARGUMENT;
		goto send;
	}

	ret = 0;
	if (method && ctx->pre_invoke)
		ret = ctx->pre_invoke(ctx, obj, method, &req,
				      attrbuf[UBUS_ATTR_DATA]);
	if (!ret)
		ret = (method ? method->handler : ctx->request_handler)(ctx, obj,
			&req, blob_data(attrbuf[UBUS_ATTR_METHOD]),
			attrbuf[UBUS_ATTR_DATA]);
	if (req.deferred || no_reply) {
		if (req.req_fd >= 0)
			close(req.req_fd);
		if (req.caller_pidfd >= 0)
			close(req.caller_pidfd);
		return;
	}

send:
	if (req.req_fd >= 0)
		close(req.req_fd);
	if (req.caller_pidfd >= 0)
		close(req.caller_pidfd);
	ubus_complete_deferred_request(ctx, &req, ret);
}


void __hidden ubus_process_obj_msg(struct ubus_context *ctx, struct ubus_msghdr_buf *buf, int fd,
				   int pidfd)
{
	void (*cb)(struct ubus_context *, struct ubus_msghdr *,
		   struct ubus_object *, struct blob_attr **, int fd, int pidfd);
	struct ubus_msghdr *hdr = &buf->hdr;
	struct blob_attr **attrbuf;
	struct ubus_object *obj;
	uint32_t objid;
	void *prev_data = NULL;
	attrbuf = ubus_parse_msg(buf->data, blob_raw_len(buf->data));
	if (!attrbuf[UBUS_ATTR_OBJID])
		goto drop;

	objid = blob_get_u32(attrbuf[UBUS_ATTR_OBJID]);
	obj = avl_find_element(&ctx->objects, &objid, obj, avl);

	switch (hdr->type) {
	case UBUS_MSG_INVOKE:
		cb = ubus_process_invoke;
		break;
	case UBUS_MSG_UNSUBSCRIBE:
		cb = ubus_process_unsubscribe;
		break;
	case UBUS_MSG_NOTIFY:
		cb = ubus_process_notify;
		break;
	default:
		goto drop;
	}

	if (buf == &ctx->msgbuf) {
		prev_data = buf->data;
		buf->data = NULL;
	}

	cb(ctx, hdr, obj, attrbuf, fd, pidfd);

	if (prev_data) {
		if (buf->data)
			free(prev_data);
		else
			buf->data = prev_data;
	}

	return;

drop:
	if (fd >= 0)
		close(fd);
	if (pidfd >= 0)
		close(pidfd);
}

static void ubus_add_object_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct ubus_object *obj = req->priv;
	struct blob_attr **attrbuf = ubus_parse_msg(msg, blob_raw_len(msg));

	if (!attrbuf[UBUS_ATTR_OBJID])
		return;

	obj->id = blob_get_u32(attrbuf[UBUS_ATTR_OBJID]);

	if (attrbuf[UBUS_ATTR_OBJTYPE])
		obj->type->id = blob_get_u32(attrbuf[UBUS_ATTR_OBJTYPE]);

	obj->avl.key = &obj->id;
	avl_insert(&req->ctx->objects, &obj->avl);
}

static void ubus_push_method_data(const struct ubus_method *m)
{
	void *mtbl;
	int i;

	mtbl = blobmsg_open_table(&b, m->name);

	for (i = 0; i < m->n_policy; i++) {
		if (m->mask && !(m->mask & (1 << i)))
			continue;

		blobmsg_add_u32(&b, m->policy[i].name, m->policy[i].type);
	}

	blobmsg_close_table(&b, mtbl);
}

static bool ubus_push_object_type(const struct ubus_object_type *type)
{
	void *s;
	int i;

	s = blob_nest_start(&b, UBUS_ATTR_SIGNATURE);

	for (i = 0; i < type->n_methods; i++)
		ubus_push_method_data(&type->methods[i]);

	blob_nest_end(&b, s);

	return true;
}

static int __ubus_add_object(struct ubus_context *ctx, struct ubus_object *obj)
{
	struct ubus_request req;
	int ret;

	blob_buf_init(&b, 0);

	if (obj->flags)
		blob_put_int32(&b, UBUS_ATTR_OBJFLAGS, obj->flags);

	if (obj->name && obj->type) {
		blob_put_string(&b, UBUS_ATTR_OBJPATH, obj->name);

		if (obj->type->id)
			blob_put_int32(&b, UBUS_ATTR_OBJTYPE, obj->type->id);
		else if (!ubus_push_object_type(obj->type))
			return UBUS_STATUS_INVALID_ARGUMENT;
	}

	if (ubus_start_request(ctx, &req, b.head, UBUS_MSG_ADD_OBJECT, 0) < 0)
		return UBUS_STATUS_INVALID_ARGUMENT;

	req.raw_data_cb = ubus_add_object_cb;
	req.priv = obj;
	ret = ubus_complete_request(ctx, &req, 0);
	if (ret)
		return ret;

	if (!obj->id)
		return UBUS_STATUS_NO_DATA;

	return 0;
}

int ubus_add_object(struct ubus_context *ctx, struct ubus_object *obj)
{
	int ret;

	if (ubus_context_is_channel(ctx))
		return UBUS_STATUS_INVALID_ARGUMENT;

	ret = __ubus_add_object(ctx, obj);
	if (ret != UBUS_STATUS_NOT_FOUND || !obj->name || !obj->type ||
	    !obj->type->id)
		return ret;

	/*
	 * ubusd does not know the type id: the ubusd that assigned it, or the
	 * last object of the type, is gone. Register the type again.
	 */
	obj->type->id = 0;

	return __ubus_add_object(ctx, obj);
}

static void ubus_object_forget(struct ubus_context *ctx, struct ubus_object *obj,
			       bool type_removed)
{
	ubus_event_patterns_forget(ctx, obj);
	obj->id = 0;

	if (type_removed && obj->type)
		obj->type->id = 0;
}

static void ubus_remove_object_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct ubus_object *obj = req->priv;
	struct blob_attr **attrbuf = ubus_parse_msg(msg, blob_raw_len(msg));

	if (!attrbuf[UBUS_ATTR_OBJID])
		return;

	ubus_object_forget(req->ctx, obj, !!attrbuf[UBUS_ATTR_OBJTYPE]);
}

static bool ubus_object_linked(struct ubus_context *ctx, struct ubus_object *obj)
{
	return avl_find(&ctx->objects, &obj->id) == &obj->avl;
}

static bool ubus_object_type_used(struct ubus_context *ctx,
				  const struct ubus_object_type *type)
{
	struct ubus_object *obj;

	avl_for_each_element(&ctx->objects, obj, avl)
		if (obj->type == type)
			return true;

	return false;
}

/*
 * The remove waits with no timeout, so UBUS_STATUS_TIMEOUT comes only from
 * ubus_flush_requests(): the connection was lost, or the caller flushed the
 * requests, before ubusd answered. A connection_lost callback may have
 * reconnected already, which clears eof. A reconnect that fails clears eof
 * too, and leaves no socket.
 */
static void ubus_remove_object_failed(struct ubus_context *ctx,
				      struct ubus_object *obj, int ret,
				      bool taken)
{
	if (!ctx->sock.eof && ret != UBUS_STATUS_TIMEOUT) {
		if (taken)
			avl_insert(&ctx->objects, &obj->avl);
		return;
	}

	/* after a reconnect, another object of the type holds a new type id */
	ubus_object_forget(ctx, obj, ctx->sock.eof || ctx->sock.fd < 0 ||
			   !ubus_object_type_used(ctx, obj->type));
}

/*
 * libubus gave up the connection. ubusd drops the objects and types of this
 * client when the socket closes, at the reconnect or at ubus_shutdown(), so a
 * reconnect must not register the object again.
 */
static void ubus_remove_object_lost(struct ubus_context *ctx, struct ubus_object *obj)
{
	if (!ctx->sock.eof || !obj->id)
		return;

	if (ubus_object_linked(ctx, obj))
		avl_delete(&ctx->objects, &obj->avl);
	ubus_object_forget(ctx, obj, true);
}

struct ubus_remove_request {
	struct ubus_request req;
	bool taken;
};

/*
 * ubus_complete_request() calls this after the wait and before it dispatches
 * the messages queued during the wait, whose handlers may reconnect.
 */
static void ubus_remove_object_complete(struct ubus_request *req, int ret)
{
	struct ubus_remove_request *rreq;
	struct ubus_object *obj = req->priv;

	rreq = container_of(req, struct ubus_remove_request, req);
	if (obj->id)
		ubus_remove_object_failed(req->ctx, obj, ret, rreq->taken);
}

int ubus_remove_object(struct ubus_context *ctx, struct ubus_object *obj)
{
	struct ubus_remove_request rreq;
	int ret;

	if (ubus_context_is_channel(ctx))
		return UBUS_STATUS_INVALID_ARGUMENT;

	blob_buf_init(&b, 0);
	blob_put_int32(&b, UBUS_ATTR_OBJID, obj->id);

	if (ubus_start_request(ctx, &rreq.req, b.head, UBUS_MSG_REMOVE_OBJECT, 0) < 0) {
		ubus_remove_object_lost(ctx, obj);
		return UBUS_STATUS_INVALID_ARGUMENT;
	}

	/*
	 * A reconnect inside the wait must not register the object again. A
	 * remove of the same object from a callback inside the wait finds it
	 * taken out already.
	 */
	rreq.taken = ubus_object_linked(ctx, obj);
	if (rreq.taken)
		avl_delete(&ctx->objects, &obj->avl);

	rreq.req.raw_data_cb = ubus_remove_object_cb;
	rreq.req.complete_cb = ubus_remove_object_complete;
	rreq.req.priv = obj;
	ret = ubus_complete_request(ctx, &rreq.req, 0);

	if (ret)
		return ret;

	if (obj->id)
		return UBUS_STATUS_NO_DATA;

	return 0;
}
