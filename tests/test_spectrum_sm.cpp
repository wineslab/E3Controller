/*
 * Tests of the Spectrum SM codecs (src/e3sm/sm_spectrum/e3sm_spect_wrapper.*).
 *
 * Build with -DE3C_BUILD_TESTS=ON and run with ctest, or directly:
 *   out/bin/test_spectrum_sm
 *
 * The expected bytes come from outside this code, so a test cannot pass by
 * agreeing with itself:
 *   - IQ indication and RAN function data: encoded by the controller built from
 *     main, i.e. with the previous grammar. The two types did not change, and
 *     neither may their bytes.
 *   - dApp control envelope and xApp control outcome: derived by hand from
 *     X.691 (aligned PER), see the comment at each vector.
 *   - JSON control: the string the adaptive_cpu dApp builds
 *     (BuildPrbBlockControlJson in subcarrier_power_app.cpp).
 */

#include "e3sm/sm_spectrum/e3sm_spect_wrapper.h"
#include "e3sm/prb_block_msg.h"
#include "e3sm/xapp_control_outcome.h"

extern "C" {
#include "Spectrum-ApplyOutcomeData.h"
#include "Spectrum-ApplyOutcomePayload.h"
#include "Spectrum-PRBBlockApplyOutcome.h"
#include "Spectrum-DAppControlData.h"
#include "Spectrum-DAppControlPayload.h"
#include "Spectrum-SensingPolicyControl.h"
#include "Spectrum-SensingPuschSlotsControl.h"
#include "Spectrum-SensingReservationControl.h"
#include "aper_decoder.h"
#include "aper_encoder.h"
}

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace e3sm_spectrum;

static int g_failures = 0;

static void check(bool condition, const std::string& what)
{
    if (condition) {
        std::printf("  ok    %s\n", what.c_str());
    } else {
        std::printf("  FAIL  %s\n", what.c_str());
        g_failures++;
    }
}

static std::string hex(const std::vector<uint8_t>& bytes)
{
    std::string text;
    char        octet[4];
    for (uint8_t b : bytes) {
        std::snprintf(octet, sizeof(octet), "%02x ", b);
        text += octet;
    }
    return text;
}

static void check_bytes(const std::vector<uint8_t>& actual,
                        const std::vector<uint8_t>& expected,
                        const std::string&          what)
{
    check(actual == expected, what);
    if (actual != expected) {
        std::printf("        expected %s\n        actual   %s\n", hex(expected).c_str(), hex(actual).c_str());
    }
}

static std::vector<uint8_t> bytes_of(const std::string& text)
{
    return std::vector<uint8_t>(text.begin(), text.end());
}

// ---------------------------------------------------------------------------
// Unchanged types: the bytes of the previous grammar
// ---------------------------------------------------------------------------

static void test_iq_indication_bytes_unchanged()
{
    std::printf("IQ indication (legacy eCPRI path)\n");

    SpectrumIQIndication indication;
    indication.iq_data      = {1, 2, 3, 4};
    indication.sample_count = 2;
    indication.timestamp    = 7;

    std::vector<uint8_t> encoded;
    check(encode_spectrum_iq_indication(indication, encoded), "encodes");
    check_bytes(encoded, {0x80, 0x00, 0x03, 0x01, 0x02, 0x03, 0x04, 0x00, 0x02, 0x00, 0x07},
                "same bytes as with the previous grammar");
}

static void test_ran_function_data()
{
    std::printf("RAN function data\n");

    // Encoded by the controller built from main.
    const std::vector<uint8_t> expected_aper = {
        0x50, 0x73, 0x70, 0x65, 0x63, 0x74, 0x72, 0x75, 0x6d, 0x5f, 0x73, 0x6d, 0x00, 0x01, 0x82, 0x53,
        0x70, 0x65, 0x63, 0x74, 0x72, 0x75, 0x6d, 0x20, 0x73, 0x65, 0x72, 0x76, 0x69, 0x63, 0x65, 0x20,
        0x6d, 0x6f, 0x64, 0x65, 0x6c, 0x20, 0x66, 0x6f, 0x72, 0x20, 0x49, 0x51, 0x20, 0x69, 0x6e, 0x64,
        0x69, 0x63, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x20, 0x61, 0x6e, 0x64, 0x20, 0x50, 0x52, 0x42, 0x20,
        0x62, 0x6c, 0x61, 0x63, 0x6b, 0x6c, 0x69, 0x73, 0x74, 0x20, 0x63, 0x6f, 0x6e, 0x74, 0x72, 0x6f,
        0x6c};
    std::vector<uint8_t> aper;
    check(encode_spectrum_ran_function_data(aper), "APER encodes");
    check_bytes(aper, expected_aper, "APER: same bytes as with the previous grammar");

    std::vector<uint8_t> json;
    check(encode_spectrum_ran_function_data_json(json), "JSON encodes");
    check_bytes(json,
                bytes_of("{\"name\":\"spectrum_sm\",\"version\":1,\"description\":"
                         "\"Spectrum service model for IQ indication and PRB blacklist control\"}"),
                "JSON: the grammar's fields, in its order");
}

// ---------------------------------------------------------------------------
// dApp control, APER
// ---------------------------------------------------------------------------

static void test_control_aper_vectors()
{
    std::printf("dApp control, APER vectors derived from X.691\n");

    // {controlPayload prbBlacklistControl {blacklistedPRBs {5, 6}}}
    //   CHOICE with an extension marker: 1 bit, 0 = root alternative. The root has
    //     one alternative, so its index takes 0 bits.
    //   SEQUENCE preamble: 2 bits, both optional fields absent.
    //   Then 5 bits of padding to the octet:                        00
    //   SIZE (0..273) count 2: range 274 > 256, two aligned octets:  00 02
    //   INTEGER (0..272) each: range 273 > 256, two aligned octets:  00 05  00 06
    const std::vector<uint8_t> two_prbs = {0x00, 0x00, 0x02, 0x00, 0x05, 0x00, 0x06};

    // {controlPayload prbBlacklistControl {blacklistedPRBs {}, samplingThreshold 10,
    //  validityPeriod 60}}
    //   bits 0 (root), 1 1 (both optionals present), 5 bits of padding:  60
    //   count 0, two aligned octets:                                     00 00
    //   INTEGER (0..100) = 10: range 101, a 7-bit field, 0001010,
    //     then 1 bit of padding before the next aligned field:           14
    //   INTEGER (1..3600) = 60, as 60 - 1 = 59: two aligned octets:      00 3b
    const std::vector<uint8_t> clear_with_options = {0x60, 0x00, 0x00, 0x14, 0x00, 0x3b};

    SpectrumPRBBlacklistControl control;
    control.blacklisted_prbs = {5, 6};
    std::vector<uint8_t> encoded;
    check(encode_spectrum_dapp_control_aper(control, encoded), "encodes {5, 6}");
    check_bytes(encoded, two_prbs, "{5, 6} matches the hand-derived bytes");

    SpectrumPRBBlacklistControl clear;
    clear.sampling_threshold = 10;
    clear.validity_period    = 60;
    encoded.clear();
    check(encode_spectrum_dapp_control_aper(clear, encoded), "encodes the clear with options");
    check_bytes(encoded, clear_with_options, "clear with options matches the hand-derived bytes");

    SpectrumPRBBlacklistControl decoded;
    std::string                 why;
    check(decode_spectrum_dapp_control_aper(two_prbs, decoded, why) == DecodeResult::ok, "decodes {5, 6}");
    check(decoded.blacklisted_prbs == std::vector<int>{5, 6}, "  PRBs 5, 6");
    check(!decoded.sampling_threshold.has_value() && !decoded.validity_period.has_value(),
          "  no optional fields");

    check(decode_spectrum_dapp_control_aper(clear_with_options, decoded, why) == DecodeResult::ok,
          "decodes the clear with options");
    check(decoded.blacklisted_prbs.empty(), "  empty PRB list");
    check(decoded.sampling_threshold == 10 && decoded.validity_period == 60, "  samplingThreshold 10, validityPeriod 60");
}

static void test_control_aper_rejections()
{
    std::printf("dApp control, APER rejections\n");

    SpectrumPRBBlacklistControl decoded;
    std::string                 why;

    // Not a DAppControlData: an empty buffer.
    check(decode_spectrum_dapp_control_aper({}, decoded, why) == DecodeResult::malformed, "empty input is malformed");

    // A valid envelope holding the other alternative, a sensing policy. Building
    // and encoding it goes through the BOOLEAN runtime (its "deactivate" field).
    // A CHOICE and its alternative are each a pointer of their own; the runtime
    // frees them with the envelope's contents.
    Spectrum_DAppControlData_t envelope;
    std::memset(&envelope, 0, sizeof(envelope));
    envelope.controlPayload = (Spectrum_DAppControlPayload_t*)calloc(1, sizeof(Spectrum_DAppControlPayload_t));
    envelope.controlPayload->present = Spectrum_DAppControlPayload_PR_sensingPolicyControl;
    Spectrum_SensingPolicyControl_t* policy = (Spectrum_SensingPolicyControl_t*)calloc(1, sizeof(Spectrum_SensingPolicyControl_t));
    envelope.controlPayload->choice.sensingPolicyControl = policy;
    for (int slot = 0; slot < 20; slot++) {
        long* mask = (long*)calloc(1, sizeof(long));
        *mask      = 0x3C00;
        ASN_SEQUENCE_ADD(&policy->maskPerSlot.list, mask);
    }
    policy->deactivate = 1;  // BOOLEAN DEFAULT FALSE: a plain value, not a pointer

    uint8_t        buffer[512];
    asn_enc_rval_t ret = aper_encode_to_buffer(&asn_DEF_Spectrum_DAppControlData, NULL, &envelope, buffer, sizeof(buffer));
    ASN_STRUCT_FREE_CONTENTS_ONLY(asn_DEF_Spectrum_DAppControlData, &envelope);
    check(ret.encoded > 0, "a sensing policy envelope encodes (BOOLEAN runtime linked)");

    const std::vector<uint8_t> sensing_policy(buffer, buffer + (ret.encoded + 7) / 8);
    check(decode_spectrum_dapp_control_aper(sensing_policy, decoded, why) == DecodeResult::unsupported,
          "a sensing policy is unsupported, not malformed");

    // The two alternatives the grammar added after it: a sensing slot
    // reservation (control 3) and the capture PUSCH slots (control 4).
    std::memset(&envelope, 0, sizeof(envelope));
    envelope.controlPayload = (Spectrum_DAppControlPayload_t*)calloc(1, sizeof(Spectrum_DAppControlPayload_t));
    envelope.controlPayload->present = Spectrum_DAppControlPayload_PR_sensingReservationControl;
    auto* reservation_control = (Spectrum_SensingReservationControl_t*)calloc(1, sizeof(Spectrum_SensingReservationControl_t));
    envelope.controlPayload->choice.sensingReservationControl = reservation_control;
    long* reserved = (long*)calloc(1, sizeof(long));
    *reserved      = 19;
    ASN_SEQUENCE_ADD(&reservation_control->reservedSlots.list, reserved);
    ret = aper_encode_to_buffer(&asn_DEF_Spectrum_DAppControlData, NULL, &envelope, buffer, sizeof(buffer));
    ASN_STRUCT_FREE_CONTENTS_ONLY(asn_DEF_Spectrum_DAppControlData, &envelope);
    check(ret.encoded > 0, "a sensing reservation envelope encodes");
    const std::vector<uint8_t> reservation(buffer, buffer + (ret.encoded + 7) / 8);
    check(decode_spectrum_dapp_control_aper(reservation, decoded, why) == DecodeResult::unsupported,
          "a sensing reservation is unsupported, not malformed");

    std::memset(&envelope, 0, sizeof(envelope));
    envelope.controlPayload = (Spectrum_DAppControlPayload_t*)calloc(1, sizeof(Spectrum_DAppControlPayload_t));
    envelope.controlPayload->present = Spectrum_DAppControlPayload_PR_sensingPuschSlotsControl;
    auto* pusch_control = (Spectrum_SensingPuschSlotsControl_t*)calloc(1, sizeof(Spectrum_SensingPuschSlotsControl_t));
    envelope.controlPayload->choice.sensingPuschSlotsControl = pusch_control;
    long* pusch_slot = (long*)calloc(1, sizeof(long));
    *pusch_slot      = 8;
    ASN_SEQUENCE_ADD(&pusch_control->puschSlots.list, pusch_slot);
    ret = aper_encode_to_buffer(&asn_DEF_Spectrum_DAppControlData, NULL, &envelope, buffer, sizeof(buffer));
    ASN_STRUCT_FREE_CONTENTS_ONLY(asn_DEF_Spectrum_DAppControlData, &envelope);
    check(ret.encoded > 0, "a capture PUSCH slots envelope encodes");
    const std::vector<uint8_t> pusch_slots(buffer, buffer + (ret.encoded + 7) / 8);
    check(decode_spectrum_dapp_control_aper(pusch_slots, decoded, why) == DecodeResult::unsupported,
          "capture PUSCH slots are unsupported, not malformed");
}

// ---------------------------------------------------------------------------
// dApp control, JSON
// ---------------------------------------------------------------------------

static DecodeResult decode_json(const std::string& text, SpectrumPRBBlacklistControl& out)
{
    std::string why;
    return decode_spectrum_dapp_control_json(bytes_of(text), out, why);
}

static void test_control_json()
{
    std::printf("dApp control, JSON\n");

    SpectrumPRBBlacklistControl decoded;

    // Exactly what the adaptive_cpu dApp sends.
    const std::string from_dapp =
        "{\"controlType\":\"prbBlacklist\",\"controlPayload\":{\"prbBlacklistControl\":{\"blacklistedPRBs\":[5,6]}}}";
    check(decode_json(from_dapp, decoded) == DecodeResult::ok, "the dApp's control decodes");
    check(decoded.blacklisted_prbs == std::vector<int>{5, 6}, "  PRBs 5, 6");
    // The dApp sends this JSON on an ASN.1 link too.
    check(dapp_control_is_json(false, bytes_of(from_dapp)), "  taken as JSON on an ASN.1 link");
    check(!dapp_control_is_json(false, {0x00, 0x00, 0x02, 0x00, 0x05, 0x00, 0x06}) &&
              !dapp_control_is_json(false, {0x60, 0x00, 0x00, 0x14, 0x00, 0x3b}),
          "  APER controls stay APER on an ASN.1 link");
    check(dapp_control_is_json(true, {0x00, 0x00, 0x00}), "  everything is JSON on a JSON link");

    check(decode_json("{\"controlPayload\":{\"prbBlacklistControl\":{\"blacklistedPRBs\":[272]}}}", decoded) ==
              DecodeResult::ok,
          "controlType may be absent");
    check(decoded.blacklisted_prbs == std::vector<int>{272}, "  PRB 272");

    check(decode_json("{\"controlType\":\"prbBlacklist\",\"controlPayload\":{\"prbBlacklistControl\":"
                      "{\"blacklistedPRBs\":[],\"samplingThreshold\":10,\"validityPeriod\":60}}}",
                      decoded) == DecodeResult::ok,
          "an empty list with both options decodes");
    check(decoded.blacklisted_prbs.empty() && decoded.sampling_threshold == 10 && decoded.validity_period == 60,
          "  empty list, 10, 60");

    check(decode_json("{\"controlType\":\"sensingPolicy\",\"controlPayload\":{\"sensingPolicyControl\":"
                      "{\"maskPerSlot\":[0]}}}",
                      decoded) == DecodeResult::unsupported,
          "a sensing policy is unsupported");
    check(decode_json("{\"controlPayload\":{\"sensingPolicyControl\":{\"maskPerSlot\":[0]}}}", decoded) ==
              DecodeResult::unsupported,
          "a sensing policy without controlType is unsupported");

    check(decode_json("not json", decoded) == DecodeResult::malformed, "not JSON is malformed");
    check(decode_json("{\"controlType\":\"prbBlacklist\"}", decoded) == DecodeResult::malformed,
          "no controlPayload is malformed");
    check(decode_json("{\"controlType\":\"other\",\"controlPayload\":{\"prbBlacklistControl\":"
                      "{\"blacklistedPRBs\":[1]}}}",
                      decoded) == DecodeResult::malformed,
          "an unknown controlType is malformed");
    check(decode_json("{\"controlPayload\":{\"prbBlacklistControl\":{}}}", decoded) == DecodeResult::malformed,
          "no blacklistedPRBs is malformed, not a clear");
    check(decode_json("{\"controlPayload\":{\"prbBlacklistControl\":{\"blacklistedPRBs\":[273]}}}", decoded) ==
              DecodeResult::malformed,
          "PRB 273 is malformed");
    check(decode_json("{\"controlPayload\":{\"prbBlacklistControl\":{\"blacklistedPRBs\":[1.5]}}}", decoded) ==
              DecodeResult::malformed,
          "a non-integer PRB is malformed");
    check(decode_json("{\"controlPayload\":{\"prbBlacklistControl\":{\"blacklistedPRBs\":[1],"
                      "\"samplingThreshold\":101}}}",
                      decoded) == DecodeResult::malformed,
          "samplingThreshold 101 is malformed");
}

// ---------------------------------------------------------------------------
// The outcome of an xApp control: Spectrum-ApplyOutcomeData, and when each one
// is due
// ---------------------------------------------------------------------------

static void test_apply_outcome_aper()
{
    std::vector<uint8_t> out;

    // On air, every field:
    //   80        timestamp present (the only OPTIONAL), padding to the octet
    //   02 03 e8  timestamp 1000: unconstrained, length 2 then two's complement
    //   3c        CHOICE extension bit 0, no index bits (one root alternative),
    //             SEQUENCE extension bit 0, presence 1111, padding to the octet
    //   01 05     installedTimestamp 5
    //   02 01 2c  onAirTimestamp 300
    //   02 01     sfn 513: range 1024, two octets, aligned
    //   07        slot 7: range 160, an 8-bit field
    SpectrumPRBBlockApplyOutcome on_air;
    on_air.installed_ns = 5;
    on_air.on_air_ns    = 300;
    on_air.sfn          = 513;
    on_air.slot         = 7;
    check(encode_spectrum_apply_outcome_aper(1000, on_air, out), "on-air outcome encodes");
    check_bytes(out, {0x80, 0x02, 0x03, 0xe8, 0x3c, 0x01, 0x05, 0x02, 0x01, 0x2c, 0x02, 0x01, 0x07},
                "on-air outcome, bytes");

    // Replaced before the air: installedTimestamp only.
    //   20        extension bits 0 0, presence 1000, padding
    SpectrumPRBBlockApplyOutcome replaced;
    replaced.installed_ns = 5;
    check(encode_spectrum_apply_outcome_aper(1000, replaced, out), "replaced outcome encodes");
    check_bytes(out, {0x80, 0x02, 0x03, 0xe8, 0x20, 0x01, 0x05}, "replaced outcome, bytes");

    // Real times (2027 in ns) take eight octets each: they must come back whole.
    const uint64_t               t0 = 1798761600000000000ULL;
    SpectrumPRBBlockApplyOutcome real;
    real.installed_ns = t0;
    real.on_air_ns    = t0 + 431000;
    real.sfn          = 1023;
    real.slot         = 159;
    check(encode_spectrum_apply_outcome_aper(t0 + 500000, real, out), "outcome with real times encodes");

    Spectrum_ApplyOutcomeData_t* data = nullptr;
    const asn_dec_rval_t ret =
        aper_decode(NULL, &asn_DEF_Spectrum_ApplyOutcomeData, (void**)&data, out.data(), out.size(), 0, 0);
    bool same = ret.code == RC_OK && data != nullptr && data->timestamp != nullptr &&
                *data->timestamp == static_cast<long>(t0 + 500000) && data->applyOutcomePayload != nullptr &&
                data->applyOutcomePayload->present == Spectrum_ApplyOutcomePayload_PR_prbBlockApplyOutcome;
    if (same) {
        const Spectrum_PRBBlockApplyOutcome_t* prb = data->applyOutcomePayload->choice.prbBlockApplyOutcome;
        same = prb != nullptr && prb->installedTimestamp != nullptr &&
               *prb->installedTimestamp == static_cast<long>(t0) && prb->onAirTimestamp != nullptr &&
               *prb->onAirTimestamp == static_cast<long>(t0 + 431000) && prb->sfn != nullptr && *prb->sfn == 1023 &&
               prb->slot != nullptr && *prb->slot == 159;
    }
    check(same, "outcome with real times decodes back");
    if (data != nullptr) {
        ASN_STRUCT_FREE(asn_DEF_Spectrum_ApplyOutcomeData, data);
    }
}

static void test_xapp_outcome_rules()
{
    using e3sm_pipeline::XAppOutcome;
    using e3sm_pipeline::XAppOutcomeTracker;
    using e3sm_pipeline::XAppTag;
    using Fate = XAppOutcome::Fate;

    const XAppTag            xapp{7, 42, 1000};  // dApp 7 answers sequence 42, installed at 1000
    const XAppTag            own{7, 0, 0};       // a block the dApp sent on its own
    XAppOutcomeTracker       tracker;
    std::vector<XAppOutcome> out;

    tracker.sent(1, xapp);
    tracker.applied(1, 5000, 513, 7, out);
    check(out.size() == 1 && out[0].fate == Fate::on_air && out[0].dapp_id == 7 && out[0].sequence_id == 42 &&
              out[0].installed_ns == 1000 && out[0].on_air_ns == 5000 && out[0].sfn == 513 && out[0].slot == 7,
          "the block on air ends its control on air, with its slot");

    // Taken in the same slot as a newer block: replaced; the dApp's own block
    // ends in nothing.
    out.clear();
    tracker.sent(2, xapp);
    tracker.sent(3, own);
    tracker.applied(3, 6000, 1, 2, out);
    check(out.size() == 1 && out[0].fate == Fate::replaced && out[0].sequence_id == 42 && out[0].on_air_ns == 0,
          "a block coalesced with a newer one is replaced");

    out.clear();
    tracker.superseded(xapp, out);
    tracker.refused(xapp, out);
    tracker.superseded(own, out);
    tracker.refused(own, out);
    check(out.size() == 2 && out[0].fate == Fate::replaced && out[1].fate == Fate::refused &&
              out[1].installed_ns == 1000,
          "superseded in the queue is replaced, not handed over is refused; the dApp's own blocks give nothing");

    out.clear();
    tracker.sent(4, xapp);
    tracker.applied(99, 7000, 0, 0, out);
    check(out.empty(), "the report of a block never sent changes nothing");
    tracker.applied(4, 7000, 0, 0, out);
    check(out.size() == 1 && out[0].fate == Fate::on_air, "and the block sent is still waiting for its own");

    // A report that never comes: the entry falls off the front.
    out.clear();
    tracker.sent(5, xapp);
    for (uint32_t id = 100; id < 100 + XAppOutcomeTracker::kMaxInFlight; id++) {
        tracker.sent(id, own);
    }
    tracker.applied(5, 8000, 0, 0, out);
    check(out.empty(), "at most kMaxInFlight blocks wait for their report");
}

// ---------------------------------------------------------------------------
// The block the controller sends the gNB's prb_block codelet
// ---------------------------------------------------------------------------

static bool mask_bit(const struct e3_prb_block_msg& msg, unsigned prb)
{
    return (msg.mask[prb / 64] >> (prb % 64)) & 1ULL;
}

static void test_prb_block_msg()
{
    std::printf("PRB block message to the gNB\n");

    const struct e3_prb_block_msg msg = e3sm_pipeline::make_prb_block_msg(42, {0, 63, 64, 100, 100, 272}, 1234);
    check(msg.id == 42 && msg.version == E3_PRB_BLOCK_VERSION && msg.ctrl_rx_ns == 1234, "id, version, receive time");
    check(msg.n_prbs == 5, "5 PRBs: the repeated 100 counts once");
    check(mask_bit(msg, 0) && mask_bit(msg, 63) && mask_bit(msg, 64) && mask_bit(msg, 100) && mask_bit(msg, 272),
          "  bits 0, 63, 64, 100, 272 set (words 0, 0, 1, 1, 4)");
    unsigned set = 0;
    for (unsigned prb = 0; prb < E3_PRB_BLOCK_MAX_PRBS; prb++) {
        set += mask_bit(msg, prb) ? 1 : 0;
    }
    check(set == 5, "  and no other bit");
    check(msg.mask[0] == ((1ULL << 0) | (1ULL << 63)) && msg.mask[1] == ((1ULL << 0) | (1ULL << 36)) &&
              msg.mask[4] == (1ULL << 16),
          "  bit p is word p / 64, bit p % 64");

    const struct e3_prb_block_msg clear = e3sm_pipeline::make_prb_block_msg(43, {}, 0);
    check(clear.n_prbs == 0, "an empty list is a clear");
    check(clear.mask[0] == 0 && clear.mask[4] == 0, "  with no bit set");

    const struct e3_prb_block_msg outside = e3sm_pipeline::make_prb_block_msg(44, {-1, 275, 1000, 7}, 0);
    check(outside.n_prbs == 1 && mask_bit(outside, 7), "PRBs outside the mask are dropped");

    check(sizeof(struct e3_prb_block_msg) == 56 && sizeof(struct e3_prb_block_slot) == 56 &&
              sizeof(struct e3_prb_block_applied) == 32,
          "message sizes 56 / 56 / 32 B, the same in the codelet and the gNB");
}

int main()
{
    test_iq_indication_bytes_unchanged();
    test_ran_function_data();
    test_control_aper_vectors();
    test_control_aper_rejections();
    test_control_json();
    test_apply_outcome_aper();
    test_xapp_outcome_rules();
    test_prb_block_msg();

    if (g_failures > 0) {
        std::printf("%d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
