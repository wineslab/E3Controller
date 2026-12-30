/*
 * xapp_control_outcome.c
 *
 * Codelet attached to the gNB hook `e3_dapp_report_poll`, next to
 * dapp_report_relay. The bridge fires the hook every 0.5 ms while an xApp has a
 * data subscription, and for 150 ms after it forwards an xApp control.
 *
 * The E3Controller queues the outcome of each forwarded control as control
 * input (struct e3_xapp_control_outcome_msg). Each time the hook fires, this
 * codelet hands the queued ones to the bridge with the helper
 * e3_xapp_control_outcome_push, and E2SM-DAPP sends the RIC Control
 * Acknowledge. The helper checks the message.
 * See codelets/include/jbpf_e3_dapp_api.h for the whole path.
 */

#include "jbpf_defs.h"
#include "jbpf_helper.h"

#include "jbpf_e3_dapp_api.h"

#ifndef JBPF_CODELET_SUCCESS
#define JBPF_CODELET_SUCCESS (0)
#endif

/* The most outcomes one call moves; the loop has to be bounded for the
 * verifier. One control waits at a time, so one call normally moves one. */
#define OUTCOMES_PER_CALL 8

/* ---- Helper stub (ID from jbpf_e3_dapp_api.h, shared with the gNB) ---- */

static long (*jbpf_e3_xapp_control_outcome_push)(const struct e3_xapp_control_outcome_msg* msg,
                                                 uint64_t                                  msg_len) =
    (void*)JBPF_E3_XAPP_CONTROL_OUTCOME_PUSH_ID;

/* The outcomes the E3Controller sends. Same contract as xapp_control_out in
 * xapp_control_forward.c. */
jbpf_control_input_map(outcome_in, struct e3_xapp_control_outcome_msg, 16);

SEC(JBPF_E3_SEC_E2_DAPP)
uint64_t
jbpf_main(void* state)
{
    (void)state;

    /* 280 B, within the 512-byte eBPF stack. */
    struct e3_xapp_control_outcome_msg msg;
    for (int i = 0; i < OUTCOMES_PER_CALL; i++) {
        /* 1 means a message was waiting and is now in msg. */
        if (jbpf_control_input_receive(&outcome_in, &msg, sizeof(msg)) != 1) {
            break;
        }
        jbpf_e3_xapp_control_outcome_push(&msg, sizeof(msg));
    }
    return JBPF_CODELET_SUCCESS;
}
