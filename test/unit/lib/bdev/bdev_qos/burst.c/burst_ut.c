/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 */

#include "spdk/stdinc.h"
#include "spdk_internal/cunit.h"
#include "spdk/thread.h"
#include "spdk/bdev_module.h"
#include "spdk_internal/bdev_qos_module.h"

#include "common/lib/ut_multithread.c"

#include "bdev_qos/burst/burst.c"

/*
 * The module takes a limit as the parameters of the RPC. A field left at
 * BDEV_BURST_QOS_LIMIT_DEFAULT is omitted from them, so that the module
 * substitutes the default of the metric.
 */
#define BDEV_BURST_QOS_LIMIT_DEFAULT UINT64_MAX

struct bdev_burst_qos_limit_opts {
	enum bdev_qos_metric qos_metric;
	uint64_t avg_rate;
	enum bdev_qos_mode qos_mode;
	uint64_t burst_size;
	uint64_t max_burst_rate;
	uint64_t max_burst_time_in_sec;
	uint64_t refill_period_us;
	uint64_t per_core_guaranteed_refill;
	uint64_t max_withdraw_batch_size;
	uint64_t additive_increase_step;
};

static void
ut_json_append(char *json, size_t size, const char *name, uint64_t value)
{
	size_t len = strlen(json);

	if (value != BDEV_BURST_QOS_LIMIT_DEFAULT) {
		snprintf(json + len, size - len, ", \"%s\": %" PRIu64, name, value);
	}
}

static void
ut_set_limit_json(struct spdk_bdev_qos *qos, struct bdev_burst_qos_limit_opts *opts,
		  spdk_bdev_qos_op_cb cb_fn, void *cb_arg)
{
	static const char *const metrics[] = { "rw_iops", "rw_mbps", "r_mbps", "w_mbps" };
	static const char *const modes[] = { "strict", "burst_ready", "earned_burst" };
	struct spdk_json_val values[32];
	char json[512];
	ssize_t num_values;

	snprintf(json, sizeof(json), "{\"qos_metric\": \"%s\", \"qos_mode\": \"%s\"",
		 opts->qos_metric < SPDK_COUNTOF(metrics) ? metrics[opts->qos_metric] : "unknown",
		 opts->qos_mode < SPDK_COUNTOF(modes) ? modes[opts->qos_mode] : "unknown");
	ut_json_append(json, sizeof(json), "avg_rate", opts->avg_rate);
	ut_json_append(json, sizeof(json), "burst_size", opts->burst_size);
	ut_json_append(json, sizeof(json), "max_burst_rate", opts->max_burst_rate);
	ut_json_append(json, sizeof(json), "max_burst_time_in_sec", opts->max_burst_time_in_sec);
	ut_json_append(json, sizeof(json), "refill_period_us", opts->refill_period_us);
	ut_json_append(json, sizeof(json), "per_core_guaranteed_refill",
		       opts->per_core_guaranteed_refill);
	ut_json_append(json, sizeof(json), "max_withdraw_batch_size", opts->max_withdraw_batch_size);
	ut_json_append(json, sizeof(json), "additive_increase_step", opts->additive_increase_step);
	snprintf(json + strlen(json), sizeof(json) - strlen(json), "}");

	num_values = spdk_json_parse(json, strlen(json), values, SPDK_COUNTOF(values), NULL, 0);
	SPDK_CU_ASSERT_FATAL(num_values > 0 && num_values <= (ssize_t)SPDK_COUNTOF(values));

	bdev_burst_qos_set_limit_json(qos, values, cb_fn, cb_arg);
}

#define bdev_burst_qos_set_limit_json ut_set_limit_json

/*
 * The unit test environment ticks once per microsecond, so a tick of the burst
 * QoS manager is BDEV_QOS_TICK_PERIOD_US microseconds of simulated time and
 * there are TICKS_PER_SEC of them in a second.
 */
#define UT_TICK_US	BDEV_QOS_TICK_PERIOD_US
#define UT_TICKS_PER_SEC	(SPDK_SEC_TO_USEC / UT_TICK_US)

/* Number of cores the refill period derivation is told to size itself for. */
#define UT_NUM_CORES	2

/* Enough threads to give every core of the load tests its own channel. */
#define UT_NUM_THREADS	32

struct spdk_bdev_qos_desc {
	struct spdk_bdev_qos *qos;
};

/* The burst module spins on its own atomic helpers, and spdk_pause() is only a
 * CPU hint, so a no-op is enough here.
 */
DEFINE_STUB_V(spdk_pause, (void));

DEFINE_STUB_V(spdk_bdev_qos_module_list_add, (struct spdk_bdev_qos_module *qos_module));

DEFINE_STUB(spdk_bdev_qos_module_list_find, struct spdk_bdev_qos_module *, (const char *name),
	    &bdev_burst_qos_if);

DEFINE_STUB_V(spdk_bdev_qos_module_fini_done, (void));

uint32_t
spdk_bdev_io_get_block_size(struct spdk_bdev_io *bdev_io)
{
	return bdev_io->bdev->blocklen;
}

static void
bdev_io_complete(struct spdk_bdev_io *bdev_io, enum spdk_bdev_io_status status)
{
	bdev_io->internal.status = status;
	bdev_io->internal.cb(bdev_io, bdev_io->internal.status == SPDK_BDEV_IO_STATUS_SUCCESS,
			     bdev_io->internal.caller_ctx);
}

static void
bdev_io_init(struct spdk_bdev_io *bdev_io, struct spdk_bdev *bdev,
	     enum spdk_bdev_io_type io_type, uint32_t num_blocks,
	     void *cb_arg, spdk_bdev_io_completion_cb cb)
{
	bdev_io->bdev = bdev;
	bdev_io->type = io_type;
	bdev_io->u.bdev.num_blocks = num_blocks;
	bdev_io->internal.caller_ctx = cb_arg;
	bdev_io->internal.cb = cb;
	bdev_io->internal.status = SPDK_BDEV_IO_STATUS_PENDING;
}

bool
spdk_bdev_abort_queued_io(bdev_io_tailq_t *queue, struct spdk_bdev_io *bio_to_abort)
{
	struct spdk_bdev_io *bdev_io;

	TAILQ_FOREACH(bdev_io, queue, internal.link) {
		if (bdev_io == bio_to_abort) {
			TAILQ_REMOVE(queue, bio_to_abort, internal.link);
			bdev_io_complete(bio_to_abort, SPDK_BDEV_IO_STATUS_ABORTED);
			return true;
		}
	}

	return false;
}

void
spdk_bdev_abort_all_queued_io(bdev_io_tailq_t *queue, struct spdk_bdev_channel *bdev_ch)
{
	struct spdk_bdev_io *bdev_io, *tmp;

	TAILQ_FOREACH_SAFE(bdev_io, queue, internal.link, tmp) {
		TAILQ_REMOVE(queue, bdev_io, internal.link);
		bdev_io_complete(bdev_io, SPDK_BDEV_IO_STATUS_ABORTED);
	}
}

void
spdk_bdev_unblock_all_queued_io(bdev_io_tailq_t *queue, struct spdk_bdev_channel *bdev_ch)
{
	struct spdk_bdev_io *bdev_io;

	while (!TAILQ_EMPTY(queue)) {
		/* Re-submit the queued I/O. */
		bdev_io = TAILQ_FIRST(queue);
		TAILQ_REMOVE(queue, bdev_io, internal.link);
		bdev_io_complete(bdev_io, SPDK_BDEV_IO_STATUS_SUCCESS);
	}
}

void
spdk_bdev_qos_channel_impl_queue_io_done(struct spdk_bdev_io *bdev_io)
{
	bdev_io_complete(bdev_io, SPDK_BDEV_IO_STATUS_SUCCESS);
}

struct spdk_bdev_qos_impl *
spdk_bdev_qos_find_impl(struct spdk_bdev_qos *qos, const struct spdk_bdev_qos_module *module)
{
	struct spdk_bdev_qos_impl *qos_impl;

	TAILQ_FOREACH(qos_impl, &qos->impl_list, link) {
		if (qos_impl->module == module) {
			return qos_impl;
		}
	}

	return NULL;
}

struct spdk_bdev_qos_channel_impl *
spdk_bdev_qos_channel_find_impl(struct spdk_bdev_qos_channel *qos_ch,
				const struct spdk_bdev_qos_module *module)
{
	struct spdk_bdev_qos_channel_impl *qos_ch_impl;

	TAILQ_FOREACH(qos_ch_impl, &qos_ch->impl_list, link) {
		if (qos_ch_impl->qos_impl->module == module) {
			return qos_ch_impl;
		}
	}

	return NULL;
}

static void
io_during_io_done(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	enum spdk_bdev_io_status *status = cb_arg;

	*status = bdev_io->internal.status;
}

static int
bdev_qos_channel_create(void *io_device, void *ctx_buf)
{
	struct spdk_bdev_qos *qos = io_device;
	struct spdk_bdev_qos_channel *qos_ch = ctx_buf;
	struct spdk_bdev_qos_impl *qos_impl;
	struct spdk_bdev_qos_channel_impl *qos_ch_impl;

	TAILQ_INIT(&qos_ch->impl_list);
	qos_ch->qos = qos;

	qos_impl = TAILQ_FIRST(&qos->impl_list);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	qos_ch_impl = bdev_burst_qos_channel_get(qos_impl);
	SPDK_CU_ASSERT_FATAL(qos_ch_impl != NULL);

	qos_ch_impl->qos_ch = qos_ch;

	TAILQ_INSERT_TAIL(&qos_ch->impl_list, qos_ch_impl, link);

	return 0;
}

static void
bdev_qos_channel_destroy(void *io_device, void *ctx_buf)
{
	struct spdk_bdev_qos_channel *qos_ch = ctx_buf;
	struct spdk_bdev_qos_channel_impl *qos_ch_impl;

	qos_ch_impl = TAILQ_FIRST(&qos_ch->impl_list);
	SPDK_CU_ASSERT_FATAL(qos_ch_impl != NULL);

	TAILQ_REMOVE(&qos_ch->impl_list, qos_ch_impl, link);

	bdev_burst_qos_channel_put(qos_ch_impl);
}

static struct spdk_bdev_qos *
bdev_qos_create(const char *name)
{
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;

	qos = calloc(1, sizeof(*qos));
	SPDK_CU_ASSERT_FATAL(qos != NULL);

	qos->name = strdup(name);
	SPDK_CU_ASSERT_FATAL(qos->name != NULL);

	TAILQ_INIT(&qos->impl_list);

	qos_impl = bdev_burst_qos_get();
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	qos_impl->qos = qos;
	TAILQ_INSERT_TAIL(&qos->impl_list, qos_impl, link);

	spdk_io_device_register(qos,
				bdev_qos_channel_create,
				bdev_qos_channel_destroy,
				sizeof(struct spdk_bdev_qos_channel),
				qos->name);

	return qos;
}

static void
bdev_qos_destroy(struct spdk_bdev_qos *qos)
{
	struct spdk_bdev_qos_impl *qos_impl;

	qos_impl = TAILQ_FIRST(&qos->impl_list);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	TAILQ_REMOVE(&qos->impl_list, qos_impl, link);

	bdev_burst_qos_put(qos_impl);

	spdk_io_device_unregister(qos, NULL);

	free(qos->name);
	free(qos);
}

static void
bdev_qos_channel_impl_queue_io(struct spdk_bdev_qos_channel_impl *qos_ch_impl,
			       struct spdk_bdev_io *bdev_io)
{
	bdev_io->internal.blocked_qos_ch_impl = qos_ch_impl;

	qos_ch_impl->qos_impl->module->queue_io(qos_ch_impl, bdev_io);
}

static void
set_limit_done(void *cb_arg, int status)
{
	int *rc = cb_arg;

	*rc = status;
}

/*
 * Set a rate limit the way the RPC does, leaving the per metric defaults to be
 * substituted by bdev_burst_qos_set_limit_json().
 */
static int
ut_set_limit_opts(struct spdk_bdev_qos *qos, struct bdev_burst_qos_limit_opts *opts)
{
	int rc = -1;

	bdev_burst_qos_set_limit_json(qos, opts, set_limit_done, &rc);
	poll_threads();

	return rc;
}

static int
ut_set_limit(struct spdk_bdev_qos *qos, struct bdev_burst_qos_limit_opts *opts)
{
	opts->per_core_guaranteed_refill = BDEV_BURST_QOS_LIMIT_DEFAULT;
	opts->max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT;
	opts->additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT;

	return ut_set_limit_opts(qos, opts);
}

static uint64_t
ut_or_default(uint64_t value)
{
	return value != 0 ? value : BDEV_BURST_QOS_LIMIT_DEFAULT;
}

/* Advance simulated time by a whole number of manager ticks and let the
 * refill poller and the retry pollers run.
 */
static void
ut_advance_ticks(uint64_t ticks)
{
	spdk_delay_us(ticks * UT_TICK_US);
	poll_threads();
	poll_threads();
}

/*
 * A strict bucket starts empty, so the first I/O is always throttled and only
 * the refill poller can release it. Covers queueing, the refill handing tokens
 * to the local buckets, the retry poller draining them, and aborting a queued
 * I/O.
 */
static void
burst_qos_strict_mode(void)
{
	struct spdk_bdev_io bdev_io, bdev_io2;
	struct spdk_bdev bdev = { .blocklen = 4096 };
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *global_bucket;
	struct spdk_io_channel *io_ch[2];
	struct spdk_bdev_qos_channel *qos_ch[2];
	struct spdk_bdev_qos_channel_impl *qos_ch_impl[2];
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
	};
	enum spdk_bdev_io_status status, status2;
	int rc;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit(qos, &opts);
	CU_ASSERT(rc == 0);

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(global_bucket != NULL);

	/* A strict bucket is capped at a single refill worth of tokens and starts
	 * empty, so it cannot burst.
	 */
	CU_ASSERT(global_bucket->mode == BDEV_QOS_MODE_STRICT);
	CU_ASSERT(global_bucket->steady_bucket.capacity == global_bucket->income_per_refill);
	CU_ASSERT(global_bucket->steady_bucket.tokens == 0);
	CU_ASSERT(global_bucket->burst_bucket.capacity == 0);

	set_thread(0);
	io_ch[0] = spdk_get_io_channel(qos);
	SPDK_CU_ASSERT_FATAL(io_ch[0] != NULL);
	qos_ch[0] = spdk_io_channel_get_ctx(io_ch[0]);
	qos_ch_impl[0] = spdk_bdev_qos_channel_find_impl(qos_ch[0], &bdev_burst_qos_if);
	SPDK_CU_ASSERT_FATAL(qos_ch_impl[0] != NULL);

	set_thread(1);
	io_ch[1] = spdk_get_io_channel(qos);
	SPDK_CU_ASSERT_FATAL(io_ch[1] != NULL);
	qos_ch[1] = spdk_io_channel_get_ctx(io_ch[1]);
	qos_ch_impl[1] = spdk_bdev_qos_channel_find_impl(qos_ch[1], &bdev_burst_qos_if);
	SPDK_CU_ASSERT_FATAL(qos_ch_impl[1] != NULL);

	/* The buckets are empty, so the first I/O of each thread is queued. */
	set_thread(0);
	status = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
	bdev_qos_channel_impl_queue_io(qos_ch_impl[0], &bdev_io);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_PENDING);

	set_thread(1);
	status2 = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&bdev_io2, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status2, io_during_io_done);
	bdev_qos_channel_impl_queue_io(qos_ch_impl[1], &bdev_io2);
	CU_ASSERT(status2 == SPDK_BDEV_IO_STATUS_PENDING);

	/* A refill gives every local bucket its share, and the retry poller then
	 * drains both queues.
	 */
	set_thread(0);
	ut_advance_ticks(global_bucket->refill_period_ticks);

	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_SUCCESS);
	CU_ASSERT(status2 == SPDK_BDEV_IO_STATUS_SUCCESS);

	/* Drain the tokens handed out above so the next I/O is queued again. */
	set_thread(0);
	status = SPDK_BDEV_IO_STATUS_PENDING;
	while (status == SPDK_BDEV_IO_STATUS_SUCCESS || status == SPDK_BDEV_IO_STATUS_PENDING) {
		status = SPDK_BDEV_IO_STATUS_PENDING;
		bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
		bdev_qos_channel_impl_queue_io(qos_ch_impl[0], &bdev_io);
		if (status == SPDK_BDEV_IO_STATUS_PENDING) {
			break;
		}
	}
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_PENDING);

	/* A queued I/O can be aborted. */
	CU_ASSERT(bdev_burst_qos_channel_abort_queued_io(qos_ch_impl[0], &bdev_io) == true);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_ABORTED);

	set_thread(0);
	spdk_put_io_channel(io_ch[0]);
	set_thread(1);
	spdk_put_io_channel(io_ch[1]);
	poll_threads();

	set_thread(0);
	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

struct ut_late_ctx {
	struct spdk_bdev_qos			*qos;
	struct global_token_bucket		*global_bucket;
	struct local_token_bucket		*local_bucket;
	struct spdk_io_channel			*io_ch;
	struct spdk_bdev_qos_channel_impl	*qos_ch_impl;
	struct bdev_burst_qos_limit_opts	opts;
	uint64_t				income;
};

/* A strict rw_iops limit with a refill every tick and an income of 100. */
static void
ut_late_setup(struct ut_late_ctx *ctx)
{
	struct spdk_bdev_qos_impl *qos_impl;
	int rc;

	memset(ctx, 0, sizeof(*ctx));
	ctx->opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 10000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 1,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};

	set_thread(0);

	bdev_burst_qos_library_init();

	ctx->qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(ctx->qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit_opts(ctx->qos, &ctx->opts);
	CU_ASSERT(rc == 0);

	ctx->global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(ctx->global_bucket != NULL);
	CU_ASSERT(ctx->global_bucket->refill_period_ticks == 1);
	ctx->income = ctx->global_bucket->income_per_refill;
	CU_ASSERT(ctx->income == 100);
}

static void
ut_late_open_channel(struct ut_late_ctx *ctx)
{
	struct spdk_bdev_qos_channel *qos_ch;

	set_thread(0);
	ctx->io_ch = spdk_get_io_channel(ctx->qos);
	SPDK_CU_ASSERT_FATAL(ctx->io_ch != NULL);
	qos_ch = spdk_io_channel_get_ctx(ctx->io_ch);
	ctx->qos_ch_impl = spdk_bdev_qos_channel_find_impl(qos_ch, &bdev_burst_qos_if);
	SPDK_CU_ASSERT_FATAL(ctx->qos_ch_impl != NULL);
	ctx->local_bucket = TAILQ_FIRST(&ctx->global_bucket->local_buckets);
	SPDK_CU_ASSERT_FATAL(ctx->local_bucket != NULL);
}

static void
ut_late_teardown(struct ut_late_ctx *ctx)
{
	set_thread(0);
	if (ctx->io_ch != NULL) {
		spdk_put_io_channel(ctx->io_ch);
		poll_threads();
	}

	bdev_qos_destroy(ctx->qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/*
 * Leave no token anywhere, queue an I/O, and let the refill run after ticks.
 * The I/O is throttled until that refill, as it would be during a stall.
 */
static void
ut_late_refill_with_queued_io(struct ut_late_ctx *ctx, uint64_t ticks)
{
	struct spdk_bdev_io bdev_io;
	struct spdk_bdev bdev = { .blocklen = 4096 };
	enum spdk_bdev_io_status status;

	set_thread(0);
	ctx->local_bucket->tokens = 0;
	__atomic_store_n(&ctx->local_bucket->refill_grant, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&ctx->global_bucket->steady_bucket.tokens, 0, __ATOMIC_SEQ_CST);

	status = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
	bdev_qos_channel_impl_queue_io(ctx->qos_ch_impl, &bdev_io);
	SPDK_CU_ASSERT_FATAL(status == SPDK_BDEV_IO_STATUS_PENDING);

	ut_advance_ticks(ticks);
	SPDK_CU_ASSERT_FATAL(status == SPDK_BDEV_IO_STATUS_SUCCESS);
}

/*
 * A refill late by k periods that finds I/O throttled lets the strict bucket
 * hold k - 1 periods of income above its capacity. The allowance shrinks by
 * half a period of income per refill, a refill on time never raises it, and it
 * never exceeds one second of income.
 */
static void
burst_qos_strict_late_allowance(void)
{
	struct ut_late_ctx ctx;
	uint64_t income, i;
	int rc;

	ut_late_setup(&ctx);
	ut_late_open_channel(&ctx);
	income = ctx.income;

	for (i = 0; i < 10; i++) {
		ut_advance_ticks(1);
		CU_ASSERT(ctx.global_bucket->late_allowance == 0);
	}

	/* I/O throttled at a refill on time adds nothing. */
	ut_late_refill_with_queued_io(&ctx, 1);
	CU_ASSERT(ctx.global_bucket->late_allowance == 0);

	ut_late_refill_with_queued_io(&ctx, 5);
	CU_ASSERT(ctx.global_bucket->late_allowance == 4 * income);

	/* The missed income stays for 8 more periods, half a period less each time. */
	for (i = 1; i <= 8; i++) {
		ut_advance_ticks(1);
		CU_ASSERT(ctx.global_bucket->late_allowance == 4 * income - i * income / 2);
	}
	ut_advance_ticks(1);
	CU_ASSERT(ctx.global_bucket->late_allowance == 0);
	CU_ASSERT(ctx.global_bucket->steady_bucket.tokens == income);

	/* A stall of 3 seconds is held only up to one second of income. */
	ut_late_refill_with_queued_io(&ctx, 3 * UT_TICKS_PER_SEC);
	CU_ASSERT(ctx.global_bucket->late_allowance == ctx.opts.avg_rate);

	/* Setting the limit again drops the allowance. */
	rc = ut_set_limit_opts(ctx.qos, &ctx.opts);
	CU_ASSERT(rc == 0);
	CU_ASSERT(ctx.global_bucket->late_allowance == 0);
	CU_ASSERT(ctx.global_bucket->steady_bucket.tokens == 0);

	ut_late_teardown(&ctx);
}

/*
 * A device with nothing throttled during a stall lost nothing to it. A late
 * refill keeps only the capacity, so I/O that starts right after a stall of one
 * second passes no more than a period of income and the guarantee of its core.
 */
static void
burst_qos_strict_late_allowance_idle(void)
{
	struct ut_late_ctx ctx;
	struct spdk_bdev_io bdev_io;
	struct spdk_bdev bdev = { .blocklen = 4096 };
	enum spdk_bdev_io_status status;
	uint64_t passed;

	ut_late_setup(&ctx);

	/* Without a channel. */
	ut_advance_ticks(1);
	ut_advance_ticks(UT_TICKS_PER_SEC);
	CU_ASSERT(ctx.global_bucket->late_allowance == 0);
	CU_ASSERT(ctx.global_bucket->steady_bucket.tokens == ctx.income);

	/* With an idle channel. */
	ut_late_open_channel(&ctx);
	ut_advance_ticks(1);
	ut_advance_ticks(UT_TICKS_PER_SEC);
	CU_ASSERT(ctx.global_bucket->late_allowance == 0);
	CU_ASSERT(ctx.global_bucket->steady_bucket.tokens == ctx.income);

	passed = 0;
	while (true) {
		status = SPDK_BDEV_IO_STATUS_PENDING;
		bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
		bdev_qos_channel_impl_queue_io(ctx.qos_ch_impl, &bdev_io);
		if (status == SPDK_BDEV_IO_STATUS_PENDING) {
			break;
		}
		passed++;
		SPDK_CU_ASSERT_FATAL(passed <= ctx.opts.avg_rate);
	}
	CU_ASSERT(passed <= ctx.income + ctx.opts.per_core_guaranteed_refill);
	CU_ASSERT(bdev_burst_qos_channel_abort_queued_io(ctx.qos_ch_impl, &bdev_io) == true);

	ut_late_teardown(&ctx);
}

/*
 * An I/O throttled by the IOPS limit is not checked against the byte limit
 * yet, but it will need byte tokens to catch up as well. A late refill finds
 * the byte bucket of the channel empty and must still count it as throttled.
 */
static void
burst_qos_strict_late_allowance_metrics(void)
{
	struct ut_late_ctx ctx;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *bps_bucket;
	struct bdev_burst_qos_limit_opts bps_opts = {
		.qos_metric = BDEV_QOS_RW_BPS,
		.avg_rate = 100,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 4096,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	struct local_token_bucket *bps_local_bucket;
	uint64_t bps_income;
	int rc;

	ut_late_setup(&ctx);

	rc = ut_set_limit_opts(ctx.qos, &bps_opts);
	CU_ASSERT(rc == 0);
	qos_impl = bdev_burst_qos_find_impl(ctx.qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);
	bps_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_BPS);
	SPDK_CU_ASSERT_FATAL(bps_bucket != NULL);
	CU_ASSERT(bps_bucket->refill_period_ticks == 1);
	bps_income = bps_bucket->income_per_refill;

	ut_late_open_channel(&ctx);
	bps_local_bucket = TAILQ_FIRST(&bps_bucket->local_buckets);
	SPDK_CU_ASSERT_FATAL(bps_local_bucket != NULL);

	ut_late_refill_with_queued_io(&ctx, 5);
	CU_ASSERT(TAILQ_EMPTY(&bps_local_bucket->queued_io));
	CU_ASSERT(ctx.global_bucket->late_allowance == 4 * ctx.income);
	CU_ASSERT(bps_bucket->late_allowance == 4 * bps_income);

	ut_late_teardown(&ctx);
}

/*
 * Once the income a late refill banked has been spent, on-time refills must
 * stop at the steady capacity while the allowance is still running down.
 */
static void
burst_qos_strict_late_allowance_spent(void)
{
	struct ut_late_ctx ctx;
	uint64_t income, i;

	ut_late_setup(&ctx);
	ut_late_open_channel(&ctx);
	income = ctx.income;

	/* The grant returned by the next refill banks the late income. */
	ut_late_refill_with_queued_io(&ctx, 5);
	CU_ASSERT(ctx.global_bucket->late_allowance == 4 * income);
	ut_advance_ticks(1);
	CU_ASSERT(ctx.global_bucket->steady_bucket.tokens ==
		  income + ctx.global_bucket->late_allowance);

	__atomic_store_n(&ctx.global_bucket->steady_bucket.tokens, 0, __ATOMIC_SEQ_CST);

	/* The first on-time refill adds one period either way. Later ones must
	 * not keep filling the allowance. The channel is kept active so that it
	 * does not return its grant as an idle one.
	 */
	for (i = 1; i <= 4; i++) {
		__atomic_store_n(&ctx.local_bucket->active, true, __ATOMIC_RELAXED);
		ut_advance_ticks(1);
		CU_ASSERT(ctx.global_bucket->late_allowance == 4 * income - (i + 1) * income / 2);
		CU_ASSERT(ctx.global_bucket->steady_bucket.tokens == income);
	}

	ut_late_teardown(&ctx);
}

/*
 * A channel with I/O queued keeps a late refill in its grant. The next refill
 * finds the queue empty and returns that grant, and the steady bucket holds it
 * up to the allowance.
 */
static void
burst_qos_strict_late_allowance_grant(void)
{
	struct ut_late_ctx ctx;
	uint64_t income;

	ut_late_setup(&ctx);
	ut_late_open_channel(&ctx);
	income = ctx.income;

	/* The queued I/O takes one token out of the grant and leaves the rest. */
	ut_late_refill_with_queued_io(&ctx, 5);
	CU_ASSERT(TAILQ_EMPTY(&ctx.local_bucket->queued_io));
	CU_ASSERT(ctx.global_bucket->late_allowance == 4 * income);
	CU_ASSERT(ctx.global_bucket->steady_bucket.tokens == 0);
	CU_ASSERT(ctx.local_bucket->refill_grant == 5 * income - 1);

	ut_advance_ticks(1);
	CU_ASSERT(ctx.global_bucket->late_allowance == 4 * income - income / 2);
	CU_ASSERT(ctx.global_bucket->steady_bucket.tokens ==
		  income + ctx.global_bucket->late_allowance);

	ut_late_teardown(&ctx);
}

/*
 * A burst_ready bucket starts full, so a burst is served without waiting for a
 * refill. This is what distinguishes it from strict mode.
 */
static void
burst_qos_burst_ready_mode(void)
{
	struct spdk_bdev_io bdev_io;
	struct spdk_bdev bdev = { .blocklen = 4096 };
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *global_bucket;
	struct spdk_io_channel *io_ch;
	struct spdk_bdev_qos_channel *qos_ch;
	struct spdk_bdev_qos_channel_impl *qos_ch_impl;
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_BURST_READY,
		.burst_size = 2000,
	};
	enum spdk_bdev_io_status status;
	uint64_t num_io;
	uint64_t i;
	int rc;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit(qos, &opts);
	CU_ASSERT(rc == 0);

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(global_bucket != NULL);

	/* The bucket holds burst_size and is pre-filled to it. */
	CU_ASSERT(global_bucket->mode == BDEV_QOS_MODE_BURST_READY);
	CU_ASSERT(global_bucket->steady_bucket.capacity == opts.burst_size);
	CU_ASSERT(global_bucket->steady_bucket.tokens == opts.burst_size);
	CU_ASSERT(global_bucket->burst_bucket.capacity == 0);

	io_ch = spdk_get_io_channel(qos);
	SPDK_CU_ASSERT_FATAL(io_ch != NULL);
	qos_ch = spdk_io_channel_get_ctx(io_ch);
	qos_ch_impl = spdk_bdev_qos_channel_find_impl(qos_ch, &bdev_burst_qos_if);
	SPDK_CU_ASSERT_FATAL(qos_ch_impl != NULL);

	/* More I/Os than a single refill covers are served straight away, so they
	 * can only have come from the pre-filled bucket.
	 */
	num_io = global_bucket->income_per_refill + 10;
	SPDK_CU_ASSERT_FATAL(num_io < opts.burst_size);

	for (i = 0; i < num_io; i++) {
		status = SPDK_BDEV_IO_STATUS_PENDING;
		bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
		bdev_qos_channel_impl_queue_io(qos_ch_impl, &bdev_io);
		CU_ASSERT(status == SPDK_BDEV_IO_STATUS_SUCCESS);
	}

	spdk_put_io_channel(io_ch);
	poll_threads();

	/* A refill late by more than burst_size worth of periods pays more than
	 * burst_size at once. With no channel, all of it reaches the steady bucket,
	 * which still holds no more than burst_size.
	 */
	__atomic_store_n(&global_bucket->steady_bucket.tokens, 0, __ATOMIC_SEQ_CST);
	num_io = opts.burst_size / global_bucket->income_per_refill + 2;
	ut_advance_ticks(global_bucket->refill_period_ticks * num_io);
	CU_ASSERT(global_bucket->steady_bucket.tokens == opts.burst_size);

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/*
 * An earned_burst bucket starts empty and saves the income it does not spend
 * into the burst bucket, then deploys those credits at up to
 * transfer_per_refill per refill.
 */
static void
burst_qos_earned_burst_mode(void)
{
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *global_bucket;
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_EARNED_BURST,
		.max_burst_rate = 3000,
		.max_burst_time_in_sec = 2,
	};
	struct bdev_burst_qos_limit_opts bad_opts;
	uint64_t saved, read_avg, read_burst, read_max;
	int rc;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit(qos, &opts);
	CU_ASSERT(rc == 0);

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(global_bucket != NULL);

	CU_ASSERT(global_bucket->mode == BDEV_QOS_MODE_EARNED_BURST);
	CU_ASSERT(global_bucket->steady_bucket.tokens == 0);

	/* The savings cover the excess over avg_rate for the whole burst. */
	CU_ASSERT(global_bucket->burst_bucket.capacity ==
		  (opts.max_burst_rate - opts.avg_rate) * opts.max_burst_time_in_sec);

	/* The steady bucket must hold one refill of income plus one refill worth
	 * of deployed credits, so that the peak rate can be sustained.
	 */
	CU_ASSERT(global_bucket->transfer_per_refill ==
		  (opts.max_burst_rate - opts.avg_rate) *
		  global_bucket->refill_period_ticks / UT_TICKS_PER_SEC);
	CU_ASSERT(global_bucket->steady_bucket.capacity ==
		  global_bucket->income_per_refill + global_bucket->transfer_per_refill);

	/* With no channel consuming anything, the income fills the steady bucket
	 * and the excess is saved in the burst bucket.
	 */
	ut_advance_ticks(global_bucket->refill_period_ticks * 4);

	CU_ASSERT(global_bucket->steady_bucket.tokens == global_bucket->steady_bucket.capacity);
	CU_ASSERT(global_bucket->burst_bucket.tokens > 0);

	/* Savings keep growing but never past the capacity of the burst bucket. */
	saved = global_bucket->burst_bucket.tokens;
	ut_advance_ticks(global_bucket->refill_period_ticks * 4);
	CU_ASSERT(global_bucket->burst_bucket.tokens > saved);
	CU_ASSERT(global_bucket->burst_bucket.tokens <= global_bucket->burst_bucket.capacity);

	ut_advance_ticks(UT_TICKS_PER_SEC * 4);
	CU_ASSERT(global_bucket->burst_bucket.tokens == global_bucket->burst_bucket.capacity);

	/* A burst cannot be slower than the average it is a burst above, and the
	 * rejection must leave the credits already saved where they are. Zeroing
	 * max_burst_time_in_sec on the way out would make the info path divide
	 * by zero.
	 */
	saved = global_bucket->steady_bucket.tokens;
	bad_opts = opts;
	bad_opts.max_burst_rate = opts.avg_rate - 1;
	rc = ut_set_limit(qos, &bad_opts);
	CU_ASSERT(rc == -EINVAL);
	CU_ASSERT(global_bucket->mode == BDEV_QOS_MODE_EARNED_BURST);
	CU_ASSERT(global_bucket->avg_rate == opts.avg_rate);
	CU_ASSERT(global_bucket->max_burst_time_in_sec == opts.max_burst_time_in_sec);
	CU_ASSERT(global_bucket->burst_bucket.capacity ==
		  (opts.max_burst_rate - opts.avg_rate) * opts.max_burst_time_in_sec);
	CU_ASSERT(global_bucket->steady_bucket.tokens == saved);

	global_token_bucket_get_limit(global_bucket, &read_avg, &read_burst, &read_max);
	CU_ASSERT(read_avg == opts.avg_rate);
	CU_ASSERT(read_max == opts.max_burst_rate);

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/*
 * earned_burst with max_burst_rate equal to avg_rate has no burst bucket, so a
 * late refill that finds I/O throttled leaves the steady bucket above its
 * capacity, like strict mode. A later refill that the local buckets absorb
 * entirely adds nothing to the steady bucket but must still clamp it back.
 */
static void
burst_qos_earned_burst_no_burst_bucket(void)
{
	struct spdk_bdev_io bdev_io;
	struct spdk_bdev bdev = { .blocklen = 4096 };
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *global_bucket;
	struct local_token_bucket *local_bucket;
	struct spdk_io_channel *io_ch;
	struct spdk_bdev_qos_channel *qos_ch;
	struct spdk_bdev_qos_channel_impl *qos_ch_impl;
	enum spdk_bdev_io_status status;
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 10000,
		.qos_mode = BDEV_QOS_MODE_EARNED_BURST,
		.max_burst_rate = 10000,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 1,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	uint64_t income, i;
	int rc;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit_opts(qos, &opts);
	CU_ASSERT(rc == 0);

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(global_bucket != NULL);
	CU_ASSERT(global_bucket->burst_bucket.capacity == 0);
	CU_ASSERT(global_bucket->refill_period_ticks == 1);
	income = global_bucket->income_per_refill;
	CU_ASSERT(income == 100);
	CU_ASSERT(global_bucket->steady_bucket.capacity == income);

	io_ch = spdk_get_io_channel(qos);
	SPDK_CU_ASSERT_FATAL(io_ch != NULL);
	qos_ch = spdk_io_channel_get_ctx(io_ch);
	qos_ch_impl = spdk_bdev_qos_channel_find_impl(qos_ch, &bdev_burst_qos_if);
	SPDK_CU_ASSERT_FATAL(qos_ch_impl != NULL);
	local_bucket = TAILQ_FIRST(&global_bucket->local_buckets);
	SPDK_CU_ASSERT_FATAL(local_bucket != NULL);

	/* An I/O throttled through a refill late by 5 periods leaves the rest of
	 * that refill in the grant. The next refill returns the grant, and the
	 * steady bucket holds it above its capacity.
	 */
	status = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
	bdev_qos_channel_impl_queue_io(qos_ch_impl, &bdev_io);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_PENDING);
	ut_advance_ticks(5);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_SUCCESS);
	ut_advance_ticks(1);
	CU_ASSERT(global_bucket->steady_bucket.tokens > income);

	/* The local bucket now absorbs all of its share, so the refills add
	 * nothing to the steady bucket.
	 */
	__atomic_store_n(&local_bucket->capacity, UINT64_MAX, __ATOMIC_RELAXED);
	for (i = 0; i < 9; i++) {
		ut_advance_ticks(1);
	}
	CU_ASSERT(global_bucket->steady_bucket.tokens == income);

	spdk_put_io_channel(io_ch);
	poll_threads();

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/*
 * The refill period is derived in whole ticks, and is stretched until a single
 * refill covers the guaranteed share of every core. The income follows from the
 * period, so the enforced rate stays at avg_rate either way.
 */
static void
burst_qos_refill_period(void)
{
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *global_bucket;
	struct bdev_burst_qos_limit_opts opts;
	uint64_t batch_demand, expected_ticks;
	int rc;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(global_bucket != NULL);

	/*
	 * A guarantee small enough to be covered by a single tick of income
	 * leaves the requested period alone.
	 */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 100000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 8,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	rc = -1;
	bdev_burst_qos_set_limit_json(qos, &opts, set_limit_done, &rc);
	poll_threads();
	CU_ASSERT(rc == 0);

	CU_ASSERT(global_bucket->refill_period_ticks == 1);
	CU_ASSERT(global_bucket->income_per_refill == opts.avg_rate / UT_TICKS_PER_SEC);

	/*
	 * A guarantee that one tick of income cannot cover stretches the period
	 * until it can, rounded up so the guarantee is never short.
	 */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 64,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	rc = -1;
	bdev_burst_qos_set_limit_json(qos, &opts, set_limit_done, &rc);
	poll_threads();
	CU_ASSERT(rc == 0);

	batch_demand = opts.per_core_guaranteed_refill * UT_NUM_CORES;
	expected_ticks = spdk_divide_round_up(batch_demand * UT_TICKS_PER_SEC, opts.avg_rate);

	CU_ASSERT(global_bucket->refill_period_ticks == expected_ticks);
	CU_ASSERT(global_bucket->refill_period_ticks > 1);

	/* One refill now covers the guarantee of every core. */
	CU_ASSERT(global_bucket->income_per_refill >= batch_demand);

	/* The income still matches avg_rate over the period. */
	CU_ASSERT(global_bucket->income_per_refill ==
		  opts.avg_rate * global_bucket->refill_period_ticks / UT_TICKS_PER_SEC);

	/*
	 * A guarantee no refill period can cover is clamped at one second rather
	 * than growing without bound.
	 */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 100000,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	rc = -1;
	bdev_burst_qos_set_limit_json(qos, &opts, set_limit_done, &rc);
	poll_threads();
	CU_ASSERT(rc == 0);

	CU_ASSERT(global_bucket->refill_period_ticks == UT_TICKS_PER_SEC);

	/*
	 * A period shorter than a tick is rounded up to one, because a tick is
	 * the finest granularity the refill poller can deliver.
	 */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 100000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = 1,
		.per_core_guaranteed_refill = 8,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	rc = -1;
	bdev_burst_qos_set_limit_json(qos, &opts, set_limit_done, &rc);
	poll_threads();
	CU_ASSERT(rc == 0);

	CU_ASSERT(global_bucket->refill_period_ticks == 1);

	/*
	 * A period too short for one token per refill is rejected, and the limit
	 * in place is kept. 1000 IOPS needs a period of at least 1 ms.
	 */
	g_qos_opts.tick_period_us = 100;
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = 900,
		.per_core_guaranteed_refill = 1,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	rc = 0;
	bdev_burst_qos_set_limit_json(qos, &opts, set_limit_done, &rc);
	poll_threads();
	CU_ASSERT(rc == -EINVAL);

	CU_ASSERT(global_bucket->avg_rate == 100000);
	CU_ASSERT(global_bucket->refill_period_ticks == 1);

	opts.refill_period_us = 1000;
	rc = -1;
	bdev_burst_qos_set_limit_json(qos, &opts, set_limit_done, &rc);
	poll_threads();
	CU_ASSERT(rc == 0);

	CU_ASSERT(global_bucket->avg_rate == 1000);
	CU_ASSERT(global_bucket->income_per_refill >= 1);
	g_qos_opts.tick_period_us = UT_TICK_US;

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/*
 * The parameters defaulted per metric are substituted by the RPC entry point,
 * and the rest are validated before any bucket state is changed.
 */
static void
burst_qos_set_limit_params(void)
{
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *iops_bucket, *bps_bucket;
	struct bdev_burst_qos_limit_opts opts;
	struct spdk_bdev_io bdev_io;
	struct spdk_bdev bdev = { .blocklen = 4096 };
	struct spdk_io_channel *io_ch;
	struct spdk_bdev_qos_channel *qos_ch;
	struct spdk_bdev_qos_channel_impl *qos_ch_impl;
	enum spdk_bdev_io_status status;
	uint64_t avg_rate, burst_size, max_burst_rate;
	int rc;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	iops_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(iops_bucket != NULL);
	bps_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_BPS);
	SPDK_CU_ASSERT_FATAL(bps_bucket != NULL);

	/*
	 * A disabled bucket lets I/O through. Rejecting an earned burst here must
	 * leave it disabled: publishing avg_rate while the steady capacity is
	 * still 0 would queue every later I/O with nothing to complete it.
	 */
	io_ch = spdk_get_io_channel(qos);
	SPDK_CU_ASSERT_FATAL(io_ch != NULL);
	qos_ch = spdk_io_channel_get_ctx(io_ch);
	qos_ch_impl = spdk_bdev_qos_channel_find_impl(qos_ch, &bdev_burst_qos_if);
	SPDK_CU_ASSERT_FATAL(qos_ch_impl != NULL);

	status = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
	bdev_qos_channel_impl_queue_io(qos_ch_impl, &bdev_io);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_SUCCESS);

	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_EARNED_BURST,
		.max_burst_rate = 1,
	};
	rc = ut_set_limit(qos, &opts);
	CU_ASSERT(rc == -EINVAL);
	CU_ASSERT(iops_bucket->mode == BDEV_QOS_MODE_STRICT);
	CU_ASSERT(iops_bucket->avg_rate == UINT64_MAX);
	CU_ASSERT(iops_bucket->steady_bucket.capacity == 0);

	status = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
	bdev_qos_channel_impl_queue_io(qos_ch_impl, &bdev_io);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_SUCCESS);

	spdk_put_io_channel(io_ch);
	poll_threads();

	/* An IOPS metric takes the I/O defaults. */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
	};
	rc = ut_set_limit(qos, &opts);
	CU_ASSERT(rc == 0);

	CU_ASSERT(iops_bucket->max_withdraw_batch_size == g_qos_opts.max_io_withdraw_batch_size);
	CU_ASSERT(iops_bucket->additive_increase_step == g_qos_opts.io_additive_increase_step);
	CU_ASSERT(iops_bucket->per_core_guaranteed_refill == 0);
	CU_ASSERT(iops_bucket->min_withdraw_batch_size == BDEV_QOS_MIN_IO_WITHDRAW_BATCH_SIZE);

	/*
	 * A batch the metric cannot serve is rejected before the mode is stored.
	 * This bucket is strict, so max_burst_time_in_sec is 0, and storing
	 * earned_burst anyway would make the info path divide by zero.
	 */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_EARNED_BURST,
		.max_burst_rate = 2000,
		.per_core_guaranteed_refill = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.max_withdraw_batch_size = 0,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	rc = -1;
	bdev_burst_qos_set_limit_json(qos, &opts, set_limit_done, &rc);
	poll_threads();
	CU_ASSERT(rc == -EINVAL);
	CU_ASSERT(iops_bucket->mode == BDEV_QOS_MODE_STRICT);
	CU_ASSERT(iops_bucket->avg_rate == 1000);
	CU_ASSERT(iops_bucket->max_burst_time_in_sec == 0);

	global_token_bucket_get_limit(iops_bucket, &avg_rate, &burst_size, &max_burst_rate);
	CU_ASSERT(avg_rate == 1000);
	CU_ASSERT(max_burst_rate == 0);

	/* A bandwidth metric takes the byte defaults instead. */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_BPS,
		.avg_rate = 8,
		.qos_mode = BDEV_QOS_MODE_STRICT,
	};
	rc = ut_set_limit(qos, &opts);
	CU_ASSERT(rc == 0);

	CU_ASSERT(bps_bucket->per_core_guaranteed_refill == 0);
	CU_ASSERT(bps_bucket->max_withdraw_batch_size == g_qos_opts.max_byte_withdraw_batch_size);
	CU_ASSERT(bps_bucket->additive_increase_step == g_qos_opts.byte_additive_increase_step);
	CU_ASSERT(bps_bucket->min_withdraw_batch_size == BDEV_QOS_MIN_BYTE_WITHDRAW_BATCH_SIZE);

	/* A bandwidth rate is given in megabytes but held in bytes. */
	CU_ASSERT(bps_bucket->avg_rate == 8 * 1024 * 1024);

	/* The burst cap is given in the same mebibytes. An omitted cap is one
	 * second of the average, already in bytes, so it must not be scaled again.
	 */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_BPS,
		.avg_rate = 8,
		.qos_mode = BDEV_QOS_MODE_BURST_READY,
		.burst_size = 16,
	};
	rc = ut_set_limit(qos, &opts);
	CU_ASSERT(rc == 0);
	CU_ASSERT(bps_bucket->steady_bucket.capacity == 16ULL * 1024 * 1024);
	CU_ASSERT(bps_bucket->steady_bucket.tokens == 16ULL * 1024 * 1024);

	global_token_bucket_get_limit(bps_bucket, &avg_rate, &burst_size, &max_burst_rate);
	CU_ASSERT(avg_rate == 8);
	CU_ASSERT(burst_size == 16);

	opts.burst_size = 0;
	rc = ut_set_limit(qos, &opts);
	CU_ASSERT(rc == 0);
	CU_ASSERT(bps_bucket->steady_bucket.capacity == 8ULL * 1024 * 1024);

	global_token_bucket_get_limit(bps_bucket, &avg_rate, &burst_size, &max_burst_rate);
	CU_ASSERT(burst_size == 8);

	/* A guarantee given explicitly is kept, and 0 shares the refills by demand
	 * as an omitted one does.
	 */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.per_core_guaranteed_refill = 16,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	rc = -1;
	bdev_burst_qos_set_limit_json(qos, &opts, set_limit_done, &rc);
	poll_threads();
	CU_ASSERT(rc == 0);
	CU_ASSERT(iops_bucket->per_core_guaranteed_refill == 16);

	opts.per_core_guaranteed_refill = 0;
	rc = -1;
	bdev_burst_qos_set_limit_json(qos, &opts, set_limit_done, &rc);
	poll_threads();
	CU_ASSERT(rc == 0);
	CU_ASSERT(iops_bucket->per_core_guaranteed_refill == 0);
	/* An omitted refill period is 100 ms. */
	CU_ASSERT(iops_bucket->refill_period_ticks == 100000 / UT_TICK_US);

	/* A batch smaller than the minimum of the metric could not serve one I/O. */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_BPS,
		.avg_rate = 8,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.per_core_guaranteed_refill = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.max_withdraw_batch_size = BDEV_QOS_MIN_BYTE_WITHDRAW_BATCH_SIZE - 1,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	rc = -1;
	bdev_burst_qos_set_limit_json(qos, &opts, set_limit_done, &rc);
	poll_threads();
	CU_ASSERT(rc == -EINVAL);

	/* A step of zero would never grow the batch, and a step above the maximum
	 * would overshoot it on the first increase.
	 */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.per_core_guaranteed_refill = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = 0,
	};
	rc = -1;
	bdev_burst_qos_set_limit_json(qos, &opts, set_limit_done, &rc);
	poll_threads();
	CU_ASSERT(rc == -EINVAL);

	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.per_core_guaranteed_refill = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.max_withdraw_batch_size = 16,
		.additive_increase_step = 17,
	};
	rc = -1;
	bdev_burst_qos_set_limit_json(qos, &opts, set_limit_done, &rc);
	poll_threads();
	CU_ASSERT(rc == -EINVAL);

	/* An unknown mode is rejected. */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = (enum bdev_qos_mode)(BDEV_QOS_MODE_EARNED_BURST + 1),
	};
	rc = ut_set_limit(qos, &opts);
	CU_ASSERT(rc == -EINVAL);

	/* An unknown metric has no bucket to configure. */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_NUM_METRICS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
	};
	rc = ut_set_limit(qos, &opts);
	CU_ASSERT(rc == -EINVAL);

	/* A rate of zero disables the metric rather than being rejected. */
	opts = (struct bdev_burst_qos_limit_opts) {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 0,
		.qos_mode = BDEV_QOS_MODE_STRICT,
	};
	rc = ut_set_limit(qos, &opts);
	CU_ASSERT(rc == 0);
	CU_ASSERT(iops_bucket->avg_rate == UINT64_MAX);

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

static void
get_stats_done(void *cb_arg, const struct bdev_burst_qos_stats *stats, int status)
{
	struct bdev_burst_qos_stats *out = cb_arg;

	SPDK_CU_ASSERT_FATAL(status == 0);
	SPDK_CU_ASSERT_FATAL(stats != NULL);

	*out = *stats;
}

static void
ut_get_stats(struct spdk_bdev_qos *qos, struct bdev_burst_qos_stats *stats)
{
	memset(stats, 0, sizeof(*stats));

	bdev_burst_qos_get_stats(qos, get_stats_done, stats);
	poll_threads();
}

/*
 * Throttle counters accumulate per metric while I/O waits, and survive the
 * channel they were collected on being torn down.
 */
static void
burst_qos_get_stats(void)
{
	struct spdk_bdev_io bdev_io;
	struct spdk_bdev bdev = { .blocklen = 4096 };
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *global_bucket;
	struct spdk_io_channel *io_ch;
	struct spdk_bdev_qos_channel *qos_ch;
	struct spdk_bdev_qos_channel_impl *qos_ch_impl;
	struct bdev_burst_qos_stats stats;
	/* A refill period longer than a tick keeps the I/O queued between the steps. */
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.per_core_guaranteed_refill = 64,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	uint64_t events, ticks;
	enum spdk_bdev_io_status status;
	int rc;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit_opts(qos, &opts);
	CU_ASSERT(rc == 0);

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(global_bucket != NULL);

	/* Nothing has been throttled yet. */
	ut_get_stats(qos, &stats);
	CU_ASSERT(stats.ticks_rate == spdk_get_ticks_hz());
	CU_ASSERT(stats.metrics[BDEV_QOS_RW_IOPS].throttled_events == 0);
	CU_ASSERT(stats.metrics[BDEV_QOS_RW_IOPS].throttled_ticks == 0);

	io_ch = spdk_get_io_channel(qos);
	SPDK_CU_ASSERT_FATAL(io_ch != NULL);
	qos_ch = spdk_io_channel_get_ctx(io_ch);
	qos_ch_impl = spdk_bdev_qos_channel_find_impl(qos_ch, &bdev_burst_qos_if);
	SPDK_CU_ASSERT_FATAL(qos_ch_impl != NULL);

	/* The strict bucket starts empty, so this I/O is throttled. */
	status = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
	bdev_qos_channel_impl_queue_io(qos_ch_impl, &bdev_io);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_PENDING);

	ut_get_stats(qos, &stats);
	CU_ASSERT(stats.metrics[BDEV_QOS_RW_IOPS].throttled_events == 1);

	/* Only the metric that throttled is counted. */
	CU_ASSERT(stats.metrics[BDEV_QOS_RW_BPS].throttled_events == 0);

	/* Time spent waiting is reported while the I/O is still queued. */
	spdk_delay_us(UT_TICK_US);
	ut_get_stats(qos, &stats);
	CU_ASSERT(stats.metrics[BDEV_QOS_RW_IOPS].throttled_ticks >= UT_TICK_US);

	/* Let the refill release the I/O and stop counting throttled ticks. */
	ut_advance_ticks(global_bucket->refill_period_ticks);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_SUCCESS);

	ut_get_stats(qos, &stats);
	events = stats.metrics[BDEV_QOS_RW_IOPS].throttled_events;
	ticks = stats.metrics[BDEV_QOS_RW_IOPS].throttled_ticks;
	CU_ASSERT(events == 1);
	CU_ASSERT(ticks > 0);

	/* Aborting the queued I/O must stop counting throttled ticks too, or they keep
	 * growing on every read even though nothing is waiting. The refill above
	 * left the bucket with tokens, so spend them until one I/O is queued.
	 */
	status = SPDK_BDEV_IO_STATUS_PENDING;
	while (status == SPDK_BDEV_IO_STATUS_SUCCESS || status == SPDK_BDEV_IO_STATUS_PENDING) {
		status = SPDK_BDEV_IO_STATUS_PENDING;
		bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
		bdev_qos_channel_impl_queue_io(qos_ch_impl, &bdev_io);
		if (status == SPDK_BDEV_IO_STATUS_PENDING) {
			break;
		}
	}
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_PENDING);

	CU_ASSERT(bdev_burst_qos_channel_abort_queued_io(qos_ch_impl, &bdev_io) == true);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_ABORTED);

	ut_get_stats(qos, &stats);
	ticks = stats.metrics[BDEV_QOS_RW_IOPS].throttled_ticks;

	spdk_delay_us(UT_TICK_US);
	ut_get_stats(qos, &stats);
	CU_ASSERT(stats.metrics[BDEV_QOS_RW_IOPS].throttled_ticks == ticks);

	/* Same when the whole queue is dropped without a retry. */
	status = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
	bdev_qos_channel_impl_queue_io(qos_ch_impl, &bdev_io);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_PENDING);

	bdev_burst_qos_channel_abort_all_queued_io(qos_ch_impl, NULL);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_ABORTED);

	ut_get_stats(qos, &stats);
	ticks = stats.metrics[BDEV_QOS_RW_IOPS].throttled_ticks;

	spdk_delay_us(UT_TICK_US);
	ut_get_stats(qos, &stats);
	CU_ASSERT(stats.metrics[BDEV_QOS_RW_IOPS].throttled_ticks == ticks);

	/* And when the queued I/O is unblocked instead of aborted. */
	status = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
	bdev_qos_channel_impl_queue_io(qos_ch_impl, &bdev_io);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_PENDING);

	bdev_burst_qos_channel_unblock_all_queued_io(qos_ch_impl, NULL);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_SUCCESS);

	ut_get_stats(qos, &stats);
	ticks = stats.metrics[BDEV_QOS_RW_IOPS].throttled_ticks;

	spdk_delay_us(UT_TICK_US);
	ut_get_stats(qos, &stats);
	CU_ASSERT(stats.metrics[BDEV_QOS_RW_IOPS].throttled_ticks == ticks);

	/* Tearing the channel down retains what it counted. */
	ut_get_stats(qos, &stats);
	events = stats.metrics[BDEV_QOS_RW_IOPS].throttled_events;
	ticks = stats.metrics[BDEV_QOS_RW_IOPS].throttled_ticks;

	spdk_put_io_channel(io_ch);
	poll_threads();

	ut_get_stats(qos, &stats);
	CU_ASSERT(stats.metrics[BDEV_QOS_RW_IOPS].throttled_events == events);
	CU_ASSERT(stats.metrics[BDEV_QOS_RW_IOPS].throttled_ticks == ticks);

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/*
 * The drain serves channels round-robin and remembers where it stopped. Destroying
 * that channel must move the mark to the one after it. Resetting the mark instead
 * starts the next drain at the head again, so the channels already served are served
 * once more while the ones not yet reached keep waiting.
 */
static void
burst_qos_drain_cursor(void)
{
	struct spdk_bdev_io io[3], io_again;
	struct spdk_bdev bdev = { .blocklen = 4096 };
	struct spdk_bdev_qos *qos[3];
	struct global_token_bucket *bucket[3];
	struct spdk_io_channel *io_ch[3], *pg_ch;
	struct spdk_bdev_qos_channel *qos_ch;
	struct spdk_bdev_qos_channel_impl *impl[3];
	struct bdev_burst_qos_poll_group *bgroup;
	struct bdev_burst_qos_channel *ch_c;
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
	};
	enum spdk_bdev_io_status status[3], status_again;
	const char *name[3] = {"ut_qos_a", "ut_qos_b", "ut_qos_c"};
	uint64_t saved_budget;
	int i, rc;

	set_thread(0);

	bdev_burst_qos_library_init();

	/* One I/O per call, so the drain stops on a channel instead of finishing. */
	saved_budget = g_qos_opts.retry_budget;
	g_qos_opts.retry_budget = 1;

	for (i = 0; i < 3; i++) {
		struct spdk_bdev_qos_impl *qos_impl;

		qos[i] = bdev_qos_create(name[i]);
		qos_impl = bdev_burst_qos_find_impl(qos[i]);
		SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

		rc = ut_set_limit(qos[i], &opts);
		SPDK_CU_ASSERT_FATAL(rc == 0);

		bucket[i] = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
		SPDK_CU_ASSERT_FATAL(bucket[i] != NULL);

		io_ch[i] = spdk_get_io_channel(qos[i]);
		SPDK_CU_ASSERT_FATAL(io_ch[i] != NULL);
		qos_ch = spdk_io_channel_get_ctx(io_ch[i]);
		impl[i] = spdk_bdev_qos_channel_find_impl(qos_ch, &bdev_burst_qos_if);
		SPDK_CU_ASSERT_FATAL(impl[i] != NULL);
	}

	pg_ch = spdk_get_io_channel(&g_qos_mgr);
	SPDK_CU_ASSERT_FATAL(pg_ch != NULL);
	bgroup = spdk_io_channel_get_ctx(pg_ch);

	/* The buckets start empty, so each of these is queued. */
	for (i = 0; i < 3; i++) {
		status[i] = SPDK_BDEV_IO_STATUS_PENDING;
		bdev_io_init(&io[i], &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status[i], io_during_io_done);
		bdev_qos_channel_impl_queue_io(impl[i], &io[i]);
		SPDK_CU_ASSERT_FATAL(status[i] == SPDK_BDEV_IO_STATUS_PENDING);
	}

	for (i = 0; i < 3; i++) {
		__atomic_store_n(&bucket[i]->steady_bucket.tokens, 1000000, __ATOMIC_RELAXED);
	}

	/* Serves A and stops on A. */
	bdev_burst_qos_poll_group_drain_queued_io(bgroup);
	CU_ASSERT(status[0] == SPDK_BDEV_IO_STATUS_SUCCESS);
	CU_ASSERT(status[1] == SPDK_BDEV_IO_STATUS_PENDING);

	/* A is empty, so this serves B and stops on B. */
	bdev_burst_qos_poll_group_drain_queued_io(bgroup);
	CU_ASSERT(status[1] == SPDK_BDEV_IO_STATUS_SUCCESS);
	CU_ASSERT(status[2] == SPDK_BDEV_IO_STATUS_PENDING);
	CU_ASSERT(bgroup->next_ch == bdev_burst_qos_channel(impl[1]));

	/* Queue on A again, with the bucket emptied so the I/O waits. */
	__atomic_store_n(&bucket[0]->steady_bucket.tokens, 0, __ATOMIC_RELAXED);
	status_again = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&io_again, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status_again, io_during_io_done);
	bdev_qos_channel_impl_queue_io(impl[0], &io_again);
	SPDK_CU_ASSERT_FATAL(status_again == SPDK_BDEV_IO_STATUS_PENDING);
	__atomic_store_n(&bucket[0]->steady_bucket.tokens, 1000000, __ATOMIC_RELAXED);

	/* Destroying B moves the mark to C. */
	ch_c = bdev_burst_qos_channel(impl[2]);
	spdk_put_io_channel(io_ch[1]);
	poll_threads();
	CU_ASSERT(bgroup->next_ch == ch_c);

	/* The next drain serves C. A's new I/O is still waiting. */
	bdev_burst_qos_poll_group_drain_queued_io(bgroup);
	CU_ASSERT(status[2] == SPDK_BDEV_IO_STATUS_SUCCESS);
	CU_ASSERT(status_again == SPDK_BDEV_IO_STATUS_PENDING);

	g_qos_opts.retry_budget = saved_budget;

	spdk_put_io_channel(pg_ch);
	spdk_put_io_channel(io_ch[0]);
	spdk_put_io_channel(io_ch[2]);
	poll_threads();

	for (i = 0; i < 3; i++) {
		bdev_qos_destroy(qos[i]);
	}
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/* Saturate at the cap without wrapping. */
static void
burst_qos_add_capped(void)
{
	uint64_t value, overflow;

	value = 10;
	overflow = atomic_add_capped(&value, 5, 20);
	CU_ASSERT(value == 15);
	CU_ASSERT(overflow == 0);

	value = 10;
	overflow = atomic_add_capped(&value, 15, 20);
	CU_ASSERT(value == 20);
	CU_ASSERT(overflow == 5);

	value = 20;
	overflow = atomic_add_capped(&value, 5, 20);
	CU_ASSERT(value == 20);
	CU_ASSERT(overflow == 5);

	value = UINT64_MAX - 10;
	overflow = atomic_add_capped(&value, 30, UINT64_MAX);
	CU_ASSERT(value == UINT64_MAX);
	CU_ASSERT(overflow == 20);

	/* Already past the cap: clamp, and report the excess together with the add. */
	value = 25;
	overflow = atomic_add_capped(&value, 5, 20);
	CU_ASSERT(value == 20);
	CU_ASSERT(overflow == 10);
}

struct ut_idle_ch {
	uint32_t				thread;
	struct spdk_io_channel			*io_ch;
	struct spdk_bdev_qos_channel_impl	*impl;
	struct local_token_bucket		*local_bucket;
};

static void
ut_idle_open_channel(struct spdk_bdev_qos *qos, struct ut_idle_ch *ch, uint32_t thread)
{
	struct spdk_bdev_qos_channel *qos_ch;

	ch->thread = thread;
	set_thread(thread);
	ch->io_ch = spdk_get_io_channel(qos);
	SPDK_CU_ASSERT_FATAL(ch->io_ch != NULL);
	qos_ch = spdk_io_channel_get_ctx(ch->io_ch);
	ch->impl = spdk_bdev_qos_channel_find_impl(qos_ch, &bdev_burst_qos_if);
	SPDK_CU_ASSERT_FATAL(ch->impl != NULL);
	ch->local_bucket = &bdev_burst_qos_channel(ch->impl)->local_buckets[BDEV_QOS_RW_IOPS];
	set_thread(0);
}

static void
ut_idle_close_channel(struct ut_idle_ch *ch)
{
	set_thread(ch->thread);
	spdk_put_io_channel(ch->io_ch);
	set_thread(0);
	poll_threads();
}

/*
 * Submit an I/O with nothing cached locally, so that it has to claim or
 * withdraw tokens. An I/O that has to wait is aborted.
 */
static void
ut_idle_submit(struct ut_idle_ch *ch)
{
	struct spdk_bdev_io bdev_io;
	struct spdk_bdev bdev = { .blocklen = 4096 };
	enum spdk_bdev_io_status status;

	set_thread(ch->thread);
	ch->local_bucket->tokens = 0;
	status = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
	bdev_qos_channel_impl_queue_io(ch->impl, &bdev_io);
	if (status == SPDK_BDEV_IO_STATUS_PENDING) {
		CU_ASSERT(bdev_burst_qos_channel_abort_queued_io(ch->impl, &bdev_io) == true);
	}
	set_thread(0);
}

/*
 * A local bucket that neither claims nor withdraws tokens for
 * BDEV_QOS_IDLE_REFILLS refills becomes idle. It returns its grant and gets no
 * share of the refills, which go to the active local bucket instead. Its next
 * I/O makes it active again.
 */
static void
burst_qos_idle_local_bucket(void)
{
	struct spdk_bdev_io bdev_io;
	struct spdk_bdev bdev = { .blocklen = 4096 };
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *global_bucket;
	struct ut_idle_ch ch[2];
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 10000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 8,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	enum spdk_bdev_io_status status;
	uint64_t income, i;
	int rc;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit_opts(qos, &opts);
	CU_ASSERT(rc == 0);

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(global_bucket != NULL);
	CU_ASSERT(global_bucket->refill_period_ticks == 1);
	income = global_bucket->income_per_refill;
	CU_ASSERT(income == 100);

	ut_idle_open_channel(qos, &ch[0], 0);
	ut_idle_open_channel(qos, &ch[1], 1);
	CU_ASSERT(global_bucket->num_active_buckets == 2);

	/* The quiet channel keeps its guarantee until the last refill before it
	 * becomes idle.
	 */
	for (i = 1; i < BDEV_QOS_IDLE_REFILLS; i++) {
		ut_idle_submit(&ch[0]);
		ut_advance_ticks(1);
		CU_ASSERT(global_bucket->num_active_buckets == 2);
		CU_ASSERT(!local_token_bucket_is_idle(ch[1].local_bucket));
	}
	CU_ASSERT(ch[1].local_bucket->refill_grant == opts.per_core_guaranteed_refill);

	ut_idle_submit(&ch[0]);
	ut_advance_ticks(1);
	CU_ASSERT(global_bucket->num_active_buckets == 1);
	CU_ASSERT(!local_token_bucket_is_idle(ch[0].local_bucket));
	CU_ASSERT(local_token_bucket_is_idle(ch[1].local_bucket));
	CU_ASSERT(ch[1].local_bucket->refill_grant == 0);

	/* The whole income goes to the active channel. Its capacity is lifted to
	 * see the share it gets.
	 */
	__atomic_store_n(&ch[0].local_bucket->capacity, UINT64_MAX, __ATOMIC_RELAXED);
	ut_idle_submit(&ch[0]);
	__atomic_store_n(&ch[0].local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
	ut_advance_ticks(1);
	CU_ASSERT(ch[0].local_bucket->refill_grant == income);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 0);

	/* An I/O wakes the idle channel up, at the latest at the next refill. */
	set_thread(1);
	ch[1].local_bucket->tokens = 0;
	status = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
	bdev_qos_channel_impl_queue_io(ch[1].impl, &bdev_io);
	set_thread(0);

	ut_idle_submit(&ch[0]);
	__atomic_store_n(&ch[0].local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
	ut_advance_ticks(1);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_SUCCESS);
	CU_ASSERT(global_bucket->num_active_buckets == 2);
	CU_ASSERT(!local_token_bucket_is_idle(ch[1].local_bucket));
	CU_ASSERT(ch[0].local_bucket->refill_grant == income / 2);

	ut_idle_close_channel(&ch[0]);
	ut_idle_close_channel(&ch[1]);

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/*
 * The refill period is derived for every core when the limit is set, and idle
 * cores do not change it.
 */
static void
burst_qos_idle_refill_period(void)
{
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *global_bucket;
	struct ut_idle_ch ch[2];
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 1000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 64,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	uint64_t all_cores_ticks, income, i;
	int rc;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit_opts(qos, &opts);
	CU_ASSERT(rc == 0);

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(global_bucket != NULL);

	all_cores_ticks = spdk_divide_round_up(opts.per_core_guaranteed_refill * UT_NUM_CORES *
					       UT_TICKS_PER_SEC, opts.avg_rate);
	SPDK_CU_ASSERT_FATAL(all_cores_ticks > 1);
	CU_ASSERT(global_bucket->refill_period_ticks == all_cores_ticks);
	income = global_bucket->income_per_refill;

	ut_idle_open_channel(qos, &ch[0], 0);
	ut_idle_open_channel(qos, &ch[1], 1);

	/* Both channels are active until the quiet one becomes idle. */
	for (i = 1; i <= BDEV_QOS_IDLE_REFILLS; i++) {
		CU_ASSERT(global_bucket->refill_period_ticks == all_cores_ticks);
		ut_idle_submit(&ch[0]);
		ut_advance_ticks(global_bucket->refill_period_ticks);
	}
	CU_ASSERT(global_bucket->num_active_buckets == 1);
	CU_ASSERT(global_bucket->refill_period_ticks == all_cores_ticks);
	CU_ASSERT(global_bucket->income_per_refill == income);

	for (i = 0; i <= BDEV_QOS_IDLE_REFILLS; i++) {
		ut_advance_ticks(global_bucket->refill_period_ticks);
	}
	CU_ASSERT(global_bucket->num_active_buckets == 0);
	CU_ASSERT(global_bucket->refill_period_ticks == all_cores_ticks);
	CU_ASSERT(global_bucket->income_per_refill == income);

	ut_idle_close_channel(&ch[0]);
	ut_idle_close_channel(&ch[1]);

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/* Let the channels take tokens, then run one refill with empty grants and an
 * empty steady bucket.
 */
static void
ut_demand_refill(struct global_token_bucket *global_bucket, struct ut_idle_ch *ch,
		 uint64_t taken0, uint64_t taken1)
{
	uint64_t taken[2] = {taken0, taken1};
	int i;

	for (i = 0; i < 2; i++) {
		ch[i].local_bucket->taken += taken[i];
		__atomic_store_n(&ch[i].local_bucket->active, true, __ATOMIC_RELAXED);
		__atomic_store_n(&ch[i].local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&global_bucket->steady_bucket.tokens, 0, __ATOMIC_RELAXED);
	g_qos_mgr.ticks++;
	global_token_bucket_refill(global_bucket);
}

/*
 * Without a per-core guarantee, a refill of 100 is shared by demand. A channel
 * without I/O queued gets its demand with a quarter of it and one I/O, but at
 * most an even share of 50. The channels with I/O queued split what is left,
 * which goes to the global bucket otherwise. The demand rises at once and
 * falls by a quarter of the difference per refill, but not while I/O is
 * queued, when a channel takes what it gets. A grant is capped at the
 * share of one period, so neither what a channel did not spend nor the income
 * a late refill pays piles up, and the steady bucket clamps them. A new limit
 * and a closed channel do not leave tokens behind in the grants.
 */
static void
burst_qos_share_by_demand(void)
{
	struct spdk_bdev_io queued[2] = {};
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *global_bucket;
	struct ut_idle_ch ch[2];
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 10000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 0,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	int rc, i;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit_opts(qos, &opts);
	CU_ASSERT(rc == 0);

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(global_bucket != NULL);
	CU_ASSERT(global_bucket->refill_period_ticks == 1);
	CU_ASSERT(global_bucket->income_per_refill == 100);

	ut_idle_open_channel(qos, &ch[0], 0);
	ut_idle_open_channel(qos, &ch[1], 1);

	/* 10 + 2 + 1 and 30 + 7 + 1, and the other 49 go to the global bucket. */
	ut_demand_refill(global_bucket, ch, 10, 30);
	CU_ASSERT(ch[0].local_bucket->demand == 10);
	CU_ASSERT(ch[1].local_bucket->demand == 30);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 13);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 38);
	CU_ASSERT(global_bucket->steady_bucket.tokens == 49);

	/* (3 * 30 + 0) / 4 = 22, and 22 + 5 + 1. */
	ut_demand_refill(global_bucket, ch, 10, 0);
	CU_ASSERT(ch[1].local_bucket->demand == 22);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 13);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 28);
	CU_ASSERT(global_bucket->steady_bucket.tokens == 59);

	/* A channel with I/O queued takes all that the other does not need, and
	 * keeps its demand of 22 although it took nothing.
	 */
	TAILQ_INSERT_TAIL(&ch[1].local_bucket->queued_io, &queued[1], internal.link);
	local_token_bucket_update_queued_io(ch[1].local_bucket);
	ut_demand_refill(global_bucket, ch, 10, 0);
	CU_ASSERT(ch[1].local_bucket->demand == 22);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 13);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 87);
	CU_ASSERT(global_bucket->steady_bucket.tokens == 0);

	/* Two channels with I/O queued split it evenly. A refill 4 periods late
	 * pays the 400 of the stall without a cap, and the channels, which took
	 * 10 and 0 while the refills stalled, keep their demand.
	 */
	TAILQ_INSERT_TAIL(&ch[0].local_bucket->queued_io, &queued[0], internal.link);
	local_token_bucket_update_queued_io(ch[0].local_bucket);
	ut_demand_refill(global_bucket, ch, 10, 0);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 50);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 50);

	ch[0].local_bucket->taken += 10;
	for (i = 0; i < 2; i++) {
		__atomic_store_n(&ch[i].local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
	}
	g_qos_mgr.ticks += 4;
	global_token_bucket_refill(global_bucket);
	CU_ASSERT(ch[0].local_bucket->demand == 10);
	CU_ASSERT(ch[1].local_bucket->demand == 22);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 200);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 200);

	TAILQ_REMOVE(&ch[0].local_bucket->queued_io, &queued[0], internal.link);
	local_token_bucket_update_queued_io(ch[0].local_bucket);
	TAILQ_REMOVE(&ch[1].local_bucket->queued_io, &queued[1], internal.link);
	local_token_bucket_update_queued_io(ch[1].local_bucket);

	/* A demand above the even share gets the even share. The other falls to
	 * 16 once its queue is empty, and gets 16 + 4 + 1.
	 */
	ut_demand_refill(global_bucket, ch, 80, 0);
	CU_ASSERT(ch[0].local_bucket->demand == 80);
	CU_ASSERT(ch[1].local_bucket->demand == 16);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 50);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 21);
	CU_ASSERT(global_bucket->steady_bucket.tokens == 29);

	/* Nothing was spent, and the grants stay at the shares, 50 and 12 + 3 + 1.
	 * The 71 pushed out and the 34 left over exceed the steady capacity of 100,
	 * but the stall with I/O queued above left a late allowance to keep them.
	 */
	__atomic_store_n(&ch[0].local_bucket->active, true, __ATOMIC_RELAXED);
	__atomic_store_n(&ch[1].local_bucket->active, true, __ATOMIC_RELAXED);
	__atomic_store_n(&global_bucket->steady_bucket.tokens, 0, __ATOMIC_RELAXED);
	g_qos_mgr.ticks++;
	global_token_bucket_refill(global_bucket);
	CU_ASSERT(ch[0].local_bucket->demand == 60);
	CU_ASSERT(ch[1].local_bucket->demand == 12);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 50);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 16);
	CU_ASSERT(global_bucket->late_allowance > 0);
	CU_ASSERT(global_bucket->steady_bucket.tokens == 105);

	/* A refill 4 periods late decays the demand 4 times, to 18 and 3. The
	 * shares are (18 + 4 + 1) x 4 and (3 + 0 + 1) x 4, but the grants keep one
	 * period of them, and the steady bucket drops the income of the stall.
	 */
	__atomic_store_n(&ch[0].local_bucket->active, true, __ATOMIC_RELAXED);
	__atomic_store_n(&ch[1].local_bucket->active, true, __ATOMIC_RELAXED);
	__atomic_store_n(&ch[0].local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&ch[1].local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&global_bucket->steady_bucket.tokens, 0, __ATOMIC_RELAXED);
	g_qos_mgr.ticks += 4;
	global_token_bucket_refill(global_bucket);
	CU_ASSERT(ch[0].local_bucket->demand == 18);
	CU_ASSERT(ch[1].local_bucket->demand == 3);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 23);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 4);
	CU_ASSERT(global_bucket->steady_bucket.tokens == 100);

	/* A new limit drops the grants and starts the demand over. */
	rc = ut_set_limit_opts(qos, &opts);
	CU_ASSERT(rc == 0);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 0);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 0);
	CU_ASSERT(ch[0].local_bucket->demand == 0);
	CU_ASSERT(ch[1].local_bucket->demand == 0);

	/* A closed channel returns its grant and its tokens at the next refill.
	 * The other channel gets 7 + 1 + 1 of it, and the steady bucket the
	 * other 91 and the 6.
	 */
	ut_demand_refill(global_bucket, ch, 10, 0);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 1);
	ch[1].local_bucket->tokens = 5;
	ut_idle_close_channel(&ch[1]);
	CU_ASSERT(global_bucket->released == 6);
	__atomic_store_n(&ch[0].local_bucket->active, true, __ATOMIC_RELAXED);
	__atomic_store_n(&ch[0].local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&global_bucket->steady_bucket.tokens, 0, __ATOMIC_RELAXED);
	g_qos_mgr.ticks++;
	global_token_bucket_refill(global_bucket);
	CU_ASSERT(global_bucket->released == 0);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 9);
	CU_ASSERT(global_bucket->steady_bucket.tokens == 97);

	ut_idle_close_channel(&ch[0]);

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/*
 * Three channels with I/O queued split a refill of 100 into 33 each, and take
 * turns at the token left over.
 */
static void
burst_qos_share_by_demand_remainder(void)
{
	struct spdk_bdev_io queued[3] = {};
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *global_bucket;
	struct ut_idle_ch ch[3];
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 10000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 0,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	uint32_t i, j;
	int rc;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit_opts(qos, &opts);
	CU_ASSERT(rc == 0);

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(global_bucket != NULL);
	CU_ASSERT(global_bucket->income_per_refill == 100);

	for (i = 0; i < 3; i++) {
		ut_idle_open_channel(qos, &ch[i], i);
		TAILQ_INSERT_TAIL(&ch[i].local_bucket->queued_io, &queued[i], internal.link);
		local_token_bucket_update_queued_io(ch[i].local_bucket);
	}

	for (j = 0; j < 4; j++) {
		for (i = 0; i < 3; i++) {
			__atomic_store_n(&ch[i].local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
		}
		__atomic_store_n(&global_bucket->steady_bucket.tokens, 0, __ATOMIC_RELAXED);
		g_qos_mgr.ticks++;
		global_token_bucket_refill(global_bucket);

		for (i = 0; i < 3; i++) {
			CU_ASSERT(ch[i].local_bucket->refill_grant == (i == j % 3 ? 34 : 33));
		}
		CU_ASSERT(global_bucket->steady_bucket.tokens == 0);
	}

	for (i = 0; i < 3; i++) {
		TAILQ_REMOVE(&ch[i].local_bucket->queued_io, &queued[i], internal.link);
		local_token_bucket_update_queued_io(ch[i].local_bucket);
		ut_idle_close_channel(&ch[i]);
	}

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/*
 * Only an I/O queued for a metric opens the share of its channel for that
 * metric. An I/O waiting for another metric cannot spend the tokens of this one
 * yet, so the channel keeps a share by its demand, which holds meanwhile.
 * Neither channel took anything, so a share by demand is the minimum withdraw
 * batch, 1 I/O or 4096 bytes.
 */
static void
burst_qos_share_by_demand_metrics(void)
{
	struct spdk_bdev_io queued = {};
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *iops_bucket, *bps_bucket;
	struct local_token_bucket *bps_local[2];
	struct ut_idle_ch ch[2];
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 10000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 0,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	uint64_t bps_income;
	int rc, i;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit_opts(qos, &opts);
	CU_ASSERT(rc == 0);
	opts.qos_metric = BDEV_QOS_RW_BPS;
	opts.avg_rate = 10;
	opts.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT;
	opts.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT;
	rc = ut_set_limit_opts(qos, &opts);
	CU_ASSERT(rc == 0);

	iops_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	bps_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_BPS);
	SPDK_CU_ASSERT_FATAL(iops_bucket != NULL && bps_bucket != NULL);
	CU_ASSERT(iops_bucket->income_per_refill == 100);
	bps_income = bps_bucket->income_per_refill;
	CU_ASSERT(bps_income == 10 * 1024 * 1024 / 100);

	for (i = 0; i < 2; i++) {
		ut_idle_open_channel(qos, &ch[i], i);
		bps_local[i] = &bdev_burst_qos_channel(ch[i].impl)->local_buckets[BDEV_QOS_RW_BPS];
	}

	/* Queued for rw_mbps: only the rw_mbps share is open. */
	TAILQ_INSERT_TAIL(&bps_local[1]->queued_io, &queued, internal.link);
	local_token_bucket_update_queued_io(bps_local[1]);
	g_qos_mgr.ticks++;
	global_token_bucket_refill(iops_bucket);
	global_token_bucket_refill(bps_bucket);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 1);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 1);
	CU_ASSERT(bps_local[0]->refill_grant == 4096);
	CU_ASSERT(bps_local[1]->refill_grant == bps_income - 4096);

	/* Still queued at the next refill: the rw_iops grant of channel 1 keeps
	 * one period, and only the rw_mbps grant with I/O queued grows.
	 */
	g_qos_mgr.ticks++;
	global_token_bucket_refill(iops_bucket);
	global_token_bucket_refill(bps_bucket);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 1);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 1);
	CU_ASSERT(bps_local[0]->refill_grant == 4096);
	CU_ASSERT(bps_local[1]->refill_grant == 2 * (bps_income - 4096));
	TAILQ_REMOVE(&bps_local[1]->queued_io, &queued, internal.link);
	local_token_bucket_update_queued_io(bps_local[1]);

	/* Queued for rw_iops: only the rw_iops share is open. */
	TAILQ_INSERT_TAIL(&ch[1].local_bucket->queued_io, &queued, internal.link);
	local_token_bucket_update_queued_io(ch[1].local_bucket);
	for (i = 0; i < 2; i++) {
		__atomic_store_n(&ch[i].local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&bps_local[i]->refill_grant, 0, __ATOMIC_RELAXED);
	}
	/* Keep the quiet channel 0 active. */
	__atomic_store_n(&ch[0].local_bucket->active, true, __ATOMIC_RELAXED);
	__atomic_store_n(&bps_local[0]->active, true, __ATOMIC_RELAXED);
	g_qos_mgr.ticks++;
	global_token_bucket_refill(iops_bucket);
	global_token_bucket_refill(bps_bucket);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 1);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 99);
	CU_ASSERT(bps_local[0]->refill_grant == 4096);
	CU_ASSERT(bps_local[1]->refill_grant == 4096);

	/* A late refill while queued for rw_iops: the rw_mbps estimate does not
	 * decay, and channel 1 gets a share of rw_mbps by it, with one period kept.
	 */
	bps_local[1]->demand = 8192;
	for (i = 0; i < 2; i++) {
		__atomic_store_n(&ch[i].local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&bps_local[i]->refill_grant, 0, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&ch[0].local_bucket->active, true, __ATOMIC_RELAXED);
	__atomic_store_n(&bps_local[0]->active, true, __ATOMIC_RELAXED);
	g_qos_mgr.ticks += 2;
	global_token_bucket_refill(iops_bucket);
	global_token_bucket_refill(bps_bucket);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 198);
	CU_ASSERT(bps_local[1]->demand == 8192);
	CU_ASSERT(bps_local[1]->refill_grant == 8192 + 8192 / 4 + 4096);
	CU_ASSERT(bps_local[0]->refill_grant == 4096);
	TAILQ_REMOVE(&ch[1].local_bucket->queued_io, &queued, internal.link);
	local_token_bucket_update_queued_io(ch[1].local_bucket);

	ut_idle_close_channel(&ch[0]);
	ut_idle_close_channel(&ch[1]);

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/*
 * A read queued for r_mbps never spends w_mbps tokens, so the w_mbps share of
 * its channel stays by demand and the rest of w_mbps stays in the pool.
 */
static void
burst_qos_share_by_demand_read_write(void)
{
	struct spdk_bdev_io queued = {};
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *r_bucket, *w_bucket;
	struct local_token_bucket *r_local[2], *w_local[2];
	struct ut_idle_ch ch[2];
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_R_BPS,
		.avg_rate = 10,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 0,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	uint64_t income;
	int rc, i;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit_opts(qos, &opts);
	CU_ASSERT(rc == 0);
	opts.qos_metric = BDEV_QOS_W_BPS;
	opts.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT;
	opts.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT;
	rc = ut_set_limit_opts(qos, &opts);
	CU_ASSERT(rc == 0);

	r_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_R_BPS);
	w_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_W_BPS);
	SPDK_CU_ASSERT_FATAL(r_bucket != NULL && w_bucket != NULL);
	income = r_bucket->income_per_refill;
	CU_ASSERT(income == 10 * 1024 * 1024 / 100);
	CU_ASSERT(w_bucket->income_per_refill == income);

	for (i = 0; i < 2; i++) {
		ut_idle_open_channel(qos, &ch[i], i);
		r_local[i] = &bdev_burst_qos_channel(ch[i].impl)->local_buckets[BDEV_QOS_R_BPS];
		w_local[i] = &bdev_burst_qos_channel(ch[i].impl)->local_buckets[BDEV_QOS_W_BPS];
	}

	TAILQ_INSERT_TAIL(&r_local[1]->queued_io, &queued, internal.link);
	local_token_bucket_update_queued_io(r_local[1]);
	g_qos_mgr.ticks++;
	global_token_bucket_refill(r_bucket);
	global_token_bucket_refill(w_bucket);
	CU_ASSERT(r_local[0]->refill_grant == 4096);
	CU_ASSERT(r_local[1]->refill_grant == income - 4096);
	CU_ASSERT(r_bucket->steady_bucket.tokens == 0);
	CU_ASSERT(w_local[0]->refill_grant == 4096);
	CU_ASSERT(w_local[1]->refill_grant == 4096);
	CU_ASSERT(w_bucket->steady_bucket.tokens == income - 2 * 4096);
	TAILQ_REMOVE(&r_local[1]->queued_io, &queued, internal.link);
	local_token_bucket_update_queued_io(r_local[1]);

	ut_idle_close_channel(&ch[0]);
	ut_idle_close_channel(&ch[1]);

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/* Run one refill with empty grants and an empty steady bucket. */
static void
ut_wake_up_refill(struct global_token_bucket *global_bucket, struct ut_idle_ch *ch)
{
	int i;

	for (i = 0; i < 2; i++) {
		__atomic_store_n(&ch[i].local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&global_bucket->steady_bucket.tokens, 0, __ATOMIC_RELAXED);
	g_qos_mgr.ticks++;
	global_token_bucket_refill(global_bucket);
}

/*
 * Channel 0 is busy and takes the whole refill of 100 while channel 1 is idle.
 * An I/O on channel 1 finds nothing to take and is queued, and the next refill
 * splits 50/50. The split stays at 50/50 after the I/O passes, whether or not
 * channel 0 has I/O queued.
 */
static void
burst_qos_share_by_demand_wake_up(void)
{
	struct spdk_bdev_io busy = {};
	struct spdk_bdev_io bdev_io;
	struct spdk_bdev bdev = { .blocklen = 4096 };
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *global_bucket;
	struct ut_idle_ch ch[2];
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = 10000,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = UT_TICK_US,
		.per_core_guaranteed_refill = 0,
		.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT,
		.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT,
	};
	enum spdk_bdev_io_status status;
	int rc, i;

	set_thread(0);

	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");

	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	rc = ut_set_limit_opts(qos, &opts);
	CU_ASSERT(rc == 0);

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, BDEV_QOS_RW_IOPS);
	SPDK_CU_ASSERT_FATAL(global_bucket != NULL);
	CU_ASSERT(global_bucket->income_per_refill == 100);

	ut_idle_open_channel(qos, &ch[0], 0);
	ut_idle_open_channel(qos, &ch[1], 1);

	/* Channel 0 keeps I/O queued and spends all it gets. */
	TAILQ_INSERT_TAIL(&ch[0].local_bucket->queued_io, &busy, internal.link);
	local_token_bucket_update_queued_io(ch[0].local_bucket);
	for (i = 0; i < BDEV_QOS_IDLE_REFILLS; i++) {
		ut_wake_up_refill(global_bucket, ch);
		ch[0].local_bucket->taken += ch[0].local_bucket->refill_grant;
	}
	CU_ASSERT(local_token_bucket_is_idle(ch[1].local_bucket));
	CU_ASSERT(global_bucket->num_active_buckets == 1);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 100);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 0);

	/* Nothing is left for channel 1, so its I/O is queued. */
	set_thread(1);
	ch[1].local_bucket->tokens = 0;
	status = SPDK_BDEV_IO_STATUS_PENDING;
	bdev_io_init(&bdev_io, &bdev, SPDK_BDEV_IO_TYPE_READ, 1, &status, io_during_io_done);
	bdev_qos_channel_impl_queue_io(ch[1].impl, &bdev_io);
	set_thread(0);
	CU_ASSERT(status == SPDK_BDEV_IO_STATUS_PENDING);
	CU_ASSERT(!TAILQ_EMPTY(&ch[1].local_bucket->queued_io));

	/* Both channels have I/O queued and split the next refill evenly. */
	ut_wake_up_refill(global_bucket, ch);
	CU_ASSERT(!local_token_bucket_is_idle(ch[1].local_bucket));
	CU_ASSERT(global_bucket->num_active_buckets == 2);
	CU_ASSERT(ch[0].local_bucket->refill_grant == 50);
	CU_ASSERT(ch[1].local_bucket->refill_grant == 50);

	/* The I/O of channel 1 passes and channel 1 keeps spending its share. Its
	 * demand of 50 gets 50, the even share, and channel 0 the rest.
	 */
	set_thread(1);
	CU_ASSERT(bdev_burst_qos_channel_abort_queued_io(ch[1].impl, &bdev_io) == true);
	set_thread(0);
	for (i = 0; i < 3; i++) {
		ch[0].local_bucket->taken += ch[0].local_bucket->refill_grant;
		ch[1].local_bucket->taken += ch[1].local_bucket->refill_grant;
		__atomic_store_n(&ch[1].local_bucket->active, true, __ATOMIC_RELAXED);
		ut_wake_up_refill(global_bucket, ch);
		CU_ASSERT(ch[1].local_bucket->demand == 50);
		CU_ASSERT(ch[0].local_bucket->refill_grant == 50);
		CU_ASSERT(ch[1].local_bucket->refill_grant == 50);
	}

	/* Without I/O queued, the demand of channel 0 still exceeds the even share,
	 * so neither channel gets more than 50.
	 */
	TAILQ_REMOVE(&ch[0].local_bucket->queued_io, &busy, internal.link);
	local_token_bucket_update_queued_io(ch[0].local_bucket);
	for (i = 0; i < 3; i++) {
		ch[0].local_bucket->taken += ch[0].local_bucket->refill_grant;
		ch[1].local_bucket->taken += ch[1].local_bucket->refill_grant;
		__atomic_store_n(&ch[0].local_bucket->active, true, __ATOMIC_RELAXED);
		__atomic_store_n(&ch[1].local_bucket->active, true, __ATOMIC_RELAXED);
		ut_wake_up_refill(global_bucket, ch);
		CU_ASSERT(ch[0].local_bucket->refill_grant == 50);
		CU_ASSERT(ch[1].local_bucket->refill_grant == 50);
		CU_ASSERT(global_bucket->steady_bucket.tokens == 0);
	}

	ut_idle_close_channel(&ch[0]);
	ut_idle_close_channel(&ch[1]);

	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();
}

/*
 * A closed loop load: every channel keeps its own number of I/Os outstanding,
 * and an I/O that passes the rate limiter spends rtt_us in the device before
 * it is submitted again. Simulated time advances in steps of UT_LOAD_STEP_US.
 */
#define UT_LOAD_STEP_US	100
#define UT_LOAD_MAX_QD	64

struct ut_load_io {
	struct spdk_bdev_io		bdev_io;
	struct ut_load_ch		*ch;
	uint64_t			due_tsc;
	TAILQ_ENTRY(ut_load_io)		link;
};

struct ut_load_ch {
	struct spdk_io_channel			*io_ch;
	struct spdk_bdev_qos_channel_impl	*impl;
	struct ut_load_io			ios[UT_LOAD_MAX_QD];
	TAILQ_HEAD(, ut_load_io)		in_device;
	uint64_t				rtt_us;
	uint64_t				passed;
};

struct ut_load_params {
	enum bdev_qos_metric	qos_metric;
	enum bdev_qos_mode	qos_mode;
	uint64_t	avg_rate;
	/* 0 shares the refills by demand. */
	uint64_t	per_core_guaranteed_refill;
	/* 0 leaves the per metric defaults. */
	uint64_t	max_withdraw_batch_size;
	uint64_t	additive_increase_step;
	/* A second, rw_iops limit is set when iops_avg_rate is not 0. */
	uint64_t	iops_avg_rate;
	uint64_t	iops_refill_period_us;
	uint64_t	iops_per_core_guaranteed_refill;
	uint64_t	io_num_blocks;
	uint32_t	qd[UT_NUM_THREADS];
	/* Open a channel only on the threads that submit I/O. */
	bool		loaded_channels_only;
	uint64_t	rtt_us;
	/* 0 uses rtt_us. */
	uint64_t	ch_rtt_us[UT_NUM_THREADS];
	uint64_t	warmup_periods;
	uint64_t	measure_periods;
	/* Lower bound on the refill period. 0 leaves the period derived from the guarantee. */
	uint64_t	refill_period_us;
	/* Every stall_every refill periods, the app thread is not polled for stall_us. */
	uint64_t	stall_every;
	uint64_t	stall_us;
};

static struct {
	struct spdk_bdev	bdev;
	uint64_t		io_num_blocks;
	bool			measuring;
	uint64_t		passed;
	uint64_t		period_us;
	struct ut_load_ch	ch[UT_NUM_THREADS];
} g_load;

static void
ut_load_io_done(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct ut_load_io *io = cb_arg;

	if (!success) {
		return;
	}

	if (g_load.measuring) {
		g_load.passed++;
		io->ch->passed++;
	}

	io->due_tsc = spdk_get_ticks() + io->ch->rtt_us;
	TAILQ_INSERT_TAIL(&io->ch->in_device, io, link);
}

static void
ut_load_submit(struct ut_load_io *io)
{
	bdev_io_init(&io->bdev_io, &g_load.bdev, SPDK_BDEV_IO_TYPE_READ, g_load.io_num_blocks, io,
		     ut_load_io_done);
	bdev_qos_channel_impl_queue_io(io->ch->impl, &io->bdev_io);
}

/* Complete what the device has finished and submit it again, one channel per thread. */
static void
ut_load_complete_due(bool app_thread_stalled)
{
	uint64_t now = spdk_get_ticks();
	struct ut_load_io *io;
	uint32_t i;

	for (i = 0; i < UT_NUM_THREADS; i++) {
		if (app_thread_stalled && i == 0) {
			continue;
		}
		set_thread(i);
		while ((io = TAILQ_FIRST(&g_load.ch[i].in_device)) != NULL && io->due_tsc <= now) {
			TAILQ_REMOVE(&g_load.ch[i].in_device, io, link);
			ut_load_submit(io);
		}
	}
}

static void
ut_load_poll(bool app_thread_stalled)
{
	uint32_t i;
	bool busy;

	if (!app_thread_stalled) {
		poll_threads();
		return;
	}

	do {
		busy = false;
		for (i = 1; i < UT_NUM_THREADS; i++) {
			busy |= poll_thread(i);
		}
	} while (busy);
}

/* Run the load against a strict rw_iops limit on UT_NUM_THREADS cores and
 * return the rate that passed the limiter over the measured periods.
 */
static uint64_t
ut_load_run(const struct ut_load_params *params)
{
	struct spdk_bdev_qos *qos;
	struct spdk_bdev_qos_impl *qos_impl;
	struct global_token_bucket *global_bucket;
	struct spdk_bdev_qos_channel *qos_ch;
	struct bdev_burst_qos_limit_opts opts = {
		.qos_metric = params->qos_metric,
		.avg_rate = params->avg_rate,
		.qos_mode = params->qos_mode,
		.refill_period_us = params->refill_period_us,
	};
	struct bdev_burst_qos_limit_opts iops_opts = {
		.qos_metric = BDEV_QOS_RW_IOPS,
		.avg_rate = params->iops_avg_rate,
		.qos_mode = BDEV_QOS_MODE_STRICT,
		.refill_period_us = params->iops_refill_period_us,
	};
	uint64_t period_us, start_tsc, end_tsc, now, elapsed;
	struct ut_load_ch *ch;
	uint32_t i, j;
	bool stalled;
	int rc;

	free_cores();
	allocate_cores(UT_NUM_THREADS);

	memset(&g_load, 0, sizeof(g_load));
	g_load.bdev.blocklen = 4096;
	g_load.io_num_blocks = params->io_num_blocks;

	set_thread(0);
	bdev_burst_qos_library_init();

	qos = bdev_qos_create("ut_qos");
	qos_impl = bdev_burst_qos_find_impl(qos);
	SPDK_CU_ASSERT_FATAL(qos_impl != NULL);

	if (params->iops_avg_rate != 0) {
		iops_opts.per_core_guaranteed_refill = ut_or_default(params->iops_per_core_guaranteed_refill);
		iops_opts.max_withdraw_batch_size = BDEV_BURST_QOS_LIMIT_DEFAULT;
		iops_opts.additive_increase_step = BDEV_BURST_QOS_LIMIT_DEFAULT;
		rc = ut_set_limit_opts(qos, &iops_opts);
		SPDK_CU_ASSERT_FATAL(rc == 0);
	}

	opts.per_core_guaranteed_refill = ut_or_default(params->per_core_guaranteed_refill);
	opts.max_withdraw_batch_size = ut_or_default(params->max_withdraw_batch_size);
	opts.additive_increase_step = ut_or_default(params->additive_increase_step);
	rc = ut_set_limit_opts(qos, &opts);
	SPDK_CU_ASSERT_FATAL(rc == 0);

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, params->qos_metric);
	SPDK_CU_ASSERT_FATAL(global_bucket != NULL);
	period_us = global_bucket->refill_period_ticks * UT_TICK_US;
	g_load.period_us = period_us;

	for (i = 0; i < UT_NUM_THREADS; i++) {
		ch = &g_load.ch[i];
		TAILQ_INIT(&ch->in_device);
		ch->rtt_us = params->ch_rtt_us[i] != 0 ? params->ch_rtt_us[i] : params->rtt_us;
		if (params->loaded_channels_only && params->qd[i] == 0) {
			continue;
		}

		set_thread(i);
		ch->io_ch = spdk_get_io_channel(qos);
		SPDK_CU_ASSERT_FATAL(ch->io_ch != NULL);
		qos_ch = spdk_io_channel_get_ctx(ch->io_ch);
		ch->impl = spdk_bdev_qos_channel_find_impl(qos_ch, &bdev_burst_qos_if);
		SPDK_CU_ASSERT_FATAL(ch->impl != NULL);
	}
	poll_threads();

	SPDK_CU_ASSERT_FATAL(params->qd[0] <= UT_LOAD_MAX_QD);
	for (i = 0; i < UT_NUM_THREADS; i++) {
		ch = &g_load.ch[i];
		SPDK_CU_ASSERT_FATAL(params->qd[i] <= UT_LOAD_MAX_QD);
		set_thread(i);
		for (j = 0; j < params->qd[i]; j++) {
			ch->ios[j].ch = ch;
			ut_load_submit(&ch->ios[j]);
		}
	}

	start_tsc = spdk_get_ticks() + params->warmup_periods * period_us;
	end_tsc = start_tsc + params->measure_periods * period_us;

	while ((now = spdk_get_ticks()) < end_tsc) {
		g_load.measuring = now >= start_tsc;
		elapsed = now - (start_tsc - params->warmup_periods * period_us);

		stalled = params->stall_every != 0 &&
			  elapsed % (params->stall_every * period_us) < params->stall_us;

		spdk_delay_us(UT_LOAD_STEP_US);
		ut_load_complete_due(stalled);
		ut_load_poll(stalled);
	}
	g_load.measuring = false;

	for (i = 0; i < UT_NUM_THREADS; i++) {
		if (g_load.ch[i].io_ch == NULL) {
			continue;
		}
		set_thread(i);
		bdev_burst_qos_channel_abort_all_queued_io(g_load.ch[i].impl, NULL);
		spdk_put_io_channel(g_load.ch[i].io_ch);
	}
	poll_threads();

	set_thread(0);
	bdev_qos_destroy(qos);
	poll_threads();

	bdev_burst_qos_library_fini();
	poll_threads();

	free_cores();
	allocate_cores(UT_NUM_CORES);

	return g_load.passed * SPDK_SEC_TO_USEC / (params->measure_periods * period_us);
}

static void
ut_load_set_qd(struct ut_load_params *params, uint32_t num_ch, uint32_t qd_per_ch)
{
	uint32_t i;

	for (i = 0; i < UT_NUM_THREADS; i++) {
		params->qd[i] = i < num_ch ? qd_per_ch : 0;
	}
}

static void
ut_load_params_init(struct ut_load_params *params)
{
	memset(params, 0, sizeof(*params));
	params->qos_metric = BDEV_QOS_RW_IOPS;
	params->qos_mode = BDEV_QOS_MODE_STRICT;
	params->avg_rate = 71000;
	params->io_num_blocks = 1;
	params->rtt_us = 100;
	/* The loads are sized for refills every tick. */
	params->refill_period_us = UT_TICK_US;
	params->iops_refill_period_us = UT_TICK_US;
	params->warmup_periods = 10;
	params->measure_periods = 200;
}

/*
 * A core with nothing queued keeps at most its guarantee and returns the rest
 * of its share to the global bucket, so how the outstanding I/Os are spread
 * over the cores does not change the rate.
 *
 * Shared by demand, the refill period stays at the requested 10 ms and the
 * rate does not change either. Neither does it at the default period of 100 ms.
 */
static void
burst_qos_load_uneven(void)
{
	struct ut_load_params params;
	uint32_t num_ch[] = {32, 4, 1};
	uint64_t rate;
	uint32_t i;

	ut_load_params_init(&params);
	params.per_core_guaranteed_refill = 64;

	for (i = 0; i < SPDK_COUNTOF(num_ch); i++) {
		ut_load_set_qd(&params, num_ch[i], UT_LOAD_MAX_QD / num_ch[i]);
		rate = ut_load_run(&params);
		CU_ASSERT(rate <= params.avg_rate);
		CU_ASSERT(rate >= params.avg_rate * 99 / 100);
	}

	params.per_core_guaranteed_refill = 0;

	for (i = 0; i < SPDK_COUNTOF(num_ch); i++) {
		ut_load_set_qd(&params, num_ch[i], UT_LOAD_MAX_QD / num_ch[i]);
		rate = ut_load_run(&params);
		CU_ASSERT(g_load.period_us == 10000);
		CU_ASSERT(rate <= params.avg_rate);
		CU_ASSERT(rate >= params.avg_rate * 99 / 100);
	}

	params.refill_period_us = 0;

	for (i = 0; i < SPDK_COUNTOF(num_ch); i++) {
		ut_load_set_qd(&params, num_ch[i], UT_LOAD_MAX_QD / num_ch[i]);
		rate = ut_load_run(&params);
		CU_ASSERT(g_load.period_us == 100000);
		CU_ASSERT(rate <= params.avg_rate);
		CU_ASSERT(rate >= params.avg_rate * 99 / 100);
	}
}

/*
 * Two channels that can pass far more than the limit share the cores with two
 * that keep one I/O outstanding at a device latency of 200 us, so pass at most
 * 5000 IOPS each. Shared by demand, the light channels pass all they can and
 * the heavy channels split the rest evenly. With a fixed guarantee, the refill
 * period is derived for all 32 cores, 30 ms, so the 64 I/Os a light channel is
 * guaranteed per refill cover about 2133 IOPS, and it takes the rest from the
 * shared pool in competition with the heavy channels.
 *
 * The grants of the light channels hold their shares when the measurement
 * starts, and the measured rate may pass the limit by what they spend in it.
 * Thread 0 runs the refill and polls first, so its heavy channel passes a few
 * percent more.
 */
static void
burst_qos_load_mixed(void)
{
	struct ut_load_params params;
	uint64_t guaranteed_refill[] = {64, 0};
	uint64_t measured_us, rate, heavy[2], light[2];
	uint32_t i, j;

	ut_load_params_init(&params);
	ut_load_set_qd(&params, 4, 1);
	params.qd[0] = 32;
	params.qd[1] = 32;
	params.ch_rtt_us[2] = 200;
	params.ch_rtt_us[3] = 200;

	for (i = 0; i < SPDK_COUNTOF(guaranteed_refill); i++) {
		params.per_core_guaranteed_refill = guaranteed_refill[i];
		rate = ut_load_run(&params);
		CU_ASSERT(rate <= params.avg_rate * 1001 / 1000);
		CU_ASSERT(rate >= params.avg_rate * 99 / 100);

		measured_us = params.measure_periods * g_load.period_us;
		for (j = 0; j < 2; j++) {
			heavy[j] = g_load.ch[j].passed * SPDK_SEC_TO_USEC / measured_us;
			light[j] = g_load.ch[2 + j].passed * SPDK_SEC_TO_USEC / measured_us;
			CU_ASSERT(light[j] >= (guaranteed_refill[i] == 0 ? 4900 : 3000));
			CU_ASSERT(light[j] <= 5000);
		}
		CU_ASSERT(heavy[0] <= heavy[1] * 115 / 100);
		CU_ASSERT(heavy[1] <= heavy[0] * 115 / 100);
	}
}

/*
 * A refill that runs one or more periods late pays the missed income at once.
 * A core with I/O queued takes its share without a cap, but an idle core whose
 * grant is already full returns all of it to the global bucket. With the load
 * on one core of 32, nearly all of the missed income goes through the global
 * bucket, and a strict bucket that kept only one period of it would lose about
 * 10% with a stall every ten periods.
 */
static void
burst_qos_load_app_thread_stall(void)
{
	struct ut_load_params params;
	uint32_t num_ch[] = {32, 4, 1};
	uint64_t stall_us[] = {20000, 30000, 60000};
	uint64_t guaranteed_refill[] = {64, 0};
	uint64_t rate;
	uint32_t i, j, k;

	ut_load_params_init(&params);
	params.stall_every = 10;

	for (k = 0; k < SPDK_COUNTOF(guaranteed_refill); k++) {
		params.per_core_guaranteed_refill = guaranteed_refill[k];
		for (i = 0; i < SPDK_COUNTOF(stall_us); i++) {
			params.stall_us = stall_us[i];
			for (j = 0; j < SPDK_COUNTOF(num_ch); j++) {
				ut_load_set_qd(&params, num_ch[j], UT_LOAD_MAX_QD / num_ch[j]);
				rate = ut_load_run(&params);
				CU_ASSERT(rate <= params.avg_rate);
				CU_ASSERT(rate >= params.avg_rate * 99 / 100);
			}
		}
	}
}

/*
 * 64 outstanding I/Os at a device latency of 600 us pass about 1.5 times the
 * limit, so they cannot spend the income a stall missed within one period. The
 * steady bucket keeps the missed income for twice as long as it was missed, so
 * a stall that spans a refill loses none. A refill period longer than the stall
 * loses none either, because the late refill then pays only one period.
 */
static void
burst_qos_load_longer_refill_period(void)
{
	struct ut_load_params params;
	uint64_t rate;

	ut_load_params_init(&params);
	params.per_core_guaranteed_refill = 64;
	params.rtt_us = 600;
	params.stall_us = 30000;
	ut_load_set_qd(&params, 1, UT_LOAD_MAX_QD);

	/* Derived period is 30 ms, and the stall repeats every 300 ms. */
	params.stall_every = 10;
	rate = ut_load_run(&params);
	CU_ASSERT(g_load.period_us == 30000);
	CU_ASSERT(rate <= params.avg_rate);
	CU_ASSERT(rate >= params.avg_rate * 99 / 100);

	/* 100 ms is longer than the stall. Same 30 ms stall, still every 300 ms. */
	params.refill_period_us = 100000;
	params.stall_every = 3;
	rate = ut_load_run(&params);
	CU_ASSERT(g_load.period_us == 100000);
	CU_ASSERT(rate <= params.avg_rate);
	CU_ASSERT(rate >= params.avg_rate * 99 / 100);
}

/*
 * A stall of the app thread of 800 ms every 3 seconds, with the load on one
 * core that is not the app thread and a device that passes about 1.8 times the
 * limit. A late refill misses 7 periods of income, which the steady bucket used
 * to keep for one period only, so the rate fell to about 79%. The measurement
 * covers whole stalls and their catch-up.
 */
static void
burst_qos_load_long_stall(void)
{
	struct ut_load_params params;
	uint32_t j;
	uint64_t rate;

	for (j = 0; j < 2; j++) {
		ut_load_params_init(&params);
		params.avg_rate = 9000;
		params.refill_period_us = 100000;
		params.per_core_guaranteed_refill = 16;
		params.qd[1] = 32;
		params.rtt_us = 2000;
		params.stall_every = 30;
		params.stall_us = 800000;
		params.warmup_periods = 20;
		params.measure_periods = 270;
		params.loaded_channels_only = j == 1;

		rate = ut_load_run(&params);
		CU_ASSERT(g_load.period_us == 100000);
		CU_ASSERT(rate <= params.avg_rate);
		CU_ASSERT(rate >= params.avg_rate * 99 / 100);
	}
}

/*
 * 128 KiB I/Os against a strict byte limit with a guarantee of one I/O, and a
 * device that can pass about 16% above the limit. When I/O is queued at a
 * refill, the whole share goes to the grant of the core and none to the global
 * bucket. A batch halved by a failed withdrawal used to claim only half an I/O
 * from the grant and leave the rest to the empty global bucket. The I/O then
 * waited for the next refill while its grant was returned and clamped, which
 * cost about 17% of the rate with the load on one core.
 */
static void
burst_qos_load_large_io(void)
{
	struct ut_load_params params;
	uint32_t num_ch[] = {16, 4, 1};
	uint64_t rate, cap;
	uint32_t i, j;

	for (i = 0; i < SPDK_COUNTOF(num_ch); i++) {
		for (j = 0; j < 2; j++) {
			ut_load_params_init(&params);
			params.qos_metric = BDEV_QOS_RW_BPS;
			params.avg_rate = 1077;
			params.per_core_guaranteed_refill = 131072;
			params.max_withdraw_batch_size = 131072;
			params.additive_increase_step = 131072;
			params.iops_avg_rate = 203000;
			params.iops_refill_period_us = 20000;
			params.iops_per_core_guaranteed_refill = 64;
			params.io_num_blocks = 32;
			params.rtt_us = 1600;
			params.measure_periods = 100;
			ut_load_set_qd(&params, num_ch[i], 16 / num_ch[i]);
			params.loaded_channels_only = j == 1;

			/* A core may hold a guarantee when the measurement starts. */
			cap = (params.avg_rate * 1024 * 1024 + num_ch[i] * 131072) / 131072;
			rate = ut_load_run(&params);
			CU_ASSERT(rate <= cap);
			CU_ASSERT(rate >= params.avg_rate * 1024 * 1024 / 131072 * 99 / 100);
		}
	}
}

int
main(int argc, char **argv)
{
	CU_pSuite	suite = NULL;
	unsigned int	num_failures;

	CU_initialize_registry();

	suite = CU_add_suite("bdev_burst_qos", NULL, NULL);

	CU_ADD_TEST(suite, burst_qos_strict_mode);
	CU_ADD_TEST(suite, burst_qos_strict_late_allowance);
	CU_ADD_TEST(suite, burst_qos_strict_late_allowance_idle);
	CU_ADD_TEST(suite, burst_qos_strict_late_allowance_metrics);
	CU_ADD_TEST(suite, burst_qos_strict_late_allowance_spent);
	CU_ADD_TEST(suite, burst_qos_strict_late_allowance_grant);
	CU_ADD_TEST(suite, burst_qos_burst_ready_mode);
	CU_ADD_TEST(suite, burst_qos_earned_burst_mode);
	CU_ADD_TEST(suite, burst_qos_earned_burst_no_burst_bucket);
	CU_ADD_TEST(suite, burst_qos_refill_period);
	CU_ADD_TEST(suite, burst_qos_set_limit_params);
	CU_ADD_TEST(suite, burst_qos_get_stats);
	CU_ADD_TEST(suite, burst_qos_drain_cursor);
	CU_ADD_TEST(suite, burst_qos_add_capped);
	CU_ADD_TEST(suite, burst_qos_idle_local_bucket);
	CU_ADD_TEST(suite, burst_qos_idle_refill_period);
	CU_ADD_TEST(suite, burst_qos_share_by_demand);
	CU_ADD_TEST(suite, burst_qos_share_by_demand_remainder);
	CU_ADD_TEST(suite, burst_qos_share_by_demand_metrics);
	CU_ADD_TEST(suite, burst_qos_share_by_demand_read_write);
	CU_ADD_TEST(suite, burst_qos_share_by_demand_wake_up);
	CU_ADD_TEST(suite, burst_qos_load_uneven);
	CU_ADD_TEST(suite, burst_qos_load_mixed);
	CU_ADD_TEST(suite, burst_qos_load_app_thread_stall);
	CU_ADD_TEST(suite, burst_qos_load_longer_refill_period);
	CU_ADD_TEST(suite, burst_qos_load_long_stall);
	CU_ADD_TEST(suite, burst_qos_load_large_io);

	allocate_cores(UT_NUM_CORES);
	allocate_threads(UT_NUM_THREADS);
	set_thread(0);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);

	set_thread(0);
	free_threads();
	free_cores();

	CU_cleanup_registry();
	return num_failures;
}
