/*
 * XAppControlRelay — passes xApp controls from the gNB to a dApp, and their
 * outcome back.
 *
 * An xApp sends an E2SM-DAPP RIC Control Request for a dApp. OAI's gNB hands it
 * to its E3 agent; on OCUDU the E3 agent is this process, and jbpf is the only
 * way between the two:
 *
 *   1. The gNB's E2SM-DAPP bridge fires the hook e3_dapp_xapp_control; the
 *      codelet xapp_control_forward copies the control to its output channel,
 *      and the dispatcher calls on_controls() on the main loop.
 *   2. on_controls() sends it to the dApp as an E3 XAppControlAction, unless
 *      the dApp is not registered or libe3 refuses it: then it answers at once,
 *      nothing applied.
 *   3. The dApp sends back a PRB block carrying the control's sequence id.
 *      PrbBlockRelay and E3SMSpectrum build the outcome once the block is on air
 *      (or cannot be) and call send_outcome().
 *   4. poll() sends the outcome to the codelet xapp_control_outcome, which hands
 *      it to the bridge at the next e3_dapp_report_poll, and the gNB sends the
 *      RIC Control Acknowledge.
 *
 * E3SMSpectrum loads the codeletset together with prb_block, on the first
 * RAN function 1 subscription, and unloads it on the last: the PRB block is the
 * only control a dApp can apply. Without the codeletset the gNB acknowledges
 * every control at once, as not applied.
 *
 * The message formats are in codelets/include/jbpf_e3_dapp_api.h, shared with
 * ocudu.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include <libe3/libe3.hpp>

extern "C" {
#include "jbpf_io.h"
#include "jbpf_io_channel.h"
#include "jbpf_common.h"
}

#include "../../codelets/include/jbpf_e3_dapp_api.h"
#include "jbpf_dispatcher.h"

namespace e3sm_pipeline {

class XAppControlRelay {
public:
    struct Config {
        std::string lcm_socket_path;    // jbpf LCM socket of the gNB
        std::string codelet_base_path;  // the codelets/ directory
    };

    /// Registers the codelet's control stream with the dispatcher.
    XAppControlRelay(jbpf_io_ctx* io_ctx, JbpfDispatcher& dispatcher, libe3::E3Agent& agent, Config cfg);
    ~XAppControlRelay();

    XAppControlRelay(const XAppControlRelay&)            = delete;
    XAppControlRelay& operator=(const XAppControlRelay&) = delete;

    // E3SMSpectrum::start()/stop(), on libe3's thread: load and unload the
    // codeletset.
    bool start();
    void stop();

    // Any thread. The outcome of the control (dapp_id, sequence_id), the
    // e3-control-outcome of the RIC Control Acknowledge; empty = nothing applied.
    // built_ts_ns: the timestamp inside outcome, 0 when it is empty.
    void send_outcome(uint32_t dapp_id, uint32_t sequence_id, uint64_t built_ts_ns,
                      const std::vector<uint8_t>& outcome);

    // Main loop, the thread that owns io_ctx. Sends the queued outcomes.
    void poll();

    // One line with the counters, for the shutdown summary.
    std::string summary() const;

private:
    bool load_codelets();
    void unload_codelets();

    // Main loop (the dispatcher): controls from the codelet.
    void on_controls(void** bufs, int num_bufs);

    jbpf_io_ctx*    io_ctx_;
    JbpfDispatcher& dispatcher_;
    libe3::E3Agent& agent_;
    Config          config_;

    // Filled by send_outcome(), drained by poll(). `queued_` mirrors its size so
    // that poll(), which runs in a busy loop, skips the lock when it is empty.
    static constexpr std::size_t                  kQueueDepth = 64;
    std::mutex                                    queue_mutex_;
    std::deque<struct e3_xapp_control_outcome_msg> queue_;
    std::atomic<std::size_t>                      queued_{0};

    // A send and the unload never overlap: poll() sends and stop() unloads
    // under this lock, on different threads.
    std::mutex        io_mutex_;
    bool              codelet_loaded_ = false;  // under io_mutex_
    std::atomic<bool> running_{false};

    // Counters, cumulative.
    std::atomic<uint64_t> controls_{0};      // from the gNB
    std::atomic<uint64_t> forwarded_{0};     // sent to the dApp
    std::atomic<uint64_t> not_forwarded_{0}; // dApp not registered, libe3 refused, or malformed
    std::atomic<uint64_t> outcomes_{0};      // handed to the gNB
    std::atomic<uint64_t> applied_{0};       // of which with an outcome payload
    std::atomic<uint64_t> outcome_lost_{0};  // queue full, no codelet, or the gNB's queue full

    // Must match codelets/xapp_control_relay/xapp_control_relay.yaml.
    struct jbpf_io_stream_id xapp_control_out_stream_id_ {
        0x75, 0x31, 0xab, 0xcd, 0x12, 0x34, 0x56, 0x78,
        0x90, 0xfe, 0xdc, 0xba, 0x09, 0x87, 0x65, 0x8a
    };
    struct jbpf_io_stream_id outcome_in_stream_id_ {
        0x75, 0x31, 0xab, 0xcd, 0x12, 0x34, 0x56, 0x78,
        0x90, 0xfe, 0xdc, 0xba, 0x09, 0x87, 0x65, 0x8b
    };
};

}  // namespace e3sm_pipeline
