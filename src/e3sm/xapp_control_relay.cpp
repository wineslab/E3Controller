/*
 * XAppControlRelay — see xapp_control_relay.h.
 */

#include "xapp_control_relay.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

extern "C" {
#include "jbpf_lcm_ipc.h"
}

namespace e3sm_pipeline {

static constexpr const char* kCodeletSetName = "xapp_control_relay";

XAppControlRelay::XAppControlRelay(jbpf_io_ctx* io_ctx, JbpfDispatcher& dispatcher, libe3::E3Agent& agent, Config cfg)
    : io_ctx_(io_ctx), dispatcher_(dispatcher), agent_(agent), config_(std::move(cfg))
{
    // Registered before the codelet exists, so that no control is lost. The
    // dispatcher releases the buffers after the handler returns.
    dispatcher_.register_stream(xapp_control_out_stream_id_,
                                [this](struct jbpf_io_stream_id*, void** bufs, int num_bufs) {
                                    on_controls(bufs, num_bufs);
                                });
}

XAppControlRelay::~XAppControlRelay()
{
    stop();
    dispatcher_.unregister_stream(xapp_control_out_stream_id_);
}

// ---------------------------------------------------------------------------
// libe3's threads
// ---------------------------------------------------------------------------

bool XAppControlRelay::start()
{
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
    if (!load_codelets()) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(io_mutex_);
        codelet_loaded_ = true;
    }
    running_.store(true, std::memory_order_release);
    return true;
}

void XAppControlRelay::stop()
{
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    std::lock_guard<std::mutex> lock(io_mutex_);
    if (codelet_loaded_) {
        unload_codelets();
        codelet_loaded_ = false;
    }
}

void XAppControlRelay::send_outcome(uint32_t dapp_id, uint32_t sequence_id, uint64_t built_ts_ns,
                                    const std::vector<uint8_t>& outcome)
{
    struct e3_xapp_control_outcome_msg msg;
    std::memset(&msg, 0, sizeof(msg));
    msg.version     = E3_XAPP_CONTROL_OUTCOME_VERSION;
    msg.dapp_id     = dapp_id;
    msg.sequence_id = sequence_id;
    msg.built_ts_ns = built_ts_ns;
    // An outcome too large for the channel goes as "nothing applied" rather
    // than not at all, so the xApp is not left waiting for the timeout.
    if (outcome.size() <= E3_XAPP_CONTROL_OUTCOME_MAX) {
        msg.outcome_len = static_cast<uint16_t>(outcome.size());
        std::memcpy(msg.outcome, outcome.data(), outcome.size());
    } else {
        std::fprintf(stderr, "[XAppControlRelay] outcome of dApp %u sequence %u is %zu bytes, more than %d: sent empty\n",
                     dapp_id, sequence_id, outcome.size(), E3_XAPP_CONTROL_OUTCOME_MAX);
    }

    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (queue_.size() >= kQueueDepth) {
        outcome_lost_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    queue_.push_back(msg);
    queued_.store(queue_.size(), std::memory_order_release);
}

bool XAppControlRelay::load_codelets()
{
    jbpf_lcm_ipc_address_t address = {};
    std::strncpy(address.path, config_.lcm_socket_path.c_str(), JBPF_LCM_IPC_ADDRESS_LEN - 1);

    jbpf_codeletset_load_req_s load_req = {};
    std::strncpy(load_req.codeletset_id.name, kCodeletSetName, JBPF_CODELETSET_NAME_LEN - 1);
    load_req.num_codelet_descriptors = 2;

    // The control hook: copies each control to the output channel.
    auto&             forward      = load_req.codelet_descriptor[0];
    const std::string forward_path = config_.codelet_base_path + "/xapp_control_relay/xapp_control_forward.o";
    std::strncpy(forward.codelet_name, "forward", JBPF_CODELET_NAME_LEN - 1);
    std::strncpy(forward.hook_name, "e3_dapp_xapp_control", sizeof(forward.hook_name) - 1);
    std::strncpy(forward.codelet_path, forward_path.c_str(), JBPF_PATH_LEN - 1);
    forward.priority           = 1;
    forward.runtime_threshold  = 0;
    forward.num_linked_maps    = 0;
    forward.num_in_io_channel  = 0;
    forward.num_out_io_channel = 1;
    std::strncpy(forward.out_io_channel[0].name, "xapp_control_out", sizeof(forward.out_io_channel[0].name) - 1);
    std::memcpy(&forward.out_io_channel[0].stream_id, &xapp_control_out_stream_id_, sizeof(jbpf_io_stream_id_t));
    forward.out_io_channel[0].has_serde = false;

    // The bridge's poll hook, next to dapp_report_relay: hands the outcomes in.
    auto&             outcome      = load_req.codelet_descriptor[1];
    const std::string outcome_path = config_.codelet_base_path + "/xapp_control_relay/xapp_control_outcome.o";
    std::strncpy(outcome.codelet_name, "outcome", JBPF_CODELET_NAME_LEN - 1);
    std::strncpy(outcome.hook_name, "e3_dapp_report_poll", sizeof(outcome.hook_name) - 1);
    std::strncpy(outcome.codelet_path, outcome_path.c_str(), JBPF_PATH_LEN - 1);
    outcome.priority           = 2;
    outcome.runtime_threshold  = 0;
    outcome.num_linked_maps    = 0;
    outcome.num_in_io_channel  = 1;
    std::strncpy(outcome.in_io_channel[0].name, "outcome_in", sizeof(outcome.in_io_channel[0].name) - 1);
    std::memcpy(&outcome.in_io_channel[0].stream_id, &outcome_in_stream_id_, sizeof(jbpf_io_stream_id_t));
    outcome.in_io_channel[0].has_serde = false;
    outcome.num_out_io_channel         = 0;

    const int rc = jbpf_lcm_ipc_send_codeletset_load_req(&address, &load_req);
    if (rc != 0) {
        std::fprintf(stderr,
                     "[XAppControlRelay] Failed to load codeletset '%s' (rc=%d). Is the gNB running, built with "
                     "the E2SM-DAPP bridge's e3_dapp_xapp_control hook? The gNB acknowledges xApp controls as not "
                     "applied.\n",
                     kCodeletSetName, rc);
        return false;
    }
    std::printf("[XAppControlRelay] Codeletset '%s' loaded: xApp controls go to the dApps\n", kCodeletSetName);
    return true;
}

void XAppControlRelay::unload_codelets()
{
    jbpf_lcm_ipc_address_t address = {};
    std::strncpy(address.path, config_.lcm_socket_path.c_str(), JBPF_LCM_IPC_ADDRESS_LEN - 1);

    jbpf_codeletset_unload_req_s unload_req = {};
    std::strncpy(unload_req.codeletset_id.name, kCodeletSetName, JBPF_CODELETSET_NAME_LEN - 1);

    const int rc = jbpf_lcm_ipc_send_codeletset_unload_req(&address, &unload_req);
    if (rc != 0) {
        std::fprintf(stderr, "[XAppControlRelay] Failed to unload codeletset '%s' (rc=%d)\n", kCodeletSetName, rc);
    } else {
        std::printf("[XAppControlRelay] Codeletset '%s' unloaded: the gNB acknowledges xApp controls as not "
                    "applied\n",
                    kCodeletSetName);
    }
}

// ---------------------------------------------------------------------------
// Main loop
// ---------------------------------------------------------------------------

void XAppControlRelay::on_controls(void** bufs, int num_bufs)
{
    for (int i = 0; i < num_bufs; i++) {
        const auto* msg = static_cast<const struct e3_xapp_control_msg*>(bufs[i]);
        if (msg == nullptr) {
            continue;
        }
        controls_.fetch_add(1, std::memory_order_relaxed);

        const char* why = nullptr;
        if (msg->version != E3_XAPP_CONTROL_VERSION || msg->data_len == 0 || msg->data_len > E3_XAPP_CONTROL_MAX) {
            why = "malformed message from the codelet";
        } else {
            const std::vector<uint32_t> dapps = agent_.get_registered_dapps();
            if (std::find(dapps.begin(), dapps.end(), msg->dapp_id) == dapps.end()) {
                why = "no such dApp";
            } else {
                // shortcut: on a JSON E3 link libe3 accepts only JSON data and drops anything else
                // after returning SUCCESS, so such a control waits for the gNB's timeout; check the
                // data here if xApps ever send non-JSON controls to JSON dApps.
                const std::vector<uint8_t> data(msg->data, msg->data + msg->data_len);
                if (agent_.send_xapp_control(msg->dapp_id, msg->ran_function_id, data, msg->sequence_id) !=
                    libe3::ErrorCode::SUCCESS) {
                    why = "libe3 could not send it";
                }
            }
        }

        if (why == nullptr) {
            forwarded_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        not_forwarded_.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "[XAppControlRelay] xApp control for dApp %u (RAN function %u, sequence %u) not "
                     "forwarded: %s\n",
                     msg->dapp_id, msg->ran_function_id, msg->sequence_id, why);
        send_outcome(msg->dapp_id, msg->sequence_id, 0, {});
    }
}

void XAppControlRelay::poll()
{
    if (queued_.load(std::memory_order_acquire) == 0) {
        return;
    }
    // Take the whole queue at once, then send outside the lock so that
    // send_outcome() never waits on a send.
    std::deque<struct e3_xapp_control_outcome_msg> batch;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        batch.swap(queue_);
        queued_.store(0, std::memory_order_release);
    }
    std::lock_guard<std::mutex> lock(io_mutex_);
    for (struct e3_xapp_control_outcome_msg& msg : batch) {
        // Fails when the codelet's queue in the gNB is full; without the codelet
        // the gNB has acknowledged the control already.
        const int rc =
            codelet_loaded_ ? jbpf_io_channel_send_msg(io_ctx_, &outcome_in_stream_id_, &msg, sizeof(msg)) : -1;
        if (rc != 0) {
            outcome_lost_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        outcomes_.fetch_add(1, std::memory_order_relaxed);
        if (msg.outcome_len > 0) {
            applied_.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

std::string XAppControlRelay::summary() const
{
    char line[256];
    std::snprintf(line, sizeof(line),
                  "[XAppControlRelay] xApp controls %lu, forwarded %lu, not forwarded %lu; outcomes %lu (applied "
                  "%lu), lost %lu",
                  static_cast<unsigned long>(controls_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long>(forwarded_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long>(not_forwarded_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long>(outcomes_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long>(applied_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long>(outcome_lost_.load(std::memory_order_relaxed)));
    return line;
}

}  // namespace e3sm_pipeline
