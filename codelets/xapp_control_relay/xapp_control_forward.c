/*
 * xapp_control_forward.c
 *
 * Codelet attached to the gNB control hook `e3_dapp_xapp_control`, which the
 * gNB's E2SM-DAPP bridge fires once per xApp control (RIC Control Request) for
 * a dApp. The hook's data is a struct e3_xapp_control_msg; the codelet copies it
 * to the E3Controller on xapp_control_out and returns
 * E3_XAPP_CONTROL_FORWARDED, so the bridge waits for the outcome, which comes
 * back through xapp_control_outcome.c.
 *
 * Returning anything else, or having no codelet loaded (jbpf's default, 0),
 * makes the gNB acknowledge the control at once, as not applied.
 * See codelets/include/jbpf_e3_dapp_api.h for the whole path.
 */

#include "jbpf_defs.h"
#include "jbpf_helper.h"

#include "jbpf_e3_dapp_api.h"

/* The controls for the E3Controller. The bridge waits for one control at a
 * time, so 16 is plenty. The name and the stream id are a contract with
 * xapp_control_relay.yaml and src/e3sm/xapp_control_relay.cpp. */
jbpf_ringbuf_map(xapp_control_out, struct e3_xapp_control_msg, 16);

SEC(JBPF_E3_SEC_E2_DAPP)
uint64_t
jbpf_main(void* state)
{
    struct jbpf_e2_dapp_ctx* ctx = (struct jbpf_e2_dapp_ctx*)state;

    void*          msg = (void*)(uintptr_t)ctx->data;
    const uint8_t* end = (const uint8_t*)(uintptr_t)ctx->data_end;
    if ((const uint8_t*)msg + sizeof(struct e3_xapp_control_msg) > end) {
        return E3_XAPP_CONTROL_NOT_FORWARDED;
    }

    /* The helper copies the message; it fails when the channel is full. */
    if (jbpf_ringbuf_output(&xapp_control_out, msg, sizeof(struct e3_xapp_control_msg)) < 0) {
        return E3_XAPP_CONTROL_NOT_FORWARDED;
    }
    return E3_XAPP_CONTROL_FORWARDED;
}
