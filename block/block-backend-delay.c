/*
 * Keep track of ongoing BlockBackend requests, notify about excessive
 * latency (i.e. delays), and potentially even pause the VM until such a
 * request is done.
 *
 * Copyright (c) 2026 Hanna Czenczek <hreitz@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "block/block-backend-delay.h"
#include "qapi/error.h"
#include "qapi/qapi-events-block.h"
#include "system/block-backend.h"
#include "system/qtest.h"
#include "system/runstate.h"

static void delay_track_timer(void *opaque);

void blk_delay_tracker_init(BlockBackend *blk)
{
    BlockDelayTracker *bdt = blk_delay_tracker(blk);

    assert(bdt != NULL);

    bdt->clock_type = qtest_enabled() ? QEMU_CLOCK_VIRTUAL
                                      : QEMU_CLOCK_REALTIME;

    qemu_mutex_init(&bdt->lock);
    QTAILQ_INIT(&bdt->requests);

    bdt->timer = aio_timer_new(qemu_get_aio_context(), bdt->clock_type,
                               SCALE_NS, delay_track_timer, blk);
}

void blk_delay_tracker_destroy(BlockDelayTracker *bdt)
{
    timer_free(bdt->timer);
    qemu_mutex_destroy(&bdt->lock);
    assert(QTAILQ_EMPTY(&bdt->requests));
    g_free(bdt);
}

bool blk_set_delay_thresholds(BlockBackend *blk,
                              uint64_t report_ns, uint64_t stop_ns,
                              Error **errp)
{
    BlockDelayTracker *bdt = blk_delay_tracker(blk);

    if (report_ns && stop_ns && report_ns >= stop_ns) {
        error_setg(errp,
                   "I/O request delay report threshold must be strictly less "
                   "than the stop threshold");
        return false;
    }

    WITH_QEMU_LOCK_GUARD(&bdt->lock) {
        bdt->threshold_ns[BLOCK_DELAY_REPORT] = report_ns;
        bdt->threshold_ns[BLOCK_DELAY_STOP] = stop_ns;
    }

    /* Wake the timer immediately to adjust to the new thresholds */
    timer_mod(bdt->timer, 0);

    return true;
}

uint64_t blk_get_delay_report_threshold(BlockBackend *blk)
{
    BlockDelayTracker *bdt = blk_delay_tracker(blk);
    QEMU_LOCK_GUARD(&bdt->lock);
    return bdt->threshold_ns[BLOCK_DELAY_REPORT];
}

uint64_t blk_get_delay_stop_threshold(BlockBackend *blk)
{
    BlockDelayTracker *bdt = blk_delay_tracker(blk);
    QEMU_LOCK_GUARD(&bdt->lock);
    return bdt->threshold_ns[BLOCK_DELAY_STOP];
}

/**
 * Fill in @qapi_req to describe the ongoing request @request.
 *
 * @request must have exceeded at least one delay threshold already.
 */
static void fill_delayed_block_request(DelayedBlockRequest *qapi_req,
                                       BlockDelayTrackerRequest *request,
                                       uint64_t time_now)
{
    BlockErrorAction action;

    if (request->threshold_exceeded[BLOCK_DELAY_STOP]) {
        action = BLOCK_ERROR_ACTION_STOP;
    } else {
        /* Guaranteed by caller */
        assert(request->threshold_exceeded[BLOCK_DELAY_REPORT]);
        action = BLOCK_ERROR_ACTION_REPORT;
    }

    /* Is set once a threshold is exceeded, so must be set */
    assert(request->device_path);

    *qapi_req = (DelayedBlockRequest) {
        .qom_path = g_strdup(request->device_path),
        .operation = request->op_type,
        .latency_ns = usub64_saturate(time_now, request->start_time_ns),
        .action = action,
        .has_offset = request->offset >= 0,
        .offset = request->offset,
        .has_bytes = request->bytes > 0,
        .bytes = request->bytes,
    };
}

void blk_track_delay_begin(BlockBackend *blk,
                           BlockDelayTrackerRequest *request,
                           int64_t offset,
                           uint64_t bytes,
                           IoAccountingOperation op_type)
{
    BlockDelayTracker *bdt = blk_delay_tracker(blk);

    *request = (BlockDelayTrackerRequest) {
        .offset = offset,
        .bytes = bytes,
        .op_type = op_type,
    };

    WITH_QEMU_LOCK_GUARD(&bdt->lock) {
        if (!bdt->threshold_ns[BLOCK_DELAY_REPORT] &&
            !bdt->threshold_ns[BLOCK_DELAY_STOP]) {
            /* Must be so by 0-initialization of .list */
            assert(!QTAILQ_IN_USE(request, list));
            return;
        }

        /* Set this under the lock so `bdt->requests` is correctly ordered */
        request->start_time_ns = qemu_clock_get_ns(bdt->clock_type);
        QTAILQ_INSERT_TAIL(&bdt->requests, request, list);
    }

}

/**
 * Send a BLOCK_IO_DONE event.
 *
 * @opaque must be a @DelayedBlockRequestDone object, which this function frees
 * after use.
 */
static void send_done_event(void *opaque)
{
    g_autoptr(DelayedBlockRequestDone) event = opaque;
    qapi_event_send_block_io_done(event);
}

void blk_track_delay_end(BlockBackend *blk,
                         BlockDelayTrackerRequest *request,
                         int ret)
{
    BlockDelayTracker *bdt = blk_delay_tracker(blk);
    BlockErrorAction action = BLOCK_ERROR_ACTION_IGNORE;

    if (!QTAILQ_IN_USE(request, list)) {
        return;
    }

    WITH_QEMU_LOCK_GUARD(&bdt->lock) {
        if (request->threshold_exceeded[BLOCK_DELAY_STOP]) {
            action = BLOCK_ERROR_ACTION_STOP;
        } else if (request->threshold_exceeded[BLOCK_DELAY_REPORT]) {
            action = BLOCK_ERROR_ACTION_REPORT;
        }
        QTAILQ_REMOVE(&bdt->requests, request, list);
    }

    /* `device_path` is set if and only if any `threshold_exceeded` are set */
    assert(!!request->device_path == (action != BLOCK_ERROR_ACTION_IGNORE));

    if (action != BLOCK_ERROR_ACTION_IGNORE) {
        DelayedBlockRequestDone *event;
        DelayedBlockRequest *qapi_req;

        event = g_new(DelayedBlockRequestDone, 1);
        qapi_req = qapi_DelayedBlockRequestDone_base(event);

        fill_delayed_block_request(qapi_req, request,
                                   qemu_clock_get_ns(bdt->clock_type));
        event->failed = ret < 0;

        /*
         * Emit the event in the main loop, where the timer runs, too, so we
         * always emit BLOCK_IO_DONE after all corresponding BLOCK_IO_DELAY
         * events.
         */
        aio_bh_schedule_oneshot(qemu_get_aio_context(), send_done_event, event);

        g_free(request->device_path);
    }
}

/**
 * Track and periodically check for stalled requests.
 *
 * @opaque is the `BlockBackend`.
 *
 * Emits events when requests take longer than the BLOCK_DELAY_REPORT
 * threshold, and stops the VM if one takes longer than the BLOCK_DELAY_STOP
 * threshold.
 *
 * Handles spurious wakes.
 */
static void delay_track_timer(void *opaque)
{
    BlockBackend *blk = opaque;
    BlockDelayTracker *bdt = blk_delay_tracker(blk);
    g_autofree char *dev_path = NULL;
    bool stop_vm = false;
    uint64_t now;
    /* When to wake up next */
    uint64_t timer_time = INT64_MAX;
    /* List of DelayedBlockRequest objects to emit as BLOCK_IO_DELAY events */
    GQueue delay_events = G_QUEUE_INIT;

    WITH_QEMU_LOCK_GUARD(&bdt->lock) {
        now = qemu_clock_get_ns(bdt->clock_type);

        for (int i = 0; i < BLOCK_DELAY__MAX; i++) {
            BlockDelayTrackerRequest *request;
            uint64_t threshold_ns = bdt->threshold_ns[i];

            if (!threshold_ns) {
                continue;
            }

            /*
             * Sleep at most for the duration of this threshold, so that we
             * will regularly check new requests as they come in.
             */
            timer_time = MIN(timer_time, uadd64_saturate(now, threshold_ns));

            QTAILQ_FOREACH(request, &bdt->requests, list) {
                DelayedBlockRequest *qapi_req;
                char *req_dev_path;
                uint64_t duration_ns;

                /*
                 * New requests are entered at the end of the list, so it
                 * is always sorted by start_time_ns (ascending).  We can
                 * stop iterating on the first request that is not yet older
                 * than the delay threshold.
                 */
                duration_ns = usub64_saturate(now, request->start_time_ns);
                if (duration_ns < threshold_ns) {
                    /*
                     * Ensure waking when we need to emit a delay event for
                     * this request, the one closest to the delay threshold.
                     */
                    timer_time = MIN(timer_time,
                                     uadd64_saturate(request->start_time_ns,
                                                     threshold_ns));
                    break;
                }

                /* Only emit a delay event once */
                if (request->threshold_exceeded[i]) {
                    continue;
                }

                /*
                 * Always use the same device path for a single request, so use
                 * the cached path if it exists already.  Otherwise, use the
                 * current device path.
                 */
                req_dev_path = request->device_path ?: dev_path;
                if (!req_dev_path) {
                    assert(!request->device_path && !dev_path);

                    /*
                     * Fine to call under `BlockDelayTracker.lock` because this
                     * will not take a lock itself.
                     * The alternative would be to either call it before the
                     * lock (not yet knowing if there will be delayed requests),
                     * or call it after, at which point `request` may no longer
                     * be alive, which would disallow putting the result into
                     * `request`. We want to put it into `request`, though, so
                     * the `BLOCK_IO_DONE` event will always emit the same path
                     * as the `BLOCK_IO_DELAY` event(s) before.
                     * So, in order to call `blk_get_attached_dev_path()` only
                     * when needed and to make `request->device_path` work as a
                     * per-request cache, we have to call it under the lock.
                     */
                    req_dev_path = dev_path = blk_get_attached_dev_path(blk);
                }

                /* For BLOCK_IO_DONE */
                if (!request->device_path) {
                    request->device_path = g_strdup(req_dev_path);
                }
                request->threshold_exceeded[i] = true;

                qapi_req = g_new(DelayedBlockRequest, 1);
                fill_delayed_block_request(qapi_req, request, now);
                g_queue_push_tail(&delay_events, qapi_req);

                if (i == BLOCK_DELAY_STOP) {
                    stop_vm = true;
                }
            }
        }
    }

    if (stop_vm) {
        qemu_system_vmstop_request_prepare();
    }
    while (!g_queue_is_empty(&delay_events)) {
        g_autoptr(DelayedBlockRequest) evt = g_queue_pop_head(&delay_events);
        qapi_event_send_block_io_delay(evt);
    }
    if (stop_vm) {
        qemu_system_vmstop_request(RUN_STATE_IO_HANG);
    }

    if (timer_time < INT64_MAX) {
        timer_mod_ns(bdt->timer, timer_time);
    }
}

DelayedBlockRequestList *blk_query_delayed_block_requests(BlockBackend *blk)
{
    BlockDelayTracker *bdt = blk_delay_tracker(blk);
    DelayedBlockRequestList *list = NULL, **tail = &list;
    BlockDelayTrackerRequest *request;
    uint64_t now = qemu_clock_get_ns(bdt->clock_type);

    /*
     * Note that we could have a list of delayed requests specifically, but that
     * would complicate everything for a little speed gain when querying through
     * QMP (not a hot path).
     * The number of requests is effectively limited by the queue depth, so not
     * gargantuan either.
     */
    WITH_QEMU_LOCK_GUARD(&bdt->lock) {
        QTAILQ_FOREACH(request, &bdt->requests, list) {
            DelayedBlockRequest *qapi_req;

            if (!request->threshold_exceeded[BLOCK_DELAY_REPORT] &&
                !request->threshold_exceeded[BLOCK_DELAY_STOP]) {
                continue;
            }

            qapi_req = g_new(DelayedBlockRequest, 1);
            fill_delayed_block_request(qapi_req, request, now);
            QAPI_LIST_APPEND(tail, qapi_req);
        }
    }

    return list;
}
