// Receive-only Lightbridge downlink worker. No radio linkage: IQ visits in on stdin, compact
// JSON results out on stdout, one line per message (docs/LIGHTBRIDGE_UI_INTEGRATION_PLAN.md).
//
// Each message is a 64-byte header followed by `count` complex-float32 samples:
//   "LBV1" u32 kind | u64 count | f64 rate | f64 centre Hz | f64 device time s | u64 visit | u64 session | u64 flags
//   kind 1: samples of one visit (consecutive messages of one visit are contiguous)
//   kind 2: end of visit (decode what is buffered)
//   kind 3: finish and exit
// A visit is one tuning. Samples are never joined across visits: every visit starts a new segment
// of Lightbridge Studio's DownlinkDecoder, which keeps its per-channel telemetry keys between them.
// A new session (radio reconnect), a rate change or time running backwards recreates the decoder.
#include "lb/aircraft.hpp"
#include "lb/downlink.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

using lb::Json;

namespace {
constexpr char kProtocol[] = "lightbridge-worker-v1";
constexpr uint64_t kMaxMessageSamples = 60000000;  // 1.2 s at 50 MS/s per message
constexpr std::size_t kMaxPendingPackets = 4000;

struct Header {
    char magic[4];
    uint32_t kind;
    uint64_t count;
    double rate, center_hz, device_time_s;
    uint64_t visit, session, flags;
};
static_assert(sizeof(Header) == 64, "header layout");

// ---------------------------------------------------------------- SHA-256 (map manifest check)
struct Sha256 {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t block[64]{};
    std::size_t used = 0;
    uint64_t bits = 0;
    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void compress() {
        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = uint32_t(block[4 * i]) << 24 | uint32_t(block[4 * i + 1]) << 16 | uint32_t(block[4 * i + 2]) << 8 | block[4 * i + 3];
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    void update(const uint8_t* p, std::size_t n) {
        bits += uint64_t(n) * 8;
        while (n--) {
            block[used++] = *p++;
            if (used == 64) { compress(); used = 0; }
        }
    }
    std::string hex() {
        const uint64_t total = bits;
        const uint8_t one = 0x80, zero = 0;
        update(&one, 1);
        while (used != 56) update(&zero, 1);
        for (int i = 7; i >= 0; --i) { const uint8_t b = uint8_t(total >> (8 * i)); update(&b, 1); }
        char out[65];
        for (int i = 0; i < 8; ++i) std::snprintf(out + 8 * i, 9, "%08x", h[i]);
        return out;
    }
};
std::string sha256_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    Sha256 s;
    std::vector<char> buf(1 << 16);
    while (f) {
        f.read(buf.data(), std::streamsize(buf.size()));
        s.update(reinterpret_cast<const uint8_t*>(buf.data()), std::size_t(f.gcount()));
    }
    return s.hex();
}

// ---------------------------------------------------------------- IO
bool read_all(void* data, std::size_t bytes) {
    auto* p = static_cast<char*>(data);
    while (bytes) {
        const ssize_t n = ::read(STDIN_FILENO, p, bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        bytes -= std::size_t(n);
    }
    return true;
}
void reply(const Json& j) {
    const std::string line = j.dump(-1, ' ', false, Json::error_handler_t::replace) + "\n";
    const char* p = line.data();
    std::size_t left = line.size();
    while (left) {
        const ssize_t n = ::write(STDOUT_FILENO, p, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) std::exit(0);  // the app went away
        p += n;
        left -= std::size_t(n);
    }
}

struct Maps {
    std::string slot, qpsk, qam64;
    Json report = Json::object();
    std::string error;
};
// Loads every map once to prove it is readable, and checks the manifest's hashes when given.
Maps check_maps(const std::string& dir, const std::string& manifest_path) {
    Maps m;
    Json manifest;
    if (!manifest_path.empty()) {
        std::ifstream f(manifest_path);
        if (!f) { m.error = "Map manifest missing: " + manifest_path; return m; }
        try { f >> manifest; } catch (const std::exception& e) { m.error = std::string("Map manifest unreadable: ") + e.what(); return m; }
    }
    const std::array<std::pair<const char*, std::string*>, 3> names{{{"downlink_slot_map", &m.slot},
                                                                     {"downlink_qpsk_map", &m.qpsk},
                                                                     {"downlink_qam64_map", &m.qam64}}};
    for (const auto& [name, target] : names) {
        const std::string path = dir + "/" + name + ".bin";
        Json r = {{"path", path}};
        if (!std::filesystem::is_regular_file(path)) {
            r["available"] = false;
            r["reason"] = "missing";
        } else {
            const auto hash = sha256_file(path);
            r["sha256"] = hash;
            std::string expected;
            if (manifest.is_object() && manifest.contains("maps") && manifest["maps"].contains(name))
                expected = manifest["maps"][name].value("sha256", std::string());
            if (!manifest_path.empty() && expected != hash) {
                r["available"] = false;
                r["reason"] = expected.empty() ? "not in manifest" : "hash differs from manifest";
            } else {
                try {
                    const auto map = lb::SlotMap::load(path);
                    r["bits"] = map.mapped_bits();
                    r["available"] = map.mapped_bits() > 0;
                    if (!map.mapped_bits()) r["reason"] = "empty map";
                    else *target = path;
                } catch (const std::exception& e) {
                    r["available"] = false;
                    r["reason"] = std::string("load failed: ") + e.what();
                }
            }
        }
        m.report[name] = r;
    }
    if (m.slot.empty()) m.error = "16-QAM slot map unavailable: " + m.report["downlink_slot_map"].value("reason", std::string("unknown"));
    return m;
}

struct VisitSpan {
    uint64_t visit{}, first{}, end{};
    double device_time_s{}, rate{}, center_hz{};
};

class Worker {
public:
    explicit Worker(Maps maps) : maps_(std::move(maps)) {}

    Json samples(const Header& h, const std::vector<lb::Sample>& iq) {
        if (!lb::downlink_rate_supported(h.rate)) {
            ++unsupported_rate_;
            return {{"ok", false}, {"skipped", "unsupported rate"}};
        }
        if (h.visit == broken_visit_) return {{"ok", false}, {"skipped", "visit broken earlier"}};
        for (const auto& s : iq)
            if (!std::isfinite(s.real()) || !std::isfinite(s.imag())) {
                ++nonfinite_;
                abandon(h.visit);
                return {{"ok", false}, {"skipped", "non-finite sample"}};
            }
        if (!decoder_ || h.rate != rate_ || h.session != session_) restart(h);
        if (h.visit != visit_.visit || !in_visit_) {
            if (in_visit_) end_visit();  // the previous visit's end message was lost
            double stream = h.device_time_s + offset_s_;
            if (stream * h.rate < double(timeline_end_) - 1) {  // time ran backwards: new timeline
                ++time_resets_;
                restart(h);
                stream = h.device_time_s + offset_s_;
            }
            uint64_t first = uint64_t(std::llround(std::max(0.0, stream) * h.rate));
            first = std::max(first, timeline_end_ + 1);
            visit_ = {h.visit, first, first, h.device_time_s, h.rate, h.center_hz};
            spans_.push_back(visit_);
            while (spans_.size() > 256) spans_.pop_front();
            in_visit_ = true;
            ++visits_;
            decoder_->set_center_frequency(h.center_hz);
        }
        // The span covers these samples before the decoder sees them: packets come out of consume().
        const uint64_t at = visit_.end;
        const bool first_message = at == visit_.first;
        visit_.end += iq.size();
        spans_.back().end = visit_.end;
        timeline_end_ = visit_.end;
        samples_ += iq.size();
        decoder_->consume(iq.data(), iq.size(), at, first_message);
        return {{"ok", true}};
    }
    Json end_visit() {
        if (decoder_ && in_visit_) decoder_->flush();
        in_visit_ = false;
        return {{"ok", true}};
    }
    void finish() { if (decoder_) decoder_->finish(); }

    void add_results(Json& out) {
        if (!pending_.empty()) {
            out["packets"] = std::move(pending_);
            pending_ = Json::array();
            Json list = Json::array();
            for (const auto& a : tracker_.aircraft()) {
                list.push_back({{"id", a.id}, {"label", a.label}, {"model", a.model}, {"session", a.session},
                                {"key", a.key}, {"channel_hz", a.channel_hz}, {"packets", a.packets},
                                {"modulation", a.modulation}});
            }
            out["aircraft"] = list;
        }
        Json merges = Json::array();
        for (auto it = emitted_.begin(); it != emitted_.end();) {
            const int to = tracker_.resolve(*it);
            if (to != *it) { merges.push_back({*it, to}); it = emitted_.erase(it); }
            else ++it;
        }
        if (!merges.empty()) out["merges"] = merges;
        lb::Stats s;
        if (decoder_) s = decoder_->stats();
        out["stats"] = {{"samples", samples_}, {"visits", visits_}, {"events", base_.events + s.events},
                        {"synchronized", base_.synchronized + s.synchronized}, {"bursts_read", base_.frames + s.frames},
                        {"packets", base_.packets + s.packets}, {"unmapped", unmapped_},
                        {"dropped_results", dropped_results_}, {"decoders", decoders_},
                        {"time_resets", time_resets_}, {"unsupported_rate", unsupported_rate_},
                        {"nonfinite", nonfinite_}, {"profile", s.active_profile}};
        if (!last_log_.empty()) { out["log"] = last_log_; last_log_.clear(); }
    }

private:
    void restart(const Header& h) {
        if (decoder_) {
            if (in_visit_) decoder_->flush();
            const auto& s = decoder_->stats();
            base_.events += s.events; base_.synchronized += s.synchronized;
            base_.frames += s.frames; base_.packets += s.packets;
        }
        decoder_.reset();
        in_visit_ = false;
        // Keep the tracker's clock moving forward across timelines: one second after the last.
        const double last_s = rate_ > 0 ? double(timeline_end_) / rate_ : 0;
        offset_s_ = (decoders_ ? last_s : 0.0) + 1.0 - h.device_time_s;
        timeline_end_ = 0;
        spans_.clear();
        rate_ = h.rate;
        session_ = h.session;
        lb::DownlinkOptions o;
        o.sample_rate = h.rate;
        o.slot_map_path = maps_.slot;
        o.qpsk_map_path = maps_.qpsk;
        o.qam64_map_path = maps_.qam64;
        o.source_id = "rfmon session " + std::to_string(h.session);
        o.center_frequency_hz = h.center_hz;
        lb::Callbacks cb;
        cb.packet = [this](const Json& p) { on_packet(p); };
        cb.log = [this](const std::string& s) { last_log_ = s; };
        decoder_ = std::make_unique<lb::DownlinkDecoder>(o, cb);
        ++decoders_;
    }
    void abandon(uint64_t visit) {
        if (decoder_ && in_visit_ && visit_.visit == visit) decoder_->flush();
        in_visit_ = false;
        broken_visit_ = visit;
    }
    void on_packet(const Json& in) {
        Json p = in;
        const uint64_t burst = p["radio"].value("burst_first_sample", uint64_t{0});
        const VisitSpan* span = nullptr;
        for (const auto& s : spans_)
            if (burst >= s.first && burst < s.end) { span = &s; break; }
        if (!span) { ++unmapped_; return; }  // never assigned to the current tuning by default
        p["visit"] = span->visit;
        p["offset_s"] = double(burst - span->first) / span->rate;
        p["device_time_s"] = span->device_time_s + double(burst - span->first) / span->rate;
        const int id = tracker_.observe(p);
        p["aircraft_id"] = tracker_.resolve(id);
        emitted_.insert(tracker_.resolve(id));
        p.erase("payload_hex");
        p.erase("source_id");
        if (p.contains("fields"))
            for (auto& f : p["fields"]) { f.erase("offset"); f.erase("type"); }
        if (pending_.size() >= kMaxPendingPackets) { ++dropped_results_; return; }
        pending_.push_back(std::move(p));
    }

    Maps maps_;
    std::unique_ptr<lb::DownlinkDecoder> decoder_;
    lb::AircraftTracker tracker_;
    std::deque<VisitSpan> spans_;
    VisitSpan visit_;
    bool in_visit_ = false;
    uint64_t broken_visit_ = UINT64_MAX;
    double rate_ = 0, offset_s_ = 0;
    uint64_t session_ = UINT64_MAX, timeline_end_ = 0;
    Json pending_ = Json::array();
    std::set<int> emitted_;
    struct { uint64_t events = 0, synchronized = 0, frames = 0, packets = 0; } base_;
    uint64_t samples_ = 0, visits_ = 0, unmapped_ = 0, dropped_results_ = 0, decoders_ = 0, time_resets_ = 0,
             unsupported_rate_ = 0, nonfinite_ = 0;
    std::string last_log_;
};
}  // namespace

int main(int argc, char** argv) {
    std::string map_dir, manifest;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--maps" && i + 1 < argc) map_dir = argv[++i];
        else if (a == "--manifest" && i + 1 < argc) manifest = argv[++i];
        else if (a == "--threads" && i + 1 < argc) setenv("LB_THREADS", argv[++i], 1);
        else {
            std::cerr << "usage: lightbridge_worker --maps DIR [--manifest FILE] [--threads N]\n";
            return 2;
        }
    }
    Maps maps = check_maps(map_dir, manifest);
    Json hello = {{"protocol", kProtocol}, {"maps", maps.report}, {"ready", maps.error.empty()}};
    if (const char* t = std::getenv("LB_THREADS")) hello["threads"] = t;
    if (!maps.error.empty()) hello["error"] = maps.error;
    reply(hello);
    if (!maps.error.empty()) return 1;

    Worker worker(std::move(maps));
    std::vector<lb::Sample> iq;
    Header h{};
    while (read_all(&h, sizeof h)) {
        if (std::memcmp(h.magic, "LBV1", 4) != 0 || h.count > kMaxMessageSamples) {
            reply({{"ok", false}, {"error", "bad message header"}});
            return 1;
        }
        iq.resize(h.count);
        if (h.count && !read_all(iq.data(), h.count * sizeof(lb::Sample))) break;
        const auto start = std::chrono::steady_clock::now();
        Json out;
        try {
            if (h.kind == 1) out = worker.samples(h, iq);
            else if (h.kind == 2) out = worker.end_visit();
            else if (h.kind == 3) { worker.end_visit(); worker.finish(); out = {{"ok", true}, {"finished", true}}; }
            else out = {{"ok", false}, {"error", "unknown message kind"}};
        } catch (const std::exception& e) {
            out = {{"ok", false}, {"error", e.what()}};
        }
        out["kind"] = h.kind;
        out["visit"] = h.visit;
        out["count"] = h.count;
        out["processing_ms"] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        worker.add_results(out);
        reply(out);
        if (h.kind == 3) return 0;
    }
    return 0;
}
