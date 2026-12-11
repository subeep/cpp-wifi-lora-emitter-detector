#pragma once
#include <cstdint>
#include <string>
#include <optional>
#include <vector>
#include <complex>
#include "lora_phy_std.hpp"

namespace rfmon {
// One SF/BW hypothesis: preamble evidence or a decoder result.
// CRC and payload completeness are independent of header validity.
struct LoraPacketRow {
    std::string time;      // HH:MM:SS
    std::string status;    // explicit decode outcome, never a protocol identity
    std::string decoder = "Preamble detector";
    std::string detail;
    bool header_valid = false;
    bool payload_complete = false;
    enum class Crc { NotChecked, Absent, Failed, Valid };
    Crc crc = Crc::NotChecked;
    std::string payload_hex;
    std::optional<std::string> lorawan_candidate, lorawan_detail;
    std::optional<std::string> lorawan_device_kind, lorawan_device_id;  // DevEUI / DevAddr the frame names
    bool lorawan_uplink = false;
    std::optional<double> power_dbfs;
    double freq_mhz = 0;
    int sf = 0;
    double bandwidth_khz = 0;  // which of LORA_LISTEN_BW_LIST_HZ this was found at -
                            // a real hypothesis that matched, not a measurement
    std::optional<int> cr;
    std::optional<int> payload_len;
    std::optional<bool> crc_valid;
    // Payload LDRO is inferred, not transmitted in the explicit PHY header.
    std::optional<bool> ldro;
    bool ldro_ambiguous = false;
    std::optional<int> sync_word; // observation only, never a network/device ID
    std::optional<bool> sync_check_skipped; // legacy laboratory codec only
    std::optional<bool> inverted_iq;
    std::optional<double> preamble_peak_ratio, sfd_peak_ratio;
    std::optional<double> cfo_hz, drift_hz_per_symbol, capture_offset_s;
    std::optional<int> fec_disagreements;
    std::optional<size_t> decoder_sample_start, decoder_sample_end;
    std::optional<size_t> decoder_data_start; // SFD-derived data anchor, at BW sample rate
    // Capture-local hypothesis grouping. This does not identify a transmitter.
    std::string reception_id;
    size_t reception_hypotheses = 0;
    bool reception_grouping_limited = false;
    size_t start_uncertainty_samples = 0; // coarse preamble search; not exact packet arrival
    bool analysis_limited = false; // hypothesis output may have reached receiver cap
    int cfo_bins = 0;
    std::optional<std::string> payload_repr;

    // RF fingerprint (see fingerprint.hpp) - the "stable core" Tier-1
    // parameters plus the SNR they were gated on. Unset when extraction
    // was gated out (e.g. below the SNR floor) or not attempted for
    // this row (only the "detected" path currently extracts one - see
    // run_lora_listen_step()).
    std::optional<double> fp_cfo_ppm;
    std::optional<double> fp_irr_db;
    std::optional<double> fp_iq_eps;
    std::optional<double> fp_iq_phi_deg;
    std::optional<double> fp_dc_dbc;
    std::optional<double> fp_dc_ang_deg;
    std::optional<double> fp_snr_db;
    std::optional<std::string> fp_gate_reason;  // set only when gated out
    // Persistent master cluster (lora_master) whose accepted fingerprint was
    // taken from this same burst. Heuristic RF match, not authentication.
    std::optional<int> rf_cluster_id;
    // Set when this row is most likely the receiver's IQ-imbalance image of a
    // stronger packet decoded at the same time (tag_lora_iq_images()): the
    // channel (MHz) of that packet. The row is a receiver artefact, not a
    // separate transmission.
    std::optional<double> iq_image_of_mhz;

    // Fit-quality covariates - shown regardless of gate outcome, once
    // actually computed (unset only if gating happened before the fit
    // ever ran, e.g. the SNR floor). A high SNR alone doesn't mean the
    // (SF, BW) hypothesis was correct - these reveal whether the fit
    // actually explains the signal, which is exactly what the
    // LORA_EVM_CEILING_PCT/LORA_SYNC_CORR_FLOOR gate uses them for.
    std::optional<double> fp_evm_pct;
    std::optional<double> fp_sync_corr;
    int64_t host_time_ns = 0;
    bool capture_time_only = false;
    uint64_t capture_seq = 0;
    size_t capture_row = 0;
};

// One LoRaWAN end device named by frames whose LoRa CRC was valid (DevAddr
// of a data frame, DevEUI of a join request). Structural: the MIC is not
// verified, so this is an address the air carried, not an authenticated one.
struct LoraDeviceRow {
    std::string kind, id;  // "DevAddr" / "DevEUI"; hex, most significant byte first
    uint64_t frames = 0, uplinks = 0, downlinks = 0;  // one per reception
    int64_t first_seen_ts = 0, last_seen_ts = 0;      // Unix seconds
    double last_freq_hz = 0, last_bw_hz = 0;
    int64_t last_uplink_host_ns = 0;
    double last_uplink_freq_hz = 0;
    std::optional<double> last_uplink_power_dbfs;
    int last_sf = 0;
    std::string last_type;
    std::optional<uint16_t> last_fcnt16;  // data frames only, lower 16 bits
    std::vector<int> rf_clusters;         // master clusters heard naming this address (bounded)
};

struct LoraReceptionGroup {
    std::vector<size_t> hypotheses; // indices into the unchanged source rows
    size_t representative = 0;
    bool located = false;
};
struct LoraReceptionGrouping {
    std::vector<LoraReceptionGroup> groups;
    size_t unlocated = 0;
    bool comparison_limited = false;
};
// One call = one capture/context. Coordinates are compared at the actual input
// rate; incompatible PHYs, payloads and integrity states never collapse.
LoraReceptionGrouping group_lora_receptions(const std::vector<LoraPacketRow>& rows, double sample_rate_hz);
void annotate_lora_receptions(std::vector<LoraPacketRow>& rows, double sample_rate_hz,
                              const std::string& capture_scope);

const char* lora_crc_label(LoraPacketRow::Crc crc);
// Bounded GUI log retention. CRC-valid rows and other rows (failed, partial,
// detection-only) have separate budgets, so a burst of undecodable
// hypotheses can never push a decoded packet out. Time order is kept.
void trim_lora_packet_log(std::vector<LoraPacketRow>& log, size_t decoded_max, size_t other_max);

// analyze_lora_packets() on `decimated` (= `raw` decimated by `factor` at
// sub-chip phase 0, lora_decimator.hpp), then every explicit-PHY row whose
// header decoded but whose payload CRC failed is re-decoded over its own span
// at the other factor-1 sub-chip sampling phases of `raw`; the first CRC-valid
// result of the same polarity and data start replaces it (timing mapped back
// to the phase-0 grid, detail says so). The decoder aligns timing to whole
// samples at one sample per chip, so the residual sub-chip offset depends on
// where the raw samples fall; on the recorded SX1262 fixtures one phase alone
// decodes 44 of 60 phase/CFO cases CRC-valid, any of four phases 60 of 60.
// A CRC check gates every replacement. Laboratory mode and factor <= 1 return
// the phase-0 rows unchanged.
std::vector<LoraPacketRow> analyze_lora_packets_phased(const std::vector<std::complex<float>>& raw,
                                                       const std::vector<std::complex<float>>& decimated, int factor,
                                                       int sf, double bandwidth, bool laboratory_mode);

// Rows of one channel and bandwidth hypothesis from a single wideband capture.
struct LoraRowGroup {
    double channel_hz = 0, bw_hz = 0;
    std::vector<LoraPacketRow>* rows = nullptr;
};
// Receiver IQ imbalance mirrors every signal about the tuned centre: a packet
// at f also appears, much weaker, at 2*center - f with the opposite IQ
// polarity. Tags (iq_image_of_mhz, detail) each decoded row whose mirror
// frequency holds a packet of the same SF/BW and opposite polarity, starting
// within 4 symbols, that is either CRC-valid (or stronger) while this row is
// not CRC-valid, or CRC-valid with the same bytes and a stronger preamble
// while this row is CRC-valid too (an image can decode cleanly). Returns the
// number of rows tagged.
size_t tag_lora_iq_images(const std::vector<LoraRowGroup>& groups, double center_hz,
                          double freq_tolerance_hz = 10e3);
void set_lora_integrity(LoraPacketRow& row, bool complete, bool crc_on, bool crc_valid);
// Production defaults to the receive-only explicit PHY. Legacy codecs are
// available only through the explicit laboratory flag; never an auto fallback.
std::vector<LoraPacketRow> analyze_lora_packets(const std::vector<std::complex<float>>& iq,
                                                int sf, double bandwidth, bool laboratory_mode = false);
// Convenience wrapper for 125 kHz input, returning only the first observation.
std::optional<LoraPacketRow> analyze_lora_hypothesis(const std::vector<std::complex<float>>& iq, int sf,
                                                       bool laboratory_mode = false);
std::vector<LoraPacketRow> analyze_lora_capture(const std::vector<std::complex<float>>& iq, double rate,
                                                 double frequency, bool laboratory_mode = false);
} // namespace rfmon
