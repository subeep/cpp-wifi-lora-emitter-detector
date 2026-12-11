#pragma once
// Lightbridge downlink decoding beside the scanner (docs/LIGHTBRIDGE_UI_INTEGRATION_PLAN.md).
//
// An optional observer: it never owns, tunes or waits for the radio. Each capture the scanner
// offers is checked (contiguous, device clock, 20 or 50 MS/s, a Lightbridge band, not too long),
// copied into a bounded queue of whole visits and sent to tools/lightbridge_worker, a separate
// process running Lightbridge Studio's decoder. When the queue is full the new visit is skipped
// and counted; a visit is never truncated. Results become lightbridge::State aircraft.
#include "lightbridge_state.hpp"
#include "security/wifi_frame_event.hpp"

#include <atomic>
#include <complex>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rfmon::lightbridge {

struct Config {
    std::string worker;    // path of lightbridge_worker; "" = not built
    std::string maps;      // directory with the three downlink maps
    std::string manifest;  // manifest.json with their hashes ("" = no hash check)
    // Decoder threads in the worker (LB_THREADS). Offline, 50 MS/s with two aircraft: 2 threads 1.28x
    // real time, 4 threads 0.84x (Studio's own default is at most 4).
    int threads = 4;
    double max_visit_s = 0.65;     // longest ordinary capture admitted
    double max_priority_s = 1.05;  // longest Lightbridge follow-up capture admitted
    std::size_t waiting_visits = 1;  // visits queued behind the one being decoded
    std::size_t message_samples = 8000000;  // samples per worker message
};

struct Stats {
    bool built{}, running{}, ready{};
    std::string status = "Off", maps;
    uint64_t offered{}, accepted{}, priority{}, skipped_busy{}, skipped_rate{}, skipped_band{}, skipped_unhealthy{},
             skipped_long{}, skipped_stopped{}, displaced{}, worker_errors{}, restarts{};
    uint64_t visits_decoded{}, samples_decoded{}, packets{}, unmapped{}, dropped_results{}, bursts_read{}, events{};
    double last_rate_hz{}, last_processing_ms{}, last_visit_ms{}, max_visit_ms{}, queue_age_ms{}, copy_ms{}, max_copy_ms{};
    double worker_peak_mb{};  // the worker process's peak resident memory (Linux VmHWM)
    std::size_t waiting{}, aircraft{};
    std::string profile, last_error;
};

class Monitor {
public:
    explicit Monitor(Config config = {});
    ~Monitor();
    Monitor(const Monitor&) = delete;
    Monitor& operator=(const Monitor&) = delete;

    bool built() const { return !config_.worker.empty(); }
    void start();
    void stop();
    bool running() const { return running_; }
    // True for a capture the Lightbridge follow-up asked for (set before scanning starts).
    std::function<bool(uint64_t capture_seq)> priority;

    // Scanner IQ observer. Never throws, never blocks on the worker.
    void observe(const std::vector<std::complex<float>>& iq, const wifi_security::CaptureRecord& c) noexcept;
    // Offline and test input: one whole visit. False when it was not admitted.
    bool submit(std::vector<std::complex<float>> iq, double rate, double center_hz, double device_time_s,
                uint64_t session, Clock::time_point acquired, bool priority_visit = false);
    // Nothing waiting and nothing being decoded.
    bool idle();

    std::vector<AircraftPtr> aircraft();  // rebuilt only when something changed
    uint64_t version();
    Stats stats();
    void clear();  // forget aircraft (receiver disconnected)
    // Packets in the last `window`: channel and when (for the follow-up).
    struct Sighting { double channel_hz{}, rx_center_hz{}; Clock::time_point observed{}; };
    std::vector<Sighting> recent_packets(Clock::duration window = std::chrono::seconds(30));

private:
    struct Visit {
        std::vector<std::complex<float>> iq;
        double rate{}, center{}, device_time{};
        uint64_t visit{}, session{};
        Clock::time_point acquired{}, queued{};
        bool priority{};
    };
    bool admit(std::size_t samples, double rate, double center, bool priority_visit);
    void enqueue(Visit v);
    void run();
    bool session(int fd);
    void apply(const Json& reply, const Visit& v);
    std::vector<std::complex<float>> buffer(std::size_t n);
    void recycle(std::vector<std::complex<float>>&& b);

    Config config_;
    std::atomic<bool> running_{false};
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Visit> queue_;
    bool busy_ = false;
    std::vector<std::vector<std::complex<float>>> spare_;
    State state_;
    Stats stats_;
    uint64_t next_visit_ = 0;
    std::vector<AircraftPtr> cached_;
    uint64_t cached_version_ = UINT64_MAX;
    std::deque<Sighting> sightings_;
    std::map<uint64_t, Clock::time_point> visit_times_;
    std::atomic<int> child_{-1};  // recent visits' acquisition times
};

}  // namespace rfmon::lightbridge
