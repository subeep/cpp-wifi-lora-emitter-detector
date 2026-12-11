#include "lightbridge_monitor.hpp"

#include <cerrno>
#include <fstream>
#include <cmath>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace rfmon::lightbridge {
namespace {
struct Header {
    char magic[4];
    uint32_t kind;
    uint64_t count;
    double rate, center_hz, device_time_s;
    uint64_t visit, session, flags;
};
static_assert(sizeof(Header) == 64, "worker header layout");

bool rate_supported(double rate) { return std::abs(rate - 20e6) < 1 || std::abs(rate - 50e6) < 1; }
// Lightbridge uses the 2.4 and 5.8 GHz bands.
bool lightbridge_band(double hz) { return (hz >= 2.38e9 && hz <= 2.52e9) || (hz >= 5.68e9 && hz <= 5.90e9); }

bool write_all(int fd, const void* data, std::size_t bytes, const std::atomic<bool>& running) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    auto* p = static_cast<const char*>(data);
    while (bytes && running) {
        pollfd item{fd, POLLOUT, 0};
        const int rc = poll(&item, 1, 50);
        if (std::chrono::steady_clock::now() > deadline) return false;
        if (rc < 0) { if (errno == EINTR) continue; return false; }
        if (!rc) continue;
        if (!(item.revents & POLLOUT)) return false;
        const ssize_t n = ::write(fd, p, bytes);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) return false;
        p += n;
        bytes -= std::size_t(n);
    }
    return bytes == 0;
}

class LineReader {
public:
    explicit LineReader(int fd) : fd_(fd) {}
    bool line(std::string& out, const std::atomic<bool>& running, std::chrono::seconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (running) {
            if (const auto nl = buffer_.find('\n'); nl != std::string::npos) {
                out.assign(buffer_, 0, nl);
                buffer_.erase(0, nl + 1);
                return true;
            }
            if (buffer_.size() > (64u << 20)) return false;
            if (std::chrono::steady_clock::now() > deadline) return false;
            pollfd item{fd_, POLLIN, 0};
            const int rc = poll(&item, 1, 50);
            if (rc < 0) { if (errno == EINTR) continue; return false; }
            if (!rc) continue;
            char chunk[65536];
            const ssize_t n = ::read(fd_, chunk, sizeof chunk);
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (n <= 0) return false;
            buffer_.append(chunk, std::size_t(n));
        }
        return false;
    }

private:
    int fd_;
    std::string buffer_;
};
}  // namespace

Monitor::Monitor(Config config) : config_(std::move(config)) {
    stats_.built = built();
    stats_.status = built() ? "Off" : "Not built (RFMON_ENABLE_LIGHTBRIDGE=OFF)";
}
Monitor::~Monitor() { stop(); }

void Monitor::start() {
    if (!built() || running_) return;
    running_ = true;
    {
        std::lock_guard lock(mutex_);
        stats_.running = true;
        stats_.status = "Starting Lightbridge decoder...";
    }
    thread_ = std::thread(&Monitor::run, this);
}

void Monitor::stop() {
    running_ = false;
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
    std::lock_guard lock(mutex_);
    queue_.clear();
    busy_ = false;
    stats_.running = stats_.ready = false;
    if (built()) stats_.status = "Off";
}

bool Monitor::admit(std::size_t samples, double rate, double center, bool priority_visit) {
    std::lock_guard lock(mutex_);
    ++stats_.offered;
    if (!running_) { ++stats_.skipped_stopped; return false; }
    if (!rate_supported(rate)) { ++stats_.skipped_rate; return false; }
    if (!lightbridge_band(center)) { ++stats_.skipped_band; return false; }
    const double seconds = samples / rate;
    if (seconds > (priority_visit ? config_.max_priority_s : config_.max_visit_s)) { ++stats_.skipped_long; return false; }
    if (queue_.size() >= config_.waiting_visits) {
        if (!priority_visit) { ++stats_.skipped_busy; return false; }
        const auto victim = std::find_if(queue_.begin(), queue_.end(), [](const Visit& v) { return !v.priority; });
        if (victim == queue_.end()) { ++stats_.skipped_busy; return false; }
        spare_.push_back(std::move(victim->iq));
        queue_.erase(victim);
        ++stats_.displaced;
    }
    return true;
}

std::vector<std::complex<float>> Monitor::buffer(std::size_t n) {
    std::vector<std::complex<float>> out;
    {
        std::lock_guard lock(mutex_);
        for (auto it = spare_.begin(); it != spare_.end(); ++it)
            if (it->capacity() >= n) { out = std::move(*it); spare_.erase(it); break; }
        if (out.capacity() < n && !spare_.empty()) spare_.pop_back();  // too small: let it go
    }
    out.resize(n);
    return out;
}
void Monitor::recycle(std::vector<std::complex<float>>&& b) {
    std::lock_guard lock(mutex_);
    if (spare_.size() < 2) spare_.push_back(std::move(b));
}

void Monitor::enqueue(Visit v) {
    std::lock_guard lock(mutex_);
    if (!running_) { ++stats_.skipped_stopped; return; }
    if (queue_.size() >= config_.waiting_visits + (v.priority ? 1 : 0)) { ++stats_.skipped_busy; return; }
    v.visit = ++next_visit_;
    v.queued = Clock::now();
    ++stats_.accepted;
    stats_.priority += v.priority;
    stats_.last_rate_hz = v.rate;
    queue_.push_back(std::move(v));
    stats_.waiting = queue_.size();
    wake_.notify_one();
}

void Monitor::observe(const std::vector<std::complex<float>>& iq, const wifi_security::CaptureRecord& c) noexcept {
    if (!running_) return;
    try {
        if (!c.contiguous() || c.samples_received != iq.size() || c.clock != wifi_security::ClockDomain::UsrpDevice ||
            !std::isfinite(c.sample_rate_hz) || c.sample_rate_hz <= 0) {
            std::lock_guard lock(mutex_);
            ++stats_.offered;
            ++stats_.skipped_unhealthy;
            return;
        }
        const bool prio = priority && priority(c.capture_seq);
        const double center = c.stream_center_hz();
        if (!admit(iq.size(), c.sample_rate_hz, center, prio)) return;
        const auto copy_start = Clock::now();
        Visit v;
        v.iq = buffer(iq.size());
        std::copy(iq.begin(), iq.end(), v.iq.begin());
        const double copy_ms = std::chrono::duration<double, std::milli>(Clock::now() - copy_start).count();
        v.rate = c.sample_rate_hz;
        v.center = center;
        v.device_time = c.device_time_ns * 1e-9;
        v.session = c.radio_session;
        v.acquired = copy_start;
        v.priority = prio;
        {
            std::lock_guard lock(mutex_);
            stats_.copy_ms = copy_ms;
            stats_.max_copy_ms = std::max(stats_.max_copy_ms, copy_ms);
        }
        enqueue(std::move(v));
    } catch (...) {
        std::lock_guard lock(mutex_);
        ++stats_.skipped_unhealthy;
    }
}

bool Monitor::submit(std::vector<std::complex<float>> iq, double rate, double center_hz, double device_time_s,
                     uint64_t session, Clock::time_point acquired, bool priority_visit) {
    if (!admit(iq.size(), rate, center_hz, priority_visit)) return false;
    Visit v;
    v.iq = std::move(iq);
    v.rate = rate;
    v.center = center_hz;
    v.device_time = device_time_s;
    v.session = session;
    v.acquired = acquired;
    v.priority = priority_visit;
    const auto before = stats().accepted;
    enqueue(std::move(v));
    return stats().accepted > before;
}

bool Monitor::idle() {
    std::lock_guard lock(mutex_);
    return queue_.empty() && !busy_;
}

std::vector<AircraftPtr> Monitor::aircraft() {
    std::lock_guard lock(mutex_);
    if (cached_version_ != state_.version()) {
        state_.expire(Clock::now());
        cached_ = state_.snapshot();
        cached_version_ = state_.version();
    }
    return cached_;
}
uint64_t Monitor::version() {
    std::lock_guard lock(mutex_);
    return state_.version();
}
Stats Monitor::stats() {
    std::lock_guard lock(mutex_);
    auto s = stats_;
    s.waiting = queue_.size();
    s.aircraft = state_.size();
    if (!queue_.empty())
        s.queue_age_ms = std::chrono::duration<double, std::milli>(Clock::now() - queue_.front().queued).count();
    if (const int pid = child_; pid > 0) {
        std::ifstream f("/proc/" + std::to_string(pid) + "/status");
        std::string line;
        while (std::getline(f, line))
            if (line.rfind("VmHWM:", 0) == 0) stats_.worker_peak_mb = std::max(stats_.worker_peak_mb, std::stod(line.substr(6)) / 1024.0);
        s.worker_peak_mb = stats_.worker_peak_mb;
    }
    return s;
}
void Monitor::clear() {
    std::lock_guard lock(mutex_);
    state_.clear();
    sightings_.clear();
}
std::vector<Monitor::Sighting> Monitor::recent_packets(Clock::duration window) {
    std::lock_guard lock(mutex_);
    const auto now = Clock::now();
    std::vector<Sighting> out;
    for (const auto& s : sightings_)
        if (now - s.observed <= window) out.push_back(s);
    return out;
}

void Monitor::apply(const Json& reply, const Visit& v) {
    std::lock_guard lock(mutex_);
    if (const auto it = reply.find("packets"); it != reply.end() && it->is_array()) {
        for (const auto& p : *it) {
            // A packet the decoder released late belongs to its own visit, not to this one.
            Clock::time_point observed = v.acquired;
            const uint64_t visit = p.value("visit", uint64_t{0});
            const double offset = p.value("offset_s", 0.0);
            if (visit != v.visit) {
                const auto at = visit_times_.find(visit);
                if (at == visit_times_.end()) { ++stats_.unmapped; continue; }
                observed = at->second;
            }
            observed += std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(std::max(0.0, offset)));
            state_.packet(p, observed);
            ++stats_.packets;
            const auto& radio = p.contains("radio") ? p["radio"] : Json::object();
            sightings_.push_back({radio.value("channel_hz", 0.0), radio.value("rx_center_hz", 0.0), observed});
            while (sightings_.size() > 512) sightings_.pop_front();
        }
    }
    if (const auto it = reply.find("aircraft"); it != reply.end()) state_.aircraft(*it);
    if (const auto it = reply.find("merges"); it != reply.end() && it->is_array())
        for (const auto& m : *it)
            if (m.is_array() && m.size() == 2) state_.merge(m[0].get<int>(), m[1].get<int>());
    if (const auto it = reply.find("stats"); it != reply.end() && it->is_object()) {
        stats_.unmapped = std::max(stats_.unmapped, it->value("unmapped", uint64_t{0}));
        stats_.dropped_results = it->value("dropped_results", uint64_t{0});
        stats_.bursts_read = it->value("bursts_read", uint64_t{0});
        stats_.events = it->value("events", uint64_t{0});
        stats_.profile = it->value("profile", std::string());
    }
    if (!reply.value("ok", false) && reply.contains("error")) {
        ++stats_.worker_errors;
        stats_.last_error = reply.value("error", std::string());
    }
}

bool Monitor::session(int fd) {
    LineReader reader(fd);
    std::string line;
    if (!reader.line(line, running_, std::chrono::seconds(30))) throw std::runtime_error("Lightbridge worker did not start");
    const Json hello = Json::parse(line);
    {
        std::lock_guard lock(mutex_);
        std::string maps;
        if (const auto m = hello.find("maps"); m != hello.end() && m->is_object())
            for (const auto& [name, r] : m->items()) {
                const std::string label = name == "downlink_slot_map" ? "16-QAM" : name == "downlink_qpsk_map" ? "QPSK" : "64-QAM";
                maps += (maps.empty() ? "" : ", ") + label + (r.value("available", false) ? " ok" : " unavailable (" + r.value("reason", std::string("?")) + ")");
            }
        stats_.maps = maps;
        if (hello.value("protocol", std::string()) != protocol) {
            stats_.status = "Lightbridge worker protocol mismatch";
            return false;
        }
        if (!hello.value("ready", false)) {
            stats_.status = "Lightbridge decoder unavailable: " + hello.value("error", std::string("unknown"));
            return false;
        }
        stats_.ready = true;
        stats_.status = "Lightbridge downlink decoder ready";
    }
    while (running_) {
        Visit v;
        {
            std::unique_lock lock(mutex_);
            wake_.wait_for(lock, std::chrono::milliseconds(100), [&] { return !queue_.empty() || !running_; });
            if (!running_) break;
            if (queue_.empty()) continue;
            v = std::move(queue_.front());
            queue_.pop_front();
            stats_.waiting = queue_.size();
            busy_ = true;
            visit_times_[v.visit] = v.acquired;
            while (visit_times_.size() > 64) visit_times_.erase(visit_times_.begin());
        }
        const auto start = Clock::now();
        double processing = 0;
        const auto send = [&](uint32_t kind, const std::complex<float>* data, std::size_t count, std::size_t offset) {
            Header h{};
            std::memcpy(h.magic, "LBV1", 4);
            h.kind = kind;
            h.count = count;
            h.rate = v.rate;
            h.center_hz = v.center;
            h.device_time_s = v.device_time + offset / v.rate;
            h.visit = v.visit;
            h.session = v.session;
            if (!write_all(fd, &h, sizeof h, running_)) throw std::runtime_error("Lightbridge worker write failed");
            if (count && !write_all(fd, data, count * sizeof(std::complex<float>), running_))
                throw std::runtime_error("Lightbridge worker IQ write failed");
            std::string response;
            if (!reader.line(response, running_, std::chrono::seconds(60)))
                throw std::runtime_error("Lightbridge worker did not answer");
            const Json reply = Json::parse(response);
            processing += reply.value("processing_ms", 0.0);
            apply(reply, v);
        };
        for (std::size_t offset = 0; offset < v.iq.size() && running_; offset += config_.message_samples)
            send(1, v.iq.data() + offset, std::min(config_.message_samples, v.iq.size() - offset), offset);
        if (running_) send(2, nullptr, 0, v.iq.size());
        {
            std::lock_guard lock(mutex_);
            busy_ = false;
            ++stats_.visits_decoded;
            stats_.samples_decoded += v.iq.size();
            stats_.last_processing_ms = processing;
            stats_.last_visit_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            stats_.max_visit_ms = std::max(stats_.max_visit_ms, stats_.last_visit_ms);
        }
        recycle(std::move(v.iq));
    }
    return true;
}

void Monitor::run() {
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &blocked, nullptr);
    int backoff_s = 1;
    while (running_) {
        int sockets[2] = {-1, -1};
        pid_t child = -1;
        bool retry = true;
        try {
            if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets)) throw std::runtime_error("Cannot create worker socket");
            posix_spawn_file_actions_t actions;
            posix_spawn_file_actions_init(&actions);
            posix_spawn_file_actions_adddup2(&actions, sockets[1], STDIN_FILENO);
            posix_spawn_file_actions_adddup2(&actions, sockets[1], STDOUT_FILENO);
            posix_spawn_file_actions_addclose(&actions, sockets[0]);
            posix_spawn_file_actions_addclose(&actions, sockets[1]);
            const std::string threads = std::to_string(std::max(1, config_.threads));
            std::vector<const char*> args{config_.worker.c_str(), "--maps", config_.maps.c_str(), "--threads", threads.c_str()};
            if (!config_.manifest.empty()) { args.push_back("--manifest"); args.push_back(config_.manifest.c_str()); }
            args.push_back(nullptr);
            const int rc = posix_spawn(&child, config_.worker.c_str(), &actions, nullptr, const_cast<char* const*>(args.data()), environ);
            posix_spawn_file_actions_destroy(&actions);
            close(sockets[1]);
            sockets[1] = -1;
            if (rc) { child = -1; throw std::runtime_error("Cannot launch Lightbridge worker: " + std::string(strerror(rc))); }
            child_ = child;
            const int flags = fcntl(sockets[0], F_GETFL);
            if (flags < 0 || fcntl(sockets[0], F_SETFL, flags | O_NONBLOCK) < 0) throw std::runtime_error("Cannot configure worker IPC");
            {
                std::lock_guard lock(mutex_);
                state_.new_worker();
            }
            retry = session(sockets[0]);
            backoff_s = 1;
        } catch (const std::exception& e) {
            std::lock_guard lock(mutex_);
            stats_.ready = false;
            stats_.last_error = e.what();
            stats_.status = std::string("Lightbridge worker stopped: ") + e.what();
            busy_ = false;
        }
        for (int fd : sockets) if (fd >= 0) close(fd);
        child_ = -1;
        if (child > 0) {
            kill(child, SIGTERM);
            int rc = 0;
            for (int i = 0; i < 50 && !(rc = waitpid(child, nullptr, WNOHANG)); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (!rc) { kill(child, SIGKILL); while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {} }
        }
        if (!running_) break;
        if (!retry) {
            // Missing maps or a protocol mismatch will not fix itself: stay down, keep the reason.
            std::unique_lock lock(mutex_);
            queue_.clear();
            wake_.wait(lock, [&] { return !running_; });
            break;
        }
        {
            std::lock_guard lock(mutex_);
            ++stats_.restarts;
            // Visits queued for the dead worker are dropped: they would join a new timeline.
            stats_.skipped_busy += queue_.size();
            queue_.clear();
        }
        for (int i = 0; i < backoff_s * 10 && running_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        backoff_s = std::min(backoff_s * 2, 10);
    }
    std::lock_guard lock(mutex_);
    stats_.ready = false;
    stats_.running = false;
}

}  // namespace rfmon::lightbridge
