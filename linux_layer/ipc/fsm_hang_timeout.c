/* FSM WAIT_* hang-timeout — see include/linux_compat/ipc/fsm_hang_timeout.h */

#include <linux_compat/ipc/fsm_hang_timeout.h>
#include <modules/log/log.h>
#include <rendezvos/ipc/ipc_serial.h>
#include <rendezvos/ipc/kmsg_system.h>
#include <rendezvos/smp/percpu.h>
#include <rendezvos/system/powerd.h>

void fsm_hang_timeout_cancel(fsm_hang_timeout_t *ht)
{
        if (!ht || !ht->armed)
                return;

        ht->armed = false;
        if (rendezvos_timer_event_exist(&ht->event))
                (void)rendezvos_timer_event_cancel(&ht->event);
        (void)rendezvos_timer_event_fini(&ht->event);
        ht->tag = NULL;
}

error_t fsm_hang_timeout_arm(fsm_hang_timeout_t *ht, Thread_Base *data_thread,
                             const char *tag, u64 timeout_ms)
{
        tick_t gap;
        tick_t expires_at;
        error_t err;
        u64 token;

        if (!ht || !data_thread)
                return -E_IN_PARAM;

        fsm_hang_timeout_cancel(ht);

        if (!timeout_ms)
                timeout_ms = FSM_HANG_TIMEOUT_MS;
        gap = rendezvos_time_ms_to_count(timeout_ms);
        if (!gap)
                gap = 1;

        token = ht->token + 1;
        if (!token)
                token = 1;

        err = rendezvos_timer_event_init(&ht->event, 0, NULL, data_thread, token,
                                         NULL);
        if (err != REND_SUCCESS)
                return err;

        expires_at = arch_timer_read() + gap;
        err = rendezvos_timer_event_add(&ht->event, expires_at);
        if (err != REND_SUCCESS) {
                (void)rendezvos_timer_event_fini(&ht->event);
                return err;
        }

        ht->token = token;
        ht->tag = tag;
        ht->armed = true;
        return REND_SUCCESS;
}

bool fsm_hang_timeout_is_timer_opcode(u32 opcode)
{
        return opcode == KMSG_OP_SYSTEM_TIMER_EXPIRE
               || opcode == KMSG_OP_SYSTEM_TIMER_CANCEL;
}

bool fsm_hang_timeout_handle_kmsg(fsm_hang_timeout_t *ht, const kmsg_t *km)
{
        i64 tok;
        const char *tag;

        if (!ht || !km || !fsm_hang_timeout_is_timer_opcode(km->hdr.opcode))
                return false;

        if (ipc_serial_decode(km->payload, km->hdr.payload_len,
                              KMSG_FMT_SYSTEM_TIMER, &tok)
            != REND_SUCCESS)
                return false;

        if ((u64)tok != ht->token)
                return false;

        if (km->hdr.opcode == KMSG_OP_SYSTEM_TIMER_CANCEL)
                return true;

        /* EXPIRE with our token but already disarmed → drain stale. */
        if (!ht->armed)
                return true;

        tag = ht->tag ? ht->tag : "(unnamed WAIT)";
        pr_error("[fsm-hang] TIMEOUT still waiting: %s token=%llu cpu=%d — "
                 "poweroff\n",
                 tag, (unsigned long long)ht->token, (int)percpu(cpu_number));
        fsm_hang_timeout_cancel(ht);
        (void)rendezvos_request_poweroff();
        return true;
}
