/*
 * What became of the PRB block that answers an xApp control, for the outcome
 * the gNB sends the xApp in its RIC Control Acknowledge. On its own, without
 * jbpf, so that the unit test can check the rules.
 *
 * A dApp answers an xApp control with a PRB block that carries the control's
 * sequence id. PrbBlockRelay tells the tracker what happened to each block, and
 * the tracker says how each xApp control ended, as OAI's gNB does:
 *   on_air    the first slot that applied the block: installed, on air, SFN, slot;
 *   replaced  a newer block replaced it before it reached the air: installed only;
 *   refused   it could not be handed to the gNB: no outcome payload.
 * A block the dApp sends on its own (sequence id 0) ends in no outcome.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace e3sm_pipeline {

struct XAppOutcome {
    enum class Fate { on_air, replaced, refused };

    Fate     fate         = Fate::refused;
    uint32_t dapp_id      = 0;
    uint32_t sequence_id  = 0;
    uint64_t installed_ns = 0;  // CLOCK_REALTIME: when the Spectrum SM accepted the block
    uint64_t on_air_ns    = 0;  // CLOCK_REALTIME, on_air only
    uint16_t sfn          = 0;  // on_air only
    uint8_t  slot         = 0;  // on_air only
};

// Who sent a block. sequence_id 0: the dApp's own block, not an xApp control.
struct XAppTag {
    uint32_t dapp_id      = 0;
    uint32_t sequence_id  = 0;
    uint64_t installed_ns = 0;  // CLOCK_REALTIME
};

// The main loop only.
class XAppOutcomeTracker {
public:
    // Blocks handed to the gNB whose first slot has not been reported. An entry
    // whose report never comes (codelet unloaded) falls off the front; the gNB
    // acknowledges that control after its timeout.
    static constexpr std::size_t kMaxInFlight = 64;

    // A newer block replaced this one in the relay's queue.
    void superseded(const XAppTag& tag, std::vector<XAppOutcome>& out) const
    {
        emit(XAppOutcome::Fate::replaced, tag, out);
    }

    // The block could not be handed to the gNB.
    void refused(const XAppTag& tag, std::vector<XAppOutcome>& out) const
    {
        emit(XAppOutcome::Fate::refused, tag, out);
    }

    // Block `id` went to the gNB. The dApp's own blocks are kept too: the report
    // of one of them also ends the xApp blocks sent before it.
    void sent(uint32_t id, const XAppTag& tag)
    {
        if (in_flight_.size() >= kMaxInFlight) {
            in_flight_.pop_front();
        }
        in_flight_.push_back({id, tag});
    }

    // The first slot that applied block `id`, at on_air_ns (CLOCK_REALTIME). The
    // blocks sent before it were replaced: the codelet took them in the same
    // slot, or their own report came first and removed them already.
    void applied(uint32_t id, uint64_t on_air_ns, uint16_t sfn, uint8_t slot, std::vector<XAppOutcome>& out)
    {
        bool known = false;
        for (const Entry& e : in_flight_) {
            known = known || e.id == id;
        }
        if (!known) {
            return;
        }
        while (!in_flight_.empty()) {
            const Entry e = in_flight_.front();
            in_flight_.pop_front();
            if (e.id != id) {
                emit(XAppOutcome::Fate::replaced, e.tag, out);
                continue;
            }
            if (e.tag.sequence_id != 0) {
                XAppOutcome o = make(XAppOutcome::Fate::on_air, e.tag);
                o.on_air_ns   = on_air_ns;
                o.sfn         = sfn;
                o.slot        = slot;
                out.push_back(o);
            }
            return;
        }
    }

private:
    struct Entry {
        uint32_t id;
        XAppTag  tag;
    };

    static XAppOutcome make(XAppOutcome::Fate fate, const XAppTag& tag)
    {
        XAppOutcome o;
        o.fate         = fate;
        o.dapp_id      = tag.dapp_id;
        o.sequence_id  = tag.sequence_id;
        o.installed_ns = tag.installed_ns;
        return o;
    }

    static void emit(XAppOutcome::Fate fate, const XAppTag& tag, std::vector<XAppOutcome>& out)
    {
        if (tag.sequence_id != 0) {
            out.push_back(make(fate, tag));
        }
    }

    std::deque<Entry> in_flight_;
};

}  // namespace e3sm_pipeline
