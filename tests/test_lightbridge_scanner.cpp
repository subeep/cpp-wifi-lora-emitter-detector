// Lightbridge end to end through the production Scanner in coordinated mode at 50 MS/s, with a
// fake radio playing back a recording instead of a B210 (docs/LIGHTBRIDGE_UI_INTEGRATION_PLAN.md).
//
// The recording is Lightbridge Studio's synthetic 50 MS/s capture centred at 2440 MHz: a Phantom 4
// (plaintext, 16-QAM) at 2427.5 MHz and a Phantom 4 Pro (key 0xd3, 64-QAM) at 2448.5 MHz, made from
// two real 20 MS/s recordings. The fake radio returns, for a 2.4 GHz visit centred at c, the
// recording's samples at the radio's own clock, shifted by (2440 MHz - c); other bands get noise.
// The shift is circular, so a signal pushed past +-25 MHz would fold back to the other edge. For
// shifts above 22 MHz (the 2465.5 MHz window) such a fold would land inside the decoder's
// +-15.3 MHz reach as a ghost, so that tuning gets noise instead: physically neither aircraft is
// decodable there (one lies outside the capture, the other beyond the reach). Smaller shifts fold
// only to beyond the reach. Real-time pacing, as the radio would.
//
// Checks: the ordinary visits feed the worker; both aircraft are decoded and become Confirmed
// rows; packets open Lightbridge follow-ups centred 5 MHz off the decoded channel, which are
// admitted as priority visits and decoded; the follow-ups stay within their share of the
// scanner's time and the ordinary schedule keeps running; "Follow" pins one aircraft.
// Skips (77) when the recording is not present.
#include "drones/evidence_claims.hpp"
#include "drones/lightbridge_followup_wiring.hpp"
#include "drones/model_verdict.hpp"
#include "four_band_schedule.hpp"
#include "scanner.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <thread>

using namespace rfmon;
namespace fs = std::filesystem;
using cf = std::complex<float>;

namespace rfmon {
struct ScannerTestAccess {
    static void set_device_factory(Scanner& s, decltype(Scanner::device_factory_) f) { s.device_factory_ = std::move(f); }
};
}  // namespace rfmon

namespace {
const char* kFile = "/tmp/claude-1000/-home-sudeep-Music-lb-decode/709034d9-ff17-4104-a790-a4f4eba16351/scratchpad/wide/c_far/2440000000.sc16";
constexpr double kFileCentre = 2440e6, kRate = 50e6;
int failures = 0;
void check(bool ok, const std::string& name, const std::string& detail = "") {
    std::printf("%s [%s]%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), detail.empty() ? "" : ": ", detail.c_str());
    std::fflush(stdout);
    failures += !ok;
}

struct Log {
    std::mutex mu;
    std::vector<std::pair<double, double>> calls;  // centre, duration
};

class PlaybackRadio : public CaptureDevice {
public:
    explicit PlaybackRadio(std::shared_ptr<Log> log) : log_(std::move(log)), file_(kFile, std::ios::binary) {
        file_.seekg(0, std::ios::end);
        total_ = uint64_t(file_.tellg()) / 4;
    }
    CaptureResult capture_detailed(double center, double rate, double duration, double settle, bool retune) override {
        const auto start = std::chrono::steady_clock::now();
        const size_t n = size_t(std::llround(rate * duration));
        CaptureResult r;
        r.sample_rate_hz = rate;
        r.samples.resize(n);
        device_s_ += settle;
        if (rate == kRate && std::abs(kFileCentre - center) <= 22e6) {
            // The recording at the radio's clock (looping), mixed to this tuning.
            const uint64_t span = total_ - n - 1;
            const uint64_t first = uint64_t(device_s_ * kRate) % span;
            std::vector<int16_t> raw(2 * n);
            file_.seekg(std::streamoff(first * 4));
            file_.read(reinterpret_cast<char*>(raw.data()), std::streamsize(raw.size() * 2));
            const double step = 2 * M_PI * (kFileCentre - center) / kRate;
            std::complex<double> ph(1, 0);
            const std::complex<double> rot(std::cos(step), std::sin(step));
            for (size_t i = 0; i < n; ++i) {
                r.samples[i] = cf(raw[2 * i] / 32768.f, raw[2 * i + 1] / 32768.f) * cf(ph);
                ph *= rot;
                if ((i & 4095) == 0) ph /= std::abs(ph);
            }
        } else {
            std::normal_distribution<float> g(0.f, 1e-3f);
            for (auto& x : r.samples) x = {g(rng_), g(rng_)};
        }
        auto& t = r.timing;
        t.device_time_valid = true;
        t.device_time_ns = int64_t(device_s_ * 1e9);
        t.requested_samples = n;
        t.actual_rf_hz = center;
        t.retuned = retune;
        device_s_ += duration + 0.001;
        {
            std::lock_guard l(log_->mu);
            log_->calls.push_back({center, duration});
        }
        std::this_thread::sleep_until(start + std::chrono::duration<double>(settle + duration));
        return r;
    }
    void set_gain(std::optional<double>) override {}

private:
    std::shared_ptr<Log> log_;
    std::ifstream file_;
    uint64_t total_ = 0;
    double device_s_ = 3.0;
    std::mt19937 rng_{11};
};

template <class F> bool wait_for(F f, double seconds) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < end) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return f();
}
}  // namespace

int main() {
    if (!fs::exists(kFile)) {
        std::printf("SKIP recording not present: %s\n", kFile);
        return 77;
    }
    char tmp[] = "/tmp/rfmon-lightbridge-scanner-XXXXXX";
    if (!mkdtemp(tmp)) return 1;
    const auto cwd = fs::current_path();
    fs::current_path(tmp);
    {
        symbol_timing::Monitor timing;
        timing.start();
        lightbridge::Config config;
        config.worker = RFMON_LIGHTBRIDGE_WORKER;
        config.maps = RFMON_LIGHTBRIDGE_MAPS;
        config.manifest = RFMON_LIGHTBRIDGE_MANIFEST;
        config.threads = 4;
        lightbridge::Monitor monitor(config);
        lightbridge_followup::Followup followup;
        lightbridge_followup::connect(followup, timing, monitor);
        monitor.start();
        auto log = std::make_shared<Log>();
        Scanner scanner(tmp, [&](const std::vector<cf>& iq, const wifi_security::CaptureRecord& r) {
            monitor.observe(iq, r);
            timing.observe(iq, r);
        });
        scanner.set_device_type(SdrDeviceType::B210);
        ScannerTestAccess::set_device_factory(scanner, [log](const DeviceProfile&, std::optional<double>) {
            return std::unique_ptr<CaptureDevice>(new PlaybackRadio(log));
        });
        check(scanner.set_wifi_sample_rate(kRate), "50 MS/s coordinated schedule");
        scanner.set_lightbridge_followup(&followup);
        scanner.set_active_band(BAND_COORDINATED);
        const auto plan = scanner.effective_coordinated_schedule();
        check(plan.slots.size() == 4 && std::abs(plan.slots[1].dwell_s - 0.160) < 1e-9, "the GUI's schedule: 160 ms wideband dwell");
        scanner.start();

        // 1. Ordinary visits decode both aircraft.
        const bool both = wait_for([&] {
            int found = 0;
            for (const auto& a : monitor.aircraft()) found += a->key == 0 || a->key == 0xd3;
            return found >= 2 && monitor.aircraft().size() >= 2;
        }, 90);
        auto aircraft = monitor.aircraft();
        std::string seen;
        for (const auto& a : aircraft)
            seen += " [" + std::to_string(a->channel_hz / 1e6) + " MHz, " + lightbridge::key_text(a->key) + ", " +
                    std::to_string(a->packets) + " pkts, model '" + a->model + "']";
        check(both, "both aircraft decoded from the scanner's own visits", seen);
        bool p4 = false, p4p = false;
        for (const auto& a : aircraft) {
            p4 = p4 || (std::abs(a->channel_hz - 2427.5e6) < 0.3e6 && a->key == 0);
            p4p = p4p || (std::abs(a->channel_hz - 2448.5e6) < 0.3e6 && a->key == 0xd3);
        }
        check(p4 && p4p, "on their channels with their keys (P4 plaintext at 2427.5, P4 Pro 0xd3 at 2448.5)");

        // 2. Rows: both Confirmed.
        {
            const auto now = drone_claims::Clock::now();
            const auto rows = drone_claims::detections(drone_claims::Store{}, now, {}, aircraft);
            int confirmed = 0;
            std::string models;
            for (const auto& [id, row] : rows) {
                const auto v = drone_claims::verdict(row);
                confirmed += v.tier == drone_claims::Tier::Confirmed;
                models += " " + drone_claims::model_and_link(v) + ";";
            }
            check(rows.size() == 2 && confirmed == 2, "two Confirmed Drones-page rows", models);
        }

        // 3. Follow-ups: planned from packets, 5 MHz off the channel, admitted first, decoded.
        const bool followed = wait_for([&] { return followup.status().visits >= 6 && monitor.stats().priority >= 4; }, 40);
        const auto fs1 = followup.status();
        const auto ms1 = monitor.stats();
        check(followed, "Lightbridge follow-up visits made and admitted as priority visits",
              std::to_string(fs1.visits) + " visits, " + std::to_string(ms1.priority) + " priority");
        std::set<long long> centres;
        double extra_s = 0, all_s = 0;
        {
            std::lock_guard l(log->mu);
            for (const auto& [c, d] : log->calls) {
                all_s += d;
                if (std::abs(d - (0.5 + plan.preroll_s)) < 1e-6) { extra_s += d; centres.insert(std::llround(c / 1e5)); }
            }
        }
        check(centres.count(24325) && centres.count(24535), "follow-ups centred 5 MHz above each decoded channel");
        check(extra_s / all_s < 0.36, "follow-ups stay within their share of receiver time",
              std::to_string(int(100 * extra_s / all_s)) + "% of captured time");
        const auto cs = scanner.coordinated_status();
        bool all_slots = true;
        for (const auto& s : cs.slots) all_slots = all_slots && s.visits >= 5;
        check(all_slots && cs.overflows == 0, "the ordinary schedule keeps running (every slot visited)");
        check(ms1.unmapped == 0 && ms1.worker_errors == 0 && ms1.restarts == 0, "no unmapped packets, worker errors or restarts");

        // 4. Follow one aircraft: its channel nearly every cycle.
        double p4_hz = 0;
        for (const auto& a : monitor.aircraft()) if (a->key == 0) p4_hz = a->channel_hz;
        followup.focus(p4_hz, Scanner::now_steady_s());
        const uint64_t before = followup.status().visits, cycle0 = scanner.coordinated_status().cycle;
        wait_for([&] { return scanner.coordinated_status().cycle >= cycle0 + 8; }, 40);
        const uint64_t cycles = scanner.coordinated_status().cycle - cycle0, focused = followup.status().visits - before;
        check(focused + 2 >= cycles && followup.focus_hz() == p4_hz, "following: one visit to the aircraft per cycle",
              std::to_string(focused) + " visits in " + std::to_string(cycles) + " cycles");
        const auto ms2 = monitor.stats();
        std::printf("monitor: offered %llu accepted %llu priority %llu busy %llu long %llu band %llu | decoded %llu visits, %llu packets | "
                    "last visit %.0f ms, max %.0f ms | copy max %.1f ms | worker peak %.0f MB\n",
                    (unsigned long long)ms2.offered, (unsigned long long)ms2.accepted, (unsigned long long)ms2.priority,
                    (unsigned long long)ms2.skipped_busy, (unsigned long long)ms2.skipped_long, (unsigned long long)ms2.skipped_band,
                    (unsigned long long)ms2.visits_decoded, (unsigned long long)ms2.packets, ms2.last_visit_ms, ms2.max_visit_ms,
                    ms2.max_copy_ms, ms2.worker_peak_mb);
        scanner.stop();
        scanner.set_lightbridge_followup(nullptr);
        monitor.stop();
        timing.stop();
    }
    fs::current_path(cwd);
    fs::remove_all(tmp);
    std::printf("%s (%d failures)\n", failures ? "FAILED" : "ALL PASSED", failures);
    return failures ? 1 : 0;
}
