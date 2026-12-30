/*
 * e3_controller.cpp
 *
 * E3Controller: a standalone daemon that acts as a jbpf IPC primary process
 * and an E3 agent. It connects to ocudu's jbpf shared memory to receive
 * codelet output data, and uses libe3 to expose the data as E3
 * Service Model indications to subscribed dApps.
 *
 * Architecture:
 *   - A single JbpfDispatcher polls jbpf shared memory in the main loop
 *   - Service models register their stream_ids with the dispatcher
 *   - The dispatcher routes buffers to the right SM and releases them
 *
 *
 * The IPC primary must start BEFORE ocudu (IPC secondary).
 */

#include <iostream>
#include <memory>
#include <csignal>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <unistd.h>
#include <sys/stat.h>
#include <getopt.h>
#include <atomic>
#include <pthread.h>
#include <sched.h>
#include "libe3_stamp.h"   // generated: which libe3 we linked against
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#include <libe3/libe3.hpp>
#include <libe3/latrec.h>

extern "C" {
#include "jbpf_io.h"
#include "jbpf_io_channel.h"
#include "jbpf_common.h"
#include "jbpf_mem_mgmt.h"
}

#include "e3_config.h"
#include "jbpf_dispatcher.h"
#include "e3sm/sm_spectrum/e3sm_spectrum.h"
#include "e3sm/l1_kpm/e3sm_layer_1.h"
#include "e3sm/iq_pipeline.h"
#include "e3sm/slot_iq_pipeline.h"
#include "e3sm/prb_block_relay.h"
#include "e3sm/dapp_report_relay.h"
#include "e3sm/xapp_control_relay.h"

// ---- Global state ----

static std::atomic<bool> g_running{true};

// ---- Signal handler ----

static void signal_handler(int signo)
{
    if (signo == SIGINT || signo == SIGTERM) {
        std::printf("\n[E3Controller] Received signal %d, shutting down...\n", signo);
        g_running = false;
    }
}

// ---- Configuration ----
//
// The controller is configured by a single YAML file. 
// See include/e3_config.h for the schema and for why the geometry is treated as
// a bootstrap that gets validated against the RAN rather than as truth.

static void print_usage(const char* prog)
{
    std::printf("Usage: %s --config <file.yaml>\n"
                "\n"
                "  --config <file>   YAML configuration (required)\n"
                "  --help            this message\n"
                "\n"
                "See configs/e3_controller.yaml for a documented example.\n",
                prog);
}

/* Report which libe3 this binary was linked against, and shout if /usr/local has
 * moved on since.
 *
 * libe3 is linked STATICALLY (libe3::libe3 is STATIC IMPORTED -> liblibe3.a), so
 * `cmake --install libe3/build` has no effect on an already-built controller and
 * leaves no runtime trace. Editing SLEEP_DURATION, reinstalling, and forgetting
 * to relink yields a controller that still has the old value with nothing to
 * indicate it -- the only symptom is a queue-wait distribution that quietly
 * refuses to move. Comparing the .a's mtime against our own is enough to catch
 * it, and needs no build-time bookkeeping beyond the stamp header. */
static void report_libe3_provenance()
{
    std::cout << "[libe3] linked " << LIBE3_STAMP_VERSION
              << " static, SLEEP_DURATION=" << LIBE3_STAMP_SLEEP_US << "us"
              << ", build type '" << LIBE3_STAMP_BUILDTYPE << "'\n";
    if (std::strlen(LIBE3_STAMP_BUILDTYPE) == 0) {
        std::cout << "[libe3] WARNING: libe3 was built with an EMPTY CMAKE_BUILD_TYPE,"
                     " i.e. no -O flag.\n"
                     "        The E3AP encoder, connector and outbound queue are"
                     " unoptimised; latency\n"
                     "        numbers from this build are not comparable with a"
                     " Release one. Rebuild:\n"
                     "          cmake -S libe3 -B libe3/build -DCMAKE_BUILD_TYPE=Release"
                     " && cmake --build libe3/build -j\n"
                     "          cmake --install libe3/build && cmake --build build"
                     " --target e3_controller\n";
    }

    struct stat lib{}, self{};
    if (::stat(LIBE3_STAMP_LIB, &lib) != 0) { return; }   // not installed there; nothing to compare
    if (::stat("/proc/self/exe", &self) != 0) { return; }
    if (lib.st_mtime > self.st_mtime) {
        std::cout << "[libe3] WARNING: " << LIBE3_STAMP_LIB << " is NEWER than this"
                     " binary.\n"
                     "        libe3 was reinstalled after this controller was linked,"
                     " so you are running\n"
                     "        a STALE snapshot -- the reinstalled changes are NOT in"
                     " this process. Relink:\n"
                     "          cmake --build build --target e3_controller\n";
    }
}

int main(int argc, char** argv)
{
    report_libe3_provenance();

    // Single argument by design; see print_usage.
    std::string config_path;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config_path = argv[++i];
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "unexpected argument '%s'\n\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }
    if (config_path.empty()) {
        std::fprintf(stderr, "--config is required\n\n");
        print_usage(argv[0]);
        return 1;
    }

    e3config::ControllerConfig config;
    std::string cfg_err;
    if (!e3config::load_config(config_path, config, cfg_err)) {
        std::fprintf(stderr, "[E3Controller] configuration error: %s\n", cfg_err.c_str());
        return 1;
    }
    /* Where the stage-record rings go. This has to run before any thread opens
     * one: the directory is read at each ring open, and both libe3's agent
     * threads and our own pipeline worker open theirs as they start up. A no-op
     * in a build without the recorder, so it is unconditional. */
    if (!config.logging.latrec_dir.empty()) {
        latrec_set_output_dir(config.logging.latrec_dir.c_str());
    }
    /* The main loop records the PRB block stages, and also emits their ACKs:
     * open its ring under our name before libe3 opens one under its own. */
    if (config.prb_block.enabled) {
        latrec_tls_open_as(e3sm_pipeline::PrbBlockRelay::kRingRole);
    }

    e3config::print_config(config);

    /* The LCM socket is created by the gNB, so its absence usually means the gNB
     * is not up yet or the two disagree on the path. Say which, here, rather than
     * letting it surface later as a codeletset load failure whose message
     * ("is srsRAN running?") points at the wrong thing.
     *
     * Not fatal: the controller is the IPC PRIMARY and is supposed to start
     * first, so at this point the gNB legitimately may not exist yet. */
    {
        struct stat st;
        if (::stat(config.jbpf.lcm_socket_path.c_str(), &st) != 0) {
            std::fprintf(stderr,
                "[E3Controller] NOTE: LCM socket '%s' does not exist yet.\n"
                "  Codelet loading will fail until it appears. The gNB composes this path as\n"
                "  <jbpf_run_path>/<jbpf_namespace>/<jbpf_lcm_ipc_name> from its own YAML — with\n"
                "  the usual /dev/shm + jbpf + jbpf_lcm_ipc that is /dev/shm/jbpf/jbpf_lcm_ipc.\n"
                "  If the gNB is already running, jbpf.run_path here (%s) disagrees with it.\n",
                config.jbpf.lcm_socket_path.c_str(), config.jbpf.run_path.c_str());
        }
    }

    // E3 agent configuration — single encoding on a single channel.
    std::string ran_id = "ocudu-janus";

    libe3::E3Config agentConfig;
    agentConfig.ran_identifier = ran_id;
    agentConfig.link_layer = config.e3.link_layer;
    agentConfig.transport_layer = config.e3.transport;
    // One encoding, chosen via --encoding. dApps must speak the same encoding
    // and connect to setup/publisher/subscriber ports below.
    agentConfig.encoding        = config.e3.encoding;
    agentConfig.setup_port      = config.e3.setup_port;
    agentConfig.publisher_port  = config.e3.publisher_port;
    agentConfig.subscriber_port = config.e3.subscriber_port;
    agentConfig.log_level = config.logging.libe3_log_level;  // logging.libe3_log_level, default 2 (warn)
    // Pin libe3's I/O threads (the RAN outbound loop in particular — it does
    // the outer encode + zmq_send) to a dedicated core if requested. Without
    // this the publisher gets scheduled out under load and it can be
    // scheduled out for hundreds of µs.
    if (config.threads.publisher_core >= 0) {
        agentConfig.io_thread_affinity = config.threads.publisher_core;
    }

    auto encoding_name = [](libe3::EncodingFormat e) {
        return e == libe3::EncodingFormat::JSON ? "JSON" : "ASN.1 (APER)";
    };

    // Per-slot stage CSV for the legacy eCPRI SM (RF=1) only. Its own config
    // key now rather than a suffix derived from the slot-path SM's, because the
    // slot-path SM no longer writes one -- see logging.latrec_dir.
    const std::string& spectrum_stats_log_path = config.logging.spectrum_stats_log_path;

    std::cout << "=============================================\n";
    std::cout << "E3 Agent Configuration (single-encoding):\n"
              << "  RAN ID:      " << ran_id << "\n"
              << "  Encoding:    " << encoding_name(config.e3.encoding) << "\n"
              << "  Link layer:  " << libe3::link_layer_to_string(config.e3.link_layer) << "\n"
              << "  Transport:   " << libe3::transport_layer_to_string(config.e3.transport) << "\n"
              << "  Channel:     setup=" << config.e3.setup_port
              << " publisher=" << config.e3.publisher_port
              << " subscriber=" << config.e3.subscriber_port << "\n"
              << "  Spectrum stats: "
              << (spectrum_stats_log_path.empty() ? "(disabled)" : spectrum_stats_log_path)
              << "\n\n";

    libe3::E3Agent agent(std::move(agentConfig));

    std::printf("=============================================\n");
    std::printf("  E3Controller Codelet Configuration\n");
    std::printf("=============================================\n");
    std::printf("  IPC name:       %s\n", config.jbpf.ipc_name.c_str());
    std::printf("  Run path:       %s\n", config.jbpf.run_path.c_str());
    std::printf("  Memory size:    %zu bytes\n", config.jbpf.mem_size_bytes);
    std::printf("  Poll interval:  %d us%s\n", config.threads.poll_interval_us,
                config.threads.poll_core >= 0 ? " (ignored — busy poll on dedicated core)" : "");
    std::printf("  Poll core:      %s\n",
                config.threads.poll_core >= 0 ? std::to_string(config.threads.poll_core).c_str() : "(none — sleep-based)");
    std::printf("  Worker core:    %s\n",
                config.threads.worker_core >= 0 ? std::to_string(config.threads.worker_core).c_str() : "(none)");
    std::printf("  Publisher core: %s\n",
                config.threads.publisher_core >= 0 ? std::to_string(config.threads.publisher_core).c_str() : "(none)");
    std::printf("  Num PRBs:       %u\n", config.radio.nof_prbs);
    std::printf("  LCM socket:     %s\n", config.jbpf.lcm_socket_path.c_str());
    std::printf("  Codelet path:   %s\n",
                config.jbpf.codelet_base_path.empty() ? "(none — auto-loading disabled)" : config.jbpf.codelet_base_path.c_str());
    std::printf("=============================================\n\n");

    // Install signal handlers
    if (signal(SIGINT, signal_handler) == SIG_ERR ||
        signal(SIGTERM, signal_handler) == SIG_ERR) {
        std::perror("[E3Controller] Failed to install signal handlers");
        return 1;
    }

    // Initialize jbpf IO as IPC primary
    struct jbpf_io_config io_config = {};
    io_config.type = JBPF_IO_IPC_PRIMARY;

    std::strncpy(io_config.jbpf_path, config.jbpf.run_path.c_str(), JBPF_RUN_PATH_LEN - 1);
    io_config.jbpf_path[JBPF_RUN_PATH_LEN - 1] = '\0';

    std::strncpy(io_config.jbpf_namespace, JBPF_DEFAULT_NAMESPACE, JBPF_NAMESPACE_LEN - 1);
    io_config.jbpf_namespace[JBPF_NAMESPACE_LEN - 1] = '\0';

    std::strncpy(io_config.ipc_config.addr.jbpf_io_ipc_name,
                 config.jbpf.ipc_name.c_str(),
                 JBPF_IO_IPC_MAX_NAMELEN - 1);
    io_config.ipc_config.addr.jbpf_io_ipc_name[JBPF_IO_IPC_MAX_NAMELEN - 1] = '\0';

    io_config.ipc_config.mem_cfg.memory_size = config.jbpf.mem_size_bytes;

    std::printf("[E3Controller] Initializing jbpf IO (IPC primary)...\n");
    auto* io_ctx = jbpf_io_init(&io_config);
    if (!io_ctx) {
        std::fprintf(stderr, "[E3Controller] ERROR: Failed to initialize jbpf IO.\n"
                             "  Make sure no other IPC primary is running with the same name.\n");
        return 1;
    }
    std::printf("[E3Controller] jbpf IO initialized successfully.\n");

    // Register this thread for jbpf IO operations
    if (!jbpf_io_register_thread()) {
        std::fprintf(stderr, "[E3Controller] ERROR: Failed to register IO thread.\n");
        jbpf_io_stop();
        return 1;
    }
    
    // Initialize the E3 agent
    auto init_result = agent.init();
    if (init_result != libe3::ErrorCode::SUCCESS && 
        init_result != libe3::ErrorCode::ALREADY_INITIALIZED) {
        std::cerr << "Failed to initialize agent: " 
                  << libe3::error_code_to_string(init_result) << "\n";
        return 1;
    }

    // Create the central dispatcher — routes jbpf buffers to service models
    JbpfDispatcher dispatcher(io_ctx);

    // Two data-plane pipelines, both constructed eagerly but lazy-started
    // by their consumer SMs on first subscription:
    //
    //   - IqPipeline:              ecpri_iq_samples codelet, BFP-9
    //     decompress, per-section output. Consumed by E3SMSpectrum (RF=1),
    //     which FFT-pads + APER-encodes Spectrum-IQDataIndication. Lazy-
    //     started by libe3 on the first dApp subscription to RF=1.
    //
    //   - SlotIqPipeline (new):    uplink_slot_samples codelet, hooks
    //     ocudu's capture_uplink_slot, per-slot cbf16_t output. Consumed
    //     by E3SMLayer1 (RF=2). Lazy-started by libe3 on the first dApp
    //     subscription to RF=2.
    e3sm_pipeline::IqPipeline::Config pipeline_cfg;
    pipeline_cfg.lcm_socket_path    = config.jbpf.lcm_socket_path;
    pipeline_cfg.codelet_base_path  = config.jbpf.codelet_base_path;
    pipeline_cfg.expected_num_prbu  = config.radio.nof_prbs;
    pipeline_cfg.worker_core        = config.threads.worker_core;
    e3sm_pipeline::IqPipeline iq_pipeline(dispatcher, io_ctx, std::move(pipeline_cfg));

    e3sm_pipeline::SlotIqPipeline::Config slot_pipeline_cfg;
    slot_pipeline_cfg.lcm_socket_path   = config.jbpf.lcm_socket_path;
    slot_pipeline_cfg.codelet_base_path = config.jbpf.codelet_base_path;
    slot_pipeline_cfg.worker_core       = config.threads.worker_core;
    /* Gnb mode: the pipeline tells the codelet (and through it the gNB-side
     * helper) where /e3_ran_buffers is and what shape its rows are. The
     * controller owns the region, so it is the one that gets to say. */
    slot_pipeline_cfg.writer            = config.shm.writer;
    slot_pipeline_cfg.shm_name          = config.shm.name;
    slot_pipeline_cfg.radio             = config.radio;
    slot_pipeline_cfg.cbf16_scale       = config.shm.cbf16_scale;
    slot_pipeline_cfg.slot_mask         = config.slot_filter.slot_mask();
    slot_pipeline_cfg.ue_free_only      = config.slot_filter.ue_free_only;
    e3sm_pipeline::SlotIqPipeline slot_iq_pipeline(dispatcher, io_ctx,
                                                   std::move(slot_pipeline_cfg));

    /* prb_block.enabled: a dApp's PRB block (RF=1, control 1) goes into the
     * gNB's scheduler through the prb_block codelet, which E3SMSpectrum loads on
     * the first RF=1 subscription. The main loop sends the blocks. */
    std::unique_ptr<e3sm_pipeline::PrbBlockRelay> prb_block;
    if (config.prb_block.enabled) {
        e3sm_pipeline::PrbBlockRelay::Config prb_block_cfg;
        prb_block_cfg.lcm_socket_path   = config.jbpf.lcm_socket_path;
        prb_block_cfg.codelet_base_path = config.jbpf.codelet_base_path;
        prb_block_cfg.latrec_dir        = config.logging.latrec_dir;
        prb_block = std::make_unique<e3sm_pipeline::PrbBlockRelay>(io_ctx, dispatcher,
                                                                    std::move(prb_block_cfg));
    }

    /* xApp controls for a dApp (E2SM-DAPP) and their outcome, which needs the
     * PRB block: E3SMSpectrum loads its codelets together with prb_block. */
    std::unique_ptr<e3sm_pipeline::XAppControlRelay> xapp_control;
    if (prb_block) {
        e3sm_pipeline::XAppControlRelay::Config xapp_control_cfg;
        xapp_control_cfg.lcm_socket_path   = config.jbpf.lcm_socket_path;
        xapp_control_cfg.codelet_base_path = config.jbpf.codelet_base_path;
        xapp_control = std::make_unique<e3sm_pipeline::XAppControlRelay>(io_ctx, dispatcher, agent,
                                                                          std::move(xapp_control_cfg));
    }

    // Register both service models.
    //  - RF=1 Spectrum SM: PRB-blacklist control, into the gNB's scheduler
    //                       with prb_block.enabled; otherwise ecpri_iq IQ
    //                       telemetry (Spectrum-IQDataIndication, APER) via
    //                       IqPipeline.
    //  - RF=2 L1-KPM SM:   slot-level SHM-pointer IQ indications in the
    //                       configured encoding. Wired to the SlotIqPipeline.
    libe3::ErrorCode sm_result;
    /* The SM borrows the relay. Both pipelines and the relay outlive it: libe3
     * deletes the SMs in agent.stop(), before main's locals are destroyed. */
    auto spectrum_sm = std::make_unique<E3SMSpectrum>(iq_pipeline, agent, spectrum_stats_log_path, prb_block.get(),
                                                      config.radio.nof_prbs, xapp_control.get());
    sm_result = agent.register_sm(std::move(spectrum_sm));
    if (sm_result != libe3::ErrorCode::SUCCESS) {
        std::cerr << "Failed to register Spectrum SM (RF=1): "
                  << libe3::error_code_to_string(sm_result) << "\n";
        return 1;
    }
    /* Borrowed for the shutdown path's drop accounting. libe3 owns the SM and
     * deletes it in agent.stop() (SmRegistry::clear()), not when `agent` is
     * destroyed, so the shutdown path takes the summary before agent.stop(). */
    auto        layer1_sm  = std::make_unique<E3SMLayer1>(slot_iq_pipeline, agent, config);
    E3SMLayer1* layer1_ptr = layer1_sm.get();
    sm_result = agent.register_sm(std::move(layer1_sm));
    if (sm_result != libe3::ErrorCode::SUCCESS) {
        std::cerr << "Failed to register L1-KPM SM (RF=2): "
                  << libe3::error_code_to_string(sm_result) << "\n";
        return 1;
    }

    // dApp reports, passed on to the gNB's E2SM-DAPP bridge for an xApp (see
    // src/e3sm/dapp_report_relay.h). libe3 has one report handler for the whole
    // agent, which has to be set before agent.start().
    std::unique_ptr<e3sm_pipeline::DAppReportRelay> report_relay;
    if (config.dapp_reports.enabled) {
        e3sm_pipeline::DAppReportRelay::Config relay_cfg;
        relay_cfg.lcm_socket_path   = config.jbpf.lcm_socket_path;
        relay_cfg.codelet_base_path = config.jbpf.codelet_base_path;
        relay_cfg.queue_depth       = config.dapp_reports.queue_depth;
        report_relay = std::make_unique<e3sm_pipeline::DAppReportRelay>(io_ctx, dispatcher, std::move(relay_cfg));

        e3sm_pipeline::DAppReportRelay* relay = report_relay.get();
        agent.set_dapp_report_handler([relay](const libe3::DAppReport& report) { relay->on_report(report); });
    }

    // Both pipelines are deferred until first subscription. Each SM's start()
    // boots its pipeline (codelet load via LCM IPC + worker thread) on the
    // first dApp subscribe: E3SMSpectrum -> iq_pipeline (RF=1),
    // E3SMLayer1 -> slot_iq_pipeline (RF=2). Each SM's init() (called by
    // agent.register_sm above) already registered its consumer, so when the SM
    // is started later the callback is wired and no samples are missed.

    // Start the agent (libe3 spawns its setup/subscriber/publisher threads
    // and begins accepting dApp connections on both channels).
    libe3::ErrorCode start_result = agent.start();
    if (start_result != libe3::ErrorCode::SUCCESS) {
        std::cerr << "Failed to start agent: "
                  << libe3::error_code_to_string(start_result) << "\n";
        return 1;
    }
    
    std::cout << "Agent started successfully\n";
    std::cout << "State: " << libe3::agent_state_to_string(agent.state()) << "\n";

    // // Run APER self-test before accepting connections
    // if (!aper_self_test()) {
    //     std::fprintf(stderr, "[E3Controller] APER self-test FAILED — aborting.\n");
    //     agent.stop();
    //     jbpf_io_stop();
    //     return 1;
    // }

    std::cout << "Press Ctrl+C to stop...\n\n";

    // Pin polling thread to a dedicated core (if requested) AFTER agent.start():
    // libe3 spawns its IO threads inside start() and they inherit the parent's
    // affinity at the time of spawn, so pinning here keeps them on the unpinned
    // set and reserves our core for the jbpf shared-memory drain.
    bool busy_poll = (config.threads.poll_core >= 0);
    if (busy_poll) {
        cpu_set_t mask;
        CPU_ZERO(&mask);
        CPU_SET(config.threads.poll_core, &mask);
        if (pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask) != 0) {
            std::fprintf(stderr,
                "[E3Controller] WARNING: failed to pin polling thread to core %d (%s); "
                "falling back to sleep-based polling\n",
                config.threads.poll_core, std::strerror(errno));
            busy_poll = false;
        } else {
            std::printf("[E3Controller] Polling thread pinned to core %d (busy-poll)\n",
                        config.threads.poll_core);
        }
    }

    // Main polling loop — the dispatcher routes buffers to registered SMs
    while (g_running) {
        dispatcher.poll();
        if (prb_block) {
            prb_block->poll();
        }
        if (xapp_control) {
            xapp_control->poll();
        }
        if (report_relay) {
            report_relay->poll();
        }

        if (busy_poll) {
#if defined(__x86_64__) || defined(__i386__)
            _mm_pause();  // hyperthread-friendly hint
#endif
        } else if (config.threads.poll_interval_us > 0) {
            usleep(config.threads.poll_interval_us);
        }
    }

    // Cleanup. agent.stop() DELETES both SMs (libe3's SmRegistry::clear()
    // stops, destroys and erases them), so nothing may use layer1_ptr after
    // it. The slot pipeline therefore stops first: its stop() joins the
    // worker, the only thread that bumps the L1-KPM drop counters, so the
    // summary taken right after it is final while the SM still exists.
    std::printf("[E3Controller] Stopping slot IQ pipeline...\n");
    slot_iq_pipeline.stop();
    const std::string l1_drops = layer1_ptr->drops_summary();

    // Then the agent (no more dApp messages or reports), the legacy pipeline,
    // the report relay, and jbpf_io last: jbpf_io_stop tears down the IPC
    // channel the dispatcher reads from. Every stop() here is idempotent and
    // safe if it was never started, including a pipeline the agent's SM stop
    // already stopped.
    agent.stop();
    /* Unloads the prb_block codelet, which clears the block in the gNB. The
     * Spectrum SM has normally done it already, inside agent.stop(); this goes
     * through main's own relay, so it holds whatever libe3 did with the SM. */
    if (xapp_control) {
        xapp_control->stop();
    }
    if (prb_block) {
        prb_block->stop();
    }
    std::printf("[E3Controller] Stopping legacy IQ pipeline...\n");
    iq_pipeline.stop();
    if (report_relay) {
        report_relay->stop();
    }
    std::printf("[E3Controller] Shutting down jbpf IO...\n");
    jbpf_io_stop();

    /* Drop accounting, printed AFTER both pipelines have joined their workers so
     * the counters are final and no thread is still incrementing them (the
     * L1-KPM summary was taken after the slot pipeline joined, before
     * agent.stop() deleted the SM).
     *
     * Two independent sources, because a slot can be lost in two places and
     * conflating them would point at the wrong fix:
     *
     *   SlotIqPipeline  the SPSC queue between the jbpf dispatcher and the
     *                   worker was full -- the controller could not keep up.
     *   E3SMLayer1      the slot reached the SM but did not become an
     *                   indication, broken out by reason.
     *
     * Neither can see a slot the RAN never produced: under TDD only UL slots
     * fire the hook, so a missing slot index is not necessarily a loss. */
    std::printf("\n[E3Controller] --- drop accounting ---\n");
    const uint64_t queue_drops = slot_iq_pipeline.dropped_samples();
    std::printf("[SlotIqPipeline] slots dropped on a full SPSC queue: %lu\n",
                static_cast<unsigned long>(queue_drops));
    std::printf("%s\n", l1_drops.c_str());
    if (prb_block) {
        std::printf("%s\n", prb_block->summary().c_str());
    }
    if (xapp_control) {
        std::printf("%s\n", xapp_control->summary().c_str());
    }
    if (report_relay) {
        std::printf("%s\n", report_relay->summary().c_str());
    }

    std::printf("[E3Controller] Stopped.\n");

    return 0;
}
