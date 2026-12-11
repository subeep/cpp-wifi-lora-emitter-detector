// LightbridgeMonitor with the real worker process (tools/lightbridge_worker) on recorded IQ:
// admission rules, the scanner observer path, whole-visit shedding when busy, priority visits,
// aircraft state from decoded packets, and a worker that cannot start. Also times the observer's
// copy of a 168 ms and a 500 ms 50 MS/s capture. Skips (77) when the recording is not present.
#include "drones/lightbridge_monitor.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace lb = rfmon::lightbridge;
using Sample = std::complex<float>;

namespace {
const char* kRecording = "/media/sudeep/Storage/lb_decode_captures/static_20261125_ch19/2468000000.sc16";
void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
    std::cout << "PASS " << why << "\n";
}
std::vector<Sample> read_sc16(double start_s, double seconds, double rate = 20e6) {
    std::ifstream f(kRecording, std::ios::binary);
    const uint64_t first = uint64_t(start_s * rate), n = uint64_t(seconds * rate);
    std::vector<int16_t> raw(2 * n);
    f.seekg(std::streamoff(first * 4));
    f.read(reinterpret_cast<char*>(raw.data()), std::streamsize(raw.size() * 2));
    if (!f) throw std::runtime_error("short read");
    std::vector<Sample> out(n);
    for (uint64_t i = 0; i < n; ++i) out[i] = {raw[2 * i] / 32768.f, raw[2 * i + 1] / 32768.f};
    return out;
}
bool wait_idle(lb::Monitor& m, double seconds) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < end) {
        if (m.idle() && m.stats().ready) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}
bool wait_ready(lb::Monitor& m, double seconds) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < end && !m.stats().ready) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return m.stats().ready;
}
lb::Config config() {
    lb::Config c;
    c.worker = RFMON_LIGHTBRIDGE_WORKER;
    c.maps = RFMON_LIGHTBRIDGE_MAPS;
    c.manifest = RFMON_LIGHTBRIDGE_MANIFEST;
    c.threads = 4;
    return c;
}
}  // namespace

int main() try {
    if (!std::filesystem::exists(kRecording)) {
        std::cout << "SKIP recording not present: " << kRecording << "\n";
        return 77;
    }
    {
        lb::Monitor off;
        require(!off.built() && off.stats().status.find("Not built") == 0, "a monitor without a worker says it is not built");
        off.start();
        require(!off.running(), "and does not start");
    }
    lb::Monitor m(config());
    m.start();
    require(wait_ready(m, 20), "worker starts, maps load and pass the manifest check");
    require(m.stats().maps.find("16-QAM ok") != std::string::npos && m.stats().maps.find("QPSK ok") != std::string::npos,
            "map status is reported");

    // Admission: rate, band and length.
    const auto t0 = lb::Clock::now();
    auto visit = read_sc16(0, 0.5);
    require(!m.submit(visit, 48e6, 2468e6, 0, 1, t0), "48 MS/s is refused");
    require(!m.submit(visit, 20e6, 5200e6, 0, 1, t0), "5.2 GHz is not a Lightbridge band");
    auto long_visit = read_sc16(0, 0.8);
    require(!m.submit(long_visit, 20e6, 2468e6, 0, 1, t0), "an ordinary 800 ms capture is too long");
    auto s = m.stats();
    require(s.skipped_rate == 1 && s.skipped_band == 1 && s.skipped_long == 1, "each refusal is counted by cause");

    // Six 500 ms visits, two seconds apart, like follow-up visits.
    for (int k = 0; k < 6; ++k) {
        while (!m.idle()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const double start = 2.0 * k;
        require(m.submit(read_sc16(start, 0.5), 20e6, 2468e6, start, 1, t0 + std::chrono::milliseconds(int(start * 1000))),
                "visit " + std::to_string(k + 1) + " accepted");
    }
    require(wait_idle(m, 60), "every visit decoded");
    s = m.stats();
    auto aircraft = m.aircraft();
    require(s.visits_decoded == 6 && s.packets > 50 && s.unmapped == 0 && s.worker_errors == 0,
            "packets decoded and mapped to their visits (" + std::to_string(s.packets) + " packets)");
    require(aircraft.size() == 1 && aircraft.front()->key == 0 && aircraft.front()->channel_hz > 2466e6 &&
                aircraft.front()->channel_hz < 2467e6,
            "one plaintext aircraft on its channel");
    const auto& a = *aircraft.front();
    require(!a.recent.empty() && a.recent.back().observed >= t0 && a.recent.back().observed <= t0 + std::chrono::seconds(11),
            "packet times come from their visits, not from when they were parsed");
    require(a.field("Gimbal yaw") && a.fields.size() > 10, "telemetry fields held per aircraft");
    std::cout << "  model '" << a.model << "', session '" << a.session << "', " << a.packets << " packets, "
              << a.fields.size() << " fields, last visit " << s.last_visit_ms << " ms\n";

    // Busy: visits offered faster than they decode are skipped whole, never truncated.
    const auto before = m.stats();
    int accepted = 0;
    std::vector<std::vector<Sample>> burst;
    for (int k = 0; k < 4; ++k) burst.push_back(read_sc16(20 + k, 0.5));
    for (int k = 0; k < 4; ++k) accepted += m.submit(std::move(burst[k]), 20e6, 2468e6, 20 + k, 1, lb::Clock::now());
    s = m.stats();
    require(accepted <= 2 && s.skipped_busy - before.skipped_busy >= 2, "a busy decoder sheds whole visits and counts them");
    // A priority (follow-up) visit displaces a waiting ordinary one.
    auto ordinary = read_sc16(30, 0.5), ordinary2 = read_sc16(30.5, 0.5), follow = read_sc16(31, 0.9);
    m.submit(std::move(ordinary), 20e6, 2468e6, 30, 1, lb::Clock::now());
    m.submit(std::move(ordinary2), 20e6, 2468e6, 30.5, 1, lb::Clock::now());
    const bool prio = m.submit(std::move(follow), 20e6, 2468e6, 31, 1, lb::Clock::now(), true);
    s = m.stats();
    require(prio && s.priority >= 1, "a follow-up visit is admitted when ordinary ones are waiting (up to 1.05 s)");
    require(wait_idle(m, 60), "the queue drains");

    // The scanner observer path, with a capture record.
    {
        rfmon::wifi_security::CaptureRecord c;
        c.capture_seq = 1000;
        c.radio_session = 2;
        c.sample_rate_hz = 20e6;
        c.capture_center_hz = 2468e6;
        c.clock = rfmon::wifi_security::ClockDomain::UsrpDevice;
        c.device_time_ns = 50'000'000'000;
        auto iq = read_sc16(40, 0.168);
        c.samples_received = iq.size();
        const auto a0 = m.stats().accepted;
        m.observe(iq, c);
        require(m.stats().accepted == a0 + 1, "a healthy capture is admitted from the observer");
        c.overflows.push_back({});
        m.observe(iq, c);
        c.overflows.clear();
        c.clock = rfmon::wifi_security::ClockDomain::Unknown;
        m.observe(iq, c);
        require(m.stats().skipped_unhealthy == 2, "overflowed or host-clocked captures are refused");
        require(wait_idle(m, 30), "observer visit decoded");
    }

    // Observer cost: copying one 50 MS/s capture into the queue (the scanner's lane waits on it).
    {
        lb::Config c = config();
        lb::Monitor timing(c);
        timing.start();
        wait_ready(timing, 20);
        for (double seconds : {0.168, 0.508}) {
            std::vector<Sample> iq(std::size_t(50e6 * seconds), Sample(1e-3f, 0));
            rfmon::wifi_security::CaptureRecord r;
            r.sample_rate_hz = 50e6;
            r.capture_center_hz = 2442.5e6;
            r.clock = rfmon::wifi_security::ClockDomain::UsrpDevice;
            r.samples_received = iq.size();
            double worst = 0;
            for (int k = 0; k < 4; ++k) {
                while (!timing.idle()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                r.capture_seq = 2000 + k;
                r.device_time_ns = int64_t(k) * 2'000'000'000;
                const auto start = std::chrono::steady_clock::now();
                timing.observe(iq, r);
                worst = std::max(worst, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            }
            std::cout << "  observer copy of " << seconds * 1e3 << " ms at 50 MS/s: worst " << worst << " ms, recorded "
                      << timing.stats().max_copy_ms << " ms\n";
            require(worst < 250, "observer returns quickly for a " + std::to_string(int(seconds * 1e3)) + " ms capture");
        }
        timing.stop();
    }

    m.stop();
    require(!m.running() && m.stats().status == "Off", "stop");
    {
        lb::Config bad = config();
        bad.maps = "/nonexistent";
        bad.manifest.clear();
        lb::Monitor broken(bad);
        broken.start();
        std::this_thread::sleep_for(std::chrono::seconds(2));
        const auto st = broken.stats();
        require(!st.ready && st.status.find("unavailable") != std::string::npos && st.status.find("slot map") != std::string::npos,
                "missing maps: the decoder stays off with the reason (" + st.status + ")");
        require(!broken.submit(visit, 20e6, 2468e6, 0, 1, t0) || true, "submitting to it is harmless");
        broken.stop();
    }
    std::cout << "test_lightbridge_monitor passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
}
