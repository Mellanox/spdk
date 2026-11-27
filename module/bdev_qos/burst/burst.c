/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2025 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 */

#include "spdk/stdinc.h"

#include "spdk/log.h"
#include "spdk/util.h"
#include "spdk/bdev_module.h"

#include "spdk_internal/bdev.h"
#include "spdk_internal/bdev_qos_module.h"

#include "burst.h"

#define BDEV_QOS_TICK_PERIOD_US			10000
#define BDEV_QOS_MIN_IO_WITHDRAW_BATCH_SIZE	1
#define BDEV_QOS_MAX_IO_WITHDRAW_BATCH_SIZE	64
#define BDEV_QOS_IO_ADDITIVE_INCREASE_STEP	8
#define BDEV_QOS_MIN_BYTE_WITHDRAW_BATCH_SIZE	4096
#define BDEV_QOS_MAX_BYTE_WITHDRAW_BATCH_SIZE	131072
#define BDEV_QOS_BYTE_ADDITIVE_INCREASE_STEP	16384
#define BDEV_QOS_MIN_IO_PER_SEC			1000
#define BDEV_QOS_MIN_BYTE_PER_SEC		(1024 * 1024)
#define BDEV_QOS_DEFAULT_RETRY_BUDGET		256
#define BDEV_QOS_IDLE_REFILLS			4
#define BDEV_QOS_DEFAULT_REFILL_PERIOD_US	100000

/** Metric controlled by QoS rate limit */
enum bdev_qos_metric {
	/** IOPS rate limit for both read and write */
	BDEV_QOS_RW_IOPS = 0,
	/** Byte per second rate limit for both read and write */
	BDEV_QOS_RW_BPS,
	/** Byte per second rate limit for read only */
	BDEV_QOS_R_BPS,
	/** Byte per second rate limit for write only */
	BDEV_QOS_W_BPS,
	/** Keep last */
	BDEV_QOS_NUM_METRICS,
};

/** Operating mode for QoS rate limit */
enum bdev_qos_mode {
	/**
	 * Leaky bucket. Enforces avg_rate strictly. Burst parameters are ignored.
	 */
	BDEV_QOS_MODE_STRICT,
	/**
	 * Standard token bucket. Starts ready to burst immediately.
	 */
	BDEV_QOS_MODE_BURST_READY,
	/**
	 * Starts strict like leaky bucket, but can burst later if credits are earned.
	 */
	BDEV_QOS_MODE_EARNED_BURST,
};

struct token_bucket {
	/*
	 * Current tokens available. Consumers subtract from this; it never goes
	 * below zero. steady_bucket->tokens is accessed by multiple I/O threads
	 * via atomics; burst_bucket->tokens is touched only by the app-thread
	 * refill poller and requires no atomic operations.
	 */
	uint64_t tokens;

	/* Upper bound on tokens. Adding income beyond this amount produces
	 * overflow that may be redirected to the burst bucket.
	 */
	uint64_t capacity;
};

struct local_token_bucket;

struct global_token_bucket {
	/*
	 * Steady bucket is the primary "spending account" that I/O threads consume
	 * tokens from directly (via atomic_sub_floor). Its capacity and initial
	 * fill depend on the operating mode:
	 *
	 *   STRICT:       capacity = income_per_refill; starts empty.
	 *                 Tokens are replenished at exactly avg_rate — no bursting.
	 *
	 *   BURST_READY:  capacity = burst_size (≥ avg_rate); starts fully loaded.
	 *                 The pre-filled headroom lets the workload burst immediately
	 *                 without having to earn any credits first.
	 *
	 *   EARNED_BURST: capacity = income_per_refill + transfer_per_refill;
	 *                 starts empty. Each tick receives income_per_refill new
	 *                 tokens; additional tokens are transferred from the burst
	 *                 bucket (up to transfer_per_refill) to deploy saved credits.
	 *
	 * Because multiple I/O threads subtract tokens concurrently, its tokens
	 * field is accessed with atomics.
	 */
	struct token_bucket steady_bucket;

	/*
	 * Burst bucket is the "savings account" used exclusively in EARNED_BURST
	 * mode (capacity = 0 in STRICT and BURST_READY, so it is never touched).
	 *
	 * It fills when the workload is idle: income added to a full steady bucket
	 * overflows into the burst bucket (up to burst_bucket->capacity).
	 *
	 * It drains when the workload is busy: each tick, up to transfer_per_refill
	 * tokens are moved from burst bucket → steady bucket, deploying the saved
	 * credits to sustain a burst above avg_rate.
	 *
	 * The burst bucket is read and written only by the single app-thread refill
	 * poller, so no atomic operations are required.
	 */
	struct token_bucket burst_bucket;

	/* Ticks at last refill was done. */
	uint64_t last_refill_ticks;

	/* Refill period in ticks */
	uint64_t refill_period_ticks;

	/* The number of new tokens generated on each refill, based on avg_rate. */
	uint64_t income_per_refill;

	/* The maximum rate at which saved tokens can be moved from burst_bucket
	 * to steady bucket.
	 */
	uint64_t transfer_per_refill;

	/* Income of periods missed by late refills that the steady bucket may
	 * still hold above its capacity. Used only while
	 * global_token_bucket_has_late_allowance() is true. Read and written only
	 * by the refill poller.
	 */
	uint64_t late_allowance;

	/* Steady token count established by the last refill. An on-time refill
	 * does not raise the bucket above this or the capacity, except for a
	 * grant a local bucket returns. Read and written only by the refill poller.
	 */
	uint64_t steady_level;

	/* The metric this token bucket applies to. */
	enum bdev_qos_metric metric;

	/* The operating mode this token bucket uses. */
	enum bdev_qos_mode mode;

	/* Number of local buckets for this global bucket. */
	uint32_t num_local_buckets;

	/* Number of local buckets that are not idle. Protected by the spinlock. */
	uint32_t num_active_buckets;

	/* Rotates which local buckets with I/O queued get the remainder of a
	 * refill shared by demand. Protected by the spinlock.
	 */
	uint32_t remainder_cursor;

	/* Tokens held by local buckets removed since the last refill, which the
	 * next refill returns to the global bucket. Protected by the spinlock.
	 */
	uint64_t released;

	/* Local buckets for this global bucket. */
	TAILQ_HEAD(, local_token_bucket) local_buckets;

	/* Spinlock to protect local bucket list and count. */
	struct spdk_spinlock spinlock;

	/* The long-term average rate set by user. */
	uint64_t avg_rate;

	/* The duration in seconds for which the burst rate is maintained. */
	uint64_t max_burst_time_in_sec;

	/* Tokens every local bucket is guaranteed from each refill. 0 shares each
	 * refill by the demand of the local buckets instead.
	 */
	uint64_t per_core_guaranteed_refill;

	/* Minimum batch size to withdraw for this bucket. */
	uint64_t min_withdraw_batch_size;

	/* Maximum batch size to withdraw for this bucket. */
	uint64_t max_withdraw_batch_size;

	/* Step size to increase the withdraw batch on success. */
	uint64_t additive_increase_step;
};

/*
 * Note: The capacity of the local token bucket is unlimited. When a local bucket
 * needs tokens for a large I/O, if it does not have enough, it repeatedly withdraws
 * from the global bucket until it accumulates enough tokens for the I/O.
 * Hence, there is no unnecessary I/O rejection or split due to rate limiter.
 */
struct local_token_bucket {
	/* Number of tokens currently cached locally. Ready for immediate,
	 * lock-free spending.
	 */
	uint64_t tokens;

	/* The current size of the batch this local bucket will try to withdraw.
	 * This value is dynamically adjusted by the Additive Increase Multiplicative Decrease
	 * (AIMD) algorithm.
	 */
	uint64_t withdraw_batch_size;

	/* The threshold for sending guaranteed tokens back to the shared global bucket.
	 * This limits how many tokens an idle or low-load local bucket can buffer.
	 * This limit is strictly enforced when the I/O queue is empty, but effectively
	 * ignored when I/Os are queued to allow accumulation for requests larger than
	 * the bucket size. Unused when the refill is shared by demand, which caps
	 * the grant at the share instead.
	 */
	uint64_t capacity;

	/* Tokens allocated by the refill operation, waiting to be claimed. */
	uint64_t refill_grant;

	/* Set by the owning I/O thread when it claims or withdraws tokens, and
	 * cleared by the refill poller. Accessed with atomics.
	 */
	bool active;

	/* Consecutive refills that found this local bucket neither active nor
	 * throttled, saturated at BDEV_QOS_IDLE_REFILLS, where the local bucket
	 * is idle. Protected by the spinlock of the global bucket.
	 */
	uint64_t idle_refills;

	/* Tokens claimed from the grant or withdrawn from the global bucket so
	 * far. Written only by the owning I/O thread, and read by the refill
	 * poller, with atomics.
	 */
	uint64_t taken;

	/* last_taken, demand, share and unbounded are protected by the spinlock of
	 * the global bucket.
	 */

	/* taken when the last refill ran. */
	uint64_t last_taken;

	/* Estimated tokens this local bucket spends in a refill period. */
	uint64_t demand;

	/* Share of the current refill when the refill is shared by demand. Valid
	 * only while unbounded is false.
	 */
	uint64_t share;

	/* I/O is queued, so the demand is not known and the share is not bounded by it. */
	bool unbounded;

	/* List to queue the I/Os blocked to this bucket. */
	bdev_io_tailq_t queued_io;

	/* Whether queued_io is not empty. Written by the owning I/O thread after
	 * every change to queued_io, so that the refill poller can read it.
	 */
	bool has_queued_io;

	/* Function to attempt consuming tokens for the I/O. */
	bool (*consume)(struct local_token_bucket *local_bucket, struct spdk_bdev_io *bdev_io);

	/* Pointer to the global token bucket. */
	struct global_token_bucket *global_bucket;

	/* Accumulated statistics. Written only by the owning I/O thread; no locking needed. */
	struct {
		uint64_t throttled_events;
		uint64_t throttled_ticks;
	} stat;

	/*
	 * TSC when the first I/O was queued into an otherwise-empty queue (bucket
	 * transitioned from unthrottled to throttled). 0 means not currently throttled.
	 */
	uint64_t throttle_start_tsc;

	STAILQ_ENTRY(local_token_bucket) slink;
	TAILQ_ENTRY(local_token_bucket) link;
};

struct bdev_burst_qos {
	struct spdk_bdev_qos_impl base;

	struct global_token_bucket global_buckets[BDEV_QOS_NUM_METRICS];

	/*
	 * Cumulative throttle stats from channels that have been destroyed.
	 * Active channel stats are folded in here on channel put so aggregated
	 * get_stats remains useful after I/O channels are torn down.
	 */
	struct {
		uint64_t throttled_events;
		uint64_t throttled_ticks;
	} retained_stat[BDEV_QOS_NUM_METRICS];

	TAILQ_ENTRY(bdev_burst_qos) link;
};

struct bdev_burst_qos_poll_group;

struct bdev_burst_qos_channel {
	struct spdk_bdev_qos_channel_impl base;

	struct local_token_bucket local_buckets[BDEV_QOS_NUM_METRICS];
	STAILQ_HEAD(, local_token_bucket) local_bucket_list;

	struct bdev_burst_qos *bqos;

	struct bdev_burst_qos_poll_group *bgroup;

	TAILQ_ENTRY(bdev_burst_qos_channel) link;
};

struct bdev_burst_qos_mgr {
	uint64_t last_tick_tsc;
	uint64_t tick_period_tsc;
	uint64_t ticks;

	struct spdk_poller *poller;

	TAILQ_HEAD(, bdev_burst_qos) bqos_list;
};

struct bdev_burst_qos_poll_group {
	TAILQ_HEAD(, bdev_burst_qos_channel) bqos_ch_list;
	struct spdk_poller *retry_poller;
	/* Continuation cursor */
	struct bdev_burst_qos_channel *next_ch;
};

static struct spdk_bdev_qos_module bdev_burst_qos_if;

static struct bdev_burst_qos_mgr g_qos_mgr = {
	.last_tick_tsc = 0,
	.tick_period_tsc = 0,
	.ticks = 0,
	.poller = NULL,
	.bqos_list = TAILQ_HEAD_INITIALIZER(g_qos_mgr.bqos_list),
};

static struct bdev_burst_qos_opts g_qos_opts = {
	.tick_period_us = BDEV_QOS_TICK_PERIOD_US,
	.max_io_withdraw_batch_size = BDEV_QOS_MAX_IO_WITHDRAW_BATCH_SIZE,
	.io_additive_increase_step = BDEV_QOS_IO_ADDITIVE_INCREASE_STEP,
	.max_byte_withdraw_batch_size = BDEV_QOS_MAX_BYTE_WITHDRAW_BATCH_SIZE,
	.byte_additive_increase_step = BDEV_QOS_BYTE_ADDITIVE_INCREASE_STEP,
	.retry_budget = BDEV_QOS_DEFAULT_RETRY_BUDGET,
};

static inline struct bdev_burst_qos *
bdev_burst_qos(struct spdk_bdev_qos_impl *qos_impl)
{
	return SPDK_CONTAINEROF(qos_impl, struct bdev_burst_qos, base);
}

static inline struct bdev_burst_qos_channel *
bdev_burst_qos_channel(struct spdk_bdev_qos_channel_impl *qos_ch_impl)
{
	return SPDK_CONTAINEROF(qos_ch_impl, struct bdev_burst_qos_channel, base);
}

static inline struct bdev_burst_qos_channel *
bdev_burst_qos_find_channel(struct spdk_bdev_qos_channel *qos_ch)
{
	struct spdk_bdev_qos_channel_impl *qos_ch_impl;

	qos_ch_impl = spdk_bdev_qos_channel_find_impl(qos_ch, &bdev_burst_qos_if);
	return qos_ch_impl != NULL ? bdev_burst_qos_channel(qos_ch_impl) : NULL;
}

static const char *
bdev_qos_metric_str(enum bdev_qos_metric metric)
{
	switch (metric) {
	case BDEV_QOS_RW_IOPS:
		return "rw_iops";
	case BDEV_QOS_RW_BPS:
		return "rw_mbps";
	case BDEV_QOS_R_BPS:
		return "r_mbps";
	case BDEV_QOS_W_BPS:
		return "w_mbps";
	default:
		return NULL;
	}
}

static const char *
bdev_qos_mode_str(enum bdev_qos_mode mode)
{
	switch (mode) {
	case BDEV_QOS_MODE_STRICT:
		return "strict";
	case BDEV_QOS_MODE_BURST_READY:
		return "burst_ready";
	case BDEV_QOS_MODE_EARNED_BURST:
		return "earned_burst";
	default:
		return NULL;
	}
}

static inline bool
bdev_qos_metric_is_iops(enum bdev_qos_metric metric)
{
	assert(metric >= 0 && metric < BDEV_QOS_NUM_METRICS);

	switch (metric) {
	case BDEV_QOS_RW_IOPS:
		return true;
	case BDEV_QOS_RW_BPS:
	case BDEV_QOS_R_BPS:
	case BDEV_QOS_W_BPS:
		return false;
	case BDEV_QOS_NUM_METRICS:
	default:
		return false;
	}
}

/*
 * Add to_add to *value and saturate at cap. The return value is the part of
 * the sum that did not fit. When pushed_out is not NULL, it is set to the
 * part of the previous value that the cap pushed out.
 */
static inline uint64_t
_atomic_add_capped(uint64_t *value, uint64_t to_add, uint64_t cap, uint64_t *pushed_out)
{
	uint64_t current, new, potential, overflow;
	bool wrapped;

	current = __atomic_load_n(value, __ATOMIC_RELAXED);
	while (true) {
		potential = current + to_add;
		wrapped = potential < current;
		if (wrapped || potential > cap) {
			new = cap;
			/* potential - cap is exact modulo 2^64. It only falls short when
			 * the sum wrapped and the true excess is 2^64 or more.
			 */
			overflow = (wrapped && potential >= cap) ? UINT64_MAX : potential - cap;
		} else {
			new = potential;
			overflow = 0;
		}
		if (__atomic_compare_exchange_n(value, &current, new, false,
						__ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
			if (pushed_out != NULL) {
				*pushed_out = current > cap ? current - cap : 0;
			}
			return overflow;
		}
		spdk_pause();
	}
}

static inline uint64_t
atomic_add_capped(uint64_t *value, uint64_t to_add, uint64_t cap)
{
	return _atomic_add_capped(value, to_add, cap, NULL);
}

static inline uint64_t
atomic_sub_floor(uint64_t *value, uint64_t to_sub)
{
	uint64_t current, new, actual_sub;

	current = __atomic_load_n(value, __ATOMIC_RELAXED);
	while (true) {
		if (current == 0) {
			/* There is nothing to withdraw. */
			return 0;
		}
		actual_sub = spdk_min(current, to_sub);
		new = current - actual_sub;
		if (__atomic_compare_exchange_n(value, &current, new, false,
						__ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
			return actual_sub;
		}
		spdk_pause();
	}
}

void
bdev_burst_qos_get_opts(struct bdev_burst_qos_opts *opts, size_t opts_size)
{
	if (opts == NULL) {
		SPDK_ERRLOG("opts should not be NULL.\n");
		return;
	}

	if (opts_size == 0) {
		SPDK_ERRLOG("opts_size should not be zero value.\n");
		return;
	}

	opts->opts_size = opts_size;

#define SET_FIELD(field) \
	if (offsetof(struct bdev_burst_qos_opts, field) + sizeof(opts->field) <= opts_size) { \
		opts->field = g_qos_opts.field; \
	} \

	SET_FIELD(tick_period_us);
	SET_FIELD(max_io_withdraw_batch_size);
	SET_FIELD(io_additive_increase_step);
	SET_FIELD(max_byte_withdraw_batch_size);
	SET_FIELD(byte_additive_increase_step);
	SET_FIELD(retry_budget);

	/* Do not remove this statement, you should always update this statement when you adding
	 * a new field, and do not forget to add the SET_FIELD statement for your added field. */
	SPDK_STATIC_ASSERT(sizeof(struct bdev_burst_qos_opts) == 56, "Incorrect size");

#undef SET_FIELD
}

int
bdev_burst_qos_set_opts(const struct bdev_burst_qos_opts *opts)
{
	if (opts == NULL) {
		SPDK_ERRLOG("opts cannot be NULL.\n");
		return -EINVAL;
	}

	if (opts->opts_size == 0) {
		SPDK_ERRLOG("opts_size inside opts cannot be zero value.\n");
		return -EINVAL;
	}

	if (opts->tick_period_us == 0 || opts->tick_period_us > SPDK_SEC_TO_USEC) {
		SPDK_ERRLOG("tick_period must not be 0 or larger than 1 second.\n");
		return -EINVAL;
	}

	if (opts->max_io_withdraw_batch_size < BDEV_QOS_MIN_IO_WITHDRAW_BATCH_SIZE) {
		SPDK_ERRLOG("max_io_withdraw_batch_size was %" PRIu64 " but must be not less than %d.\n",
			    opts->max_io_withdraw_batch_size, BDEV_QOS_MIN_IO_WITHDRAW_BATCH_SIZE);
		return -EINVAL;
	}

	if (opts->io_additive_increase_step == 0 ||
	    opts->io_additive_increase_step > opts->max_io_withdraw_batch_size) {
		SPDK_ERRLOG("io_additive_increase_step was %" PRIu64 " but must be non-zero and"
			    " not larger than max_io_withdraw_batch_size %" PRIu64 "\n",
			    opts->io_additive_increase_step,
			    opts->max_io_withdraw_batch_size);
		return -EINVAL;
	}

	if (opts->max_byte_withdraw_batch_size < BDEV_QOS_MIN_BYTE_WITHDRAW_BATCH_SIZE) {
		SPDK_ERRLOG("max_byte_withdraw_batch_size was %" PRIu64 " but must be not less than %d.\n",
			    opts->max_byte_withdraw_batch_size, BDEV_QOS_MIN_BYTE_WITHDRAW_BATCH_SIZE);
		return -EINVAL;
	}

	if (opts->byte_additive_increase_step == 0 ||
	    opts->byte_additive_increase_step > opts->max_byte_withdraw_batch_size) {
		SPDK_ERRLOG("byte_additive_increase_step was %" PRIu64 " but must be non-zero and"
			    " not larger than max_byte_withdraw_batch_size %" PRIu64 "\n",
			    opts->byte_additive_increase_step,
			    opts->max_byte_withdraw_batch_size);
		return -EINVAL;
	}

	if (opts->retry_budget > UINT32_MAX) {
		SPDK_ERRLOG("retry_budget %" PRIu64 " exceeds maximum supported value %u.\n",
			    opts->retry_budget, UINT32_MAX);
		return -EINVAL;
	}

#define SET_FIELD(field) \
        if (offsetof(struct bdev_burst_qos_opts, field) + sizeof(opts->field) <= opts->opts_size) { \
                g_qos_opts.field = opts->field; \
        } \

	SET_FIELD(tick_period_us);
	SET_FIELD(max_io_withdraw_batch_size);
	SET_FIELD(io_additive_increase_step);
	SET_FIELD(max_byte_withdraw_batch_size);
	SET_FIELD(byte_additive_increase_step);
	SET_FIELD(retry_budget);

	g_qos_opts.opts_size = opts->opts_size;

#undef SET_FIELD

	/* A retry_budget of 0 selects the default. Resolve it here because opts may
	 * be smaller than this field.
	 */
	if (g_qos_opts.retry_budget == 0) {
		g_qos_opts.retry_budget = BDEV_QOS_DEFAULT_RETRY_BUDGET;
	}

	return 0;
}

/*
 * Attempt withdrawing tokens from the global bucket.
 *
 * \param global_bucket Global token bucket
 * \param tokens_to_withdraw Amount of tokens to withdraw.
 *
 * \return amount of tokens actually withdrawn.
 */
static inline uint64_t
global_token_bucket_withdraw(struct global_token_bucket *global_bucket,
			     uint64_t tokens_to_withdraw)
{
	struct token_bucket *steady_bucket = &global_bucket->steady_bucket;

	if (global_bucket->avg_rate == UINT64_MAX) {
		/* The bucket is disabled. */
		return tokens_to_withdraw;
	}

	return atomic_sub_floor(&steady_bucket->tokens, tokens_to_withdraw);
}

/*
 * A late refill pays the income of every missed period at once, and idle local
 * buckets return their share of it. Without a burst bucket to save it in, the
 * steady bucket may hold it above its capacity. Every refill must then reach
 * the steady bucket, even one that adds nothing, to clamp it back.
 * burst_ready has no burst bucket either, but its steady bucket already holds
 * up to burst_size, and anything above that would pass the burst limit.
 */
static inline bool
global_token_bucket_has_late_allowance(struct global_token_bucket *global_bucket)
{
	return global_bucket->burst_bucket.capacity == 0 &&
	       global_bucket->mode != BDEV_QOS_MODE_BURST_READY;
}

/*
 * After a stall, only the I/O the host queued is waiting, and the rest of the
 * missed income can be spent only as fast as the device runs above the limit,
 * which takes many periods. So the allowance shrinks by half a period of income
 * per refill, and the missed income stays available for twice as long as it was
 * missed.
 * Only a late refill that finds I/O throttled adds to the allowance. Without
 * it, the device lost nothing to the stall, and the missed income would only
 * become a burst once I/O starts.
 */
static inline void
global_token_bucket_update_late_allowance(struct global_token_bucket *global_bucket,
		uint64_t num_refills, bool throttled)
{
	uint64_t income = global_bucket->income_per_refill;
	uint64_t decay, missed;

	decay = spdk_divide_round_up(income, 2) * num_refills;
	if (global_bucket->late_allowance > decay) {
		global_bucket->late_allowance -= decay;
	} else {
		global_bucket->late_allowance = 0;
	}

	if (!throttled) {
		return;
	}

	/* At most one second of income, so a long stall cannot become a long burst.
	 * missed is compared with the refills per second, because missed * income
	 * may overflow after a long stall.
	 */
	missed = num_refills - 1;
	if (missed > global_bucket->avg_rate / income) {
		global_bucket->late_allowance = global_bucket->avg_rate;
	} else {
		global_bucket->late_allowance = spdk_min(global_bucket->late_allowance + missed * income,
						global_bucket->avg_rate);
	}
}

static inline void
_global_token_bucket_refill(struct global_token_bucket *global_bucket,
			    uint64_t tokens_to_refill, uint64_t num_refills,
			    uint64_t grant_returned)
{
	struct token_bucket *steady_bucket = &global_bucket->steady_bucket;
	struct token_bucket *burst_bucket = &global_bucket->burst_bucket;
	uint64_t cap, overflow, tokens_to_transfer, transfer;

	cap = steady_bucket->capacity;
	if (global_token_bucket_has_late_allowance(global_bucket)) {
		uint64_t floor;

		cap += global_bucket->late_allowance;

		/* An idle device must not fill the allowance back up with on-time
		 * income. A returned grant was counted in the level, so it can come back.
		 */
		if (num_refills == 1) {
			floor = spdk_max(global_bucket->steady_level, steady_bucket->capacity);
			cap = spdk_min(cap, floor + grant_returned);
		}
	}

	/* Add income to steady bucket first. */
	overflow = atomic_add_capped(&steady_bucket->tokens, tokens_to_refill, cap);

	if (overflow > 0 && burst_bucket->capacity != 0) {
		/* Handle overflow into burst bucket. */
		burst_bucket->tokens = spdk_min(burst_bucket->tokens + overflow,
						burst_bucket->capacity);

	} else if (burst_bucket->tokens > 0) {
		/* Eagerly transfer from burst bucket to steady bucket. */
		tokens_to_transfer = spdk_min(burst_bucket->tokens,
					      global_bucket->transfer_per_refill);

		overflow = atomic_add_capped(&steady_bucket->tokens, tokens_to_transfer,
					     steady_bucket->capacity);

		transfer = tokens_to_transfer - overflow;
		if (transfer > 0) {
			burst_bucket->tokens -= transfer;
		}
	}

	if (global_token_bucket_has_late_allowance(global_bucket)) {
		global_bucket->steady_level = __atomic_load_n(&steady_bucket->tokens,
					      __ATOMIC_RELAXED);
	}
}

static uint64_t local_token_bucket_refill(struct local_token_bucket *local_bucket,
		uint64_t tokens_to_refill, uint64_t cap, uint64_t *grant_returned);

/* For threads other than the owning I/O thread, which must not touch queued_io. */
static inline bool
local_token_bucket_has_queued_io(struct local_token_bucket *local_bucket)
{
	return __atomic_load_n(&local_bucket->has_queued_io, __ATOMIC_RELAXED);
}

/*
 * An I/O queued in the bucket of one metric does not reach the buckets of the
 * later metrics, so the whole channel counts as throttled. The queues of the
 * channel are not locked, so the answer can be stale by an I/O that is being
 * queued or retried.
 */
static bool
local_token_bucket_channel_has_queued_io(struct local_token_bucket *local_bucket)
{
	struct local_token_bucket *first = local_bucket - local_bucket->global_bucket->metric;
	struct bdev_burst_qos_channel *bqos_ch;
	int i;

	bqos_ch = SPDK_CONTAINEROF(first, struct bdev_burst_qos_channel, local_buckets[0]);

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		if (local_token_bucket_has_queued_io(&bqos_ch->local_buckets[i])) {
			return true;
		}
	}

	return false;
}

static inline bool
local_token_bucket_is_idle(struct local_token_bucket *local_bucket)
{
	return local_bucket->idle_refills >= BDEV_QOS_IDLE_REFILLS;
}

/*
 * A local bucket becomes idle after BDEV_QOS_IDLE_REFILLS refills without
 * claiming or withdrawing tokens and without I/O queued in its channel. An idle
 * local bucket gets no share of the refills, so it holds no grant. Its first
 * claim or withdrawal makes it active again at the next refill, and until then
 * it takes from the global bucket.
 *
 * \param local_bucket Local token bucket.
 * \param queued Whether I/O is queued in the channel of the local bucket.
 * \param num_refills Number of refill periods since the last refill.
 * \param grant_returned Incremented by the grant taken back.
 *
 * \return the grant taken back from a local bucket that has just become idle.
 */
static uint64_t
local_token_bucket_update_idle(struct local_token_bucket *local_bucket, bool queued,
			       uint64_t num_refills, uint64_t *grant_returned)
{
	struct global_token_bucket *global_bucket = local_bucket->global_bucket;
	bool busy, was_idle;
	uint64_t grant;

	/* One sample per refill. A claim or withdrawal that sets active after this
	 * exchange is counted at the next refill.
	 */
	busy = __atomic_exchange_n(&local_bucket->active, false, __ATOMIC_RELAXED) || queued;
	was_idle = local_token_bucket_is_idle(local_bucket);
	if (busy) {
		local_bucket->idle_refills = 0;
	} else if (!was_idle) {
		local_bucket->idle_refills = spdk_min(local_bucket->idle_refills + num_refills,
						      BDEV_QOS_IDLE_REFILLS);
	}

	/* No change: busy and was active, quiet and was idle, or quiet and was
	 * active but still short of BDEV_QOS_IDLE_REFILLS quiet refills.
	 */
	if (local_token_bucket_is_idle(local_bucket) == was_idle) {
		return 0;
	}

	/* Busy and was idle, so active again. */
	if (was_idle) {
		global_bucket->num_active_buckets++;
		return 0;
	}

	/* Quiet and was active, and has reached BDEV_QOS_IDLE_REFILLS quiet
	 * refills, so idle now.
	 */
	assert(global_bucket->num_active_buckets > 0);
	global_bucket->num_active_buckets--;

	grant = __atomic_exchange_n(&local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
	*grant_returned += grant;
	return grant;
}

/*
 * Estimate the tokens a local bucket spends in a refill period from what it
 * took since the last refill. The estimate follows a rise at once, so a
 * growing load gets its share from the next refill, and decays by a quarter
 * of the difference per refill, so a short dip does not take the share away.
 * A late refill decays it once for every period it covers. It does not decay
 * while I/O is queued in the channel, because the local bucket then took what
 * it got rather than what it needed, as during a stall of the refills or while
 * another metric holds the I/O back.
 */
static void
local_token_bucket_update_demand(struct local_token_bucket *local_bucket, bool queued,
				 uint64_t num_refills)
{
	uint64_t taken, consumed, i;

	taken = __atomic_load_n(&local_bucket->taken, __ATOMIC_RELAXED);
	consumed = (taken - local_bucket->last_taken) / num_refills;
	local_bucket->last_taken = taken;

	if (consumed >= local_bucket->demand) {
		local_bucket->demand = consumed;
		return;
	}

	if (queued) {
		return;
	}

	/* Decay once for every period the refill covers, as on-time refills would
	 * have. Each step keeps three quarters of the difference, rounded down, so
	 * the loop ends within 152 steps however large num_refills is.
	 */
	for (i = 0; i < num_refills && local_bucket->demand > consumed; i++) {
		local_bucket->demand = consumed + (local_bucket->demand - consumed) * 3 / 4;
	}
}

/*
 * Share a refill among the local buckets that are not idle by their demand,
 * in one round of water filling. A local bucket without I/O queued gets its
 * estimated demand with a quarter of it and the minimum withdraw batch of
 * headroom, but no more than an even share. The local buckets with I/O queued,
 * whose demand is not known, split the rest evenly, and take turns at what
 * does not split. The rest goes to the global bucket if no local bucket has
 * I/O queued, and serves a demand that grows within a period. An I/O queued
 * for another metric does not count, because it cannot spend this metric's
 * tokens until the other metric lets it through. The estimate of its local
 * bucket holds meanwhile, so it gets what it spent before.
 *
 * The grant of a local bucket without I/O queued is capped at its share of one
 * period, so the part of the last share it did not spend, and the income of
 * periods a late refill missed, go back to the global bucket, whose limits
 * apply to them.
 *
 * \param global_bucket Global token bucket.
 * \param tokens_to_refill Tokens to share.
 * \param num_refills Number of refill periods the tokens are for.
 * \param grant_returned Incremented by the grants the caps pushed out.
 *
 * \return the tokens to add to the global bucket.
 */
static uint64_t
global_token_bucket_share_by_demand(struct global_token_bucket *global_bucket,
				    uint64_t tokens_to_refill, uint64_t num_refills,
				    uint64_t *grant_returned)
{
	struct local_token_bucket *local_bucket;
	uint64_t fair_share, want, allotted, rest, level, remainder, share, to_global;
	uint32_t num_unbounded, index, first;

	assert(global_bucket->num_active_buckets > 0);
	fair_share = tokens_to_refill / global_bucket->num_active_buckets;

	allotted = 0;
	num_unbounded = 0;
	TAILQ_FOREACH(local_bucket, &global_bucket->local_buckets, link) {
		if (local_token_bucket_is_idle(local_bucket)) {
			continue;
		}

		local_bucket->unbounded = local_token_bucket_has_queued_io(local_bucket);
		if (local_bucket->unbounded) {
			num_unbounded++;
			continue;
		}

		want = local_bucket->demand + local_bucket->demand / 4 +
		       global_bucket->min_withdraw_batch_size;
		local_bucket->share = spdk_min(want * num_refills, fair_share);
		allotted += local_bucket->share;
	}

	rest = tokens_to_refill - allotted;
	to_global = 0;
	level = 0;
	remainder = 0;
	first = 0;
	if (num_unbounded == 0) {
		to_global = rest;
	} else {
		level = rest / num_unbounded;
		remainder = rest % num_unbounded;
		first = global_bucket->remainder_cursor % num_unbounded;
		global_bucket->remainder_cursor = (first + remainder) % num_unbounded;
	}

	index = 0;
	TAILQ_FOREACH(local_bucket, &global_bucket->local_buckets, link) {
		if (local_token_bucket_is_idle(local_bucket)) {
			continue;
		}

		if (local_bucket->unbounded) {
			share = level;
			/* Unbounded local buckets first..first + remainder - 1, wrapping. */
			if ((index + num_unbounded - first) % num_unbounded < remainder) {
				share++;
			}
			index++;
		} else {
			share = local_bucket->share;
		}
		to_global += local_token_bucket_refill(local_bucket, share, share / num_refills,
						       grant_returned);
	}

	return to_global;
}

/*
 * Share a refill evenly among the local buckets that are not idle. The grant
 * of a local bucket is capped at per_core_guaranteed_refill, and what does not
 * divide evenly goes to the global bucket.
 *
 * \param global_bucket Global token bucket.
 * \param tokens_to_refill Tokens to share.
 * \param grant_returned Incremented by the grants the caps pushed out.
 *
 * \return the tokens to add to the global bucket.
 */
static uint64_t
global_token_bucket_share_evenly(struct global_token_bucket *global_bucket,
				 uint64_t tokens_to_refill, uint64_t *grant_returned)
{
	struct local_token_bucket *local_bucket;
	uint64_t fair_share, to_global, cap;

	assert(global_bucket->num_active_buckets > 0);
	fair_share = tokens_to_refill / global_bucket->num_active_buckets;
	to_global = tokens_to_refill % global_bucket->num_active_buckets;

	TAILQ_FOREACH(local_bucket, &global_bucket->local_buckets, link) {
		if (local_token_bucket_is_idle(local_bucket)) {
			continue;
		}
		cap = __atomic_load_n(&local_bucket->capacity, __ATOMIC_RELAXED);
		to_global += local_token_bucket_refill(local_bucket, fair_share, cap,
						       grant_returned);
	}

	return to_global;
}

/*
 * To ensure the average rate is maintained accurately even if the periodic timer is
 * delayed or missed, the refill function calculates elapsed_ticks by itself.
 * This allows it to calculate and the correct amount of tokens to compensate for
 * the time that has passed since the last call.
 *
 * \param global_bucket Global token bucket.
 */
static inline void
global_token_bucket_refill(struct global_token_bucket *global_bucket)
{
	uint64_t elapsed_ticks, num_refills;
	uint64_t tokens_to_refill, to_global, grant_returned;
	struct local_token_bucket *local_bucket;
	bool has_late_allowance, throttled, queued, share_by_demand;

	assert(spdk_thread_is_app_thread(NULL));

	if (global_bucket->avg_rate == UINT64_MAX) {
		/* The bucket is disabled. */
		return;
	}

	assert(g_qos_mgr.ticks >= global_bucket->last_refill_ticks);
	elapsed_ticks = g_qos_mgr.ticks - global_bucket->last_refill_ticks;

	/* Check if the mandatory refill period passed. */
	if (elapsed_ticks < global_bucket->refill_period_ticks) {
		return;
	}

	num_refills = elapsed_ticks / global_bucket->refill_period_ticks;

	global_bucket->last_refill_ticks += num_refills * global_bucket->refill_period_ticks;

	tokens_to_refill = global_bucket->income_per_refill * num_refills;

	has_late_allowance = global_token_bucket_has_late_allowance(global_bucket);
	share_by_demand = global_bucket->per_core_guaranteed_refill == 0;
	throttled = false;
	grant_returned = 0;
	to_global = 0;
	spdk_spin_lock(&global_bucket->spinlock);
	TAILQ_FOREACH(local_bucket, &global_bucket->local_buckets, link) {
		queued = local_token_bucket_channel_has_queued_io(local_bucket);
		/* No refill ran during the stall, so I/O throttled then is
		 * still queued.
		 */
		throttled = throttled || queued;
		to_global += local_token_bucket_update_idle(local_bucket, queued, num_refills,
				&grant_returned);
		if (share_by_demand) {
			local_token_bucket_update_demand(local_bucket, queued, num_refills);
		}
	}

	to_global += global_bucket->released;
	grant_returned += global_bucket->released;
	global_bucket->released = 0;

	if (global_bucket->num_active_buckets == 0) {
		to_global += tokens_to_refill;
	} else if (share_by_demand) {
		to_global += global_token_bucket_share_by_demand(global_bucket, tokens_to_refill,
				num_refills, &grant_returned);
	} else {
		to_global += global_token_bucket_share_evenly(global_bucket, tokens_to_refill,
				&grant_returned);
	}
	spdk_spin_unlock(&global_bucket->spinlock);

	if (has_late_allowance) {
		global_token_bucket_update_late_allowance(global_bucket, num_refills, throttled);
	}

	if (to_global > 0 || global_bucket->burst_bucket.tokens > 0 ||
	    global_token_bucket_has_late_allowance(global_bucket)) {
		/* Excess tokens are back to the global pool to maintain work-conserving
		 * behavior. Also allow burst credits to transfer even when there is no
		 * excess refill to the global pool. A bucket with a late allowance
		 * enters with nothing to add so a steady bucket left above its
		 * capacity is clamped here.
		 */
		_global_token_bucket_refill(global_bucket, to_global, num_refills,
					    grant_returned);
	}
}

static void
token_bucket_reset(struct token_bucket *bucket)
{
	bucket->tokens = 0;
	bucket->capacity = 0;
}

/*
 * Grants and demand estimates are sized for the limit in place, so a new limit
 * must not inherit them.
 */
static void
global_token_bucket_reset_shares(struct global_token_bucket *global_bucket)
{
	struct local_token_bucket *local_bucket;

	spdk_spin_lock(&global_bucket->spinlock);
	TAILQ_FOREACH(local_bucket, &global_bucket->local_buckets, link) {
		__atomic_store_n(&local_bucket->refill_grant, 0, __ATOMIC_RELAXED);
		local_bucket->last_taken = __atomic_load_n(&local_bucket->taken, __ATOMIC_RELAXED);
		local_bucket->demand = 0;
	}
	global_bucket->released = 0;
	spdk_spin_unlock(&global_bucket->spinlock);
}

static void
global_token_bucket_reset(struct global_token_bucket *global_bucket)
{
	token_bucket_reset(&global_bucket->burst_bucket);
	token_bucket_reset(&global_bucket->steady_bucket);
	global_bucket->mode = BDEV_QOS_MODE_STRICT;
	global_bucket->avg_rate = UINT64_MAX;
	global_bucket->last_refill_ticks = 0;
	global_bucket->income_per_refill = 0;
	global_bucket->transfer_per_refill = 0;
	global_bucket->late_allowance = 0;
	global_bucket->steady_level = 0;
	global_bucket->refill_period_ticks = 0;
	global_bucket->max_burst_time_in_sec = 0;
	global_bucket->per_core_guaranteed_refill = 0;
	/* min_withdraw_batch_size is fixed by metric. */
	global_bucket->max_withdraw_batch_size = 0;
	global_bucket->additive_increase_step = 0;
}

static void
global_token_bucket_init(struct global_token_bucket *global_bucket,
			 enum bdev_qos_metric metric)
{
	global_bucket->metric = metric;
	if (bdev_qos_metric_is_iops(metric)) {
		global_bucket->min_withdraw_batch_size = BDEV_QOS_MIN_IO_WITHDRAW_BATCH_SIZE;
	} else {
		global_bucket->min_withdraw_batch_size = BDEV_QOS_MIN_BYTE_WITHDRAW_BATCH_SIZE;
	}
	TAILQ_INIT(&global_bucket->local_buckets);
	global_bucket->num_local_buckets = 0;
	spdk_spin_init(&global_bucket->spinlock);
	global_token_bucket_reset(global_bucket);
}

static void
global_token_bucket_fini(struct global_token_bucket *global_bucket)
{
	spdk_spin_destroy(&global_bucket->spinlock);
}

static void
global_token_bucket_add_local_bucket(struct global_token_bucket *global_bucket,
				     struct local_token_bucket *local_bucket)
{
	spdk_spin_lock(&global_bucket->spinlock);
	TAILQ_INSERT_TAIL(&global_bucket->local_buckets, local_bucket, link);
	global_bucket->num_local_buckets++;
	local_bucket->idle_refills = 0;
	global_bucket->num_active_buckets++;
	spdk_spin_unlock(&global_bucket->spinlock);
}

static void
global_token_bucket_remove_local_bucket(struct global_token_bucket *global_bucket,
					struct local_token_bucket *local_bucket)
{
	spdk_spin_lock(&global_bucket->spinlock);
	TAILQ_REMOVE(&global_bucket->local_buckets, local_bucket, link);
	/* Called on the thread of the channel, which owns tokens. */
	global_bucket->released += __atomic_exchange_n(&local_bucket->refill_grant, 0,
				   __ATOMIC_RELAXED) + local_bucket->tokens;
	local_bucket->tokens = 0;
	assert(global_bucket->num_local_buckets > 0);
	global_bucket->num_local_buckets--;
	if (!local_token_bucket_is_idle(local_bucket)) {
		assert(global_bucket->num_active_buckets > 0);
		global_bucket->num_active_buckets--;
	}
	spdk_spin_unlock(&global_bucket->spinlock);
}

/*
 * Configure the global token bucket based on the passed average rate.
 * Particularly, calculate and set the number of tokens to add on each refill tick, and
 * the max_burst_rate is the maximum rate the system can temporarily achieve.
 * This peak rate is only possible by consuming the "burst credits" that have been
 * saved up when the system's throughput was below the avg_rate.
 *
 * \param global_bucket Global token bucket.
 * \param avg_rate The long-term sustained throughput.
 * \param mode Operating mode.
 * \param burst_size The burst limit, in the same unit as avg_rate (Relevant only for
 *                   burst_ready mode).
 * \param max_burst_rate Peak rate allowed during a burst (Relevant only for earned_burst mode).
 * \param max_burst_time_in_sec The maximum duration max_burst_rate can be sustained (Relevant
 *                              only for earned_burst mode).
 * \param refill_period_us Requested refill period in microseconds, 100 ms if 0. A lower
 *                         bound only when per_core_guaranteed_refill is not 0.
 * \param per_core_guaranteed_refill Tokens every core is guaranteed from each refill, and so
 *                                   the most it can spend without reaching the shared pool.
 *                                   Multiplied by the core count to derive the refill period.
 *                                   0 shares each refill by the demand of the cores instead,
 *                                   and leaves the refill period at the requested one.
 */
static int
global_token_bucket_set(struct global_token_bucket *global_bucket, uint64_t avg_rate,
			enum bdev_qos_mode qos_mode, uint64_t burst_size,
			uint64_t max_burst_rate, uint64_t max_burst_time_in_sec,
			uint64_t refill_period_us, uint64_t per_core_guaranteed_refill,
			uint64_t max_withdraw_batch_size,
			uint64_t additive_increase_step)
{
	struct token_bucket *steady_bucket = &global_bucket->steady_bucket;
	struct token_bucket *burst_bucket = &global_bucket->burst_bucket;
	uint64_t min_rate, complement, ticks_per_sec, batch_demand;
	uint64_t requested_period_ticks, min_period_ticks, refill_period_ticks;
	bool period_clamped;

	switch (qos_mode) {
	case BDEV_QOS_MODE_STRICT:
	case BDEV_QOS_MODE_BURST_READY:
	case BDEV_QOS_MODE_EARNED_BURST:
		break;
	default:
		return -EINVAL;
	}

	if (avg_rate == 0 || avg_rate == UINT64_MAX) {
		global_token_bucket_reset(global_bucket);
		global_token_bucket_reset_shares(global_bucket);
		return 0;
	}

	if (bdev_qos_metric_is_iops(global_bucket->metric)) {
		min_rate = BDEV_QOS_MIN_IO_PER_SEC;
	} else {
		min_rate = BDEV_QOS_MIN_BYTE_PER_SEC;
		/* Bandwidth inputs are mebibytes. burst_size is a capacity in that
		 * unit, and 0 is left for the default of one second of avg_rate.
		 */
		avg_rate *= 1024 * 1024;
		max_burst_rate *= 1024 * 1024;
		burst_size *= 1024 * 1024;
	}

	if (max_withdraw_batch_size < global_bucket->min_withdraw_batch_size) {
		SPDK_ERRLOG("max_withdraw_batch_size was %" PRIu64 " but must be not less than %" PRIu64 ".\n",
			    max_withdraw_batch_size, global_bucket->min_withdraw_batch_size);
		return -EINVAL;
	}

	if (additive_increase_step == 0 || additive_increase_step > max_withdraw_batch_size) {
		SPDK_ERRLOG("additive_increase_step was %" PRIu64 " but must be non-zero and"
			    " not larger than max_withdraw_batch_size %" PRIu64 ".\n",
			    additive_increase_step, max_withdraw_batch_size);
		return -EINVAL;
	}

	complement = avg_rate % min_rate;
	if (complement != 0) {
		SPDK_WARNLOG("Requested avg_rate %" PRIu64 " is not multiple of %" PRIu64 "\n",
			     avg_rate, min_rate);
		avg_rate += min_rate - complement;
		SPDK_WARNLOG("Round up it to %" PRIu64 "\n", avg_rate);
	}

	/* Sanitize user input. A period of one tick leaves too few tokens per refill
	 * for an even share to be of use at a low rate on many cores.
	 */
	if (refill_period_us == 0) {
		refill_period_us = BDEV_QOS_DEFAULT_REFILL_PERIOD_US;
	}

	/* Align to the tick resolution. */
	refill_period_us = spdk_round_up(refill_period_us, g_qos_opts.tick_period_us);

	/* Derive the period in whole ticks. Ticks are the only granularity the refill
	 * poller can deliver, so deriving a frequency first and converting to ticks
	 * afterwards truncates the period while the income stays sized for the
	 * untruncated frequency, and the enforced rate then exceeds avg_rate.
	 */
	requested_period_ticks = refill_period_us / g_qos_opts.tick_period_us;

	/* The refill period only grows from the requested one, so this keeps the
	 * income of every refill at least one token. Without it, the bucket lets
	 * no I/O through, and the late allowance divides by the income.
	 */
	ticks_per_sec = SPDK_SEC_TO_USEC / g_qos_opts.tick_period_us;
	min_period_ticks = spdk_divide_round_up(ticks_per_sec, avg_rate);
	if (requested_period_ticks < min_period_ticks) {
		SPDK_ERRLOG("refill_period_us %" PRIu64 " gives no token per refill at avg_rate %"
			    PRIu64 ", and must be at least %" PRIu64 ".\n",
			    refill_period_us, avg_rate, min_period_ticks * g_qos_opts.tick_period_us);
		return -EINVAL;
	}

	/* Compare with the rounded avg_rate, which is the rate the bucket stores. */
	if (qos_mode == BDEV_QOS_MODE_EARNED_BURST &&
	    max_burst_rate != 0 && max_burst_rate < avg_rate) {
		SPDK_ERRLOG("max_burst_rate %" PRIu64 " is below avg_rate %" PRIu64 ".\n",
			    max_burst_rate, avg_rate);
		return -EINVAL;
	}

	/* Keep every rejection above this line, so that a rejected limit leaves
	 * the current one unchanged.
	 */
	global_bucket->mode = qos_mode;
	global_token_bucket_reset_shares(global_bucket);

	global_bucket->last_refill_ticks = g_qos_mgr.ticks;
	global_bucket->late_allowance = 0;
	global_bucket->steady_level = 0;

	global_bucket->avg_rate = avg_rate;

	global_bucket->per_core_guaranteed_refill = per_core_guaranteed_refill;
	global_bucket->max_withdraw_batch_size = max_withdraw_batch_size;
	global_bucket->additive_increase_step = additive_increase_step;

	/* Calculate total batch demand. We want to refill enough to satisfy one
	 * batched consumption for every local bucket per period.
	 */
	batch_demand = per_core_guaranteed_refill * spdk_env_get_core_count();

	/* The prioritize but protect logic. Stretch the period until a single refill
	 * covers the batch demand, rounding up so the guarantee is never short.
	 */
	min_period_ticks = spdk_divide_round_up(batch_demand * ticks_per_sec, avg_rate);

	refill_period_ticks = spdk_max(requested_period_ticks, min_period_ticks);

	/* One second is the longest period the refill accounting supports. */
	period_clamped = min_period_ticks > ticks_per_sec;
	refill_period_ticks = spdk_min(refill_period_ticks, ticks_per_sec);

	/* A longer period than requested is expected whenever the guarantee is sized
	 * for a full queue at a low rate, and it trades tail latency against
	 * contention among cores, so it is only informational. A period that would
	 * exceed the maximum is different: one refill cannot cover the guarantee.
	 */
	if (period_clamped || refill_period_ticks > requested_period_ticks) {
		const char *metric_str = bdev_qos_metric_str(global_bucket->metric);
		bool is_iops = bdev_qos_metric_is_iops(global_bucket->metric);
		const char *guarantee_unit = is_iops ? "I/Os" : "bytes";
		const char *rate_unit = is_iops ? "IOPS" : "MiB/s";
		uint64_t rate = is_iops ? avg_rate : avg_rate / (1024 * 1024);

		if (period_clamped) {
			SPDK_WARNLOG("%s: a guaranteed refill of %" PRIu64 " %s per core on %" PRIu32
				     " cores at %" PRIu64 " %s would need a %" PRIu64 " us refill period, "
				     "above the maximum of %" PRIu64 " us, so the guarantee cannot be covered. "
				     "Reduce the queue depth per core or the core count, or raise the rate.\n",
				     metric_str, per_core_guaranteed_refill, guarantee_unit,
				     spdk_env_get_core_count(), rate, rate_unit,
				     min_period_ticks * g_qos_opts.tick_period_us,
				     ticks_per_sec * g_qos_opts.tick_period_us);
		} else {
			SPDK_NOTICELOG("%s: a guaranteed refill of %" PRIu64 " %s per core on %" PRIu32
				       " cores at %" PRIu64 " %s needs a %" PRIu64 " us refill period "
				       "(requested %" PRIu64 " us).\n",
				       metric_str, per_core_guaranteed_refill, guarantee_unit,
				       spdk_env_get_core_count(), rate, rate_unit,
				       refill_period_ticks * g_qos_opts.tick_period_us,
				       refill_period_us);
		}
	}

	global_bucket->refill_period_ticks = refill_period_ticks;

	/* Income follows from the period, so the enforced rate is avg_rate by
	 * construction. The truncation here is under one token per refill, downwards.
	 */
	global_bucket->income_per_refill = avg_rate * refill_period_ticks / ticks_per_sec;

	burst_bucket->capacity = 0;
	global_bucket->max_burst_time_in_sec = 0;
	global_bucket->transfer_per_refill = 0;

	if (qos_mode == BDEV_QOS_MODE_STRICT) {
		steady_bucket->capacity = global_bucket->income_per_refill;

		__atomic_store_n(&steady_bucket->tokens, 0, __ATOMIC_SEQ_CST);
		burst_bucket->tokens = 0;
		return 0;

	} else if (qos_mode == BDEV_QOS_MODE_BURST_READY) {
		if (burst_size == 0) {
			burst_size = avg_rate;
		}
		steady_bucket->capacity = burst_size;

		__atomic_store_n(&steady_bucket->tokens, steady_bucket->capacity, __ATOMIC_SEQ_CST);
		burst_bucket->tokens = 0; /* burst_bucket is unused in BURST_READY mode */
	} else {
		assert(qos_mode == BDEV_QOS_MODE_EARNED_BURST);
		if (max_burst_rate == 0) {
			max_burst_rate = avg_rate;
			SPDK_WARNLOG("EARNED_BURST: max_burst_rate unset, defaulting to avg_rate — "
				     "no burst credits will accumulate. Set max_burst_rate > avg_rate "
				     "to enable bursting.\n");
		}

		if (max_burst_time_in_sec == 0) {
			max_burst_time_in_sec = 1;
		}

		global_bucket->max_burst_time_in_sec = max_burst_time_in_sec;
		global_bucket->transfer_per_refill = (max_burst_rate - avg_rate) *
						     refill_period_ticks / ticks_per_sec;

		/* Steady bucket must be large enough to handle the peak rate. */
		steady_bucket->capacity = global_bucket->income_per_refill +
					  global_bucket->transfer_per_refill;

		/* Savings cover the excess over avg_rate for the whole burst. The steady
		 * bucket only stages one refill of that excess.
		 */
		burst_bucket->capacity = (max_burst_rate - avg_rate) * max_burst_time_in_sec;

		__atomic_store_n(&steady_bucket->tokens, 0, __ATOMIC_SEQ_CST);
		burst_bucket->tokens = 0;
	}

	return 0;
}

static void
global_token_bucket_get_limit(struct global_token_bucket *global_bucket, uint64_t *avg_rate,
			      uint64_t *burst_size, uint64_t *max_burst_rate)
{
	if (global_bucket->avg_rate == UINT64_MAX) {
		*avg_rate = 0;
		*burst_size = 0;
		*max_burst_rate = 0;
	} else {
		*avg_rate = global_bucket->avg_rate;
		if (!bdev_qos_metric_is_iops(global_bucket->metric)) {
			/* Change from byte to mebibyte which is user visible. */
			*avg_rate = *avg_rate / 1024 / 1024;
		}

		if (global_bucket->mode == BDEV_QOS_MODE_BURST_READY) {
			*burst_size = global_bucket->steady_bucket.capacity;
			if (!bdev_qos_metric_is_iops(global_bucket->metric)) {
				*burst_size = *burst_size / 1024 / 1024;
			}
		} else {
			*burst_size = 0;
		}

		if (global_bucket->mode == BDEV_QOS_MODE_EARNED_BURST) {
			*max_burst_rate = global_bucket->avg_rate +
					  global_bucket->burst_bucket.capacity / global_bucket->max_burst_time_in_sec;
			if (!bdev_qos_metric_is_iops(global_bucket->metric)) {
				*max_burst_rate = *max_burst_rate / 1024 / 1024;
			}
		} else {
			*max_burst_rate = 0;
		}
	}
}

static void
global_token_bucket_config_json(struct global_token_bucket *global_bucket, const char *name,
				struct spdk_json_write_ctx *w)
{
	uint64_t avg_rate = 0, burst_size = 0, max_burst_rate = 0;

	global_token_bucket_get_limit(global_bucket, &avg_rate, &burst_size, &max_burst_rate);

	spdk_json_write_object_begin(w);

	spdk_json_write_named_string(w, "method", "bdev_burst_qos_set_limit");

	spdk_json_write_named_object_begin(w, "params");

	spdk_json_write_named_string(w, "name", name);
	spdk_json_write_named_string(w, "qos_metric", bdev_qos_metric_str(global_bucket->metric));
	spdk_json_write_named_uint64(w, "avg_rate", avg_rate);
	spdk_json_write_named_string(w, "qos_mode", bdev_qos_mode_str(global_bucket->mode));
	switch (global_bucket->mode) {
	case BDEV_QOS_MODE_BURST_READY:
		spdk_json_write_named_uint64(w, "burst_size", burst_size);
		break;
	case BDEV_QOS_MODE_EARNED_BURST:
		spdk_json_write_named_uint64(w, "max_burst_rate", max_burst_rate);
		spdk_json_write_named_uint64(w, "max_burst_time_in_sec", global_bucket->max_burst_time_in_sec);
		break;
	default:
		break;
	}
	spdk_json_write_named_uint64(w, "refill_period_us",
				     g_qos_opts.tick_period_us * global_bucket->refill_period_ticks);
	spdk_json_write_named_uint64(w, "per_core_guaranteed_refill",
				     global_bucket->per_core_guaranteed_refill);
	spdk_json_write_named_uint64(w, "max_withdraw_batch_size",
				     global_bucket->max_withdraw_batch_size);
	spdk_json_write_named_uint64(w, "additive_increase_step",
				     global_bucket->additive_increase_step);

	spdk_json_write_object_end(w);

	spdk_json_write_object_end(w);
}

static void
global_token_bucket_info_json(struct global_token_bucket *global_bucket,
			      struct spdk_json_write_ctx *w)
{
	uint64_t avg_rate = 0, burst_size = 0, max_burst_rate = 0;

	global_token_bucket_get_limit(global_bucket, &avg_rate, &burst_size, &max_burst_rate);

	spdk_json_write_object_begin(w);

	spdk_json_write_named_string(w, "qos_metric", bdev_qos_metric_str(global_bucket->metric));
	spdk_json_write_named_uint64(w, "avg_rate", avg_rate);
	spdk_json_write_named_string(w, "qos_mode", bdev_qos_mode_str(global_bucket->mode));
	switch (global_bucket->mode) {
	case BDEV_QOS_MODE_BURST_READY:
		spdk_json_write_named_uint64(w, "burst_size", burst_size);
		break;
	case BDEV_QOS_MODE_EARNED_BURST:
		spdk_json_write_named_uint64(w, "max_burst_rate", max_burst_rate);
		spdk_json_write_named_uint64(w, "max_burst_time_in_sec", global_bucket->max_burst_time_in_sec);
		break;
	default:
		break;
	}
	spdk_json_write_named_uint64(w, "refill_period_us",
				     g_qos_opts.tick_period_us * global_bucket->refill_period_ticks);
	spdk_json_write_named_uint64(w, "per_core_guaranteed_refill",
				     global_bucket->per_core_guaranteed_refill);

	spdk_json_write_object_end(w);
}

/*
 * Add a share of the refill to the grant of a local bucket.
 *
 * \param local_bucket Local token bucket.
 * \param tokens_to_refill Share of the refill.
 * \param cap The most the grant may hold, to prevent hoarding during idle
 *            periods. Lifted while I/O is queued.
 * \param grant_returned Incremented by the part of the previous grant the cap
 *                       pushed out.
 *
 * \return the part of the grant that does not fit, to go to the global bucket.
 */
static uint64_t
local_token_bucket_refill(struct local_token_bucket *local_bucket, uint64_t tokens_to_refill,
			  uint64_t cap, uint64_t *grant_returned)
{
	uint64_t effective_cap, pushed_out, overflow;

	effective_cap = cap;

	if (local_token_bucket_has_queued_io(local_bucket)) {
		/* Remove the capacity effectively to allow a starved local bucket to
		 * accumulate its guaranteed share over multiple ticks to satisfy large
		 * I/O size.
		 */
		effective_cap = UINT64_MAX;
	}

	overflow = _atomic_add_capped(&local_bucket->refill_grant, tokens_to_refill, effective_cap,
				      &pushed_out);
	*grant_returned += pushed_out;
	return overflow;
}

/* Move tokens into the wallet. Called only on the thread of the channel. */
static inline void
local_token_bucket_take(struct local_token_bucket *local_bucket, uint64_t tokens)
{
	local_bucket->tokens += tokens;
	__atomic_store_n(&local_bucket->taken, local_bucket->taken + tokens, __ATOMIC_RELAXED);
}

static inline void
local_token_bucket_increase_batch(struct local_token_bucket *local_bucket)
{
	struct global_token_bucket *global_bucket = local_bucket->global_bucket;

	local_bucket->withdraw_batch_size = spdk_min(local_bucket->withdraw_batch_size +
					    global_bucket->additive_increase_step,
					    global_bucket->max_withdraw_batch_size);
}

static inline void
local_token_bucket_decrease_batch(struct local_token_bucket *local_bucket)
{
	struct global_token_bucket *global_bucket = local_bucket->global_bucket;

	local_bucket->withdraw_batch_size = spdk_max(local_bucket->withdraw_batch_size >> 1,
					    global_bucket->min_withdraw_batch_size);
}

/*
 * The core function to consume tokens, implementing Additive Increase Multiplicative Decrease
 * (AIMD) algorithm to withdraw tokens from the global bucket.
 *
 * \param local_bucket Local token bucket
 * \param tokens_needed The number of tokens required for the operation.
 *
 * \return true if consumption was successful, or false otherwise.
 */
static inline bool
_local_token_bucket_consume(struct local_token_bucket *local_bucket, uint64_t tokens_needed)
{
	struct global_token_bucket *global_bucket = local_bucket->global_bucket;
	int64_t shortfall;
	uint64_t to_claim, claimed, actual_withdrawn;

	if (global_bucket->avg_rate == UINT64_MAX) {
		/* The bucket is disabled */
		return true;
	}

	/* Try the local bucket first without atomic operation. */
	if (local_bucket->tokens >= tokens_needed) {
		local_bucket->tokens -= tokens_needed;
		return true;
	}

	/* Written at most once per refill, so the refill poller clearing it does
	 * not bounce the cache line on every I/O.
	 */
	if (!__atomic_load_n(&local_bucket->active, __ATOMIC_RELAXED)) {
		__atomic_store_n(&local_bucket->active, true, __ATOMIC_RELAXED);
	}

	/* Move from 'guaranteed' mailbox to 'tokens' wallet. The grant is this core's,
	 * so claim at least the shortfall. When a refill went to the grant, the global
	 * bucket can be empty, and an I/O short of a shrunk batch would wait for the
	 * next refill while its grant is returned and clamped.
	 */
	to_claim = spdk_max(local_bucket->withdraw_batch_size, tokens_needed - local_bucket->tokens);
	claimed = atomic_sub_floor(&local_bucket->refill_grant, to_claim);
	if (claimed > 0) {
		local_token_bucket_take(local_bucket, claimed);

		if (claimed == to_claim) {
			/* Full claim: Apply Additive Increase. */
			local_token_bucket_increase_batch(local_bucket);
		}

		if (local_bucket->tokens >= tokens_needed) {
			local_bucket->tokens -= tokens_needed;
			return true;
		}
	}

	/* Not enough tokens. Calculate the shortfall and start taking from
	 * global bucket. */
	shortfall = tokens_needed - local_bucket->tokens;

	/* We will accumulate the needed tokens locally before spending. */
	while (shortfall > 0) {
		actual_withdrawn = global_token_bucket_withdraw(global_bucket, local_bucket->withdraw_batch_size);
		if (actual_withdrawn > 0) {
			local_token_bucket_take(local_bucket, actual_withdrawn);
			/* Reduce shortfall. */
			shortfall -= actual_withdrawn;

			if (actual_withdrawn == local_bucket->withdraw_batch_size) {
				/* Full withdrawal: Apply Additive Increase. */
				local_token_bucket_increase_batch(local_bucket);
			} else {
				/* Partial withdrawal: Keep the current batch size.
				 * Global bucket is under pressure but we could still make progress.
				 */
			}
		} else {
			/* Failed withdrawal: Apply Multiplicative Decrease. */
			local_token_bucket_decrease_batch(local_bucket);

			/* Give up immediately to give time for the global bucket to refill and
			 * give an opportunity for other less aggressive local buckets.
			 */
			return false;
		}
	}

	/* If we exit the loop, we have successfully withdrawed enough tokens. */

	/* Now, finally consume the original amount. */
	local_bucket->tokens -= tokens_needed;
	return true;
}

/*
 * Consume tokens from the RW IOPS token bucket.
 */
static bool
local_token_bucket_rw_iops_consume(struct local_token_bucket *local_bucket,
				   struct spdk_bdev_io *bdev_io)
{
	return _local_token_bucket_consume(local_bucket, 1);
}

/*
 * Consume tokens from the RW BPS token bucket.
 */
static bool
local_token_bucket_rw_bps_consume(struct local_token_bucket *local_bucket,
				  struct spdk_bdev_io *bdev_io)
{
	return _local_token_bucket_consume(local_bucket,
					   spdk_bdev_io_get_io_size_in_bytes(bdev_io));
}

/*
 * Consume tokens from the R BPS token bucket.
 */
static bool
local_token_bucket_r_bps_consume(struct local_token_bucket *local_bucket,
				 struct spdk_bdev_io *bdev_io)
{
	if (!spdk_bdev_io_is_read_io(bdev_io)) {
		return true;
	}

	return _local_token_bucket_consume(local_bucket,
					   spdk_bdev_io_get_io_size_in_bytes(bdev_io));
}

/*
 * Consume tokens from the W BPS token bucket.
 */
static bool
local_token_bucket_w_bps_consume(struct local_token_bucket *local_bucket,
				 struct spdk_bdev_io *bdev_io)
{
	if (spdk_bdev_io_is_read_io(bdev_io)) {
		return true;
	}

	return _local_token_bucket_consume(local_bucket,
					   spdk_bdev_io_get_io_size_in_bytes(bdev_io));
}

static inline void local_token_bucket_queue_io(struct local_token_bucket *_local_bucket,
		struct spdk_bdev_io *bdev_io);

/*
 * This function is called when the I/O passed rate limit check of the bucket.
 * Move to the next QoS metric's bucket if exist, or call spdk_bdev_qos_channel_impl_queue_io_done()
 * if all passed.
 */
static inline void
local_token_bucket_queue_io_done(struct local_token_bucket *_local_bucket,
				 struct spdk_bdev_io *bdev_io)
{
	struct local_token_bucket *local_bucket = STAILQ_NEXT(_local_bucket, slink);

	if (local_bucket != NULL) {
		/* Do the rate limit check for the next QoS metric if exist. */
		local_token_bucket_queue_io(local_bucket, bdev_io);
	} else {
		/* Rate limit check passed for all QoS metrics. */
		spdk_bdev_qos_channel_impl_queue_io_done(bdev_io);
	}
}

/* Anything that adds I/Os to or removes them from the queue has to call this. */
static inline void
local_token_bucket_update_queued_io(struct local_token_bucket *local_bucket)
{
	__atomic_store_n(&local_bucket->has_queued_io, !TAILQ_EMPTY(&local_bucket->queued_io),
			 __ATOMIC_RELAXED);
}

/*
 * If the queue is empty and the I/O could consume tokens, the rate limiter allows the I/O.
 * Otherwise, the rate limiter places the I/O to the tail of the queue, ensuring FIFO ordering.
 */
static inline void
local_token_bucket_queue_io(struct local_token_bucket *local_bucket,
			    struct spdk_bdev_io *bdev_io)
{
	if (!TAILQ_EMPTY(&local_bucket->queued_io)) {
		/* To ensure FIFO locally, append this I/O to the list. */
		TAILQ_INSERT_TAIL(&local_bucket->queued_io, bdev_io, internal.link);
		local_token_bucket_update_queued_io(local_bucket);
		local_bucket->stat.throttled_events++;
		return;
	}

	if (local_bucket->consume(local_bucket, bdev_io)) {
		/* Rate limit check passed for this QoS metric. */
		local_token_bucket_queue_io_done(local_bucket, bdev_io);
	} else {
		/* Queue was empty and tokens are exhausted: bucket enters throttled state. */
		local_bucket->throttle_start_tsc = spdk_get_ticks();
		TAILQ_INSERT_TAIL(&local_bucket->queued_io, bdev_io, internal.link);
		local_token_bucket_update_queued_io(local_bucket);
		local_bucket->stat.throttled_events++;
	}
}

/*
 * Stop counting throttled_ticks once nothing is queued anymore. This only
 * updates statistics.
 *
 * Anything that removes I/Os from the queue has to call this. The retry path
 * does, but so do abort and unblock, which can empty the queue without a
 * retry. Otherwise throttle_start_tsc stays set and every stats read keeps
 * adding time to throttled_ticks for the rest of the channel's life.
 */
static void
local_token_bucket_stop_throttled_ticks(struct local_token_bucket *local_bucket)
{
	if (TAILQ_EMPTY(&local_bucket->queued_io) && local_bucket->throttle_start_tsc != 0) {
		local_bucket->stat.throttled_ticks += spdk_get_ticks() - local_bucket->throttle_start_tsc;
		local_bucket->throttle_start_tsc = 0;
	}
}

/*
 * This function is called after the global token has been refilled, to spend
 * the new tokens by attempting as many queued I/Os as the rate limiter allows.
 * The original ordering is preserved.
 */
static uint32_t
local_token_bucket_retry_queued_io(struct local_token_bucket *local_bucket, uint32_t budget)
{
	struct spdk_bdev_io *bdev_io, *tmp_bdev_io;

	TAILQ_FOREACH_SAFE(bdev_io, &local_bucket->queued_io, internal.link, tmp_bdev_io) {
		if (!local_bucket->consume(local_bucket, bdev_io)) {
			/* Simply wait for the next refill. */
			break;
		}

		TAILQ_REMOVE(&local_bucket->queued_io, bdev_io, internal.link);
		local_token_bucket_queue_io_done(local_bucket, bdev_io);

		if (--budget == 0) {
			break;
		}
	}

	local_token_bucket_update_queued_io(local_bucket);
	local_token_bucket_stop_throttled_ticks(local_bucket);

	return budget;
}

static bool
local_token_bucket_abort_queued_io(struct local_token_bucket *local_bucket,
				   struct spdk_bdev_io *bio_to_abort)
{
	bool aborted;

	aborted = spdk_bdev_abort_queued_io(&local_bucket->queued_io, bio_to_abort);
	local_token_bucket_update_queued_io(local_bucket);
	local_token_bucket_stop_throttled_ticks(local_bucket);

	return aborted;
}

static void
local_token_bucket_abort_all_queued_io(struct local_token_bucket *local_bucket,
				       struct spdk_bdev_channel *bdev_ch)
{
	spdk_bdev_abort_all_queued_io(&local_bucket->queued_io, bdev_ch);
	local_token_bucket_update_queued_io(local_bucket);
	local_token_bucket_stop_throttled_ticks(local_bucket);
}

static void
local_token_bucket_unblock_all_queued_io(struct local_token_bucket *local_bucket,
		struct spdk_bdev_channel *bdev_ch)
{
	spdk_bdev_unblock_all_queued_io(&local_bucket->queued_io, bdev_ch);
	local_token_bucket_update_queued_io(local_bucket);
	local_token_bucket_stop_throttled_ticks(local_bucket);
}

static void
local_token_bucket_reset(struct local_token_bucket *local_bucket)
{
	struct global_token_bucket *global_bucket = local_bucket->global_bucket;

	local_bucket->tokens = 0;
	if (bdev_qos_metric_is_iops(local_bucket->global_bucket->metric)) {
		local_bucket->withdraw_batch_size = BDEV_QOS_MIN_IO_WITHDRAW_BATCH_SIZE;
	} else {
		local_bucket->withdraw_batch_size = BDEV_QOS_MIN_BYTE_WITHDRAW_BATCH_SIZE;
	}
	__atomic_store_n(&local_bucket->capacity,
			 global_bucket->per_core_guaranteed_refill, __ATOMIC_RELAXED);
}

static void
local_token_bucket_init(struct local_token_bucket *local_bucket,
			struct global_token_bucket *global_bucket)
{
	TAILQ_INIT(&local_bucket->queued_io);

	local_bucket->global_bucket = global_bucket;
	global_token_bucket_add_local_bucket(global_bucket, local_bucket);

	switch (global_bucket->metric) {
	case BDEV_QOS_RW_IOPS:
		local_bucket->consume = local_token_bucket_rw_iops_consume;
		break;
	case BDEV_QOS_RW_BPS:
		local_bucket->consume = local_token_bucket_rw_bps_consume;
		break;
	case BDEV_QOS_R_BPS:
		local_bucket->consume = local_token_bucket_r_bps_consume;
		break;
	case BDEV_QOS_W_BPS:
		local_bucket->consume = local_token_bucket_w_bps_consume;
		break;
	default:
		break;
	}

	local_token_bucket_reset(local_bucket);
}

static void
local_token_bucket_fini(struct local_token_bucket *local_bucket)
{
	global_token_bucket_remove_local_bucket(local_bucket->global_bucket, local_bucket);
}

static void
bdev_burst_qos_channel_retain_stats(struct bdev_burst_qos *bqos,
				    struct bdev_burst_qos_channel *bqos_ch)
{
	struct local_token_bucket *lb;
	uint64_t now = spdk_get_ticks();
	int i;

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		uint64_t throttled_ticks;

		lb = &bqos_ch->local_buckets[i];
		throttled_ticks = lb->stat.throttled_ticks;
		if (lb->throttle_start_tsc != 0) {
			throttled_ticks += now - lb->throttle_start_tsc;
		}

		__atomic_fetch_add(&bqos->retained_stat[i].throttled_events,
				   lb->stat.throttled_events, __ATOMIC_RELAXED);
		__atomic_fetch_add(&bqos->retained_stat[i].throttled_ticks,
				   throttled_ticks, __ATOMIC_RELAXED);
	}
}

static struct spdk_bdev_qos_impl *
bdev_burst_qos_get(void)
{
	struct bdev_burst_qos *bqos;
	int i;

	bqos = calloc(1, sizeof(*bqos));
	if (bqos == NULL) {
		return NULL;
	}

	bqos->base.module = &bdev_burst_qos_if;

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		global_token_bucket_init(&bqos->global_buckets[i], i);
	}

	if (TAILQ_EMPTY(&g_qos_mgr.bqos_list)) {
		g_qos_mgr.last_tick_tsc = spdk_get_ticks();
		g_qos_mgr.ticks = 0;
		spdk_poller_resume(g_qos_mgr.poller);
	}

	TAILQ_INSERT_TAIL(&g_qos_mgr.bqos_list, bqos, link);

	return &bqos->base;
}

static void
bdev_burst_qos_put(struct spdk_bdev_qos_impl *qos_impl)
{
	struct bdev_burst_qos *bqos = bdev_burst_qos(qos_impl);
	int i;

	TAILQ_REMOVE(&g_qos_mgr.bqos_list, bqos, link);

	if (TAILQ_EMPTY(&g_qos_mgr.bqos_list) && g_qos_mgr.poller != NULL) {
		spdk_poller_pause(g_qos_mgr.poller);
	}

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		global_token_bucket_fini(&bqos->global_buckets[i]);
	}

	free(bqos);
}

static struct global_token_bucket *
bdev_burst_qos_find_global_bucket(struct spdk_bdev_qos_impl *qos_impl,
				  enum bdev_qos_metric metric)
{
	struct bdev_burst_qos *bqos = bdev_burst_qos(qos_impl);

	if (metric >= BDEV_QOS_NUM_METRICS) {
		return NULL;
	}

	return &bqos->global_buckets[metric];
}

static void
bdev_burst_qos_refill(struct bdev_burst_qos *bqos)
{
	int i;

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		global_token_bucket_refill(&bqos->global_buckets[i]);
	}
}

static struct spdk_bdev_qos_channel_impl *
bdev_burst_qos_channel_get(struct spdk_bdev_qos_impl *qos_impl)
{
	struct bdev_burst_qos *bqos = bdev_burst_qos(qos_impl);
	struct bdev_burst_qos_channel *bqos_ch;
	struct spdk_io_channel *pg_io_ch;
	struct local_token_bucket *local_bucket;
	int i;

	assert(qos_impl->module == &bdev_burst_qos_if);

	bqos_ch = calloc(1, sizeof(*bqos_ch));
	if (bqos_ch == NULL) {
		return NULL;
	}

	bqos_ch->bqos = bqos;
	bqos_ch->base.qos_impl = qos_impl;

	STAILQ_INIT(&bqos_ch->local_bucket_list);

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		local_bucket = &bqos_ch->local_buckets[i];

		local_token_bucket_init(local_bucket, &bqos->global_buckets[i]);
		STAILQ_INSERT_TAIL(&bqos_ch->local_bucket_list, local_bucket, slink);
	}

	pg_io_ch = spdk_get_io_channel(&g_qos_mgr);
	if (pg_io_ch == NULL) {
		for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
			local_token_bucket_fini(&bqos_ch->local_buckets[i]);
		}
		free(bqos_ch);
		return NULL;
	}

	bqos_ch->bgroup = spdk_io_channel_get_ctx(pg_io_ch);

	TAILQ_INSERT_TAIL(&bqos_ch->bgroup->bqos_ch_list, bqos_ch, link);

	return &bqos_ch->base;
}

static void
bdev_burst_qos_channel_put(struct spdk_bdev_qos_channel_impl *qos_ch_impl)
{
	struct bdev_burst_qos_channel *bqos_ch = bdev_burst_qos_channel(qos_ch_impl);
	struct bdev_burst_qos_poll_group *bgroup = bqos_ch->bgroup;
	int i;

	/* The drain resumes from next_ch, and a NULL cursor means "start at the
	 * head". Advance to the following channel first, so destroying the one
	 * the cursor points at does not hand the next drain back to the channels
	 * already served. The tail has no successor, and NULL is the right value
	 * there.
	 */
	if (bgroup->next_ch == bqos_ch) {
		bgroup->next_ch = TAILQ_NEXT(bqos_ch, link);
	}
	TAILQ_REMOVE(&bgroup->bqos_ch_list, bqos_ch, link);

	spdk_put_io_channel(spdk_io_channel_from_ctx(bgroup));

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		local_token_bucket_fini(&bqos_ch->local_buckets[i]);
	}

	bdev_burst_qos_channel_retain_stats(bqos_ch->bqos, bqos_ch);

	free(qos_ch_impl);
}

static void
bdev_burst_qos_channel_queue_io(struct spdk_bdev_qos_channel_impl *qos_ch_impl,
				struct spdk_bdev_io *bdev_io)
{
	struct bdev_burst_qos_channel *bqos_ch = bdev_burst_qos_channel(qos_ch_impl);
	struct local_token_bucket *local_bucket;

	local_bucket = STAILQ_FIRST(&bqos_ch->local_bucket_list);
	assert(local_bucket != NULL);

	local_token_bucket_queue_io(local_bucket, bdev_io);
}

static bool
bdev_burst_qos_channel_abort_queued_io(struct spdk_bdev_qos_channel_impl *qos_ch_impl,
				       struct spdk_bdev_io *bio_to_abort)
{
	struct bdev_burst_qos_channel *bqos_ch = bdev_burst_qos_channel(qos_ch_impl);
	int i;

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		if (local_token_bucket_abort_queued_io(&bqos_ch->local_buckets[i],
						       bio_to_abort)) {
			return true;
		}
	}

	return false;
}

static void
bdev_burst_qos_channel_abort_all_queued_io(struct spdk_bdev_qos_channel_impl *qos_ch_impl,
		struct spdk_bdev_channel *bdev_ch)
{
	struct bdev_burst_qos_channel *bqos_ch = bdev_burst_qos_channel(qos_ch_impl);
	int i;

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		local_token_bucket_abort_all_queued_io(&bqos_ch->local_buckets[i], bdev_ch);
	}
}

static void
bdev_burst_qos_channel_unblock_all_queued_io(struct spdk_bdev_qos_channel_impl *qos_ch_impl,
		struct spdk_bdev_channel *bdev_ch)
{
	struct bdev_burst_qos_channel *bqos_ch = bdev_burst_qos_channel(qos_ch_impl);
	int i;

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		local_token_bucket_unblock_all_queued_io(&bqos_ch->local_buckets[i], bdev_ch);
	}
}

static bool
bdev_burst_qos_channel_is_throttled(struct spdk_bdev_qos_channel_impl *qos_ch_impl)
{
	struct bdev_burst_qos_channel *bqos_ch = SPDK_CONTAINEROF(qos_ch_impl,
			struct bdev_burst_qos_channel, base);
	int i;

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		if (!TAILQ_EMPTY(&bqos_ch->local_buckets[i].queued_io)) {
			return true;
		}
	}
	return false;
}

static uint32_t
bdev_burst_qos_channel_retry_queued_io(struct bdev_burst_qos_channel *bqos_ch, uint32_t budget)
{
	int i;

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		budget = local_token_bucket_retry_queued_io(&bqos_ch->local_buckets[i], budget);
		if (budget == 0) {
			break;
		}
	}

	return budget;
}


static int
bdev_burst_qos_poll_group_drain_queued_io(void *arg)
{
	struct bdev_burst_qos_poll_group *bgroup = arg;
	struct bdev_burst_qos_channel *bqos_ch;
	/* retry_budget is validated to fit in uint32_t by bdev_burst_qos_set_opts. */
	uint32_t budget = (uint32_t)g_qos_opts.retry_budget;
	uint32_t initial_budget = budget;

	bqos_ch = bgroup->next_ch;

	TAILQ_FOREACH_FROM(bqos_ch, &bgroup->bqos_ch_list, link) {
		budget = bdev_burst_qos_channel_retry_queued_io(bqos_ch, budget);
		if (budget == 0) {
			/* Resume from this channel on next invocation. */
			bgroup->next_ch = bqos_ch;
			return SPDK_POLLER_BUSY;
		}
	}

	/* Reached end of list - reset cursor and sleep until next refill. */
	bgroup->next_ch = NULL;
	spdk_poller_pause(bgroup->retry_poller);
	return (budget == initial_budget) ? SPDK_POLLER_IDLE : SPDK_POLLER_BUSY;
}

static void
bdev_burst_qos_poll_group_destroy(void *io_device, void *ctx_buf)
{
	struct bdev_burst_qos_poll_group *bgroup = ctx_buf;

	spdk_poller_unregister(&bgroup->retry_poller);
}

static int
bdev_burst_qos_poll_group_create(void *io_device, void *ctx_buf)
{
	struct bdev_burst_qos_poll_group *bgroup = ctx_buf;

	TAILQ_INIT(&bgroup->bqos_ch_list);

	bgroup->retry_poller = SPDK_POLLER_REGISTER(bdev_burst_qos_poll_group_drain_queued_io,
			       bgroup, 0);
	spdk_poller_pause(bgroup->retry_poller);
	bgroup->next_ch = NULL;

	return 0;
}

static void
bdev_burst_qos_poll_group_retry_queued_io(struct spdk_io_channel *ch, void *ctx)
{
	struct bdev_burst_qos_poll_group *bgroup = spdk_io_channel_get_ctx(ch);

	spdk_poller_resume(bgroup->retry_poller);
}

static void
bdev_burst_qos_library_config_json(struct spdk_json_write_ctx *w)
{
	spdk_json_write_object_begin(w);

	spdk_json_write_named_string(w, "method", "bdev_burst_qos_set_options");

	spdk_json_write_named_object_begin(w, "params");

	spdk_json_write_named_uint64(w, "tick_period_us", g_qos_opts.tick_period_us);
	spdk_json_write_named_uint64(w, "max_io_withdraw_batch_size",
				     g_qos_opts.max_io_withdraw_batch_size);
	spdk_json_write_named_uint64(w, "io_additive_increase_step", g_qos_opts.io_additive_increase_step);
	spdk_json_write_named_uint64(w, "max_byte_withdraw_batch_size",
				     g_qos_opts.max_byte_withdraw_batch_size);
	spdk_json_write_named_uint64(w, "byte_additive_increase_step",
				     g_qos_opts.byte_additive_increase_step);
	spdk_json_write_named_uint64(w, "retry_budget",
				     g_qos_opts.retry_budget);

	spdk_json_write_object_end(w);

	spdk_json_write_object_end(w);
}

static void
bdev_burst_qos_config_json(struct spdk_bdev_qos_impl *qos_impl, struct spdk_json_write_ctx *w)
{
	struct bdev_burst_qos *bqos = bdev_burst_qos(qos_impl);
	const char *name = qos_impl->qos->name;
	struct global_token_bucket *global_bucket;
	int i;

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		global_bucket = &bqos->global_buckets[i];

		if (global_bucket->avg_rate != UINT64_MAX) {
			global_token_bucket_config_json(global_bucket, name, w);
		}
	}
}

static void
bdev_burst_qos_info_json(struct spdk_bdev_qos_impl *qos_impl, struct spdk_json_write_ctx *w)
{
	struct bdev_burst_qos *bqos = bdev_burst_qos(qos_impl);
	int i;

	spdk_json_write_object_begin(w);

	spdk_json_write_named_string(w, "name", "bdev_burst_qos");

	spdk_json_write_named_array_begin(w, "token_buckets");
	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		global_token_bucket_info_json(&bqos->global_buckets[i], w);
	}
	spdk_json_write_array_end(w);

	spdk_json_write_object_end(w);
}

static int
bdev_burst_qos_poll(void *arg)
{
	uint64_t now = spdk_get_ticks();
	struct bdev_burst_qos *bqos;

	if (now < g_qos_mgr.last_tick_tsc + g_qos_mgr.tick_period_tsc) {
		return SPDK_POLLER_IDLE;
	}

	while (now >= g_qos_mgr.last_tick_tsc + g_qos_mgr.tick_period_tsc) {
		g_qos_mgr.last_tick_tsc += g_qos_mgr.tick_period_tsc;
		g_qos_mgr.ticks++;
	}

	TAILQ_FOREACH(bqos, &g_qos_mgr.bqos_list, link) {
		bdev_burst_qos_refill(bqos);
	}

	spdk_for_each_channel_broadcast_rr(&g_qos_mgr,
					   bdev_burst_qos_poll_group_retry_queued_io,
					   NULL);

	return SPDK_POLLER_BUSY;
}

static int
bdev_burst_qos_library_init(void)
{
	g_qos_mgr.tick_period_tsc = g_qos_opts.tick_period_us * spdk_get_ticks_hz() /
				    SPDK_SEC_TO_USEC;
	g_qos_mgr.last_tick_tsc = spdk_get_ticks();
	g_qos_mgr.ticks = 0;

	g_qos_mgr.poller = SPDK_POLLER_REGISTER(bdev_burst_qos_poll, NULL,
						g_qos_opts.tick_period_us);
	spdk_poller_pause(g_qos_mgr.poller);

	spdk_io_device_register(&g_qos_mgr, bdev_burst_qos_poll_group_create,
				bdev_burst_qos_poll_group_destroy,
				sizeof(struct bdev_burst_qos_poll_group),
				"bdev_burst_qos_mgr");

	return 0;
}

static void
bdev_burst_qos_mgr_unregister_cb(void *io_device)
{
	spdk_bdev_qos_module_fini_done();
}

static void
bdev_burst_qos_library_fini(void)
{
	spdk_poller_unregister(&g_qos_mgr.poller);

	spdk_io_device_unregister(&g_qos_mgr, bdev_burst_qos_mgr_unregister_cb);
}

static struct spdk_bdev_qos_module bdev_burst_qos_if = {
	.name = "burst",
	.module_init = bdev_burst_qos_library_init,
	.module_fini = bdev_burst_qos_library_fini,
	.module_config_json = bdev_burst_qos_library_config_json,
	.get_impl = bdev_burst_qos_get,
	.put_impl = bdev_burst_qos_put,
	.impl_config_json = bdev_burst_qos_config_json,
	.impl_info_json = bdev_burst_qos_info_json,
	.get_channel_impl = bdev_burst_qos_channel_get,
	.put_channel_impl = bdev_burst_qos_channel_put,
	.queue_io = bdev_burst_qos_channel_queue_io,
	.abort_queued_io = bdev_burst_qos_channel_abort_queued_io,
	.abort_all_queued_io = bdev_burst_qos_channel_abort_all_queued_io,
	.unblock_all_queued_io = bdev_burst_qos_channel_unblock_all_queued_io,
	.is_throttled = bdev_burst_qos_channel_is_throttled,
	.async_fini = true,
};

SPDK_BDEV_QOS_MODULE_REGISTER(bdev_burst_qos, &bdev_burst_qos_if)

struct burst_qos_set_limit_ctx {
	enum bdev_qos_metric metric;
	spdk_bdev_qos_op_cb cb_fn;
	void *cb_arg;
};


static void
bdev_burst_qos_set_limit_done(struct burst_qos_set_limit_ctx *ctx, int status)
{
	if (ctx->cb_fn != NULL) {
		ctx->cb_fn(ctx->cb_arg, status);
	}
	free(ctx);
}

static void
bdev_burst_qos_channel_reset(struct spdk_io_channel_iter *i)
{
	struct burst_qos_set_limit_ctx *ctx = spdk_io_channel_iter_get_ctx(i);
	struct spdk_io_channel *_ch = spdk_io_channel_iter_get_channel(i);
	struct spdk_bdev_qos_channel *qos_ch = spdk_io_channel_get_ctx(_ch);
	struct bdev_burst_qos_channel *bqos_ch;
	struct local_token_bucket *local_bucket;

	bqos_ch = bdev_burst_qos_find_channel(qos_ch);
	assert(bqos_ch != NULL);

	assert(ctx->metric < BDEV_QOS_NUM_METRICS);
	local_bucket = &bqos_ch->local_buckets[ctx->metric];
	local_token_bucket_reset(local_bucket);

	spdk_for_each_channel_continue(i, 0);
}

static void
bdev_burst_qos_channel_reset_done(struct spdk_io_channel_iter *i, int status)
{
	struct burst_qos_set_limit_ctx *ctx = spdk_io_channel_iter_get_ctx(i);

	bdev_burst_qos_set_limit_done(ctx, status);
}

static void
bdev_burst_qos_set_limit(struct spdk_bdev_qos_impl *qos_impl,
			 enum bdev_qos_metric qos_metric, uint64_t avg_rate,
			 enum bdev_qos_mode qos_mode, uint64_t burst_size,
			 uint64_t max_burst_rate, uint64_t max_burst_time_in_sec,
			 uint64_t refill_period_us, uint64_t per_core_guaranteed_refill,
			 uint64_t max_withdraw_batch_size,
			 uint64_t additive_increase_step,
			 spdk_bdev_qos_op_cb cb_fn, void *cb_arg)
{
	struct burst_qos_set_limit_ctx *ctx;
	struct global_token_bucket *global_bucket;
	int rc;

	ctx = calloc(1, sizeof(*ctx));
	if (ctx == NULL) {
		cb_fn(cb_arg, -ENOMEM);
		return;
	}

	ctx->metric = qos_metric;
	ctx->cb_fn = cb_fn;
	ctx->cb_arg = cb_arg;

	global_bucket = bdev_burst_qos_find_global_bucket(qos_impl, qos_metric);
	if (global_bucket == NULL) {
		SPDK_ERRLOG("global_bucket was not found\n");
		bdev_burst_qos_set_limit_done(ctx, -EINVAL);
		return;
	}

	rc = global_token_bucket_set(global_bucket, avg_rate, qos_mode, burst_size,
				     max_burst_rate, max_burst_time_in_sec,
				     refill_period_us, per_core_guaranteed_refill,
				     max_withdraw_batch_size, additive_increase_step);
	if (rc != 0) {
		bdev_burst_qos_set_limit_done(ctx, rc);
		return;
	}

	spdk_for_each_channel(qos_impl->qos, bdev_burst_qos_channel_reset,
			      ctx, bdev_burst_qos_channel_reset_done);
}

struct burst_qos_json {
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

static int
rpc_decode_qos_metric(const struct spdk_json_val *val, void *out)
{
	enum bdev_qos_metric *qos_metric = out;

	if (spdk_json_strequal(val, "rw_iops") == true) {
		*qos_metric = BDEV_QOS_RW_IOPS;
	} else if (spdk_json_strequal(val, "rw_mbps") == true) {
		*qos_metric = BDEV_QOS_RW_BPS;
	} else if (spdk_json_strequal(val, "r_mbps") == true) {
		*qos_metric = BDEV_QOS_R_BPS;
	} else if (spdk_json_strequal(val, "w_mbps") == true) {
		*qos_metric = BDEV_QOS_W_BPS;
	} else {
		SPDK_NOTICELOG("Invalid parameter value: qos_metric\n");
		return -EINVAL;
	}

	return 0;
}

static int
rpc_decode_qos_mode(const struct spdk_json_val *val, void *out)
{
	enum bdev_qos_mode *qos_mode = out;

	if (spdk_json_strequal(val, "strict") == true) {
		*qos_mode = BDEV_QOS_MODE_STRICT;
	} else if (spdk_json_strequal(val, "burst_ready") == true) {
		*qos_mode = BDEV_QOS_MODE_BURST_READY;
	} else if (spdk_json_strequal(val, "earned_burst") == true) {
		*qos_mode = BDEV_QOS_MODE_EARNED_BURST;
	} else {
		SPDK_NOTICELOG("Invalid parameter value: qos_mode\n");
		return -EINVAL;
	}

	return 0;
}

static const struct spdk_json_object_decoder burst_qos_json_decoders[] = {
	{"qos_metric", offsetof(struct burst_qos_json, qos_metric), rpc_decode_qos_metric},
	{"avg_rate", offsetof(struct burst_qos_json, avg_rate), spdk_json_decode_uint64},
	{"qos_mode", offsetof(struct burst_qos_json, qos_mode), rpc_decode_qos_mode, true},
	{"burst_size", offsetof(struct burst_qos_json, burst_size), spdk_json_decode_uint64, true},
	{"max_burst_rate", offsetof(struct burst_qos_json, max_burst_rate), spdk_json_decode_uint64, true},
	{"max_burst_time_in_sec", offsetof(struct burst_qos_json, max_burst_time_in_sec), spdk_json_decode_uint64, true},
};

static const struct spdk_json_object_decoder burst_qos_json_decoders2[] = {
	{"refill_period_us", offsetof(struct burst_qos_json, refill_period_us), spdk_json_decode_uint64, true},
	{
		"per_core_guaranteed_refill",
		offsetof(struct burst_qos_json, per_core_guaranteed_refill),
		spdk_json_decode_uint64, true
	},
	/* Legacy name for per_core_guaranteed_refill, kept so existing callers and saved
	 * configurations keep working. If both keys are present, the later one in the
	 * request wins.
	 */
	{"io_burst", offsetof(struct burst_qos_json, per_core_guaranteed_refill), spdk_json_decode_uint64, true},
	{"max_withdraw_batch_size", offsetof(struct burst_qos_json, max_withdraw_batch_size), spdk_json_decode_uint64, true},
	{"additive_increase_step", offsetof(struct burst_qos_json, additive_increase_step), spdk_json_decode_uint64, true},
};

struct spdk_bdev_qos_impl *
bdev_burst_qos_find_impl(struct spdk_bdev_qos *qos)
{
	return spdk_bdev_qos_find_impl(qos, &bdev_burst_qos_if);
}

static void
bdev_burst_qos_channel_get_stats(struct bdev_burst_qos_channel *bqos_ch,
				 struct bdev_burst_qos_metric_stat out[4])
{
	struct local_token_bucket *lb;
	uint64_t now = spdk_get_ticks();
	int i;

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		lb = &bqos_ch->local_buckets[i];
		out[i].throttled_events = lb->stat.throttled_events;
		out[i].throttled_ticks  = lb->stat.throttled_ticks;
		if (lb->throttle_start_tsc != 0) {
			out[i].throttled_ticks += now - lb->throttle_start_tsc;
		}
		/* Per-channel view: current_tokens is this thread's local token cache. */
		out[i].current_tokens = lb->tokens;
	}
}

bool
bdev_burst_qos_channel_get_per_channel_stats(struct spdk_bdev_qos_channel *qos_ch,
		struct bdev_burst_qos_metric_stat out[4])
{
	struct bdev_burst_qos_channel *bqos_ch;

	bqos_ch = bdev_burst_qos_find_channel(qos_ch);
	if (bqos_ch == NULL) {
		return false;
	}

	bdev_burst_qos_channel_get_stats(bqos_ch, out);
	return true;
}

struct bdev_burst_qos_get_stats_ctx {
	struct bdev_burst_qos		*bqos;
	bdev_burst_qos_get_stats_cb	cb_fn;
	void				*cb_arg;
	struct bdev_burst_qos_stats	stats;
};

static void
bdev_burst_qos_channel_collect_stats(struct spdk_io_channel_iter *it)
{
	struct bdev_burst_qos_get_stats_ctx *ctx = spdk_io_channel_iter_get_ctx(it);
	struct spdk_io_channel *_ch = spdk_io_channel_iter_get_channel(it);
	struct spdk_bdev_qos_channel *qos_ch = spdk_io_channel_get_ctx(_ch);
	struct bdev_burst_qos_channel *bqos_ch;
	struct local_token_bucket *lb;
	uint64_t now;
	int i;

	bqos_ch = bdev_burst_qos_find_channel(qos_ch);
	if (bqos_ch == NULL) {
		spdk_for_each_channel_continue(it, 0);
		return;
	}
	now = spdk_get_ticks();

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		lb = &bqos_ch->local_buckets[i];
		ctx->stats.metrics[i].throttled_events += lb->stat.throttled_events;
		ctx->stats.metrics[i].throttled_ticks  += lb->stat.throttled_ticks;
		/* Include in-flight throttle window if the bucket is currently throttled. */
		if (lb->throttle_start_tsc != 0) {
			ctx->stats.metrics[i].throttled_ticks += now - lb->throttle_start_tsc;
		}
	}

	spdk_for_each_channel_continue(it, 0);
}

static void
bdev_burst_qos_channel_collect_stats_done(struct spdk_io_channel_iter *it, int status)
{
	struct bdev_burst_qos_get_stats_ctx *ctx = spdk_io_channel_iter_get_ctx(it);
	int i;

	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		ctx->stats.metrics[i].throttled_events +=
			__atomic_load_n(&ctx->bqos->retained_stat[i].throttled_events, __ATOMIC_RELAXED);
		ctx->stats.metrics[i].throttled_ticks +=
			__atomic_load_n(&ctx->bqos->retained_stat[i].throttled_ticks, __ATOMIC_RELAXED);
	}

	/*
	 * Read current_tokens from each global steady bucket. Runs on the app thread,
	 * which is the same thread that refills steady_bucket, so a relaxed atomic
	 * load gives a consistent snapshot.
	 */
	for (i = 0; i < BDEV_QOS_NUM_METRICS; i++) {
		struct global_token_bucket *gb = &ctx->bqos->global_buckets[i];

		if (gb->avg_rate != UINT64_MAX) {
			ctx->stats.metrics[i].current_tokens =
				__atomic_load_n(&gb->steady_bucket.tokens, __ATOMIC_RELAXED);
		}
	}

	ctx->cb_fn(ctx->cb_arg, &ctx->stats, status);
	free(ctx);
}

void
bdev_burst_qos_get_stats(struct spdk_bdev_qos *qos,
			 bdev_burst_qos_get_stats_cb cb_fn, void *cb_arg)
{
	struct bdev_burst_qos_get_stats_ctx *ctx;
	struct spdk_bdev_qos_impl *qos_impl;

	qos_impl = spdk_bdev_qos_find_impl(qos, &bdev_burst_qos_if);
	if (qos_impl == NULL) {
		cb_fn(cb_arg, NULL, -EINVAL);
		return;
	}

	ctx = calloc(1, sizeof(*ctx));
	if (ctx == NULL) {
		cb_fn(cb_arg, NULL, -ENOMEM);
		return;
	}

	ctx->bqos = bdev_burst_qos(qos_impl);
	ctx->stats.ticks_rate = spdk_get_ticks_hz();
	ctx->cb_fn = cb_fn;
	ctx->cb_arg = cb_arg;

	spdk_for_each_channel(qos_impl->qos,
			      bdev_burst_qos_channel_collect_stats,
			      ctx,
			      bdev_burst_qos_channel_collect_stats_done);
}

void
bdev_burst_qos_set_limit_json(struct spdk_bdev_qos *qos,
			      const struct spdk_json_val *params,
			      spdk_bdev_qos_op_cb cb_fn, void *cb_arg)
{
	struct burst_qos_json req = {
		.qos_mode = BDEV_QOS_MODE_STRICT,
	};
	struct spdk_bdev_qos_impl *qos_impl;

	if (!spdk_thread_is_app_thread(NULL)) {
		cb_fn(cb_arg, -EINVAL);
		return;
	}

	qos_impl = spdk_bdev_qos_find_impl(qos, &bdev_burst_qos_if);
	if (qos_impl == NULL) {
		cb_fn(cb_arg, -EINVAL);
		return;
	}

	if (spdk_json_decode_object_relaxed(params, burst_qos_json_decoders,
					    SPDK_COUNTOF(burst_qos_json_decoders), &req)) {
		cb_fn(cb_arg, -EINVAL);
		return;
	}

	req.refill_period_us = 0;
	/* Share each refill by the demand of the cores. */
	req.per_core_guaranteed_refill = 0;
	if (bdev_qos_metric_is_iops(req.qos_metric)) {
		req.max_withdraw_batch_size = g_qos_opts.max_io_withdraw_batch_size;
		req.additive_increase_step = g_qos_opts.io_additive_increase_step;
	} else {
		req.max_withdraw_batch_size = g_qos_opts.max_byte_withdraw_batch_size;
		req.additive_increase_step = g_qos_opts.byte_additive_increase_step;
	}

	if (spdk_json_decode_object_relaxed(params, burst_qos_json_decoders2,
					    SPDK_COUNTOF(burst_qos_json_decoders2), &req)) {
		cb_fn(cb_arg, -EINVAL);
		return;
	}

	bdev_burst_qos_set_limit(qos_impl, req.qos_metric, req.avg_rate, req.qos_mode,
				 req.burst_size,
				 req.max_burst_rate, req.max_burst_time_in_sec,
				 req.refill_period_us, req.per_core_guaranteed_refill,
				 req.max_withdraw_batch_size,
				 req.additive_increase_step,
				 cb_fn, cb_arg);
}

SPDK_LOG_REGISTER_COMPONENT(bdev_burst_qos)
