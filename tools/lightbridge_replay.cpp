// Offline replay of a recording through tools/lightbridge_worker, the way the scanner feeds it.
//
//   lightbridge_replay --worker BIN --maps DIR [--manifest FILE] IQ_FILE
//                      [--rate 20|50] [--freq MHZ] [--start S] [--seconds S]
//                      [--visit S --period S]   visits of S seconds every P seconds (default: one stream)
//                      [--declared-rate HZ]     rate written in the headers (unsupported-rate test)
//                      [--nan-visit N]          put a NaN into visit N (corrupt-input test)
//                      [--session-every N]      new radio session every N visits (reconnect test)
//                      [--threads N] [--json OUT.json]
//   Several IQ files: each file is replayed in turn (its own centre from the name, "..._2410MHz.sc16"
//   or "2410000000.sc16"), as visits of one session. --noise S replays S seconds of Gaussian noise
//   instead of a file (centre from --freq).
//
// Without --visit the whole interval is one continuous visit, so its packets can be compared with
// Lightbridge Studio's own offline decode of the same file (tools/lightbridge_compare.py). With
// --visit each visit is a separate tuning: samples are never joined across visits.
// Receive-only; reads sc16 (scaled /32768 as Studio does) or cf32, little-endian.
#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <regex>
#include <set>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;
using Json = nlohmann::json;
using Sample = std::complex<float>;

namespace {
struct Header {
    char magic[4];
    uint32_t kind;
    uint64_t count;
    double rate, center_hz, device_time_s;
    uint64_t visit, session, flags;
};

class Worker {
public:
    Worker(const std::string& bin, const std::string& maps, const std::string& manifest, int threads) {
        int in[2], out[2];
        if (pipe(in) || pipe(out)) throw std::runtime_error("pipe failed");
        posix_spawn_file_actions_t a;
        posix_spawn_file_actions_init(&a);
        posix_spawn_file_actions_adddup2(&a, in[0], STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&a, out[1], STDOUT_FILENO);
        for (int fd : {in[0], in[1], out[0], out[1]}) posix_spawn_file_actions_addclose(&a, fd);
        const std::string t = std::to_string(threads);
        std::vector<const char*> args{bin.c_str(), "--maps", maps.c_str(), "--threads", t.c_str()};
        if (!manifest.empty()) { args.push_back("--manifest"); args.push_back(manifest.c_str()); }
        args.push_back(nullptr);
        if (posix_spawn(&pid_, bin.c_str(), &a, nullptr, const_cast<char* const*>(args.data()), environ))
            throw std::runtime_error("cannot start worker");
        posix_spawn_file_actions_destroy(&a);
        close(in[0]);
        close(out[1]);
        to_ = in[1];
        from_ = fdopen(out[0], "r");
        hello = line();
    }
    ~Worker() {
        if (to_ >= 0) close(to_);
        if (from_) fclose(from_);
        if (pid_ > 0) waitpid(pid_, nullptr, 0);
    }
    Json send(uint32_t kind, const Sample* data, uint64_t count, double rate, double centre, double t, uint64_t visit,
              uint64_t session) {
        Header h{};
        std::memcpy(h.magic, "LBV1", 4);
        h.kind = kind;
        h.count = count;
        h.rate = rate;
        h.center_hz = centre;
        h.device_time_s = t;
        h.visit = visit;
        h.session = session;
        write_all(&h, sizeof h);
        if (count) write_all(data, count * sizeof(Sample));
        return line();
    }
    Json hello;
    // Peak resident memory of the worker process, MB (Linux VmHWM).
    double peak_mb() const {
        std::ifstream f("/proc/" + std::to_string(pid_) + "/status");
        std::string line;
        while (std::getline(f, line))
            if (line.rfind("VmHWM:", 0) == 0) return std::stod(line.substr(6)) / 1024.0;
        return 0;
    }

private:
    void write_all(const void* p, std::size_t n) {
        auto* c = static_cast<const char*>(p);
        while (n) {
            const ssize_t w = ::write(to_, c, n);
            if (w <= 0) throw std::runtime_error("worker write failed");
            c += w;
            n -= std::size_t(w);
        }
    }
    Json line() {
        std::string s;
        int ch;
        while ((ch = fgetc(from_)) != EOF && ch != '\n') s += char(ch);
        if (s.empty()) throw std::runtime_error("worker closed");
        return Json::parse(s);
    }
    pid_t pid_ = -1;
    int to_ = -1;
    FILE* from_ = nullptr;
};

double rate_from_recording(const std::string& path) {
    std::ifstream f(std::filesystem::path(path).parent_path() / "recording.json");
    if (!f) return 0;
    try { Json j; f >> j; return j.at("actual").at("sample_rate_hz").get<double>(); } catch (...) { return 0; }
}
double centre_from_name(const std::string& path) {
    const auto stem = std::filesystem::path(path).stem().string();
    if (!stem.empty() && stem.size() <= 12 && stem.find_first_not_of("0123456789") == std::string::npos) {
        const double hz = std::stod(stem);
        return hz >= 1e8 && hz <= 7e9 ? hz : 0;
    }
    std::smatch m;  // "cap0000_2410MHz", "000153_2458.5MHz_Mini_2"
    if (std::regex_search(stem, m, std::regex("_([0-9]+(\\.[0-9]+)?)MHz"))) return std::stod(m[1]) * 1e6;
    return 0;
}

class Reader {
public:
    explicit Reader(const std::string& path) : file_(path, std::ios::binary) {
        if (!file_) throw std::runtime_error("cannot open " + path);
        sc16_ = std::filesystem::path(path).extension() == ".sc16";
        width_ = sc16_ ? 4 : 8;
        file_.seekg(0, std::ios::end);
        total_ = uint64_t(file_.tellg()) / width_;
    }
    // Gaussian noise at about -60 dBFS per component (no file).
    explicit Reader(uint64_t samples) : noise_(true), total_(samples) {}
    uint64_t total() const { return total_; }
    void read(uint64_t first, std::vector<Sample>& out) {
        if (noise_) {
            std::normal_distribution<float> n(0.f, 1e-3f);
            for (auto& s : out) s = {n(rng_), n(rng_)};
            return;
        }
        file_.seekg(std::streamoff(first * width_));
        if (sc16_) {
            std::vector<int16_t> raw(out.size() * 2);
            file_.read(reinterpret_cast<char*>(raw.data()), std::streamsize(raw.size() * 2));
            for (std::size_t i = 0; i < out.size(); ++i) out[i] = {raw[2 * i] / 32768.f, raw[2 * i + 1] / 32768.f};
        } else {
            file_.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size() * sizeof(Sample)));
        }
        if (!file_) throw std::runtime_error("short read");
    }

private:
    std::ifstream file_;
    bool sc16_ = false, noise_ = false;
    std::size_t width_ = 8;
    uint64_t total_ = 0;
    std::mt19937 rng_{12345};
};
}  // namespace

int main(int argc, char** argv) {
    std::string bin, maps, manifest, json_out;
    std::vector<std::string> paths;
    double rate = 0, centre = 0, start = 0, seconds = 0, visit_s = 0, period_s = 0, declared = 0, noise_s = 0;
    int threads = 4, session_every = 0;
    long nan_visit = -1;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto next = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error("missing value for " + a);
            return argv[++i];
        };
        if (a == "--worker") bin = next();
        else if (a == "--maps") maps = next();
        else if (a == "--manifest") manifest = next();
        else if (a == "--rate") rate = std::stod(next()) * 1e6;
        else if (a == "--freq") centre = std::stod(next()) * 1e6;
        else if (a == "--start") start = std::stod(next());
        else if (a == "--seconds") seconds = std::stod(next());
        else if (a == "--visit") visit_s = std::stod(next());
        else if (a == "--period") period_s = std::stod(next());
        else if (a == "--declared-rate") declared = std::stod(next());
        else if (a == "--nan-visit") nan_visit = std::stol(next());
        else if (a == "--session-every") session_every = std::stoi(next());
        else if (a == "--threads") threads = std::stoi(next());
        else if (a == "--noise") noise_s = std::stod(next());
        else if (a == "--json") json_out = next();
        else if (!a.empty() && a[0] != '-') paths.push_back(a);
        else { std::cerr << "unknown argument " << a << "\n"; return 2; }
    }
    if (bin.empty() || maps.empty() || (paths.empty() && !(noise_s > 0))) {
        std::cerr << "usage: see the header of tools/lightbridge_replay.cpp\n";
        return 2;
    }
    if (!rate && !paths.empty()) rate = rate_from_recording(paths.front());
    if (!rate) rate = 20e6;
    if (!declared) declared = rate;

    // Jobs: one per input; visits inside each. Device time runs on across inputs (1 s apart).
    struct Visit { std::size_t job; uint64_t begin, count; double time; };
    struct Job { std::unique_ptr<Reader> reader; double centre; std::string name; };
    std::vector<Job> jobs;
    std::vector<Visit> visits;
    double clock = 0, span_s = 0;
    const auto plan = [&](Job job) {
        const uint64_t first = uint64_t(start * rate) / 1024 * 1024;  // Studio's rounding
        uint64_t end = job.reader->total();
        if (seconds > 0) end = std::min<uint64_t>(end, first + uint64_t(seconds * rate));
        if (first >= end) return;
        const double base = clock - double(first) / rate;  // single input: device time = file time
        if (visit_s > 0) {
            const double period = period_s > 0 ? period_s : visit_s;
            const uint64_t n = uint64_t(std::llround(visit_s * rate));
            for (double t = 0;; t += period) {
                const uint64_t b = first + uint64_t(std::llround(t * rate));
                if (b + n > end) break;
                visits.push_back({jobs.size(), b, n, base + double(b) / rate});
            }
        } else {
            visits.push_back({jobs.size(), first, end - first, base + double(first) / rate});
        }
        span_s += double(end - first) / rate;
        clock = base + double(end) / rate + 1.0;
        jobs.push_back(std::move(job));
    };
    if (noise_s > 0) plan({std::make_unique<Reader>(uint64_t(noise_s * rate)), centre, "noise"});
    for (const auto& p : paths) {
        const double c = paths.size() == 1 && centre ? centre : centre_from_name(p);
        if (!c) { std::cerr << "no centre frequency for " << p << "\n"; return 2; }
        plan({std::make_unique<Reader>(p), c, p});
    }

    Worker worker(bin, maps, manifest, threads);
    if (!worker.hello.value("ready", false)) {
        std::cout << Json{{"ready", false}, {"hello", worker.hello}}.dump() << "\n";
        return 1;
    }
    const auto t0 = std::chrono::steady_clock::now();
    Json packets = Json::array(), errors = Json::array();
    Json last_stats;
    uint64_t session = 1, samples = 0;
    double processing_ms = 0, max_visit_ms = 0;
    std::map<std::string, uint64_t> labels;
    std::map<uint64_t, std::size_t> per_visit;
    std::map<std::string, std::size_t> per_input;
    constexpr uint64_t kMessage = 8000000;
    std::vector<Sample> buf;
    const auto collect = [&](const Json& r) {
        processing_ms += r.value("processing_ms", 0.0);
        if (r.contains("packets"))
            for (auto p : r["packets"]) {
                ++labels[p.value("command_label", std::string())];
                const uint64_t v = p.value("visit", uint64_t{0});
                ++per_visit[v];
                if (v >= 1 && v <= visits.size()) ++per_input[jobs[visits[v - 1].job].name];
                packets.push_back(std::move(p));
            }
        if (r.contains("stats")) last_stats = r["stats"];
        if (!r.value("ok", false) && (r.contains("error") || r.contains("skipped")))
            errors.push_back({{"visit", r.value("visit", 0)}, {"error", r.value("error", r.value("skipped", std::string()))}});
    };
    for (std::size_t v = 0; v < visits.size(); ++v) {
        if (session_every > 0 && v > 0 && v % std::size_t(session_every) == 0) ++session;
        const auto& visit = visits[v];
        auto& job = jobs[visit.job];
        const auto visit_start = std::chrono::steady_clock::now();
        for (uint64_t off = 0; off < visit.count; off += kMessage) {
            const uint64_t m = std::min(kMessage, visit.count - off);
            buf.resize(m);
            job.reader->read(visit.begin + off, buf);
            if (long(v) == nan_visit && off == 0) buf[m / 2] = {std::numeric_limits<float>::quiet_NaN(), 0};
            collect(worker.send(1, buf.data(), m, declared, job.centre, visit.time + double(off) / rate, v + 1, session));
            samples += m;
        }
        collect(worker.send(2, nullptr, 0, declared, job.centre, visit.time + double(visit.count) / rate, v + 1, session));
        max_visit_ms = std::max(max_visit_ms,
                                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - visit_start).count());
    }
    const double worker_peak_mb = worker.peak_mb();
    collect(worker.send(3, nullptr, 0, declared, centre, clock, visits.size() + 1, session));
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    // OSD (09/01) refresh: how often the position/attitude would update in the panel.
    std::set<uint64_t> osd_visits;
    std::set<std::string> unique;
    for (const auto& p : packets) {
        if (p.value("command_set", 0) == 9 && p.value("command_id", 0) == 1) osd_visits.insert(p.value("visit", uint64_t{0}));
        unique.insert(p.value("hex", std::string()) + "@" + std::to_string(std::llround(p.value("device_time_s", 0.0) * 1e3)));
    }
    const double observed_s = double(samples) / rate;
    std::size_t visits_with_packets = 0;
    for (const auto& [v, c] : per_visit) visits_with_packets += c > 0;
    Json summary = {{"inputs", jobs.size()}, {"file", jobs.empty() ? std::string() : jobs.front().name},
                    {"rate_hz", rate}, {"declared_rate_hz", declared},
                    {"centre_hz", jobs.empty() ? 0.0 : jobs.front().centre}, {"start_s", start},
                    {"span_s", span_s}, {"visit_s", visit_s}, {"period_s", period_s > 0 ? period_s : visit_s},
                    {"visits", visits.size()}, {"visits_with_packets", visits_with_packets},
                    {"visits_with_osd", osd_visits.size()}, {"observed_s", observed_s}, {"packets", packets.size()},
                    {"unique_packets", unique.size()}, {"duplicates", packets.size() - unique.size()},
                    {"packets_per_observed_s", observed_s > 0 ? packets.size() / observed_s : 0},
                    {"packets_per_wall_s", span_s > 0 ? packets.size() / span_s : 0},
                    {"processing_s", processing_ms / 1e3}, {"wall_s", wall}, {"max_visit_ms", max_visit_ms},
                    {"realtime_factor", observed_s > 0 ? processing_ms / 1e3 / observed_s : 0},
                    {"labels", labels}, {"inputs_with_packets", per_input}, {"errors", errors},
                    {"worker", last_stats}, {"worker_peak_mb", worker_peak_mb}, {"maps", worker.hello["maps"]}};
    std::cout << summary.dump() << "\n";
    if (!json_out.empty()) {
        std::ofstream f(json_out);
        f << Json{{"summary", summary}, {"packets", packets}}.dump(1) << "\n";
    }
    return 0;
}
