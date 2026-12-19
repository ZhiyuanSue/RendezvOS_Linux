/*
 * Futex: FUTEX_WAIT / FUTEX_WAKE (PRIVATE).
 *
 * Block model (verified against core v0.1.2; semantics unchanged since
 * v0.1.0): each waiter embeds an anonymous Message_Port_t; WAIT does recv_msg
 * with should_block_hook rechecking the user word (20 §6.8); optional timeout
 * arms rendezvos_timer_event on the same port (6-arg v0.1.2 API with a custom
 * wait_port_put; same as nanosleep). WAKE uses ipc_system_try_deliver. No
 * core waitqueue.
 */

#include <common/dsa/list.h>
#include <common/stddef.h>
#include <common/string.h>
#include <linux_compat/errno.h>
#include <linux_compat/ipc/block_wake.h>
#include <linux_compat/linux_mm_radix.h>
#include <linux_compat/proc_compat.h>
#include <linux_compat/signal/signal_deliver.h>
#include <linux_compat/sync/linux_futex.h>
#include <linux_compat/time/linux_ktime.h>
#include <linux_compat/time/linux_time_types.h>
#include <rendezvos/error.h>
#include <rendezvos/ipc/ipc.h>
#include <rendezvos/ipc/ipc_serial.h>
#include <rendezvos/ipc/kmsg.h>
#include <rendezvos/ipc/kmsg_system.h>
#include <rendezvos/ipc/message.h>
#include <rendezvos/ipc/port.h>
#include <rendezvos/mm/allocator.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/sync/barrier.h>
#include <rendezvos/sync/cas_lock.h>
#include <rendezvos/task/thread.h>
#include <rendezvos/time.h>
#include <syscall.h>

#define LINUX_FUTEX_HASH_BITS 6
#define LINUX_FUTEX_HASH_SIZE (1u << LINUX_FUTEX_HASH_BITS)

typedef struct linux_futex_waiter {
        Message_Port_t port; /* embedded anon rendezvous */
        rendezvos_timer_event timer; /* one-shot; delivers to @port */
        u64 timer_token;
        bool timer_live;
        VSpace *vs;
        u64 uaddr;
        struct list_entry hash_node;
        bool on_hash;
} linux_futex_waiter_t;

typedef struct linux_futex_bucket {
        cas_lock_t lock;
        struct list_entry head;
        bool inited;
} linux_futex_bucket_t;

static linux_futex_bucket_t g_futex_buckets[LINUX_FUTEX_HASH_SIZE];

static void linux_futex_mb(void)
{
#ifdef _AARCH64_
        dmb(ish);
#elif defined(_X86_64_)
        mfence();
#else
        barrier();
#endif
}

static tick_t linux_futex_monotonic_to_arch_expiry(tick_t deadline_monotonic)
{
        tick_t now = rendezvos_time_now();
        tick_t arch_now = arch_timer_read();

        if (!time_before(now, deadline_monotonic)) {
                return arch_now;
        }
        return arch_now + (deadline_monotonic - now);
}

static u32 linux_futex_hash(VSpace *vs, u64 uaddr)
{
        u64 x = (u64)vs ^ (uaddr >> 2);

        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
        return (u32)x & (LINUX_FUTEX_HASH_SIZE - 1u);
}

static linux_futex_bucket_t *linux_futex_bucket(VSpace *vs, u64 uaddr)
{
        linux_futex_bucket_t *b = &g_futex_buckets[linux_futex_hash(vs, uaddr)];

        if (!b->inited) {
                lock_init_cas(&b->lock);
                INIT_LIST_HEAD(&b->head);
                b->inited = true;
        }
        return b;
}

static error_t linux_futex_free_waiter_port_ref(ref_count_t *ref_count_ptr)
{
        linux_futex_waiter_t *w;
        struct allocator *alloc;

        if (!ref_count_ptr) {
                return -E_IN_PARAM;
        }

        w = container_of(ref_count_ptr, linux_futex_waiter_t, port.refcount);
        alloc = percpu(kallocator);
        if (alloc && alloc->m_free) {
                alloc->m_free(alloc, w);
        }
        return REND_SUCCESS;
}

static void linux_futex_timer_disarm(linux_futex_waiter_t *w)
{
        if (!w || !w->timer_live) {
                return;
        }
        if (rendezvos_timer_event_exist(&w->timer)) {
                rendezvos_timer_event_cancel(&w->timer);
        }
        rendezvos_timer_event_fini(&w->timer);
        w->timer_live = false;
}

static void linux_futex_waiter_destroy(linux_futex_waiter_t *w)
{
        error_t e;

        if (!w) {
                return;
        }

        linux_futex_timer_disarm(w);

        e = close_port(&w->port);
        if (e != REND_SUCCESS) {
                /* Prefer leak over free while not CLOSED. */
                return;
        }
        ref_put(&w->port.refcount, linux_futex_free_waiter_port_ref);
}

static bool linux_futex_load_word(VSpace *vs, u64 user_uaddr, u32 *out)
{
        error_t e;

        if (!vs || !out || (user_uaddr & 3ull)) {
                return false;
        }
        e = linux_mm_load_from_user(vs, user_uaddr, out, sizeof(*out));
        return e == REND_SUCCESS;
}

typedef struct {
        VSpace *vs;
        u64 uaddr;
        u32 expect_val;
} linux_futex_hook_ctx_t;

static bool linux_futex_should_block(void *ctx)
{
        linux_futex_hook_ctx_t *c = (linux_futex_hook_ctx_t *)ctx;
        u32 cur;

        if (!c) {
                return false;
        }

        linux_futex_mb();
        if (!linux_futex_load_word(c->vs, c->uaddr, &cur)) {
                return false;
        }
        return cur == c->expect_val;
}

static void linux_futex_hash_add(linux_futex_waiter_t *w)
{
        linux_futex_bucket_t *b = linux_futex_bucket(w->vs, w->uaddr);

        lock_cas(&b->lock);
        list_add_tail(&w->hash_node, &b->head);
        w->on_hash = true;
        unlock_cas(&b->lock);
}

static void linux_futex_hash_del(linux_futex_waiter_t *w)
{
        linux_futex_bucket_t *b;

        if (!w || !w->on_hash) {
                return;
        }

        b = linux_futex_bucket(w->vs, w->uaddr);
        lock_cas(&b->lock);
        if (w->on_hash) {
                list_del_init(&w->hash_node);
                w->on_hash = false;
        }
        unlock_cas(&b->lock);
}

static bool linux_futex_post_wake(Message_Port_t *port)
{
        Msg_Data_t *md;
        Message_t *msg;
        error_t err;

        if (!port) {
                return false;
        }

        md = kmsg_create(port->service_id,
                         KMSG_OP_LINUX_FUTEX_WAKE,
                         LINUX_KMSG_FMT_FUTEX_WAKE,
                         (i64)0);
        if (!md) {
                return false;
        }

        msg = create_message_with_msg(md);
        ref_put(&md->refcount, free_msgdata_ref_default);
        if (!msg) {
                return false;
        }

        err = ipc_system_try_deliver(port, msg, false);
        return err == REND_SUCCESS;
}

static bool linux_futex_parse_timer_kmsg(const Message_t *msg,
                                         Message_Port_t *port, u32 opcode,
                                         u64 expect_token)
{
        const kmsg_t *km;
        i64 token;

        if (!msg || !port) {
                return false;
        }
        km = kmsg_from_msg(msg);
        if (!km || km->hdr.module != port->service_id
            || km->hdr.opcode != opcode) {
                return false;
        }
        if (ipc_serial_decode(km->payload, km->hdr.payload_len,
                              KMSG_FMT_SYSTEM_TIMER, &token)
            != REND_SUCCESS) {
                return false;
        }
        return (u64)token == expect_token;
}

i32 linux_futex_wake(VSpace *vs, u64 user_uaddr, i32 nr_wake)
{
        linux_futex_bucket_t *b;
        struct list_entry *pos;
        struct list_entry *n;
        i32 woken = 0;

        if (!vs || !linux_vspace_is_user_table(vs) || (user_uaddr & 3ull)) {
                return -LINUX_EINVAL;
        }
        if (nr_wake <= 0) {
                return 0;
        }

        linux_futex_mb();

        b = linux_futex_bucket(vs, user_uaddr);
        lock_cas(&b->lock);
        list_for_each_safe(pos, n, &b->head)
        {
                linux_futex_waiter_t *w =
                        list_entry(pos, linux_futex_waiter_t, hash_node);

                if (w->vs != vs || w->uaddr != user_uaddr) {
                        continue;
                }

                list_del_init(&w->hash_node);
                w->on_hash = false;
                unlock_cas(&b->lock);

                if (linux_futex_post_wake(&w->port)) {
                        woken++;
                        if (woken >= nr_wake) {
                                return woken;
                        }
                } else {
                        linux_futex_hash_add(w);
                }

                lock_cas(&b->lock);
        }
        unlock_cas(&b->lock);
        return woken;
}

static i64 linux_futex_wait(VSpace *vs, u64 user_uaddr, u32 val,
                            bool has_deadline, tick_t deadline)
{
        Thread_Base *thread = get_cpu_current_thread();
        struct allocator *alloc;
        linux_futex_waiter_t *w;
        linux_futex_hook_ctx_t hook_ctx;
        u32 cur;
        error_t err;

        if (!thread || !vs || !linux_vspace_is_user_table(vs)
            || (user_uaddr & 3ull)) {
                return -LINUX_EINVAL;
        }

        if (has_deadline && !time_before(rendezvos_time_now(), deadline)) {
                return -LINUX_ETIMEDOUT;
        }

        if (!linux_futex_load_word(vs, user_uaddr, &cur)) {
                return -LINUX_EFAULT;
        }
        if (cur != val) {
                return -LINUX_EAGAIN;
        }

        alloc = percpu(kallocator);
        if (!alloc || !alloc->m_alloc) {
                return -LINUX_EAGAIN;
        }

        w = (linux_futex_waiter_t *)alloc->m_alloc(alloc, sizeof(*w));
        if (!w) {
                return -LINUX_ENOMEM;
        }
        memset(w, 0, sizeof(*w));
        INIT_LIST_HEAD(&w->hash_node);
        w->vs = vs;
        w->uaddr = user_uaddr;

        if (message_port_init(&w->port, LINUX_FUTEX_PORT_SERVICE_ID)
            != REND_SUCCESS) {
                alloc->m_free(alloc, w);
                return -LINUX_EAGAIN;
        }

        hook_ctx.vs = vs;
        hook_ctx.uaddr = user_uaddr;
        hook_ctx.expect_val = val;

        linux_futex_hash_add(w);

        while (1) {
                Message_t *msg;
                u64 token;

                if (has_deadline
                    && !time_before(rendezvos_time_now(), deadline)) {
                        linux_futex_hash_del(w);
                        linux_futex_waiter_destroy(w);
                        return -LINUX_ETIMEDOUT;
                }

                if (linux_signal_thread_has_deliverable_pending(thread)) {
                        linux_futex_hash_del(w);
                        linux_futex_waiter_destroy(w);
                        return -LINUX_EINTR;
                }

                if (!linux_futex_load_word(vs, user_uaddr, &cur)) {
                        linux_futex_hash_del(w);
                        linux_futex_waiter_destroy(w);
                        return -LINUX_EFAULT;
                }
                if (cur != val) {
                        linux_futex_hash_del(w);
                        linux_futex_waiter_destroy(w);
                        return 0;
                }

                linux_futex_timer_disarm(w);
                if (has_deadline) {
                        token = ++w->timer_token;
                        err = rendezvos_timer_event_init(
                                &w->timer, 0, &w->port, NULL, token,
                                linux_futex_free_waiter_port_ref);
                        if (err != REND_SUCCESS) {
                                schedule(percpu(core_tm));
                                continue;
                        }
                        err = rendezvos_timer_event_add(
                                &w->timer,
                                linux_futex_monotonic_to_arch_expiry(deadline));
                        if (err != REND_SUCCESS) {
                                rendezvos_timer_event_fini(&w->timer);
                                schedule(percpu(core_tm));
                                continue;
                        }
                        w->timer_live = true;
                } else {
                        token = 0;
                }

                thread_set_should_block_hook(thread, linux_futex_should_block,
                                             &hook_ctx);
                err = recv_msg(&w->port);
                thread_set_should_block_hook(thread, NULL, NULL);

                if (err == -E_REND_AGAIN) {
                        continue;
                }

                if (err == -E_REND_PORT_CLOSED) {
                        linux_futex_hash_del(w);
                        linux_futex_waiter_destroy(w);
                        return -LINUX_EINTR;
                }

                if (err != REND_SUCCESS) {
                        linux_futex_timer_disarm(w);
                        schedule(percpu(core_tm));
                        continue;
                }

                msg = dequeue_recv_msg();
                if (!msg) {
                        continue;
                }

                if (has_deadline
                    && linux_futex_parse_timer_kmsg(
                               msg, &w->port, KMSG_OP_SYSTEM_TIMER_EXPIRE,
                               token)) {
                        ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                        linux_futex_timer_disarm(w);
                        if (!time_before(rendezvos_time_now(), deadline)) {
                                linux_futex_hash_del(w);
                                linux_futex_waiter_destroy(w);
                                return -LINUX_ETIMEDOUT;
                        }
                        continue;
                }

                if (has_deadline
                    && linux_futex_parse_timer_kmsg(
                               msg, &w->port, KMSG_OP_SYSTEM_TIMER_CANCEL,
                               token)) {
                        ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                        linux_futex_hash_del(w);
                        linux_futex_waiter_destroy(w);
                        return -LINUX_EINTR;
                }

                if (linux_ipc_kmsg_is_port_closed(w->port.service_id, msg)
                    || linux_signal_thread_has_deliverable_pending(thread)) {
                        ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                        linux_futex_hash_del(w);
                        linux_futex_waiter_destroy(w);
                        return -LINUX_EINTR;
                }

                /* WAKE or generic recv interrupt without pending → treat wake */
                ref_put(&msg->ms_queue_node.refcount, free_message_ref);
                linux_futex_hash_del(w);
                linux_futex_waiter_destroy(w);
                return 0;
        }
}

static i64 linux_futex_timespec_validate(const linux_timespec_t *ts)
{
        if (!ts) {
                return -LINUX_EFAULT;
        }
        if (ts->tv_sec < 0 || ts->tv_nsec < 0
            || ts->tv_nsec >= 1000000000ll) {
                return -LINUX_EINVAL;
        }
        return 0;
}

i64 sys_futex(u64 user_uaddr, i32 futex_op, u32 val, u64 user_timeout,
              u64 user_uaddr2, u32 val3)
{
        linux_proc_resource_t *proc = linux_current_proc();
        VSpace *vs = linux_current_vs();
        i32 cmd = futex_op & LINUX_FUTEX_CMD_MASK;
        bool priv = (futex_op & LINUX_FUTEX_PRIVATE_FLAG) != 0;
        bool use_realtime = (futex_op & LINUX_FUTEX_CLOCK_REALTIME) != 0;

        (void)user_uaddr2;
        (void)val3;

        if (!proc || !vs || !linux_vspace_is_user_table(vs)) {
                return -LINUX_ESRCH;
        }

        if (!priv && (cmd == LINUX_FUTEX_WAIT || cmd == LINUX_FUTEX_WAKE)) {
                return -LINUX_ENOSYS;
        }

        switch (cmd) {
        case LINUX_FUTEX_WAIT: {
                bool has_deadline = false;
                tick_t deadline = 0;

                if (user_timeout) {
                        linux_timespec_t ts;
                        i32 clockid;
                        i64 v;
                        error_t e;

                        e = linux_mm_load_from_user(vs, user_timeout, &ts,
                                                    sizeof(ts));
                        if (e != REND_SUCCESS) {
                                return -LINUX_EFAULT;
                        }
                        v = linux_futex_timespec_validate(&ts);
                        if (v < 0) {
                                return v;
                        }
                        /*
                         * FUTEX_WAIT timeout is relative. CLOCK_REALTIME bit
                         * selects which clock the relative duration is against
                         * (converted to monotonic deadline via ktime helper).
                         */
                        clockid = use_realtime ? LINUX_CLOCK_REALTIME :
                                                 LINUX_CLOCK_MONOTONIC;
                        deadline = linux_time_resolve_deadline(clockid, &ts,
                                                               false, NULL);
                        has_deadline = true;
                }
                return linux_futex_wait(vs, user_uaddr, val, has_deadline,
                                        deadline);
        }

        case LINUX_FUTEX_WAKE:
                return (i64)linux_futex_wake(vs, user_uaddr, (i32)val);

        default:
                return -LINUX_ENOSYS;
        }
}
